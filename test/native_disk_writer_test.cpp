/* vim:set ts=2 sw=2 sts=2 et: */
/**
 * \author     Marcus Holland-Moritz (github@mhxnet.de)
 * \copyright  Copyright (c) Marcus Holland-Moritz
 *
 * This file is part of dwarfs.
 *
 * dwarfs is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * dwarfs is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with dwarfs.  If not, see <https://www.gnu.org/licenses/>.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <functional>
#include <future>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <system_error>
#include <unordered_map>
#include <utility>
#include <vector>

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <fmt/format.h>

#ifndef _WIN32
#include <sys/stat.h>
#include <unistd.h>
#endif

#include <dwarfs/error.h>
#include <dwarfs/file_util.h>
#include <dwarfs/portability/windows.h>
#include <dwarfs/scope_exit.h>
#include <dwarfs/synchronized.h>
#include <dwarfs/util.h>
#include <dwarfs/utility/detail/filesystem_writer.h>
#include <dwarfs/utility/filesystem_extractor.h>

#include <dwarfs/utility/internal/native_disk_writer.h>

#include "test_helpers.h"
#include "test_logger.h"

using namespace dwarfs;
using namespace dwarfs::utility;
using namespace dwarfs::utility::detail;
namespace fs = std::filesystem;

namespace {

struct data_block {
  file_off_t offset;
  std::string bytes;
};

struct file_data {
  file_stat::off_type size;
  std::vector<data_block> blocks;
  std::optional<size_t> fail_after{};
  std::function<void()> before_read{};
  std::function<void()> on_destroy{};
};

class test_data_cursor final : public file_data_cursor {
 public:
  test_data_cursor(file_data data, std::atomic<size_t>& live_cursors)
      : data_{std::move(data)}
      , live_cursors_{live_cursors} {
    ++live_cursors_;
  }

  ~test_data_cursor() override {
    --live_cursors_;

    if (data_.on_destroy) {
      data_.on_destroy();
    }
  }

  std::optional<file_data_block> next() override {
    if (index_ == 0 && data_.before_read) {
      data_.before_read();
    }

    if (data_.fail_after == index_) {
      DWARFS_THROW(dwarfs::runtime_error, "injected read error");
    }

    if (index_ == data_.blocks.size()) {
      return std::nullopt;
    }

    auto const& block = data_.blocks[index_++];

    return file_data_block{
        block.offset,
        std::span(reinterpret_cast<uint8_t const*>(block.bytes.data()),
                  block.bytes.size())};
  }

 private:
  file_data data_;
  std::atomic<size_t>& live_cursors_;
  size_t index_{0};
};

class test_data_source final : public file_data_source {
 public:
  prepared_file_data
  prepare_file(file_stat::ino_type inode, file_data_mode mode) override {
    EXPECT_EQ(file_data_mode::data_extents_only, mode);
    prepared.push_back(inode);
    auto const& data = files.at(inode);

    return {.extents = {{extent_kind::data, {0, data.size}}},
            .contents = std::make_unique<test_data_cursor>(data, live_cursors)};
  }

  std::unordered_map<file_stat::ino_type, file_data> files;
  std::vector<file_stat::ino_type> prepared;
  std::atomic<size_t> live_cursors{0};
};

filesystem_entry
make_entry(std::string path, file_stat::ino_type inode,
           file_stat::mode_type mode, file_stat::off_type size = 0,
           file_stat::nlink_type nlink = 1,
           file_stat::time_type mtime = 12345) {
  file_stat stat;
  stat.set_ino(inode);
  stat.set_mode(mode);
  stat.set_size(size);
  stat.set_nlink(nlink);
#ifdef _WIN32
  stat.set_uid(0);
  stat.set_gid(0);
#else
  stat.set_uid(::geteuid());
  stat.set_gid(::getegid());
#endif
  stat.set_atime(mtime);
  stat.set_mtime(mtime);
  stat.set_ctime(mtime);

  return {.path = std::move(path), .stat = std::move(stat)};
}

// Fail instead of hanging the test if two independent files cannot be read
// concurrently, e.g. if hardlink aliases occupy all remaining workers.
class read_barrier {
 public:
  void wait() {
    auto arrived = arrived_.lock();
    ++*arrived;
    cv_.notify_all();

    if (!arrived.wait_for(cv_, std::chrono::seconds(10),
                          [&] { return *arrived == 2; })) {
      DWARFS_THROW(dwarfs::runtime_error,
                   "timed out waiting for another writer");
    }
  }

 private:
  synchronized<size_t> arrived_{0};
  std::condition_variable cv_;
};

class native_disk_writer_test : public ::testing::TestWithParam<size_t> {
 protected:
  void SetUp() override {
    writer_ = utility::internal::make_native_disk_writer(
        lgr_, os_, destination_.path(), GetParam());
  }

  void begin(filesystem_extractor_options const& opts = {}) {
    source_.prepared.clear();
    progress_ = 0;

    auto const caps = writer_->begin(
        source_, opts, [this](uint64_t bytes) { progress_ += bytes; });

    EXPECT_EQ(!opts.disable_hardlinks, caps.supports_hardlinks);
    EXPECT_EQ(file_data_mode::data_extents_only, caps.data_mode);
  }

  void submit_directories(std::vector<filesystem_entry> entries = {}) {
    auto const count = entries.size();
    writer_->submit_directories(count, [entries = std::move(entries)](
                                           size_t i) { return entries.at(i); });
  }

  filesystem_entry
  add_file(std::string path, file_stat::ino_type inode, std::string data) {
    auto const size = static_cast<file_stat::off_type>(data.size());
    source_.files.emplace(inode, file_data{size, {{0, std::move(data)}}});
    return make_entry(std::move(path), inode, posix_file_type::regular | 0644,
                      size);
  }

  bool finish() {
    auto const success = writer_->finish();
    EXPECT_EQ(0, source_.live_cursors.load());
    return success;
  }

  void abort() {
    writer_->abort();
    EXPECT_EQ(0, source_.live_cursors.load());
  }

  test::test_logger lgr_;
  test::os_access_mock os_;
  temporary_directory destination_{"dwarfs"};
  test_data_source source_;
  std::atomic<uint64_t> progress_{0};
  std::unique_ptr<filesystem_writer> writer_;
};

} // namespace

TEST_P(native_disk_writer_test, existing_symlinks) {
  temporary_directory outside("dwarfs");
  auto const external_file = outside.path() / "file";
  auto const dir = destination_.path() / "dir";
  auto const file = destination_.path() / "file";
  auto const dir_link = destination_.path() / "dir-link";
  dwarfs::write_file(external_file, "outside");

  std::error_code ec;
  fs::create_directory_symlink(outside.path(), dir, ec);

  if (ec) {
    GTEST_SKIP() << "directory symlinks unavailable: " << ec.message();
  }

  fs::create_symlink(external_file, file);
  fs::create_directory_symlink(outside.path(), dir_link);

  auto const directory =
      make_entry("dir", 1, posix_file_type::directory | 0755);
  auto const entries = {add_file("dir/file", 2, "inside"),
                        add_file("file", 3, "inside"),
                        add_file("dir-link", 4, "inside")};

  auto extract = [&] {
    begin();
    submit_directories({directory});

    for (auto const& entry : entries) {
      writer_->submit(entry, {});
    }

    return finish();
  };

  // Existing leaf symlinks can be replaced, but must never be followed.
  ASSERT_TRUE(extract());

  // No cached directory handle may survive the extraction session. Replace
  // a previously visited directory with a symlink before reusing the writer.
  auto const saved = destination_.path() / "saved";
  fs::rename(dir, saved);
  fs::create_directory_symlink(outside.path(), dir);
  ASSERT_TRUE(extract());
  writer_->close();

  EXPECT_EQ("inside", dwarfs::read_file(saved / "file"));
  EXPECT_FALSE(fs::is_symlink(dir));
  EXPECT_FALSE(fs::is_symlink(file));
  EXPECT_FALSE(fs::is_symlink(dir_link));
  EXPECT_TRUE(fs::is_regular_file(dir_link));
  EXPECT_EQ("inside", dwarfs::read_file(dir_link));
  EXPECT_EQ("inside", dwarfs::read_file(file));
  EXPECT_EQ("inside", dwarfs::read_file(dir / "file"));
  EXPECT_EQ("outside", dwarfs::read_file(external_file));
}

#ifndef _WIN32
TEST_P(native_disk_writer_test, masked_metadata) {
  auto const old_mask = ::umask(0027);
  scope_exit restore_mask([&] { ::umask(old_mask); });

  auto dir = make_entry("dir", 1, posix_file_type::directory | 01777);
  auto file = add_file("dir/file", 2, "data");
  file.stat.set_mode(posix_file_type::regular | 06777);
  auto link = make_entry("dir/link", 3, posix_file_type::symlink | 0777, 4);
  link.symlink_target = "file";

  auto const uid = ::geteuid();
  auto const gid = ::getegid();
  for (auto* entry : {&dir, &file, &link}) {
    entry->stat.set_uid(uid == 0 ? 1 : 0);
    entry->stat.set_gid(gid == 0 ? 1 : 0);
  }

  begin({.same_owner = false, .same_permissions = false});
  submit_directories({dir});
  writer_->submit(file, {});
  writer_->submit(link, {});
  ASSERT_TRUE(finish());

  auto const root = destination_.path();
  EXPECT_EQ(0027, ::umask(0027));
  for (auto const* entry : {&dir, &file, &link}) {
    struct ::stat st;
    ASSERT_EQ(0, ::lstat((root / entry->path).c_str(), &st));
    EXPECT_EQ(uid, st.st_uid);
    if (!entry->stat.is_symlink()) {
      EXPECT_EQ(0750, st.st_mode & 07777);
      EXPECT_EQ(entry->stat.mtime(), st.st_mtime);
    }
  }
  EXPECT_THAT(lgr_.as_string(),
              ::testing::Not(::testing::HasSubstr("cannot restore ownership")));
}

TEST_P(native_disk_writer_test, fifo) {
#ifdef __APPLE__
  // Don't negate __builtin_available, or Clang will complain.
  if (__builtin_available(macOS 13.0, *)) {
    // Supported.
  } else {
    GTEST_SKIP() << "mkfifoat requires macOS 13";
  }
#endif

  // Exercise both the creation mode and restoration of bits masked by umask.
  // The writer must not change the process umask to work around this.
  auto const old_mask = ::umask(0);
  scope_exit restore_mask([&] { ::umask(old_mask); });

  for (auto const mask : {mode_t{0}, mode_t{0077}}) {
    SCOPED_TRACE(mask);
    ::umask(mask);

    for (auto const mode : {0640, 0000, 0666}) {
      SCOPED_TRACE(mode);
      auto const entry = make_entry("pipe", 1, posix_file_type::fifo | mode);

      for (bool const same_permissions : {true, false}) {
        SCOPED_TRACE(same_permissions);
        begin({.same_permissions = same_permissions});
        submit_directories();
        writer_->submit(entry, {});
        ASSERT_TRUE(finish());
        EXPECT_EQ(mask, ::umask(mask));

        auto const status = fs::symlink_status(destination_.path() / "pipe");
        EXPECT_EQ(fs::file_type::fifo, status.type());
        auto const expected = same_permissions ? mode : mode & ~mask;
        EXPECT_EQ(static_cast<fs::perms>(expected), status.permissions());
      }
    }
  }

  writer_->close();
}
#endif

TEST_P(native_disk_writer_test, read_error) {
  std::string const first(4096, 'a');
  std::string const second(4096, 'b');
  auto const bad = make_entry("bad", 1, posix_file_type::regular | 0644,
                              first.size() + second.size(), 3);
  auto const good = add_file("good", 2, "inside");
  auto const empty = make_entry("empty", 3, posix_file_type::regular | 0644);

  auto extract = [&](bool continue_on_error) {
    begin({.continue_on_error = continue_on_error});
    submit_directories();
    writer_->submit(bad, [i = 0]() mutable -> std::optional<std::string> {
      if (i < 2) {
        return fmt::format("alias{}", ++i);
      }
      return std::nullopt;
    });
    writer_->submit(good, {});
    writer_->submit(empty, {});
    return finish();
  };

  // Run the recoverable case first so that the failed primary and its aliases
  // do not already exist. Reuse the same writer after each error.
  for (bool const continue_on_error : {true, false}) {
    SCOPED_TRACE(continue_on_error);

    source_.files[1] = {bad.stat.size(), {{0, first}, {4096, second}}, 1};

    if (continue_on_error) {
      EXPECT_FALSE(extract(true));
      EXPECT_FALSE(fs::exists(destination_.path() / "bad"));
      EXPECT_FALSE(fs::exists(destination_.path() / "alias1"));
      EXPECT_FALSE(fs::exists(destination_.path() / "alias2"));
      EXPECT_EQ("inside", dwarfs::read_file(destination_.path() / "good"));
      EXPECT_EQ(0, fs::file_size(destination_.path() / "empty"));
      EXPECT_EQ(first.size() + good.stat.size(), progress_.load());
      EXPECT_THAT(source_.prepared, ::testing::ElementsAre(1, 2));
    } else {
      EXPECT_THAT([&] { extract(false); },
                  ::testing::ThrowsMessage<dwarfs::runtime_error>(
                      ::testing::HasSubstr("injected read error")));
      abort();
      EXPECT_GE(progress_.load(), first.size());
      EXPECT_LT(progress_.load(),
                first.size() + second.size() + good.stat.size());
    }

    // Both error paths must release all read leases before the writer can
    // be used again.
    source_.files.at(1).fail_after.reset();
    ASSERT_TRUE(extract(continue_on_error));
    EXPECT_EQ(first.size() + second.size() + good.stat.size(),
              progress_.load());
    EXPECT_THAT(source_.prepared, ::testing::ElementsAre(1, 2));
    EXPECT_EQ(first + second, dwarfs::read_file(destination_.path() / "bad"));
    EXPECT_TRUE(fs::equivalent(destination_.path() / "bad",
                               destination_.path() / "alias1"));
    EXPECT_TRUE(fs::equivalent(destination_.path() / "bad",
                               destination_.path() / "alias2"));
  }
}

TEST_P(native_disk_writer_test, metadata_warning) {
  auto file = add_file("file", 1, "inside");
  auto dir = make_entry("dir", 2, posix_file_type::directory | 0755);

  // Reject invalid nanoseconds before passing them to a platform API.
  file.stat.set_mtimespec(12345, 1000000000);
  dir.stat.set_mtimespec(12345, 1000000000);

  begin();
  submit_directories({dir});
  writer_->submit(file, {});
  ASSERT_TRUE(finish());
  EXPECT_EQ("inside", dwarfs::read_file(destination_.path() / "file"));
  EXPECT_TRUE(fs::is_directory(destination_.path() / "dir"));
  EXPECT_EQ(6, progress_.load());
  EXPECT_THAT(lgr_.as_string(),
              ::testing::HasSubstr("cannot restore metadata"));
}

TEST_P(native_disk_writer_test, directory_replay) {
  auto const directory =
      make_entry("dir", 1, posix_file_type::directory | 0755, 0, 1, 12345);
  auto const child =
      make_entry("dir/sub", 2, posix_file_type::directory | 0755, 0, 1, 23456);
  auto const missing_parent =
      make_entry("missing/child", 3, posix_file_type::directory | 0755);
  auto const untouched =
      make_entry("untouched", 4, posix_file_type::directory | 0755);

  for (bool const fail : {false, true}) {
    SCOPED_TRACE(fail);

    std::vector<size_t> replayed;
    bool replay = false;
    begin();
    scope_exit cleanup([&] { writer_->abort(); });

    auto source = [&](size_t i) -> std::optional<filesystem_entry> {
      if (replay) {
        replayed.push_back(i);
      }

      switch (i) {
      case 0:
        return directory;
      case 1:
        return std::nullopt;
      case 2:
        return child;
      case 3:
        return missing_parent;
      case 4:
        return untouched;
      default:
        throw std::out_of_range("unexpected directory index");
      }
    };

    if (fail) {
      EXPECT_THROW(
          {
            writer_->submit_directories(5, source);
            replay = true;
            finish();
          },
          fs::filesystem_error);
      replay = true;
      abort();
    } else {
      writer_->submit_directories(3, source);
      replay = true;
      ASSERT_TRUE(finish());
    }

    EXPECT_THAT(replayed, ::testing::ElementsAre(2, 1, 0));

    for (auto const& expected : {directory, child}) {
      file_stat const actual(destination_.path() / expected.path);
      ASSERT_FALSE(actual.error()) << expected.path;
      EXPECT_EQ(expected.stat.mtime(), actual.mtime()) << expected.path;
    }

    EXPECT_FALSE(fs::exists(destination_.path() / untouched.path));
    EXPECT_FALSE(fs::exists(destination_.path() / missing_parent.path));

#ifdef _WIN32
    // Directory replay can populate the cache on both finish and abort.
    // Neither operation may leave a cached handle pinning a directory.
    auto const dir = destination_.path() / directory.path;
    auto const renamed = destination_.path() / "renamed";
    fs::rename(dir, renamed);
    fs::rename(renamed, dir);
#endif
  }
}

TEST_P(native_disk_writer_test, invalid_root) {
  auto const file = destination_.path() / "file";
  dwarfs::write_file(file, "outside");

  EXPECT_THROW(utility::internal::make_native_disk_writer(
                   lgr_, os_, destination_.path() / "missing", 1),
               fs::filesystem_error);
  EXPECT_THROW(utility::internal::make_native_disk_writer(lgr_, os_, file, 1),
               fs::filesystem_error);
  EXPECT_EQ("outside", dwarfs::read_file(file));

  auto const entry = add_file("extracted", 1, "inside");
  begin();
  submit_directories();
  writer_->submit(entry, {});
  ASSERT_TRUE(finish());
  EXPECT_EQ("inside", dwarfs::read_file(destination_.path() / "extracted"));
}

#ifdef _WIN32
TEST_P(native_disk_writer_test, unpinned_root_ancestor) {
  auto const ancestor = destination_.path() / "ancestor";
  auto const root = ancestor / "root";
  ASSERT_TRUE(fs::create_directories(root));

  writer_ =
      utility::internal::make_native_disk_writer(lgr_, os_, root, GetParam());

  // The writer must not hold an ancestor handle that denies delete sharing.
  // Opening with DELETE access is sufficient to check this without relying
  // on whether the filesystem permits renaming a directory with open children.
  auto const handle = ::CreateFileW(
      ancestor.c_str(), DELETE,
      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
      OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
  ASSERT_NE(INVALID_HANDLE_VALUE, handle);
  scope_exit close_ancestor([&] { ::CloseHandle(handle); });

  auto const directory =
      make_entry("dir", 1, posix_file_type::directory | 0755);
  auto const entry = add_file("dir/file", 2, "inside");
  begin();
  submit_directories({directory});
  writer_->submit(entry, {});
  ASSERT_TRUE(finish());
  EXPECT_EQ("inside", dwarfs::read_file(root / "dir" / "file"));
}

TEST_P(native_disk_writer_test, selected_root_symlink) {
  auto const target = destination_.path() / "target";
  auto const link = destination_.path() / "link";
  ASSERT_TRUE(fs::create_directories(target / "sub"));
  std::error_code ec;
  fs::create_directory_symlink(target, link, ec);
  if (ec) {
    GTEST_SKIP() << "directory symlinks unavailable: " << ec.message();
  }

  // The explicitly selected output path may itself be a symlink, or have
  // one in an ancestor. Image entry paths must still reject such parents.
  auto const entry = add_file("file", 1, "inside");
  for (auto const& root : {link, link / "sub" / "."}) {
    SCOPED_TRACE(root);
    writer_ =
        utility::internal::make_native_disk_writer(lgr_, os_, root, GetParam());
    begin();
    submit_directories();
    writer_->submit(entry, {});
    ASSERT_TRUE(finish());
    EXPECT_TRUE(fs::is_symlink(link));
  }
  EXPECT_EQ("inside", dwarfs::read_file(target / "file"));
  EXPECT_EQ("inside", dwarfs::read_file(target / "sub" / "file"));
}
#endif

TEST_P(native_disk_writer_test, invalid_path) {
  std::vector<std::string> paths{
      "",          ".",           "..",
      "/absolute", "dir/../file", "dir/./file",
      "dir//file", "dir/",        std::string{"embedded\0nul", 12},
  };

  for (auto const& path : paths) {
    SCOPED_TRACE(path);
    begin();
    submit_directories();
    auto const entry = make_entry(path, 1, posix_file_type::regular | 0644, 1);
    EXPECT_THAT([&] { writer_->submit(entry, {}); },
                ::testing::ThrowsMessage<fs::filesystem_error>(
                    ::testing::HasSubstr("invalid extraction path")));
    abort();
    EXPECT_TRUE(source_.prepared.empty());
    EXPECT_TRUE(fs::is_empty(destination_.path()));
  }
}

TEST_P(native_disk_writer_test, valid_path_components) {
  std::vector<std::string> names{"file",    ".hidden", "a b",      "a..b",
                                 "console", "COM10",   "LPT1x.txt"};
#ifndef _WIN32
  names.insert(names.end(), {"a\\b", "Foo::Bar.3pm", "a?b", "CON", "file."});
#endif

  begin();
  submit_directories({make_entry("dir", 1, posix_file_type::directory | 0755)});
  for (size_t i = 0; i < names.size(); ++i) {
    writer_->submit(add_file("dir/" + names[i], i + 2, "inside"), {});
  }
  ASSERT_TRUE(finish());

  for (auto const& name : names) {
    EXPECT_EQ("inside", dwarfs::read_file(destination_.path() / "dir" / name));
  }
}

#ifdef _WIN32
TEST_P(native_disk_writer_test, windows_filename_translation) {
  std::vector<std::pair<std::string, std::string>> const names{
      {"Foo::Bar.3pm", "Foo__Bar.3pm"},
      {"system-systemd\\x2dcryptsetup.slice",
       "system-systemd_x2dcryptsetup.slice"},
      {"invalid?name", "invalid_name"},
      {"a<>*\"|", "a_____"},
      {"dir\\..\\file", "dir_.._file"},
      {"\\absolute", "_absolute"},
      {"C:relative", "C_relative"},
      {"trailing.", "trailing_"},
      {"space at end ", "space at end_"},
      {"... ", "____"},
      {"control\x01", "control_"},
      {"CON", "_CON"},
      {"con.txt", "_con.txt"},
      {"aux.c", "_aux.c"},
      {"NUL .txt", "_NUL .txt"},
      {"LPT9.txt", "_LPT9.txt"},
      {"COM\xc2\xb9.txt", "_COM\xc2\xb9.txt"},
      {"CONIN$", "_CONIN$"},
      {"CONOUT$.txt", "_CONOUT$.txt"},
  };

  begin();
  submit_directories(
      {make_entry("dir?", 1, posix_file_type::directory | 0755),
       make_entry("dir?/AUX", 2, posix_file_type::directory | 0755),
       make_entry("C:", 3, posix_file_type::directory | 0755)});

  for (size_t i = 0; i < names.size(); ++i) {
    writer_->submit(
        add_file("dir?/AUX/" + names[i].first, i + 4, names[i].first), {});
  }

  auto primary = add_file("C:/primary?", names.size() + 4, "hardlink");
  primary.stat.set_nlink(3);
  writer_->submit(primary, [index = 0]() mutable -> std::optional<std::string> {
    switch (index++) {
    case 0:
      return "C:/primary:";
    case 1:
      return "dir?/AUX/alias:";
    default:
      return std::nullopt;
    }
  });
  writer_->submit(add_file("unaffected", names.size() + 5, "unaffected"), {});
  ASSERT_TRUE(finish());

  auto const root = destination_.path();
  for (auto const& [original, translated] : names) {
    SCOPED_TRACE(original);
    EXPECT_EQ(original,
              dwarfs::read_file(root / "dir_" / "_AUX" /
                                fs::path(string_to_u8string(translated))));
  }
  EXPECT_TRUE(fs::equivalent(root / "C_" / "primary_",
                             root / "dir_" / "_AUX" / "alias_"));
  EXPECT_EQ("unaffected", dwarfs::read_file(root / "unaffected"));
}

TEST_P(native_disk_writer_test, windows_symlink_target_translation) {
  auto const root = destination_.path();
  std::error_code ec;
  fs::create_symlink("missing", root / "probe", ec);
  if (ec) {
    GTEST_SKIP() << "file symlinks unavailable: " << ec.message();
  }
  fs::remove(root / "probe");

  begin();
  submit_directories(
      {make_entry("dir?", 1, posix_file_type::directory | 0755),
       make_entry("dir?/AUX", 2, posix_file_type::directory | 0755),
       make_entry("other", 3, posix_file_type::directory | 0755)});
  writer_->submit(add_file("dir?/AUX/Foo\\Bar", 4, "target"), {});
  std::string const target = "../dir?/AUX/Foo\\Bar";
  auto entry = make_entry("other/link?", 5, posix_file_type::symlink | 0777,
                          static_cast<file_stat::off_type>(target.size()));
  entry.symlink_target = target;
  entry.symlink_target_style = reader::path_style::posix;
  entry.symlink_type = symlink_target_type::file;
  writer_->submit(std::move(entry), {});
  ASSERT_TRUE(finish());

  auto const link = root / "other" / "link_";
  EXPECT_EQ(fs::path(L"..\\dir_\\_AUX\\Foo_Bar"), fs::read_symlink(link));
  EXPECT_EQ("target", dwarfs::read_file(link));
}
#endif

TEST_P(native_disk_writer_test, invalid_symlink_target) {
  std::vector<std::string> targets{std::string{"embedded\0nul", 12}};
  for (auto const& target : targets) {
    SCOPED_TRACE(target);
    begin();
    submit_directories();
    auto entry = make_entry("link", 1, posix_file_type::symlink | 0777,
                            static_cast<file_stat::off_type>(target.size()));
    entry.symlink_target = target;
    writer_->submit(std::move(entry), {});
    EXPECT_THAT([&] { finish(); },
                ::testing::ThrowsMessage<fs::filesystem_error>(
                    ::testing::HasSubstr("invalid symlink target")));
    abort();
    EXPECT_TRUE(fs::is_empty(destination_.path()));
  }
}

TEST_P(native_disk_writer_test, unrepresentable_symlink_target) {
  std::string const target(32768, 'a');

  begin();
  submit_directories();
  auto entry = make_entry("link", 1, posix_file_type::symlink | 0777,
                          static_cast<file_stat::off_type>(target.size()), 2);
  entry.symlink_target = target;
  writer_->submit(entry,
                  [done = false]() mutable -> std::optional<std::string> {
                    if (std::exchange(done, true)) {
                      return std::nullopt;
                    }
                    return "alias";
                  });
  writer_->submit(add_file("independent", 2, "inside"), {});
  EXPECT_FALSE(finish());

  auto const root = destination_.path();
  EXPECT_FALSE(fs::exists(fs::symlink_status(root / "link")));
  EXPECT_FALSE(fs::exists(fs::symlink_status(root / "alias")));
  EXPECT_EQ("inside", dwarfs::read_file(root / "independent"));
  EXPECT_EQ(6, progress_.load());
}

#ifdef _WIN32
TEST_P(native_disk_writer_test, unsupported_windows_entries) {
  begin();
  submit_directories();
  writer_->submit(make_entry("fifo", 1, posix_file_type::fifo | 0644), {});

  auto entry = make_entry("link", 2, posix_file_type::symlink | 0777, 12);
  entry.symlink_target = "//host/share";
  writer_->submit(std::move(entry), {});
  writer_->submit(add_file("independent", 3, "inside"), {});
  EXPECT_FALSE(finish());

  auto const root = destination_.path();
  EXPECT_FALSE(fs::exists(root / "fifo"));
  EXPECT_FALSE(fs::exists(fs::symlink_status(root / "link")));
  EXPECT_EQ("inside", dwarfs::read_file(root / "independent"));
  EXPECT_THAT(lgr_.as_string(), ::testing::HasSubstr("2 error(s)"));
}
#endif

#ifndef _WIN32
TEST_P(native_disk_writer_test, posix_symlink_target) {
  begin();
  submit_directories();
  auto entry = make_entry("link", 1, posix_file_type::symlink | 0777, 9);
  entry.symlink_target = "dir\\file.";
  writer_->submit(std::move(entry), {});
  ASSERT_TRUE(finish());
  EXPECT_EQ(fs::path("dir\\file."),
            fs::read_symlink(destination_.path() / "link"));
}
#endif

TEST_P(native_disk_writer_test, invalid_directory_path) {
  auto const dir = make_entry("dir", 1, posix_file_type::directory | 0755);
  auto const invalid =
      make_entry("dir//nested", 2, posix_file_type::directory | 0755);
  begin();
  EXPECT_THAT([&] { submit_directories({dir, invalid}); },
              ::testing::ThrowsMessage<fs::filesystem_error>(
                  ::testing::HasSubstr("invalid extraction path")));
  abort();
  EXPECT_FALSE(fs::exists(destination_.path() / "dir" / "nested"));
}

TEST_P(native_disk_writer_test, invalid_hardlink_path) {
  auto const dir = make_entry("dir", 1, posix_file_type::directory | 0755);
  auto const primary =
      make_entry("primary", 2, posix_file_type::regular | 0644, 0, 2);

  begin();
  submit_directories({dir});
  writer_->submit(primary,
                  [done = false]() mutable -> std::optional<std::string> {
                    if (std::exchange(done, true)) {
                      return std::nullopt;
                    }
                    return "dir//alias";
                  });
  EXPECT_THAT([&] { finish(); },
              ::testing::ThrowsMessage<fs::filesystem_error>(
                  ::testing::HasSubstr("invalid extraction path")));
  abort();
  EXPECT_TRUE(fs::exists(destination_.path() / "primary"));
  EXPECT_FALSE(fs::exists(destination_.path() / "dir" / "alias"));
}

TEST_P(native_disk_writer_test, nonsequential_file_blocks) {
  auto const entry = make_entry("file", 1, posix_file_type::regular | 0644, 24);
  source_.files[1] = {entry.stat.size(),
                      {{12, "tail"}, {0, "head"}, {4, "next"}, {22, ""}}};

  begin();
  submit_directories();
  writer_->submit(entry, {});
  ASSERT_TRUE(finish());

  auto const expected =
      "headnext" + std::string(4, '\0') + "tail" + std::string(8, '\0');
  EXPECT_EQ(expected, dwarfs::read_file(destination_.path() / "file"));
  EXPECT_EQ(12, progress_.load());
}

TEST_P(native_disk_writer_test, invalid_file_data_range) {
  auto const entry = make_entry("file", 1, posix_file_type::regular | 0644, 4);

  for (file_off_t const offset : {-1, 5, 3}) {
    SCOPED_TRACE(offset);
    source_.files[1] = {entry.stat.size(), {{offset, "xx"}}};
    begin();
    submit_directories();
    writer_->submit(entry, {});
    EXPECT_THAT([&] { finish(); },
                ::testing::ThrowsMessage<dwarfs::runtime_error>(
                    ::testing::HasSubstr("invalid file data range")));
    abort();
    EXPECT_EQ(0, progress_.load());
  }

  source_.files[1] = {entry.stat.size(), {{0, "good"}}};
  begin();
  submit_directories();
  writer_->submit(entry, {});
  ASSERT_TRUE(finish());
  EXPECT_EQ("good", dwarfs::read_file(destination_.path() / "file"));
}

TEST_P(native_disk_writer_test, unsafe_parent) {
  temporary_directory outside("dwarfs");
  auto const dir = destination_.path() / "dir";
  fs::create_directories(outside.path() / "sub");
  dwarfs::write_file(outside.path() / "file", "outside");
  dwarfs::write_file(outside.path() / "sub" / "file", "outside");
  fs::create_directory(dir);
  std::error_code ec;
  fs::create_directory_symlink(outside.path(), dir / "link", ec);
  if (ec) {
    GTEST_SKIP() << "directory symlinks unavailable: " << ec.message();
  }

  // Reject symlinks in both the final and intermediate parent components,
  // including when creating a symlink.
  auto link =
      make_entry("dir/link/sub/symlink", 4, posix_file_type::symlink | 0777, 4);
  link.symlink_target = "file";
  link.symlink_type = symlink_target_type::file;
  auto const entries = {add_file("dir/link/file", 1, "inside"),
                        add_file("dir/link/sub/file", 2, "inside"), link};

  for (auto const& entry : entries) {
    SCOPED_TRACE(entry.path);
    begin();
    submit_directories();
    writer_->submit(entry, {});
    EXPECT_THROW(finish(), fs::filesystem_error);
    abort();
    EXPECT_EQ("outside", dwarfs::read_file(outside.path() / "file"));
    EXPECT_EQ("outside", dwarfs::read_file(outside.path() / "sub" / "file"));
    EXPECT_FALSE(
        fs::exists(fs::symlink_status(outside.path() / "sub" / "symlink")));
    EXPECT_TRUE(fs::is_symlink(dir / "link"));
  }

  fs::create_directory(dir / "sub");
  auto const entry = add_file("dir/sub/file", 3, "inside");
  begin();
  submit_directories();
  writer_->submit(entry, {});
  ASSERT_TRUE(finish());
  EXPECT_EQ("inside", dwarfs::read_file(dir / "sub" / "file"));
}

TEST_P(native_disk_writer_test, file_directory_collisions) {
  auto const dir = destination_.path() / "dir";
  fs::create_directories(dir / "existing");
  fs::create_directory(dir / "make-file");
  dwarfs::write_file(dir / "make-dir", "replace");
  dwarfs::write_file(dir / "existing" / "keep", "outside");

  auto const directories = {
      make_entry("dir", 1, posix_file_type::directory | 0755),
      make_entry("dir/existing", 2, posix_file_type::directory | 0755),
      make_entry("dir/make-dir", 3, posix_file_type::directory | 0755),
  };
  auto const file = add_file("dir/make-file", 4, "inside");
  auto const child = add_file("dir/make-dir/child", 5, "child");

  begin();
  submit_directories(directories);
  writer_->submit(file, {});
  writer_->submit(child, {});
  ASSERT_TRUE(finish());

  EXPECT_EQ("inside", dwarfs::read_file(dir / "make-file"));
  EXPECT_EQ("child", dwarfs::read_file(dir / "make-dir" / "child"));
  EXPECT_EQ("outside", dwarfs::read_file(dir / "existing" / "keep"));

  // A file must not replace a nonempty directory.
  auto const conflict = add_file("dir/existing", 6, "inside");
  begin();
  submit_directories();
  writer_->submit(conflict, {});
  EXPECT_THROW(finish(), fs::filesystem_error);
  abort();
  EXPECT_EQ("outside", dwarfs::read_file(dir / "existing" / "keep"));
}

#ifndef _WIN32

TEST_P(native_disk_writer_test, nested_file_collisions) {
  temporary_directory outside("dwarfs");
  auto const external_file = outside.path() / "file";
  auto const dir = destination_.path() / "dir" / "sub";
  dwarfs::write_file(external_file, "outside");
  fs::create_directories(dir);
  fs::create_symlink(external_file, dir / "symlink");
  fs::create_hard_link(external_file, dir / "hardlink");
  fs::create_symlink("missing", dir / "dangling");

  auto const entries = {add_file("dir/sub/symlink", 3, "inside"),
                        add_file("dir/sub/hardlink", 4, "inside"),
                        add_file("dir/sub/dangling", 5, "inside")};

  begin();
  submit_directories({
      make_entry("dir", 1, posix_file_type::directory | 0755),
      make_entry("dir/sub", 2, posix_file_type::directory | 0755),
  });

  for (auto const& entry : entries) {
    writer_->submit(entry, {});
  }

  ASSERT_TRUE(finish());
  EXPECT_FALSE(fs::is_symlink(dir / "symlink"));
  EXPECT_FALSE(fs::is_symlink(dir / "dangling"));
  EXPECT_FALSE(fs::equivalent(external_file, dir / "hardlink"));
  EXPECT_EQ("inside", dwarfs::read_file(dir / "symlink"));
  EXPECT_EQ("inside", dwarfs::read_file(dir / "hardlink"));
  EXPECT_EQ("inside", dwarfs::read_file(dir / "dangling"));
  EXPECT_EQ("outside", dwarfs::read_file(external_file));
}

TEST_P(native_disk_writer_test, restrictive_directories) {
  auto const dir = destination_.path() / "dir";
  auto const sub = dir / "sub";
  auto const file = sub / "file";
  auto const directory =
      make_entry("dir", 1, posix_file_type::directory | 0555, 0, 1, 12345);
  auto const child =
      make_entry("dir/sub", 2, posix_file_type::directory | 0555, 0, 1, 23456);
  auto const entry = add_file("dir/sub/file", 3, "inside");

  auto const mode = fs::perms::owner_read | fs::perms::owner_exec |
                    fs::perms::group_read | fs::perms::group_exec |
                    fs::perms::others_read | fs::perms::others_exec;

  for (bool const fail : {true, false}) {
    SCOPED_TRACE(fail);
    ASSERT_TRUE(fs::create_directories(sub));

    scope_exit cleanup([&] {
      writer_->abort();
      std::error_code ec;
      fs::permissions(dir, fs::perms::owner_all, fs::perm_options::add, ec);
      fs::permissions(sub, fs::perms::owner_all, fs::perm_options::add, ec);
      fs::remove_all(dir, ec);
    });

    if (fail) {
      ASSERT_TRUE(fs::create_directory(file));
      dwarfs::write_file(file / "keep", "outside");
    }

    fs::permissions(sub, mode);
    fs::permissions(dir, mode);

    begin();
    submit_directories({directory, child});
    writer_->submit(entry, {});

    if (fail) {
      EXPECT_THROW(finish(), fs::filesystem_error);
      abort();
    } else {
      ASSERT_TRUE(finish());
    }

    // Both finish and abort must restore directory metadata after writing
    // their children, even when the directories were initially read-only.
    for (auto const& expected : {directory, child}) {
      auto const path = destination_.path() / expected.path;
      file_stat const actual(path);
      ASSERT_FALSE(actual.error()) << expected.path;
      EXPECT_EQ(mode, fs::status(path).permissions()) << expected.path;
      EXPECT_EQ(expected.stat.mtime(), actual.mtime()) << expected.path;
    }

    if (fail) {
      EXPECT_EQ("outside", dwarfs::read_file(file / "keep"));
    } else {
      EXPECT_EQ("inside", dwarfs::read_file(file));
    }
  }
}

#else

#ifdef FILE_DISPOSITION_FLAG_IGNORE_READONLY_ATTRIBUTE
TEST_P(native_disk_writer_test, replace_open_file) {
  auto const root = destination_.path();
  constexpr DWORD kShare =
      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;

  // Probe the destination filesystem so that a regression in the writer
  // cannot cause this test to be skipped.
  auto const probe = root / "probe";
  dwarfs::write_file(probe, "probe");
  auto const probe_handle =
      ::CreateFileW(probe.c_str(), DELETE | FILE_READ_ATTRIBUTES, kShare,
                    nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  ASSERT_NE(INVALID_HANDLE_VALUE, probe_handle);
  FILE_DISPOSITION_INFO_EX disposition{};
  disposition.Flags = FILE_DISPOSITION_FLAG_DELETE |
                      FILE_DISPOSITION_FLAG_IGNORE_READONLY_ATTRIBUTE |
                      FILE_DISPOSITION_FLAG_POSIX_SEMANTICS;
  constexpr auto kFileDispositionInfoEx =
      static_cast<FILE_INFO_BY_HANDLE_CLASS>(21);
  auto const supported = ::SetFileInformationByHandle(
      probe_handle, kFileDispositionInfoEx, &disposition, sizeof(disposition));
  auto const err = supported ? DWORD{ERROR_SUCCESS} : ::GetLastError();
  ASSERT_TRUE(::CloseHandle(probe_handle));

  if (!supported &&
      (err == ERROR_INVALID_PARAMETER || err == ERROR_NOT_SUPPORTED ||
       err == ERROR_INVALID_FUNCTION || err == ERROR_INVALID_LEVEL)) {
    GTEST_SKIP() << "POSIX deletion not supported: " << err;
  }

  ASSERT_TRUE(supported) << err;
  ASSERT_FALSE(fs::exists(probe));

  auto const path = root / "file";
  dwarfs::write_file(path, "before");
  auto const reader =
      ::CreateFileW(path.c_str(), GENERIC_READ, kShare, nullptr, OPEN_EXISTING,
                    FILE_ATTRIBUTE_NORMAL, nullptr);
  ASSERT_NE(INVALID_HANDLE_VALUE, reader);
  scope_exit close_reader([&] { ::CloseHandle(reader); });

  auto const entry = add_file("file", 1, "after");
  begin();
  submit_directories();
  writer_->submit(entry, {});
  ASSERT_TRUE(finish());
  EXPECT_EQ("after", dwarfs::read_file(path));

  // The old handle must still refer to the unmodified old file.
  char buf[6]{};
  DWORD bytes_read{0};
  ASSERT_TRUE(::ReadFile(reader, buf, sizeof(buf), &bytes_read, nullptr));
  ASSERT_EQ(sizeof(buf), bytes_read);
  EXPECT_EQ("before", std::string(buf, bytes_read));
}
#endif

TEST_P(native_disk_writer_test, symlink_in_cached_directory) {
  auto const root = destination_.path();
  std::error_code ec;
  fs::create_symlink("missing", root / "probe", ec);

  if (ec) {
    GTEST_SKIP() << "file symlinks unavailable: " << ec.message();
  }

  fs::remove(root / "probe");

  auto const entry = add_file("dir/sub/file", 4, "inside");
  auto link = make_entry("dir/sub/link", 5, posix_file_type::symlink | 0777, 4);
  link.symlink_target = "file";
  link.symlink_type = symlink_target_type::file;

  for (int i = 0; i < 2; ++i) {
    begin();
    // Creating the third directory populates the cache for dir/sub before
    // either of the non-directory entries is submitted.
    submit_directories(
        {make_entry("dir", 1, posix_file_type::directory | 0755),
         make_entry("dir/sub", 2, posix_file_type::directory | 0755),
         make_entry("dir/sub/child", 3, posix_file_type::directory | 0755)});
    writer_->submit(entry, {});
    writer_->submit(link, {});
    ASSERT_TRUE(finish());

    auto const path = root / "dir" / "sub" / "link";
    EXPECT_TRUE(fs::is_symlink(path));
    EXPECT_EQ(fs::path("file"), fs::read_symlink(path));
    EXPECT_EQ("inside", dwarfs::read_file(path));
  }
}

TEST_P(native_disk_writer_test, symlink_target_paths) {
  auto const root = fs::absolute(destination_.path());
  auto const probe = root / "probe";
  std::error_code ec;
  fs::create_symlink("missing", probe, ec);

  if (ec) {
    GTEST_SKIP() << "file symlinks unavailable: " << ec.message();
  }

  fs::remove(probe);

  dwarfs::write_file(root / "target-file", "inside");
  ASSERT_TRUE(fs::create_directory(root / "target-dir"));

  struct target_case {
    fs::path target;
    bool directory{false};
    bool follows_target{false};
  };

  std::vector<target_case> targets{
      {"target-file", false, true},
      {".\\target-file", false, true},
      {"target-dir", true, true},
      {fs::path(u8"missing-\u00e4-\U0001f600")},
      {"missing"},
      {"missing-dir", true},
      {root / "target-file", false, true},
      {root / "target-dir", true, true},
      {root / "missing"},
      {R"(\\localhost\nonexistent-share\missing)"},
  };

  if (root.root_name().native().size() == 2 &&
      root.root_name().native().ends_with(L':')) {
    // Root-relative and drive-relative targets have different semantics.
    targets.push_back(
        {root.root_directory() / root.relative_path() / "target-file"});
    targets.push_back({fs::path(root.root_name().native() + L"missing")});
    targets.push_back(
        {fs::path(L"\\\\?\\" + (root / "target-file").native()), false, true});
  }

  auto const control = root / "control";
  auto const actual = root / "link";

  for (auto const& test : targets) {
    auto const target = fs::path(test.target).make_preferred();
    SCOPED_TRACE(u8string_to_string(target.u8string()));

    if (test.directory) {
      fs::create_directory_symlink(target, control);
    } else {
      fs::create_symlink(target, control);
    }

    auto name = u8string_to_string(target.u8string());
    std::ranges::replace(name, '\\', '/');
    auto entry = make_entry("link", 1, posix_file_type::symlink | 0777,
                            static_cast<file_stat::off_type>(name.size()));
    entry.symlink_target = std::move(name);
    entry.symlink_target_style = reader::path_style::windows;
    entry.symlink_type = test.directory ? symlink_target_type::directory
                                        : symlink_target_type::file;

    begin();
    submit_directories();
    writer_->submit(std::move(entry), {});
    ASSERT_TRUE(finish());
    ASSERT_TRUE(fs::is_symlink(actual));
    EXPECT_EQ(fs::read_symlink(control), fs::read_symlink(actual));
    auto const attrs = ::GetFileAttributesW(actual.c_str());
    ASSERT_NE(INVALID_FILE_ATTRIBUTES, attrs);
    EXPECT_EQ(test.directory, (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0);
    if (test.follows_target) {
      EXPECT_TRUE(fs::equivalent(control, actual));
    }
    fs::remove(control);
    fs::remove(actual);
  }
}

TEST_P(native_disk_writer_test, failed_symlink_cleanup) {
  for (auto const type :
       {symlink_target_type::file, symlink_target_type::directory}) {
    SCOPED_TRACE(type == symlink_target_type::file ? "file" : "directory");

    // Too long for a reparse buffer, but not rejected by path conversion.
    auto const target = std::string(8192, 'x');
    auto entry = make_entry("link", 1, posix_file_type::symlink | 0777,
                            static_cast<file_stat::off_type>(target.size()));
    entry.symlink_target = target;
    entry.symlink_type = type;
    begin();
    submit_directories();
    writer_->submit(std::move(entry), {});
    // An unrepresentable target is a recoverable extraction error.
    EXPECT_FALSE(finish());
    EXPECT_TRUE(fs::is_empty(destination_.path()));
  }
}

TEST_P(native_disk_writer_test, single_handle_directory_cache) {
  auto const ancestor = destination_.path() / "ancestor";
  auto const parent = ancestor / "parent";
  auto const renamed = destination_.path() / "renamed";
  ASSERT_TRUE(fs::create_directories(parent));

  auto const entry =
      make_entry("ancestor/parent/child", 1, posix_file_type::directory | 0755);
  bool replay = false;
  begin();
  scope_exit cleanup([&] { writer_->abort(); });

  // Only the requested parent should be cached. Probe the sharing and rename
  // behavior during replay, after the directory worker has released its
  // handles.
  writer_->submit_directories(1, [&](size_t) {
    if (std::exchange(replay, true)) {
      auto const open_for_delete = [](fs::path const& path) {
        return ::CreateFileW(
            path.c_str(), DELETE,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
            OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
      };

      auto const parent_handle = open_for_delete(parent);
      auto const err = ::GetLastError();
      EXPECT_EQ(INVALID_HANDLE_VALUE, parent_handle);
      if (parent_handle != INVALID_HANDLE_VALUE) {
        ::CloseHandle(parent_handle);
      } else {
        EXPECT_EQ(ERROR_SHARING_VIOLATION, err);
      }

      auto const ancestor_handle = open_for_delete(ancestor);
      EXPECT_NE(INVALID_HANDLE_VALUE, ancestor_handle);
      if (ancestor_handle != INVALID_HANDLE_VALUE) {
        ::CloseHandle(ancestor_handle);
      }

      // Although no ancestor handle is cached, an open descendant must
      // prevent moving the ancestor while its pathname is cached.
      std::error_code ec;
      fs::rename(ancestor, renamed, ec);
      EXPECT_TRUE(ec);
      if (!ec) {
        fs::rename(renamed, ancestor);
      }
    }
    return entry;
  });

  ASSERT_TRUE(finish());
  EXPECT_TRUE(fs::is_directory(parent / "child"));
  fs::rename(ancestor, renamed);
  EXPECT_TRUE(fs::is_directory(renamed / "parent" / "child"));
}

TEST_P(native_disk_writer_test, directory_cache_eviction) {
  // More distinct parents than the Windows directory cache can hold.
  static constexpr int kNumDirectories = 1050;
  std::vector<filesystem_entry> entries;

  for (int i = 0; i < kNumDirectories; ++i) {
    auto const dir = fmt::format("dir{}", i);
    entries.push_back(add_file(dir + "/file", kNumDirectories + i + 1,
                               fmt::format("data{}", i)));
  }

  begin();

  writer_->submit_directories(kNumDirectories, [](size_t i) {
    return make_entry(fmt::format("dir{}", i), i + 1,
                      posix_file_type::directory | 0755);
  });

  for (auto const& entry : entries) {
    writer_->submit(entry, {});
  }

  ASSERT_TRUE(finish());

  for (int i = 0; i < kNumDirectories; ++i) {
    auto const dir = destination_.path() / fmt::format("dir{}", i);
    EXPECT_EQ(fmt::format("data{}", i), dwarfs::read_file(dir / "file"));

    // Finishing extraction must release every cached directory handle.
    auto const renamed = destination_.path() / "renamed";
    fs::rename(dir, renamed);
    fs::rename(renamed, dir);
  }
}

#endif

TEST_P(native_disk_writer_test, concurrent_writes) {
  auto first = add_file("dir/sub/first", 3, std::string(4096, 'a'));
  auto second = add_file("dir/sub/second", 4, std::string(4096, 'b'));
  static constexpr size_t kNumAliases = 8;
  first.stat.set_nlink(kNumAliases + 1);
  auto const released = std::make_shared<std::atomic<bool>>(false);
  source_.files.at(3).on_destroy = [released] { *released = true; };

  if (GetParam() > 1) {
    auto barrier = std::make_shared<read_barrier>();
    source_.files.at(3).before_read = [barrier] { barrier->wait(); };
    source_.files.at(4).before_read = [barrier] { barrier->wait(); };
  }

  begin();
  submit_directories(
      {make_entry("dir", 1, posix_file_type::directory | 0755),
       make_entry("dir/sub", 2, posix_file_type::directory | 0755)});
  writer_->submit(
      first, [released, i = size_t{0}]() mutable -> std::optional<std::string> {
        EXPECT_TRUE(released->load());
        if (i < kNumAliases) {
          return fmt::format("dir/sub/alias{}", i++);
        }
        return std::nullopt;
      });

  writer_->submit(second, {});
  ASSERT_TRUE(finish());
  EXPECT_THAT(source_.prepared, ::testing::ElementsAre(3, 4));
  EXPECT_EQ(8192, progress_.load());

  auto const dir = destination_.path() / "dir" / "sub";
  EXPECT_EQ(std::string(4096, 'a'), dwarfs::read_file(dir / "first"));
  EXPECT_EQ(std::string(4096, 'b'), dwarfs::read_file(dir / "second"));

  for (size_t i = 0; i < kNumAliases; ++i) {
    EXPECT_TRUE(fs::equivalent(dir / "first", dir / fmt::format("alias{}", i)));
  }
}

TEST_P(native_disk_writer_test, concurrent_errors) {
  auto const first = add_file("first", 1, "first");
  auto const second = add_file("second", 2, "second");

  for (bool const continue_on_error : {true, false}) {
    SCOPED_TRACE(continue_on_error);

    for (auto const& entry : {first, second}) {
      source_.files.at(entry.stat.ino()).fail_after = 0;
    }

    if (GetParam() > 1) {
      auto barrier = std::make_shared<read_barrier>();
      source_.files.at(1).before_read = [barrier] { barrier->wait(); };
      source_.files.at(2).before_read = [barrier] { barrier->wait(); };
    }

    begin({.continue_on_error = continue_on_error});
    submit_directories();

    auto extract = [&] {
      writer_->submit(first, {});
      writer_->submit(second, {});
      return finish();
    };

    if (continue_on_error) {
      EXPECT_FALSE(extract());
      EXPECT_FALSE(fs::exists(destination_.path() / "first"));
      EXPECT_FALSE(fs::exists(destination_.path() / "second"));
    } else {
      EXPECT_THAT([&] { extract(); },
                  ::testing::ThrowsMessage<dwarfs::runtime_error>(
                      ::testing::HasSubstr("injected read error")));
      abort();
    }

    EXPECT_EQ(0, progress_.load());
  }

  for (auto const& entry : {first, second}) {
    auto& data = source_.files.at(entry.stat.ino());
    data.fail_after.reset();
    data.before_read = {};
  }

  begin();
  submit_directories();
  writer_->submit(first, {});
  writer_->submit(second, {});
  ASSERT_TRUE(finish());
  EXPECT_EQ(11, progress_.load());
  EXPECT_EQ("first", dwarfs::read_file(destination_.path() / "first"));
  EXPECT_EQ("second", dwarfs::read_file(destination_.path() / "second"));
}

TEST_P(native_disk_writer_test, cancel_in_progress_write) {
  if (GetParam() == 1) {
    GTEST_SKIP() << "requires multiple writers";
  }

  auto const first = make_entry("first", 1, posix_file_type::regular | 0644, 8);
  source_.files[1] = {8, {{0, "aaaa"}, {4, "bbbb"}}};
  auto const second = add_file("second", 2, "data");
  source_.files.at(2).fail_after = 0;

  std::promise<void> first_block_written;
  auto const first_ready = first_block_written.get_future().share();
  std::promise<void> failed_cursor_destroyed;
  auto const failure_ready = failed_cursor_destroyed.get_future().share();

  // Fail the second job only after the first has written one block. The
  // failing job releases its cursor after publishing the worker error.
  source_.files.at(2).before_read = [first_ready] {
    if (first_ready.wait_for(std::chrono::seconds(10)) !=
        std::future_status::ready) {
      DWARFS_THROW(dwarfs::runtime_error, "timed out waiting for first block");
    }
  };
  source_.files.at(2).on_destroy = [&] { failed_cursor_destroyed.set_value(); };

  scope_exit cleanup([&] { writer_->abort(); });

  writer_->begin(source_, {}, [&](uint64_t bytes) {
    if (progress_.fetch_add(bytes) == 0) {
      first_block_written.set_value();
      if (failure_ready.wait_for(std::chrono::seconds(10)) !=
          std::future_status::ready) {
        DWARFS_THROW(dwarfs::runtime_error,
                     "timed out waiting for worker error");
      }
    }
  });
  submit_directories();
  writer_->submit(first, {});
  writer_->submit(second, {});

  EXPECT_THAT([&] { finish(); },
              ::testing::ThrowsMessage<dwarfs::runtime_error>(
                  ::testing::HasSubstr("injected read error")));
  abort();

  EXPECT_EQ(4, progress_.load());
  EXPECT_FALSE(fs::exists(destination_.path() / "first"));
}

TEST_P(native_disk_writer_test, existing_hardlinks) {
  temporary_directory outside("dwarfs");
  auto const external_file = outside.path() / "file";
  dwarfs::write_file(external_file, "outside");
  static constexpr size_t kNumFiles = 64;
  std::vector<filesystem_entry> entries;

  // Distinct output paths can initially refer to the same inode, even if
  // the source entries have no hardlinks. Never modify that existing inode.
  for (size_t i = 0; i < kNumFiles; ++i) {
    auto const name = fmt::format("file{}", i);
    fs::create_hard_link(external_file, destination_.path() / name);
    entries.push_back(add_file(name, i + 1, name));
  }

  begin();
  submit_directories();

  for (auto const& entry : entries) {
    writer_->submit(entry, {});
  }

  ASSERT_TRUE(finish());

  for (auto const& entry : entries) {
    auto const path = destination_.path() / entry.path;
    EXPECT_EQ(entry.path, dwarfs::read_file(path));
    EXPECT_FALSE(fs::equivalent(path, external_file));
  }

  EXPECT_EQ("outside", dwarfs::read_file(external_file));
}

TEST_P(native_disk_writer_test, hardlink_alias_collisions) {
  temporary_directory outside("dwarfs");
  auto const external_file = outside.path() / "file";
  dwarfs::write_file(external_file, "outside");

  auto const root = destination_.path();
  fs::create_directory(root / "other");
  fs::create_hard_link(external_file, root / "other" / "alias");
  fs::create_hard_link(external_file, root / "alias");

  auto entry = add_file("dir/file", 3, "inside");
  entry.stat.set_nlink(3);

  // Exercise both initial replacement and re-extraction of the same group.
  for (int i = 0; i < 2; ++i) {
    SCOPED_TRACE(i);

    begin();
    submit_directories(
        {make_entry("dir", 1, posix_file_type::directory | 0755),
         make_entry("other", 2, posix_file_type::directory | 0755)});
    writer_->submit(entry, [index = 0]() mutable -> std::optional<std::string> {
      switch (index++) {
      case 0:
        return "other/alias";
      case 1:
        return "alias";
      default:
        return std::nullopt;
      }
    });
    ASSERT_TRUE(finish());

    EXPECT_EQ("inside", dwarfs::read_file(root / "dir" / "file"));
    EXPECT_TRUE(
        fs::equivalent(root / "dir" / "file", root / "other" / "alias"));
    EXPECT_TRUE(fs::equivalent(root / "dir" / "file", root / "alias"));
    EXPECT_FALSE(fs::equivalent(external_file, root / "alias"));
    EXPECT_EQ("outside", dwarfs::read_file(external_file));
  }
}

TEST_P(native_disk_writer_test, case_only_hardlink_alias) {
  auto const root = destination_.path();
  auto entry = add_file("primary", 1, "inside");
  entry.stat.set_nlink(3);

  begin();
  submit_directories();
  writer_->submit(entry, [index = 0]() mutable -> std::optional<std::string> {
    switch (index++) {
    case 0:
      return "PRIMARY";
    case 1:
      return "alias";
    default:
      return std::nullopt;
    }
  });
  ASSERT_TRUE(finish());

  EXPECT_EQ("inside", dwarfs::read_file(root / "primary"));
  EXPECT_TRUE(fs::equivalent(root / "primary", root / "PRIMARY"));
  EXPECT_TRUE(fs::equivalent(root / "primary", root / "alias"));
}

TEST_P(native_disk_writer_test, hardlink_primary_replacement) {
  auto const root = destination_.path();
  auto entry = add_file("primary", 1, "inside");
  entry.stat.set_nlink(2);

  begin();
  submit_directories();
  auto alias = [&, done = false]() mutable -> std::optional<std::string> {
    if (std::exchange(done, true)) {
      return std::nullopt;
    }

    // Simulate a collision while the primary's alias group is being processed.
    std::error_code ec;
    fs::rename(root / "primary", root / "moved", ec);
#ifdef _WIN32
    EXPECT_TRUE(ec);
#else
    EXPECT_FALSE(ec);
    if (!ec) {
      dwarfs::write_file(root / "primary", "replacement");
    }
#endif
    return "alias";
  };
  writer_->submit(entry, std::move(alias));

#ifdef _WIN32
  // The write handle pins the primary, so the alias links to the right file.
  ASSERT_TRUE(finish());
  EXPECT_FALSE(fs::exists(root / "moved"));
  EXPECT_EQ("inside", dwarfs::read_file(root / "primary"));
  EXPECT_TRUE(fs::equivalent(root / "primary", root / "alias"));
#else
  // POSIX allows the rename, but must not link to the replacement inode.
  EXPECT_FALSE(finish());
  EXPECT_EQ("replacement", dwarfs::read_file(root / "primary"));
  EXPECT_EQ("inside", dwarfs::read_file(root / "moved"));
  EXPECT_FALSE(fs::exists(root / "alias"));
#endif
}

TEST_P(native_disk_writer_test, hardlinked_symlink) {
  auto const root = destination_.path();
  std::error_code ec;
  fs::create_symlink("missing", root / "probe", ec);
  if (ec) {
    GTEST_SKIP() << "file symlinks unavailable: " << ec.message();
  }
  fs::remove(root / "probe");

  auto entry = make_entry("link", 1, posix_file_type::symlink | 0777, 7, 2);
  entry.symlink_target = "missing";
  entry.symlink_type = symlink_target_type::file;

  begin();
  submit_directories({make_entry("dir", 2, posix_file_type::directory | 0755)});
  writer_->submit(entry,
                  [done = false]() mutable -> std::optional<std::string> {
                    if (std::exchange(done, true)) {
                      return std::nullopt;
                    }
                    return "dir/alias";
                  });
  ASSERT_TRUE(finish());

  // A dangling target makes following the symlink during hardlink creation
  // fail. Inspect the links themselves, not their (nonexistent) targets.
  auto const primary = root / "link";
  auto const alias = root / "dir" / "alias";
  ASSERT_TRUE(fs::is_symlink(primary));
  ASSERT_TRUE(fs::is_symlink(alias));
  EXPECT_EQ(fs::path("missing"), fs::read_symlink(primary));
  EXPECT_EQ(fs::path("missing"), fs::read_symlink(alias));
  file_stat const primary_stat(primary);
  file_stat const alias_stat(alias);
  ASSERT_FALSE(primary_stat.error());
  ASSERT_FALSE(alias_stat.error());
  EXPECT_EQ(primary_stat.ino(), alias_stat.ino());
  EXPECT_EQ(2, primary_stat.nlink());
  EXPECT_EQ(2, alias_stat.nlink());
}

TEST_P(native_disk_writer_test, case_only_hardlinked_symlink) {
  auto const root = destination_.path();
  std::error_code ec;
  // A different symlink with the same target must still be replaced.
  fs::create_symlink("missing", root / "alias", ec);
  if (ec) {
    GTEST_SKIP() << "file symlinks unavailable: " << ec.message();
  }

  auto entry = make_entry("link", 1, posix_file_type::symlink | 0777, 7, 3);
  entry.symlink_target = "missing";
  entry.symlink_type = symlink_target_type::file;

  begin();
  submit_directories();
  writer_->submit(entry, [index = 0]() mutable -> std::optional<std::string> {
    switch (index++) {
    case 0:
      return "LINK";
    case 1:
      return "alias";
    default:
      return std::nullopt;
    }
  });
  ASSERT_TRUE(finish());

  file_stat const primary_stat(root / "link");
  ASSERT_FALSE(primary_stat.error());

  for (auto name : {"link", "LINK", "alias"}) {
    SCOPED_TRACE(name);
    auto const path = root / name;
    ASSERT_TRUE(fs::is_symlink(path));
    EXPECT_EQ(fs::path("missing"), fs::read_symlink(path));
    file_stat const stat(path);
    ASSERT_FALSE(stat.error());
    EXPECT_EQ(primary_stat.ino(), stat.ino());
  }
}

TEST_P(native_disk_writer_test, hardlinked_directory_symlink) {
  auto const root = destination_.path();
  std::error_code ec;
  fs::create_directory_symlink("missing", root / "probe", ec);
  if (ec) {
    GTEST_SKIP() << "directory symlinks unavailable: " << ec.message();
  }
  fs::remove(root / "probe");

  auto entry = make_entry("link", 1, posix_file_type::symlink | 0777, 7, 2);
  entry.symlink_target = "missing";
  entry.symlink_type = symlink_target_type::directory;

  begin();
  submit_directories();
  writer_->submit(entry,
                  [done = false]() mutable -> std::optional<std::string> {
                    if (std::exchange(done, true)) {
                      return std::nullopt;
                    }
                    return "alias";
                  });
  ASSERT_TRUE(finish());

  auto const primary = root / "link";
  auto const alias = root / "alias";
  EXPECT_TRUE(fs::is_symlink(primary));
  EXPECT_TRUE(fs::is_symlink(alias));
  EXPECT_EQ(fs::path("missing"), fs::read_symlink(primary));
  EXPECT_EQ(fs::path("missing"), fs::read_symlink(alias));
  file_stat const primary_stat(primary);
  file_stat const alias_stat(alias);
  ASSERT_FALSE(primary_stat.error());
  ASSERT_FALSE(alias_stat.error());
#ifdef _WIN32
  EXPECT_NE(primary_stat.ino(), alias_stat.ino());
  EXPECT_EQ(1, primary_stat.nlink());
  EXPECT_EQ(1, alias_stat.nlink());
  auto const attrs = ::GetFileAttributesW(alias.c_str());
  ASSERT_NE(INVALID_FILE_ATTRIBUTES, attrs);
  EXPECT_NE(0, attrs & FILE_ATTRIBUTE_DIRECTORY);
#else
  EXPECT_EQ(primary_stat.ino(), alias_stat.ino());
  EXPECT_EQ(2, primary_stat.nlink());
  EXPECT_EQ(2, alias_stat.nlink());
#endif
  EXPECT_EQ(7, progress_.load());
}

TEST_P(native_disk_writer_test, many_hardlink_groups) {
  static constexpr size_t kNumFiles = 256;
  std::promise<void> release;
  auto ready = release.get_future().share();
  std::vector<filesystem_entry> entries;

  for (size_t i = 0; i < kNumFiles; ++i) {
    auto entry = add_file(fmt::format("file{}", i), i + 1, "data");
    entry.stat.set_nlink(2);
    entries.push_back(std::move(entry));
  }

  // Keep the first primary's cursor alive while other groups are submitted.
  // Its failure must not affect any other group.
  source_.files.at(1).before_read = [ready] {
    if (ready.wait_for(std::chrono::seconds(10)) != std::future_status::ready) {
      DWARFS_THROW(dwarfs::runtime_error, "timed out waiting for submission");
    }
  };
  source_.files.at(1).fail_after = 0;

  begin({.continue_on_error = true});
  submit_directories();

  for (size_t i = 0; i < entries.size(); ++i) {
    writer_->submit(entries[i],
                    [i, done = false]() mutable -> std::optional<std::string> {
                      if (std::exchange(done, true)) {
                        return std::nullopt;
                      }
                      return fmt::format("alias{}", i);
                    });
  }

  release.set_value();
  EXPECT_FALSE(finish());
  EXPECT_FALSE(fs::exists(destination_.path() / "file0"));
  EXPECT_FALSE(fs::exists(destination_.path() / "alias0"));
  EXPECT_EQ((kNumFiles - 1) * 4, progress_.load());
  EXPECT_EQ(kNumFiles, source_.prepared.size());

  for (size_t i = 1; i < kNumFiles; ++i) {
    auto const path = destination_.path() / entries[i].path;
    EXPECT_EQ("data", dwarfs::read_file(path));
    EXPECT_TRUE(
        fs::equivalent(path, destination_.path() / fmt::format("alias{}", i)));
  }
}

INSTANTIATE_TEST_SUITE_P(writers, native_disk_writer_test,
                         ::testing::Values(1, 2, 4));
