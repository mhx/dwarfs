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
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <memory>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#ifndef _WIN32
#include <sys/stat.h>
#include <unistd.h>
#endif

#include <gmock/gmock.h>

#include <dwarfs/config.h>
#include <dwarfs/portability/windows.h>

#ifndef DWARFS_FILESYSTEM_EXTRACTOR_NO_OPEN_FORMAT
#include <archive.h>
#include <archive_entry.h>
#endif

#include <fmt/format.h>

#include <dwarfs/binary_literals.h>
#include <dwarfs/file_util.h>
#include <dwarfs/glob_matcher.h>
#include <dwarfs/library_dependencies.h>
#include <dwarfs/reader/filesystem_v2.h>
#include <dwarfs/scope_exit.h>
#include <dwarfs/utility/detail/filesystem_writer.h>
#include <dwarfs/utility/filesystem_extractor.h>
#include <dwarfs/utility/filesystem_extractor_archive_format.h>
#include <dwarfs/vfs_stat.h>

#include "test_tool_main_tester.h"

using namespace dwarfs::test;
using namespace dwarfs::binary_literals;
using namespace dwarfs;
namespace fs = std::filesystem;

namespace {

#ifndef DWARFS_FILESYSTEM_EXTRACTOR_NO_OPEN_FORMAT
// Reads all entry paths from an in-memory archive, normalising them the way
// the extraction tests expect ("." dropped, no trailing slash, no leading
// "./", forward slashes).
void read_archive_paths(std::string_view data, std::set<std::string>& paths) {
  auto ar = ::archive_read_new();
  ASSERT_EQ(ARCHIVE_OK, ::archive_read_support_format_all(ar))
      << ::archive_error_string(ar);
  ASSERT_EQ(ARCHIVE_OK,
            ::archive_read_open_memory(ar, data.data(), data.size()))
      << ::archive_error_string(ar);

  for (;;) {
    struct archive_entry* entry;
    int ret = ::archive_read_next_header(ar, &entry);
    if (ret == ARCHIVE_EOF) {
      break;
    }
    ASSERT_EQ(ARCHIVE_OK, ret) << ::archive_error_string(ar);
    std::string path{::archive_entry_pathname(entry)};
    if (path != ".") {
      if (path.back() == '/') {
        path.pop_back();
      }
      if (path.starts_with("./")) {
        path.erase(0, 2);
      }
      std::ranges::replace(path, '\\', '/');
      EXPECT_TRUE(paths.insert(path).second) << path;
    }
  }

  EXPECT_EQ(ARCHIVE_OK, ::archive_read_free(ar)) << ::archive_error_string(ar);
}

#endif

namespace extraction = dwarfs::utility::detail;

// A synchronous writer independent of libarchive
class recording_writer final : public extraction::filesystem_writer {
 public:
  extraction::filesystem_writer_capabilities
  begin(extraction::file_data_source& source,
        utility::filesystem_extractor_options const& opts,
        progress_callback progress) override {
    source_ = &source;
    progress_ = std::move(progress);
    paths.clear();
    contents.clear();
    symlinks.clear();
    directories_finished_ = false;
    hardlinks_ = !opts.disable_hardlinks;
    return {.supports_hardlinks = hardlinks_,
            .needs_symlink_target_type = needs_symlink_target_type,
            .data_mode = mode};
  }

  void
  submit(extraction::filesystem_entry entry, hardlink_source aliases) override {
    submit_entry(entry);
    if (aliases) {
      EXPECT_TRUE(hardlinks_);
      while (auto path = aliases()) {
        paths.push_back(std::move(*path));
      }
    }
  }

  void submit_entry(extraction::filesystem_entry const& entry) {
    auto const& path = entry.path;

    paths.push_back(path);

    if (entry.stat.is_directory()) {
      EXPECT_FALSE(directories_finished_);
      return;
    }

    EXPECT_TRUE(directories_finished_);

    if (entry.stat.is_symlink()) {
      ASSERT_TRUE(entry.symlink_target);
      symlinks.emplace(path, entry);
      if (progress_) {
        progress_(entry.stat.size());
      }
      return;
    }

    if (!entry.stat.is_regular_file() || recoverable_error) {
      return;
    }

    auto data = source_->prepare_file(entry.stat.ino(), mode);

    if (fail_after_prepare) {
      held_ = std::move(data.contents);
      throw std::runtime_error("injected submit failure");
    }

    auto& out = contents[path];
    out.resize(entry.stat.size(), '\0');
    file_off_t end{0};

    while (auto block = data.contents->next()) {
      EXPECT_GE(block->offset, end);

      if (mode == extraction::file_data_mode::logical_contents) {
        EXPECT_EQ(end, block->offset);
      }

      EXPECT_LE(block->offset + block->bytes.size(), out.size());

      out.replace(block->offset, block->bytes.size(),
                  reinterpret_cast<char const*>(block->bytes.data()),
                  block->bytes.size());

      end = block->offset + block->bytes.size();

      if (progress_) {
        progress_(block->bytes.size());
      }
    }
  }

  void submit_directories(size_t count, directory_source source) override {
    for (size_t i = 0; i < count; ++i) {
      if (auto entry = source(i)) {
        submit_entry(*entry);
      }
    }
    directories_finished_ = true;
  }

  bool finish() override {
    source_ = nullptr;
    progress_ = {};
    return !recoverable_error;
  }

  void abort() noexcept override {
    ++aborts;
    held_.reset();
    source_ = nullptr;
    progress_ = {};
  }

  void close() override { EXPECT_EQ(nullptr, source_); }

  extraction::file_data_mode mode{
      extraction::file_data_mode::data_extents_only};
  bool needs_symlink_target_type{false};
  bool fail_after_prepare{false};
  bool recoverable_error{false};
  size_t aborts{0};
  std::vector<std::string> paths;
  std::map<std::string, std::string> contents;
  std::map<std::string, extraction::filesystem_entry> symlinks;

 private:
  extraction::file_data_source* source_{nullptr};
  progress_callback progress_;
  bool directories_finished_{false};
  bool hardlinks_{false};
  std::unique_ptr<extraction::file_data_cursor> held_;
};

} // namespace

TEST(dwarfsextract_test, injected_writer) {
  auto t = mkdwarfs_tester::create_empty();
  t.add_root_dir();
  t.os->add_dir("/dir");
  t.os->add_dir("/unused");
  t.os->add_file("/unused/other", "other");
  test_file_data sparse;
  sparse.add_data(std::string(1024, 'x'));
  sparse.add_hole(2048);
  sparse.add_data(std::string(512, 'y'));
  sparse.add_hole(1024);
  auto const stat = t.os->add_file("/dir/sparse", sparse, {.nlink = 2});
  t.os->add("/dir/alias", stat);
  t.os->add_symlink("/dir/link", "sparse");

  ASSERT_EQ(0, t.run({"-i", "/", "-o", "image.dwarfs", "-l3"})) << t.err();

  auto fs = t.fs_from_file("image.dwarfs");

  utility::filesystem_extractor extractor(*t.lgr, *t.os, t.fa);
  auto mock = std::make_unique<recording_writer>();
  auto* recorder = mock.get();
  extractor.open_writer(std::move(mock));
  glob_matcher matcher{"dir/*"};
  utility::filesystem_extractor_options opts{.max_queued_bytes = 127,
                                             .enable_progress = true};
  auto const expected = std::string(1024, 'x') + std::string(2048, '\0') +
                        std::string(512, 'y') + std::string(1024, '\0');

  ASSERT_TRUE(extractor.extract(fs, &matcher, opts));
  EXPECT_THAT(recorder->paths,
              ::testing::UnorderedElementsAre("dir", "dir/alias", "dir/sparse",
                                              "dir/link"));
  ASSERT_EQ(1, recorder->symlinks.size());
  EXPECT_EQ("sparse", recorder->symlinks.at("dir/link").symlink_target);
  ASSERT_EQ(1, recorder->contents.size());
  EXPECT_EQ(expected, recorder->contents.begin()->second);
  auto pi = extractor.get_progress();
  EXPECT_EQ(1536 + 6, pi.total_bytes);
  EXPECT_EQ(1536 + 6, pi.extracted_bytes);

  // same, but consume holes and independent copies of hardlinks
  recorder->mode = extraction::file_data_mode::logical_contents;
  opts.disable_hardlinks = true;
  ASSERT_TRUE(extractor.extract(fs, &matcher, opts));
  ASSERT_EQ(2, recorder->contents.size());
  EXPECT_EQ(expected, recorder->contents.at("dir/alias"));
  EXPECT_EQ(expected, recorder->contents.at("dir/sparse"));
  pi = extractor.get_progress();
  EXPECT_EQ(2 * expected.size() + 6, pi.total_bytes);
  EXPECT_EQ(2 * expected.size() + 6, pi.extracted_bytes);

  // no selection and disabled progress should yield no progress
  glob_matcher no_match{"does-not-exist"};
  ASSERT_TRUE(extractor.extract(fs, &no_match, opts));
  EXPECT_TRUE(recorder->paths.empty());
  EXPECT_EQ(0, extractor.get_progress().total_bytes);
  EXPECT_EQ(0, extractor.get_progress().extracted_bytes);
  opts.enable_progress = false;
  ASSERT_TRUE(extractor.extract(fs, &matcher, opts));
  EXPECT_FALSE(extractor.get_progress().total_bytes);
  EXPECT_EQ(0, extractor.get_progress().extracted_bytes);

  // simulate a failure after prepare_file() and ensure proper teardown
  recorder->fail_after_prepare = true;
  EXPECT_THROW(extractor.extract(fs, &matcher, opts), std::runtime_error);
  EXPECT_EQ(1, recorder->aborts);
  recorder->fail_after_prepare = false;
  recorder->recoverable_error = true;
  opts.enable_progress = true;
  EXPECT_FALSE(extractor.extract(fs, &matcher, opts));
  auto const partial = extractor.get_progress();
  ASSERT_TRUE(partial.total_bytes);
  EXPECT_LT(partial.extracted_bytes, *partial.total_bytes);
  EXPECT_EQ(1, recorder->aborts);
  extractor.close();
}

#ifdef _WIN32
TEST(dwarfsextract_test, symlink_source_path_style) {
  auto t = mkdwarfs_tester::create_empty();
  t.add_root_dir();
  t.os->add_dir("/dir");
  t.os->add_dir("/dir/sub");
  t.os->add_file("/dir/sub/file", "file");
  t.os->add_symlink("/direct", "dir/sub");
  t.os->add_symlink("/backslash", "dir\\sub");
  t.os->add_symlink("/dir/relative", "../dir/sub");
  t.os->add_symlink("/dir/chain", "../direct");
  t.os->add_symlink("/dir/file_link", "sub/file");
  t.os->add_symlink("/dir/root", "..");
  t.os->add_symlink("/ambiguous", "direct/../dir");
  t.os->add_symlink("/missing", "missing/../dir");
  t.os->add_symlink("/absolute", "/dir/sub");
  t.os->add_symlink("/drive", "C:dir");
  t.os->add_symlink("/cycle", "cycle");
  t.os->add_symlink("/escape", "../dir");
  t.os->add_symlink("/trailing", "dir/sub/");
  t.os->add_symlink("/file_slash", "dir/sub/file/");

  ASSERT_EQ(0, t.run({"-i", "/", "-o", "image.dwarfs", "-l3"})) << t.err();

  using enum extraction::symlink_target_type;

  for (auto const source : {fs_source_os::os_linux, fs_source_os::os_windows}) {
    SCOPED_TRACE(source);

    bool const windows = source == fs_source_os::os_windows;
    auto options = default_fs_opts;
    options.metadata.source_os_hint = source;
    // The type lookup must also work with externally offset inode numbers.
    options.inode_offset = 42;
    auto image = t.fs_from_file("image.dwarfs", options);

    utility::filesystem_extractor extractor(*t.lgr, *t.os, t.fa);
    auto mock = std::make_unique<recording_writer>();
    auto* recorder = mock.get();
    recorder->needs_symlink_target_type = true;
    extractor.open_writer(std::move(mock));

    ASSERT_TRUE(extractor.extract(image));

    auto const check = [&](std::string const& name, std::string const& target,
                           extraction::symlink_target_type type) {
      SCOPED_TRACE(name);
      auto const& entry = recorder->symlinks.at(name);
      EXPECT_EQ(target, entry.symlink_target);
      EXPECT_EQ(windows ? reader::path_style::windows
                        : reader::path_style::posix,
                entry.symlink_target_style);
      EXPECT_EQ(type, entry.symlink_type);
    };

    check("direct", "dir/sub", directory);
    check("backslash", windows ? "dir/sub" : "dir\\sub",
          windows ? directory : unknown);
    check("dir/relative", "../dir/sub", directory);
    check("dir/chain", "../direct", directory);
    check("dir/file_link", "sub/file", file);
    check("dir/root", "..", directory);
    check("ambiguous", "direct/../dir", unknown);
    check("missing", "missing/../dir", unknown);
    check("absolute", "/dir/sub", unknown);
    check("drive", "C:dir", unknown);
    check("cycle", "cycle", unknown);
    check("escape", "../dir", unknown);
    check("trailing", "dir/sub/", directory);
    check("file_slash", "dir/sub/file/", unknown);

    extractor.close();
  }
}
#endif

#if !defined(_WIN32) && !defined(DWARFS_FILESYSTEM_EXTRACTOR_NO_OPEN_FORMAT)
TEST(dwarfsextract_test, archive_symlink_source_path_style) {
  utility::filesystem_extractor_archive_format const format{.name = "gnutar"};

  if (!utility::filesystem_extractor::supports_format(format)) {
    GTEST_SKIP() << "gnutar not supported";
  }

  auto t = mkdwarfs_tester::create_empty();
  t.add_root_dir();
  t.os->add_symlink("/link", "dir\\file");

  ASSERT_EQ(0, t.run({"-i", "/", "-o", "image.dwarfs", "-l3"})) << t.err();

  for (auto const source : {fs_source_os::os_linux, fs_source_os::os_windows}) {
    SCOPED_TRACE(source);

    auto options = default_fs_opts;
    options.metadata.source_os_hint = source;
    auto image = t.fs_from_file("image.dwarfs", options);
    std::ostringstream out;
    utility::filesystem_extractor extractor(*t.lgr, *t.os, t.fa);
    extractor.open_stream(out, format);
    ASSERT_TRUE(extractor.extract(image));
    extractor.close();

    auto const archive = out.str();
    std::unique_ptr<struct archive, decltype(&::archive_read_free)> ar(
        ::archive_read_new(), ::archive_read_free);
    ASSERT_EQ(ARCHIVE_OK, ::archive_read_support_format_all(ar.get()));
    ASSERT_EQ(ARCHIVE_OK, ::archive_read_open_memory(ar.get(), archive.data(),
                                                     archive.size()));
    struct archive_entry* entry;
    ASSERT_EQ(ARCHIVE_OK, ::archive_read_next_header(ar.get(), &entry));
    ASSERT_EQ(AE_IFLNK, ::archive_entry_filetype(entry));
    EXPECT_STREQ(source == fs_source_os::os_windows ? "dir/file" : "dir\\file",
                 ::archive_entry_symlink(entry));
    EXPECT_EQ(ARCHIVE_EOF, ::archive_read_next_header(ar.get(), &entry));
  }
}
#endif

TEST(dwarfsextract_test, progress_totals) {
  for (bool const symlinks : {false, true}) {
    SCOPED_TRACE(fmt::format("symlinks={}", symlinks));

    auto t = mkdwarfs_tester::create_empty();
    t.add_root_dir();
    test_file_data sparse;
    sparse.add_data(std::string(1024, 'x'));
    sparse.add_hole(2048);
    sparse.add_data(std::string(512, 'y'));
    sparse.add_hole(1024);
    auto const stat = t.os->add_file("/sparse", sparse, {.nlink = 2});
    t.os->add("/alias", stat);
    t.os->add_file("/other", "other");
    t.os->add_file("/empty", "");
    if (symlinks) {
      t.os->add_symlink("/link", "sparse", {.ino = 600, .nlink = 2});
      t.os->add_symlink("/link_alias", "sparse", {.ino = 600, .nlink = 2});
    }

    ASSERT_EQ(0, t.run({"-i", "/", "-o", "image.dwarfs", "-l3"})) << t.err();
    auto fs = t.fs_from_file("image.dwarfs");

    utility::filesystem_extractor extractor(*t.lgr, *t.os, t.fa);
    auto mock = std::make_unique<recording_writer>();
    auto* recorder = mock.get();
    extractor.open_writer(std::move(mock));

    for (auto const mode : {extraction::file_data_mode::data_extents_only,
                            extraction::file_data_mode::logical_contents}) {
      recorder->mode = mode;
      uint64_t const file_bytes =
          mode == extraction::file_data_mode::data_extents_only ? 1536 : 4608;

      for (bool const disable_hardlinks : {false, true}) {
        SCOPED_TRACE(fmt::format("file_bytes={}, disable_hardlinks={}",
                                 file_bytes, disable_hardlinks));

        utility::filesystem_extractor_options opts{.max_queued_bytes = 127,
                                                   .enable_progress = true,
                                                   .disable_hardlinks =
                                                       disable_hardlinks};

        auto const expected =
            (disable_hardlinks ? 2 : 1) * (file_bytes + (symlinks ? 6 : 0)) + 5;
        glob_matcher matcher{"*"};

        for (bool const matched : {false, true}) {
          SCOPED_TRACE(matched ? "matched" : "unfiltered");
          ASSERT_TRUE(
              extractor.extract(fs, matched ? &matcher : nullptr, opts));
          auto const pi = extractor.get_progress();
          EXPECT_EQ(expected, pi.total_bytes);
          EXPECT_EQ(expected, pi.extracted_bytes);
        }
      }
    }

    extractor.close();
  }
}

class dwarfsextract_native_disk_writer_test
    : public ::testing::TestWithParam<size_t> {};

TEST_P(dwarfsextract_native_disk_writer_test, native_disk_writer) {
  auto t = mkdwarfs_tester::create_empty();
  t.add_root_dir();
  t.os->add_dir("/dir", {.mtim = {{12345, 0}}});
  t.os->add_dir("/dir/sub", {.mtim = {{23456, 0}}});
  std::string const payload(4096, 'z');
  auto const stat = t.os->add_file("/dir/sub/file", payload,
                                   {.nlink = 2, .mtim = {{34567, 0}}});
  t.os->add("/dir/alias", stat);
  t.os->add_file("/empty", "");
  t.os->add_symlink("/dir/link", "sub");

  ASSERT_EQ(0, t.run({"-i", "/", "-o", "image.dwarfs", "-l3"})) << t.err();

  auto source = t.fs_from_file("image.dwarfs");
  temporary_directory first("dwarfs");
  temporary_directory second("dwarfs");
  temporary_directory outside("dwarfs");
  auto const external_file = outside.path() / "original";
  auto const first_file = first.path() / "dir/sub/file";
  auto const second_file = second.path() / "dir/sub/file";

  // Replacing an existing hardlink must not overwrite the original inode.
  dwarfs::write_file(external_file, "outside");
  ASSERT_TRUE(fs::create_directories(first_file.parent_path()));
  fs::create_hard_link(external_file, first_file);
  fs::create_hard_link(external_file, first.path() / "dir/alias");
  dwarfs::write_file(first.path() / "dir/link", "replace with symlink");
  dwarfs::write_file(first.path() / "empty", "replace with empty file");

  auto const cwd = fs::current_path();
  utility::filesystem_extractor a(*t.lgr, *t.os, t.fa);
  utility::filesystem_extractor b(*t.lgr, *t.os, t.fa);
  a.open_disk(first.path(), GetParam());
  b.open_disk(second.path(), GetParam());
  EXPECT_EQ(cwd, fs::current_path());

  utility::filesystem_extractor_options opts{.max_queued_bytes = 127,
                                             .enable_progress = true};
  ASSERT_TRUE(a.extract(source, opts));
  EXPECT_EQ(payload.size() + 3, a.get_progress().total_bytes);
  EXPECT_EQ(payload.size() + 3, a.get_progress().extracted_bytes);

  opts.disable_hardlinks = true;
  ASSERT_TRUE(b.extract(source, opts));
  EXPECT_EQ(2 * payload.size() + 3, b.get_progress().total_bytes);
  EXPECT_EQ(2 * payload.size() + 3, b.get_progress().extracted_bytes);

  a.close();
  b.close();
  EXPECT_EQ(cwd, fs::current_path());

  // Check timestamps before reading the extracted files or directories.
  for (auto const& root : {first.path(), second.path()}) {
    for (auto const* name : {"dir", "dir/sub", "dir/sub/file"}) {
      auto const entry = source.find(name);
      ASSERT_TRUE(entry) << name;
      auto const expected = source.getattr(entry->inode());
      file_stat const actual(root / name);
      ASSERT_FALSE(actual.error()) << name;
      EXPECT_EQ(expected.mtime(), actual.mtime()) << name;
    }

    EXPECT_EQ(0, fs::file_size(root / "empty"));
    EXPECT_TRUE(fs::is_symlink(root / "dir/link"));
    EXPECT_TRUE(fs::is_directory(root / "dir/link"));
    EXPECT_EQ(fs::path("sub"), fs::read_symlink(root / "dir/link"));
    EXPECT_EQ(payload, dwarfs::read_file(root / "dir/sub/file"));
    EXPECT_EQ(payload, dwarfs::read_file(root / "dir/alias"));
  }

  EXPECT_TRUE(fs::equivalent(first_file, first.path() / "dir/alias"));
  EXPECT_FALSE(fs::equivalent(second_file, second.path() / "dir/alias"));
  EXPECT_FALSE(fs::equivalent(first_file, external_file));
  EXPECT_EQ("outside", dwarfs::read_file(external_file));
}

TEST_P(dwarfsextract_native_disk_writer_test, matched_hardlink_group) {
  auto t = mkdwarfs_tester::create_empty();
  t.add_root_dir();
  t.os->add_dir("/dir");
  std::string const payload(4096, 'z');
  auto const stat = t.os->add_file("/a", payload, {.nlink = 4});
  t.os->add("/b", stat);
  t.os->add("/dir/c", stat);
  t.os->add("/dir/d", stat);
  t.os->add_file("/independent", payload);
  ASSERT_EQ(0, t.run({"-i", "/", "-o", "image.dwarfs", "-l3"})) << t.err();
  auto source = t.fs_from_file("image.dwarfs");

  // Select neither the first nor every subsequent name of this inode.
  // Use the reader's actual data order rather than assuming a primary name.
  auto const first = source.find("a");
  ASSERT_TRUE(first);
  auto const ino = first->inode().inode_num();
  std::vector<std::string> paths;

  for (auto const& entry : source.entries_in_data_order()) {
    if (entry.inode().inode_num() == ino) {
      paths.push_back(entry.unix_path());
    }
  }

  ASSERT_EQ(4, paths.size());
  glob_matcher matcher{paths[1], paths[3], "independent"};

  temporary_directory destination("dwarfs");
  utility::filesystem_extractor extractor(*t.lgr, *t.os, t.fa);
  extractor.open_disk(destination.path(), GetParam());
  ASSERT_TRUE(extractor.extract(
      source, &matcher, {.max_queued_bytes = 127, .enable_progress = true}));

  auto const progress = extractor.get_progress();
  EXPECT_EQ(2 * payload.size(), progress.total_bytes);
  EXPECT_EQ(2 * payload.size(), progress.extracted_bytes);
  extractor.close();

  auto const root = destination.path();
  EXPECT_FALSE(fs::exists(root / paths[0]));
  EXPECT_FALSE(fs::exists(root / paths[2]));
  EXPECT_EQ(payload, dwarfs::read_file(root / paths[1]));
  EXPECT_EQ(payload, dwarfs::read_file(root / paths[3]));
  EXPECT_EQ(payload, dwarfs::read_file(root / "independent"));
  EXPECT_TRUE(fs::equivalent(root / paths[1], root / paths[3]));
  EXPECT_FALSE(fs::equivalent(root / paths[1], root / "independent"));
}

TEST_P(dwarfsextract_native_disk_writer_test,
       native_disk_writer_retry_after_error) {
  auto t = mkdwarfs_tester::create_empty();
  t.add_root_dir();
  t.os->add_dir("/dir");

  for (int i = 0; i < 64; ++i) {
    t.os->add_file(fmt::format("/dir/file{}", i), std::string(64, 'x'));
  }

  ASSERT_EQ(0, t.run({"-i", "/", "-o", "image.dwarfs", "-l3"})) << t.err();

  auto source = t.fs_from_file("image.dwarfs");
  temporary_directory destination("dwarfs");
  auto const conflict = destination.path() / "dir/file32";
  ASSERT_TRUE(fs::create_directories(conflict));
  dwarfs::write_file(conflict / "keep", "outside");

  utility::filesystem_extractor extractor(*t.lgr, *t.os, t.fa);
  extractor.open_disk(destination.path(), GetParam());
  utility::filesystem_extractor_options opts{.max_queued_bytes =
                                                 GetParam() > 1 ? 511U : 127U,
                                             .enable_progress = true};

  // A nonempty directory cannot be replaced with a regular file. The worker
  // must propagate the error and release queued read leases before returning.
  EXPECT_THROW(extractor.extract(source, opts), fs::filesystem_error);
  EXPECT_EQ("outside", dwarfs::read_file(conflict / "keep"));
  ASSERT_TRUE(fs::remove(conflict / "keep"));

  // The now-empty directory can be replaced.
  ASSERT_TRUE(extractor.extract(source, opts));
  EXPECT_EQ(64 * 64, extractor.get_progress().total_bytes);
  EXPECT_EQ(64 * 64, extractor.get_progress().extracted_bytes);
  extractor.close();

  for (int i = 0; i < 64; ++i) {
    EXPECT_EQ(std::string(64, 'x'),
              dwarfs::read_file(destination.path() / "dir" /
                                fmt::format("file{}", i)));
  }
}

INSTANTIATE_TEST_SUITE_P(writers, dwarfsextract_native_disk_writer_test,
                         ::testing::Values(1, 4));

#ifndef _WIN32
TEST(dwarfsextract_test, ownership_and_permissions) {
  auto const old_mask = ::umask(0027);
  scope_exit restore_mask([&] { ::umask(old_mask); });

  auto const uid = ::geteuid();
  auto const gid = ::getegid();
  auto const image_uid =
      uid == 0 ? file_stat::uid_type{1} : file_stat::uid_type{0};
  auto mkdt = mkdwarfs_tester::create_empty();
  mkdt.add_root_dir();
  mkdt.os->add("/file",
               {.ino = 2,
                .mode = posix_file_type::regular | 0777,
                .uid = image_uid,
                .gid = gid,
                .size = 4},
               std::string{"data"});
  ASSERT_EQ(0, mkdt.run({"-i", "/", "-o", "image.dwarfs", "-l3"}))
      << mkdt.err();
  auto const image = mkdt.get_file("image.dwarfs");

  struct test_case {
    std::vector<std::string> flags;
    bool same_owner;
    bool same_permissions;
  };
  for (auto const& tc : {
           test_case{{}, uid == 0, uid == 0},
           test_case{{"--no-same-owner", "--same-permissions"}, false, true},
           test_case{{"--same-owner", "--no-same-permissions"}, true, false},
           test_case{{"--same-owner", "--same-permissions", "--no-same-owner",
                      "--no-same-permissions"},
                     false,
                     false},
       }) {
    auto t = dwarfsextract_tester::create_with_image(image);
    temporary_directory destination("dwarfs");
    std::vector<std::string> args{
        "-i", "image.dwarfs", "-o",
        path_to_utf8_string_sanitized(destination.path())};
    args.insert(args.end(), tc.flags.begin(), tc.flags.end());
    ASSERT_EQ(0, t.run(args)) << t.err();

    struct ::stat st;
    ASSERT_EQ(0, ::stat((destination.path() / "file").c_str(), &st));
    EXPECT_EQ(tc.same_permissions ? 0777 : 0750, st.st_mode & 07777);

    auto const owner_warning = ::testing::HasSubstr("cannot restore ownership");
    if (!tc.same_owner) {
      EXPECT_EQ(uid, st.st_uid);
      EXPECT_THAT(t.err(), ::testing::Not(owner_warning));
    } else if (st.st_uid != image_uid) {
      // Restoring a different owner may fail for an unprivileged process.
      EXPECT_EQ(uid, st.st_uid);
      EXPECT_THAT(t.err(), owner_warning);
    }
    EXPECT_EQ(0027, ::umask(0027));
  }

#ifndef DWARFS_FILESYSTEM_EXTRACTOR_NO_OPEN_FORMAT
  if (utility::filesystem_extractor::supports_format({.name = "mtree"})) {
    auto baseline = dwarfsextract_tester::create_with_image(image);
    auto t = dwarfsextract_tester::create_with_image(image);
    ASSERT_EQ(0, baseline.run({"-i", "image.dwarfs", "-f", "mtree"}))
        << baseline.err();
    ASSERT_EQ(
        0, t.run({"-i", "image.dwarfs", "-f", "mtree", "--no-same-owner",
                  "--no-same-permissions", t.safe_log_level_opt(logger::INFO)}))
        << t.err();
    EXPECT_EQ(baseline.out(), t.out());
    EXPECT_THAT(t.err(), ::testing::HasSubstr(
                             "ownership and permission options are only used "
                             "when extracting to disk"));
  }
#endif
}
#endif

#ifndef DWARFS_FILESYSTEM_EXTRACTOR_NO_OPEN_FORMAT
TEST(dwarfsextract_test, deferred_hardlink_with_small_read_budget) {
  if (!utility::filesystem_extractor::supports_format({.name = "newc"})) {
    GTEST_SKIP() << "newc not supported";
  }
  auto t = mkdwarfs_tester::create_empty();
  t.add_root_dir();
  std::string const payload(4096, 'z');
  auto const stat = t.os->add_file("/a", payload, {.nlink = 3});
  t.os->add("/b", stat);
  t.os->add("/c", stat);
  t.os->add_file("/other", "other");
  ASSERT_EQ(0, t.run({"-i", "/", "-o", "image.dwarfs", "-l3"})) << t.err();
  auto fs = t.fs_from_file("image.dwarfs");
  std::ostringstream out;
  utility::filesystem_extractor extractor(*t.lgr, *t.os, t.fa);
  extractor.open_stream(out, {.name = "newc"});
  glob_matcher matcher{"b", "other"};
  ASSERT_TRUE(extractor.extract(
      fs, &matcher, {.max_queued_bytes = 63, .enable_progress = true}));
  auto const pi = extractor.get_progress();
  EXPECT_EQ(payload.size() + 5, pi.total_bytes);
  EXPECT_EQ(payload.size() + 5, pi.extracted_bytes);
  extractor.close();

  auto const archive = out.str();
  std::unique_ptr<struct archive, decltype(&::archive_read_free)> ar(
      ::archive_read_new(), ::archive_read_free);
  ASSERT_EQ(ARCHIVE_OK, ::archive_read_support_format_all(ar.get()));
  ASSERT_EQ(ARCHIVE_OK, ::archive_read_open_memory(ar.get(), archive.data(),
                                                   archive.size()));
  std::map<std::string, std::string> extracted;
  for (;;) {
    struct archive_entry* entry;
    auto const rv = ::archive_read_next_header(ar.get(), &entry);
    if (rv == ARCHIVE_EOF) {
      break;
    }
    ASSERT_EQ(ARCHIVE_OK, rv);
    std::string data(::archive_entry_size(entry), '\0');
    size_t read = 0;
    while (read < data.size()) {
      auto const n =
          ::archive_read_data(ar.get(), data.data() + read, data.size() - read);
      ASSERT_GT(n, 0);
      read += n;
    }
    extracted.emplace(::archive_entry_pathname(entry), std::move(data));
  }
  EXPECT_EQ(
      (std::map<std::string, std::string>{{"b", payload}, {"other", "other"}}),
      extracted);
}

TEST(dwarfsextract_test, hollow_filesystem) {
  for (auto const hollow : {
           std::optional<bool>{false},
           std::optional<bool>{true},
           std::optional<bool>{},
       }) {
    SCOPED_TRACE(fmt::format("hollow={}", hollow ? (*hollow ? "true" : "false")
                                                 : "nullopt"));

    auto t = dwarfsextract_tester::create_with_image(
        build_all_hole_test_image(hollow));

    std::vector<std::string> args{"-i", "image.dwarfs", "-f", "mtree"};

    // The legacy image has enormous sparse files, filter them out to avoid
    // processing them in the test.
    if (!hollow) {
      args.push_back("--pattern=does-not-exist");
    }

    ASSERT_EQ(0, t.run(args)) << t.err();

    if (!hollow) {
      EXPECT_THAT(t.err(), ::testing::HasSubstr(
                               "using a possibly hollow filesystem image"));
    } else if (*hollow) {
      EXPECT_THAT(t.err(),
                  ::testing::HasSubstr("using a hollow filesystem image"));
    } else {
      EXPECT_THAT(t.err(), ::testing::Not(::testing::HasSubstr(
                               "hollow filesystem image")));
    }
  }
}

TEST(dwarfsextract_test, mtree) {
  auto t = dwarfsextract_tester::create_with_image();
  ASSERT_EQ(0, t.run({"-i", "image.dwarfs", "-f", "mtree", "--format-options",
                      "mtree:sha256"}))
      << t.err();
  auto out = t.out();
  EXPECT_TRUE(out.starts_with("#mtree")) << out;
  EXPECT_THAT(out, ::testing::HasSubstr("type=dir"));
  EXPECT_THAT(out, ::testing::HasSubstr("type=file"));
  EXPECT_THAT(out, ::testing::HasSubstr("sha256digest="));
}

TEST(dwarfsextract_test, filters) {
  auto t = dwarfsextract_tester::create_with_image();
  ASSERT_EQ(0, t.run({"-i", "image.dwarfs", "-f", "gnutar", "--format-filters",
                      "zstd", "--format-options", "zstd:compression-level=3",
                      t.safe_log_level_opt(logger::DEBUG)}))
      << t.err();

  auto out = t.out();

  auto ar = ::archive_read_new();
  ASSERT_EQ(ARCHIVE_OK,
            ::archive_read_set_format(ar, ARCHIVE_FORMAT_TAR_GNUTAR))
      << ::archive_error_string(ar);
  ASSERT_THAT(::archive_read_append_filter(ar, ARCHIVE_FILTER_ZSTD),
              ::testing::AnyOf(ARCHIVE_OK, ARCHIVE_WARN))
      << ::archive_error_string(ar);
  ASSERT_EQ(ARCHIVE_OK, ::archive_read_open_memory(ar, out.data(), out.size()))
      << ::archive_error_string(ar);

  struct archive_entry* entry;
  int ret = ::archive_read_next_header(ar, &entry);

  EXPECT_EQ(ARCHIVE_OK, ret) << ::archive_error_string(ar);

  EXPECT_EQ(ARCHIVE_OK, ::archive_read_free(ar)) << ::archive_error_string(ar);
}

TEST(dwarfsextract_test, auto_format) {
  auto t = dwarfsextract_tester::create_with_image();
  ASSERT_EQ(0, t.run({"-i", "image.dwarfs", "-f", "auto", "-o", "image.tar"}))
      << t.err();

  auto out = t.fa->get_file("image.tar").value();

  auto ar = ::archive_read_new();
  ASSERT_EQ(ARCHIVE_OK, ::archive_read_support_format_all(ar))
      << ::archive_error_string(ar);
  ASSERT_EQ(ARCHIVE_OK, ::archive_read_open_memory(ar, out.data(), out.size()))
      << ::archive_error_string(ar);

  struct archive_entry* entry;
  int ret = ::archive_read_next_header(ar, &entry);

  EXPECT_EQ(ARCHIVE_OK, ret) << ::archive_error_string(ar);
  auto fmt = ::archive_format(ar);
  EXPECT_EQ(ARCHIVE_FORMAT_TAR, fmt & ARCHIVE_FORMAT_BASE_MASK) << fmt::format(
      "expected TAR ({:08x}), got {:08x}", ARCHIVE_FORMAT_TAR, fmt);

  EXPECT_EQ(ARCHIVE_OK, ::archive_read_free(ar)) << ::archive_error_string(ar);
}

TEST(dwarfsextract_test, auto_format_stdout) {
  auto t = dwarfsextract_tester::create_with_image();
  EXPECT_NE(0, t.run({"-i", "image.dwarfs", "-f", "auto"})) << t.err();
  EXPECT_THAT(t.err(),
              ::testing::HasSubstr("auto format requires output path"));
}

TEST(dwarfsextract_test, auto_format_no_filters) {
  auto t = dwarfsextract_tester::create_with_image();
  EXPECT_NE(0, t.run({"-i", "image.dwarfs", "-f", "auto", "-o", "image.tar",
                      "--format-filters", "zstd"}))
      << t.err();
  EXPECT_THAT(t.err(),
              ::testing::HasSubstr("auto format does not support filters"));
}

TEST(dwarfsextract_test, patterns) {
  auto mkdt = mkdwarfs_tester::create_empty();
  mkdt.add_test_file_tree();
  ASSERT_EQ(0, mkdt.run({"-i", "/", "-o", "-", "--with-devices"}))
      << mkdt.err();
  auto t = dwarfsextract_tester::create_with_image(mkdt.out());
  ASSERT_EQ(0, t.run({"-i", "image.dwarfs", "-f", "mtree", "**/*.enc",
                      "{dev,etc,lib,var}/[m-ot-z]*"}))
      << t.err();
  auto out = t.out();
  EXPECT_TRUE(out.starts_with("#mtree")) << out;
  std::vector<std::string> const expected{
      "./dev",
      "./dev/tty37",
      "./etc",
      "./etc/netconfig",
      "./usr",
      "./usr/lib64",
      "./usr/lib64/tcl8.6",
      "./usr/lib64/tcl8.6/encoding",
      "./usr/lib64/tcl8.6/encoding/cp950.enc",
      "./usr/lib64/tcl8.6/encoding/iso8859-8.enc",
  };
  auto mtree = test::parse_mtree(out);
  std::vector<std::string> actual;
  for (auto const& entry : mtree) {
    actual.push_back(entry.first);
  }
  EXPECT_EQ(expected, actual);
}

TEST(dwarfsextract_test, stdout_progress_error) {
  auto t = dwarfsextract_tester::create_with_image();
  EXPECT_NE(0,
            t.run({"-i", "image.dwarfs", "-f", "mtree", "--stdout-progress"}))
      << t.err();
  EXPECT_THAT(t.err(), ::testing::HasSubstr(
                           "cannot use --stdout-progress with --output=-"));
}

TEST(dwarfsextract_test, archive_error) {
  auto tgen = mkdwarfs_tester::create_empty();
  tgen.add_root_dir();
  tgen.add_random_file_tree(
      {.avg_size = 32.0, .dimension = 5, .max_name_len = 250});
  ASSERT_EQ(0, tgen.run({"-i", "/", "-l3", "-o", "-"})) << tgen.err();
  auto image = tgen.out();

  auto t = dwarfsextract_tester::create_with_image(image);
  EXPECT_EQ(1, t.run({"-i", "image.dwarfs", "-f", "ustar"})) << t.err();
  EXPECT_THAT(t.err(), ::testing::HasSubstr("archive_error"));
  EXPECT_THAT(t.err(), ::testing::HasSubstr("extraction aborted"));
}

TEST(dwarfsextract_test, supports_format) {
  // Assuming "gnutar" is supported everywhere
  std::string const supported = "gnutar";

  EXPECT_TRUE(
      utility::filesystem_extractor::supports_format({.name = supported}));

  EXPECT_FALSE(utility::filesystem_extractor::supports_format(
      {.name = "nonexistent_format"}));

  EXPECT_FALSE(utility::filesystem_extractor::supports_format(
      {.name = supported, .filters = {"nonexistent_filter"}}));

  EXPECT_TRUE(utility::filesystem_extractor::supports_format(
      {.name = supported,
       .filters = {"zstd"},
       .options = "zstd:compression-level=3"}));

  EXPECT_FALSE(utility::filesystem_extractor::supports_format(
      {.name = supported,
       .filters = {"zstd"},
       .options = "zstd:nonexistent-option=3"}));
}

namespace {

struct libarchive_format_def {
  std::string name;
  std::optional<std::string> expected_error{};
  size_t min_size{1000};
};

std::ostream& operator<<(std::ostream& os, libarchive_format_def const& def) {
  return os << def.name;
}

std::vector<libarchive_format_def> const libarchive_formats{
    {"7zip"},
#if 0
    // The AR formats are disabled because they're not meant to support
    // non-regular files.
    //
    // These were removed when `filesystem_extractor` introduced a strict
    // check that `archive_write_data` actually returns that is has written
    // all bytes.

    {"ar"},
    {"arbsd"},
    {"argnu"},
    {"arsvr4"},
#endif
    {"bin"},
    {"bsdtar"},
    {"cd9660"},
    {"cpio"},
    {"gnutar"},
    {"iso"},
    {"iso9660"},
    {"mtree", std::nullopt, 500},
    {"mtree-classic", std::nullopt, 500},
    {"newc"},
    {"odc"},
    {"oldtar"},
    {"pax"},
    {"paxr"},
    {"posix"},
    {"pwb", "symbolic links cannot be represented in the PWB cpio format"},
    {"raw", "Raw format only supports filetype AE_IFREG"},
    {"rpax"},
    {"shar"},
    {"shardump"},
    {"ustar"},
    {"v7tar"},
    {"v7"},
    {"warc", "WARC format cannot archive"},
    {"xar"},
    {"zip"},
};

} // namespace

class dwarfsextract_format_test
    : public testing::TestWithParam<std::tuple<libarchive_format_def, bool>> {};

TEST_P(dwarfsextract_format_test, basic) {
  auto const [fmt, use_matcher] = GetParam();
  bool const is_ar = fmt.name.starts_with("ar");
  bool const is_shar = fmt.name.starts_with("shar");
  auto t = dwarfsextract_tester::create_with_image();
  int const expected_exit = fmt.expected_error ? 1 : 0;
  std::vector<std::string> args{"-i", "image.dwarfs", "-f", fmt.name,
                                t.safe_log_level_opt(logger::DEBUG)};
  if (use_matcher) {
    args.push_back("**/b*.pl");
    args.push_back("**/ipsum.*");
    args.push_back("**/*link");
  }
  int exit_code = t.run(args);
  if (!fmt.expected_error && exit_code != 0) {
    if (t.err().find("not supported on this platform") != std::string::npos) {
      GTEST_SKIP();
    }
  }
  ASSERT_EQ(expected_exit, exit_code) << t.err();
  if (fmt.expected_error) {
    EXPECT_THAT(t.err(), ::testing::HasSubstr(fmt.expected_error.value()));
    EXPECT_THAT(t.err(), ::testing::HasSubstr("extraction aborted"));
  } else if (!is_shar and !is_ar) {
    auto out = t.out();

    if (!use_matcher) {
      EXPECT_GE(out.size(), fmt.min_size);
    }

    std::set<std::string> paths;
    ASSERT_NO_FATAL_FAILURE(read_archive_paths(out, paths));

    if (use_matcher) {
      std::set<std::string> expected_paths_with_matcher{
          "bar.pl",  "baz.pl",           "ipsum.txt",
          "somedir", "somedir/ipsum.py", "somelink",
      };
      EXPECT_EQ(expected_paths_with_matcher, paths);
    } else {
      std::set<std::string> expected_paths{
          "bar.pl",           "baz.pl",   "empty",       "foo.pl",
          "ipsum.txt",        "somedir",  "somedir/bad", "somedir/empty",
          "somedir/ipsum.py", "somelink", "test.pl",
      };
      EXPECT_EQ(expected_paths, paths);
    }
  }
}

INSTANTIATE_TEST_SUITE_P(
    dwarfs, dwarfsextract_format_test,
    ::testing::Combine(::testing::ValuesIn(libarchive_formats),
                       ::testing::Bool()));

#else

TEST(dwarfsextract_test, archive_formats_disabled) {
  utility::filesystem_extractor_archive_format const format{.name = "gnutar"};
  EXPECT_FALSE(utility::filesystem_extractor::supports_format(format));

  library_dependencies deps;
  utility::filesystem_extractor::add_library_dependencies(deps);
  EXPECT_TRUE(deps.as_set().empty());

  auto t = dwarfsextract_tester::create_with_image();
  utility::filesystem_extractor extractor(*t.lgr, *t.os, t.fa);
  std::ostringstream out;

  EXPECT_THAT(
      [&] { extractor.open_archive("output.tar", format); },
      ::testing::ThrowsMessage<dwarfs::runtime_error>(
          ::testing::HasSubstr("open_archive() not supported in this build")));
  EXPECT_THAT(
      [&] { extractor.open_stream(out, format); },
      ::testing::ThrowsMessage<dwarfs::runtime_error>(
          ::testing::HasSubstr("open_stream() not supported in this build")));
  EXPECT_TRUE(out.str().empty());
  EXPECT_FALSE(t.fa->get_file("output.tar"));
}

#endif

class dwarfsextract_sparse_test
    : public testing::TestWithParam<std::tuple<archive_format_info, bool>> {};

TEST_P(dwarfsextract_sparse_test, extract_sparse_files) {
  auto const [fmt, use_matcher] = GetParam();

  if (!fmt.is_disk && !utility::filesystem_extractor::supports_format(
                          {.name = std::string{fmt.name}})) {
    GTEST_SKIP() << "format " << fmt.name << " not supported on this platform";
  }

  std::string const image_file = "test.dwarfs";
  std::string image;
  std::mt19937_64 rng{42};

  {
    auto t = mkdwarfs_tester::create_empty();
    t.add_root_dir();
    auto const stat1 = t.os->add_file("/sparse1",
                                      {
                                          {extent_kind::data, 10_KiB, &rng},
                                          {extent_kind::hole, 500_KiB},
                                          {extent_kind::data, 3_KiB, &rng},
                                      },
                                      {.nlink = 3});
    auto const stat2 = t.os->add_file("/sparse2",
                                      {
                                          {extent_kind::hole, 300_KiB},
                                      },
                                      {.nlink = 3});
    auto const stat3 = t.os->add_file("/sparse3",
                                      {
                                          {extent_kind::hole, 400_KiB},
                                          {extent_kind::data, 7_KiB, nullptr},
                                      },
                                      {.nlink = 3});
    auto const stat4 = t.os->add_file("/sparse4",
                                      {
                                          {extent_kind::data, 9_KiB, nullptr},
                                          {extent_kind::hole, 200_KiB},
                                      },
                                      {.nlink = 3});
    t.os->add("/hardlink1a", stat1);
    t.os->add("/hardlink1b", stat1);
    t.os->add("/hardlink2a", stat2);
    t.os->add("/hardlink2b", stat2);
    t.os->add("/hardlink3a", stat3);
    t.os->add("/hardlink3b", stat3);
    t.os->add("/hardlink4a", stat4);
    t.os->add("/hardlink4b", stat4);

    ASSERT_EQ(0, t.run({"-i", "/", "-o", image_file, "-l3"})) << t.err();

    image = t.get_file(image_file);

    auto fs =
        t.fs_from_file(image_file, {.metadata = {.enable_sparse_files = true}});

    vfs_stat vfs;
    fs.statvfs(&vfs);

    EXPECT_EQ(5, vfs.files); // root dir + 4 files (no hardlinks)
    EXPECT_EQ(1, vfs.frsize);
    EXPECT_EQ(29_KiB, vfs.blocks);

    EXPECT_EQ(1400_KiB + 29_KiB, vfs.total_fs_size);
    EXPECT_EQ((1400_KiB + 29_KiB) * 2, vfs.total_hardlink_size);
    EXPECT_EQ(29_KiB, vfs.total_allocated_fs_size);
  }

  auto t = dwarfsextract_tester::create_with_image(image);

  std::vector<std::string> args{"-i", "image.dwarfs",
                                t.safe_log_level_opt(logger::DEBUG),
                                "--num-disk-writers=8"};
  std::optional<temporary_directory> temp_dir;

  if (fmt.is_disk) {
    temp_dir.emplace("dwarfs");
    args.push_back("-o");
    args.push_back(path_to_utf8_string_sanitized(temp_dir->path()));
  } else {
    args.push_back("-f");
    args.push_back(std::string{fmt.name});
  }

  if (use_matcher) {
    args.push_back("**/sparse*");
    args.push_back("**/*b");
  }

  int exit_code = t.run(args);

  if (exit_code != 0) {
    if (t.err().find("not supported on this platform") != std::string::npos) {
      GTEST_SKIP() << "format " << fmt.name
                   << " not supported on this platform";
    }
  }

  ASSERT_EQ(0, exit_code) << t.err();

  bool const is_ar = fmt.name.starts_with("ar");
  bool const is_shar = fmt.name.starts_with("shar");

  if (!is_shar and !is_ar) {
    std::set<std::string> paths;

    if (fmt.is_disk) {
      for (auto const& entry :
           fs::recursive_directory_iterator(temp_dir->path())) {
        if (entry.path() != temp_dir->path()) {
          paths.insert(path_to_utf8_string_sanitized(
              fs::relative(entry.path(), temp_dir->path())));
        }
      }
#ifndef DWARFS_FILESYSTEM_EXTRACTOR_NO_OPEN_FORMAT
    } else {
      ASSERT_NO_FATAL_FAILURE(read_archive_paths(t.out(), paths));
#endif
    }

    if (fmt.is_disk) {
      auto source = t.fs_from_file("image.dwarfs",
                                   {.metadata = {.enable_sparse_files = true}});

      for (auto const& name : paths) {
        auto entry = source.find(name);
        ASSERT_TRUE(entry) << name;
        auto const inode = entry->inode();
        auto const size = source.getattr(inode).size();
        auto const path = temp_dir->path() / name;
        EXPECT_EQ(size, fs::file_size(path)) << name;
        std::string expected(size, '\0');
        ASSERT_EQ(
            expected.size(),
            source.read(inode.inode_num(), expected.data(), expected.size()));
        std::ifstream input(path, std::ios::binary);
        ASSERT_TRUE(input) << name;
        std::string actual((std::istreambuf_iterator<char>(input)),
                           std::istreambuf_iterator<char>{});
        EXPECT_EQ(expected, actual) << name;
      }

      for (int i = 1; i <= 4; ++i) {
        auto const primary = temp_dir->path() / fmt::format("sparse{}", i);
        EXPECT_TRUE(fs::equivalent(primary, temp_dir->path() /
                                                fmt::format("hardlink{}b", i)));
        if (!use_matcher) {
          EXPECT_TRUE(fs::equivalent(
              primary, temp_dir->path() / fmt::format("hardlink{}a", i)));
        }
      }
    }

    if (use_matcher) {
      std::set<std::string> expected_paths_with_matcher{
          "sparse1",    "sparse2",    "sparse3",    "sparse4",
          "hardlink1b", "hardlink2b", "hardlink3b", "hardlink4b",
      };
      EXPECT_EQ(expected_paths_with_matcher, paths);
    } else {
      std::set<std::string> expected_paths{
          "sparse1",    "sparse2",    "sparse3",    "sparse4",
          "hardlink1a", "hardlink1b", "hardlink2a", "hardlink2b",
          "hardlink3a", "hardlink3b", "hardlink4a", "hardlink4b",
      };
      EXPECT_EQ(expected_paths, paths);
    }
  }
}

INSTANTIATE_TEST_SUITE_P(
    dwarfs, dwarfsextract_sparse_test,
    ::testing::Combine(::testing::ValuesIn(supported_libarchive_formats(true)),
                       ::testing::Bool()));

TEST(dwarfsextract_test, invalid_source_os_hint) {
  auto t = dwarfsextract_tester::create_with_image();
  EXPECT_EQ(1, t.run({"-i", "image.dwarfs", "--source-os-hint=invalid"}));
  EXPECT_THAT(t.err(), ::testing::HasSubstr("invalid source OS hint: invalid"));
}

#ifndef DWARFS_FILESYSTEM_EXTRACTOR_NO_OPEN_FORMAT
TEST(dwarfsextract_test, source_os_hint_devices) {
  auto const image = read_file(test_dir / "compat" / "dev-macos-0.12.4.dwarfs");
  auto t = dwarfsextract_tester::create_with_image(image);

  ASSERT_EQ(0, t.run({"-i", "image.dwarfs", "-f", "pax",
                      "--source-os-hint=macos", "char"}))
      << t.err();

  auto const data = t.out();
  std::unique_ptr<struct archive, decltype(&::archive_read_free)> ar(
      ::archive_read_new(), ::archive_read_free);
  ASSERT_TRUE(ar);
  ASSERT_EQ(ARCHIVE_OK, ::archive_read_support_format_tar(ar.get()));
  ASSERT_EQ(ARCHIVE_OK,
            ::archive_read_open_memory(ar.get(), data.data(), data.size()));

  bool found{false};
  for (;;) {
    struct archive_entry* entry;
    int const ret = ::archive_read_next_header(ar.get(), &entry);
    if (ret == ARCHIVE_EOF) {
      break;
    }
    ASSERT_EQ(ARCHIVE_OK, ret) << ::archive_error_string(ar.get());
    if (::archive_entry_filetype(entry) == AE_IFCHR) {
      EXPECT_FALSE(found);
      EXPECT_EQ(234, ::archive_entry_rdevmajor(entry));
      EXPECT_EQ(123456, ::archive_entry_rdevminor(entry));
      found = true;
    }
  }
  EXPECT_TRUE(found);
}
#endif
