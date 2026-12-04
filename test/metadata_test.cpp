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

#include <array>
#include <bit>
#include <chrono>
#include <climits>
#include <filesystem>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <fmt/format.h>

#include <nlohmann/json.hpp>

#include <dwarfs/config.h>

#include <dwarfs/block_compressor.h>
#include <dwarfs/file_util.h>
#include <dwarfs/file_view.h>
#include <dwarfs/reader/filesystem_v2.h>
#include <dwarfs/reader/fsinfo_options.h>
#include <dwarfs/reader/metadata_options.h>
#include <dwarfs/thread_pool.h>
#include <dwarfs/thrift_lite/debug_writer.h>
#include <dwarfs/writer/filesystem_writer.h>
#include <dwarfs/writer/filesystem_writer_options.h>
#include <dwarfs/writer/metadata_options.h>
#include <dwarfs/writer/scanner.h>
#include <dwarfs/writer/scanner_options.h>
#include <dwarfs/writer/segmenter_factory.h>
#include <dwarfs/writer/writer_progress.h>

#include <dwarfs/reader/internal/metadata_v2.h>
#include <dwarfs/writer/internal/metadata_builder.h>
#include <dwarfs/writer/internal/metadata_freezer.h>

#include <dwarfs/gen-cpp-lite/metadata_types.h>

#include "loremipsum.h"
#include "mmap_mock.h"
#include "test_helpers.h"
#include "test_logger.h"

using namespace dwarfs;
using namespace std::string_view_literals;

namespace fs = std::filesystem;

namespace {

using test::kNoRdev;

auto const test_dir = fs::path(TEST_DATA_DIR).make_preferred();

std::string make_fragmented_file(size_t fragment_size, size_t fragment_count) {
  std::mt19937_64 rng{0};
  auto const fragment = test::create_random_string(fragment_size, rng);

  std::string file;

  for (size_t i = 0; i < fragment_count; ++i) {
    file.append(fragment);
    file.append(test::create_random_string(4, rng));
  }

  return file;
}

auto rebuild_metadata(logger& lgr, thrift::metadata::metadata const& md,
                      thrift::metadata::fs_options const* fs_options,
                      reader::filesystem_v2 const& fs,
                      writer::metadata_options const& options) {
  using namespace writer::internal;
  return metadata_freezer(lgr).freeze(
      metadata_builder(lgr, md, fs_options, fs.version(), fs.get_history(),
                       options)
          .build());
}

template <typename T>
std::string debug(T const& t) {
  std::ostringstream oss;
  thrift_lite::debug_writer w(oss);
  t.write(w);
  return oss.str();
}

template <typename T>
std::string thrift_diff(T const& t1, T const& t2) {
  return fmt::format("-----\n{}\n-----\n{}\n-----", debug(t1), debug(t2));
}

} // namespace

class metadata_test : public ::testing::Test {
 protected:
  void SetUp() override {
    os = test::os_access_mock::create_test_instance();
    os->add("lib", {333, posix_file_type::directory | 0755, 1, 1000, 100, 0,
                    kNoRdev, 100, 200, 300});
    auto libc = make_fragmented_file(1024, 130);
    os->add("lib/libc.so",
            {334, posix_file_type::regular | 0755, 1, 1000, 100,
             static_cast<file_stat::off_type>(libc.size()), kNoRdev, 100, 200,
             300},
            libc);

    writer::writer_progress prog;

    writer::segmenter_factory::config sf_cfg;
    sf_cfg.blockhash_window_size.set_default(9);
    sf_cfg.window_increment_shift.set_default(1);
    sf_cfg.max_active_blocks.set_default(1);
    sf_cfg.bloom_filter_size.set_default(4);
    sf_cfg.block_size_bits = 12;
    writer::segmenter_factory sf(lgr, prog, sf_cfg);

    thread_pool pool(lgr, *os, "worker", 4);

    writer::scanner_options options;
    options.metadata.no_create_timestamp = true;
    writer::scanner s(lgr, pool, sf, *os, options);

    block_compressor bc("null");
    std::ostringstream oss;

    writer::filesystem_writer fsw(oss, lgr, pool, prog, {});
    fsw.add_default_compressor(bc);

    writer::scan_request request;
    request.sources.push_back({.path = "/"});
    s.scan(fsw, request, prog);

    mm = test::make_mock_file_view(oss.str());
  }

  void TearDown() override {}

  test::test_logger lgr;
  std::shared_ptr<test::os_access_mock> os;
  file_view mm;
};

TEST_F(metadata_test, basic) {
  reader::filesystem_v2 fs(lgr, *os, mm);

  auto thawed1 = *fs.thawed_metadata();
  auto unpacked1 = *fs.unpacked_metadata();

  EXPECT_EQ(std::optional<bool>{false}, fs.is_hollow());
  EXPECT_EQ(std::optional<bool>{false}, unpacked1.hollow().to_optional());

  ASSERT_TRUE(unpacked1.initial_dwarfs_version().has_value());
  EXPECT_EQ(unpacked1.initial_dwarfs_version(), unpacked1.dwarfs_version());

  // std::cout << ::apache::thrift::debugString(thawed1) << std::endl;
  // std::cout << ::apache::thrift::debugString(unpacked1) << std::endl;

  {
    auto fsopts = fs.thawed_fs_options();
    auto [schema, data] = rebuild_metadata(
        lgr, unpacked1, fsopts.get(), fs,
        {.plain_names_table = true, .no_create_timestamp = true});
    reader::internal::metadata_v2 mv2(lgr, schema.span(), data.span(), {});
    EXPECT_EQ(std::optional<bool>{false}, mv2.is_hollow());
    using utils = reader::internal::metadata_v2_utils;

    auto thawed2 = *utils(mv2).thaw();
    auto unpacked2 = *utils(mv2).unpack();

    // std::cout << ::apache::thrift::debugString(unpacked2) << std::endl;

    auto history = unpacked2.metadata_version_history();

    ASSERT_TRUE(history.has_value());
    EXPECT_EQ(history->size(), 1);
    auto hent = history->at(0);
    EXPECT_EQ(hent.major().value(), fs.version().major);
    EXPECT_EQ(hent.minor().value(), fs.version().minor);
    ASSERT_TRUE(hent.dwarfs_version().has_value());
    ASSERT_TRUE(unpacked1.dwarfs_version().has_value());
    EXPECT_EQ(hent.dwarfs_version().value(),
              unpacked1.dwarfs_version().value());
    EXPECT_EQ(hent.block_size().value(), unpacked1.block_size().value());
    ASSERT_TRUE(hent.options().has_value());
    ASSERT_TRUE(unpacked1.options().has_value());
    EXPECT_EQ(hent.options().value(), unpacked1.options().value())
        << thrift_diff(hent.options().value(), unpacked1.options().value());

    unpacked2.metadata_version_history().reset();

    EXPECT_EQ(unpacked1, unpacked2) << thrift_diff(unpacked1, unpacked2);
    EXPECT_NE(thawed1, thawed2) << thrift_diff(thawed1, thawed2);

    // std::cout << thrift_diff(thawed1, thawed2);
    // std::cout << thrift_diff(unpacked1, unpacked2);
  }
}

TEST_F(metadata_test, source_system) {
  reader::filesystem_v2 fs(lgr, *os, mm);
  auto md = *fs.unpacked_metadata();
  auto const fsopts = fs.thawed_fs_options();

  ASSERT_TRUE(md.source_system().has_value());
  auto const& system = *md.source_system();

  constexpr auto expected_os =
#if defined(_WIN32)
      "windows"sv
#elif defined(__linux__)
      "linux"sv
#elif defined(__APPLE__)
      "macos"sv
#elif defined(__FreeBSD__)
      "freebsd"sv
#elif defined(__OpenBSD__)
      "openbsd"sv
#elif defined(__NetBSD__)
      "netbsd"sv
#elif defined(__DragonFly__)
      "dragonflybsd"sv
#else
      "unknown"sv
#endif
      ;

  EXPECT_EQ(system.os(), expected_os);
  EXPECT_EQ(*system.posix(), expected_os != "windows");
  EXPECT_EQ(*system.big_endian(), std::endian::native == std::endian::big);
  EXPECT_EQ(*system.pointer_width(), sizeof(void*) * CHAR_BIT);
  EXPECT_EQ(md.source_system(), fs.thawed_metadata()->source_system());

  // Simulate an image from a future, foreign system.
  // Rebuilding must not change any source system information.
  auto& foreign = *md.source_system();
  foreign.os() = "future-os";
  foreign.posix() = !*foreign.posix();
  foreign.big_endian() = !*foreign.big_endian();
  foreign.pointer_width() = sizeof(void*) == 8 ? 32 : 64;

  auto const expected = nlohmann::json{
      {"os", *foreign.os()},
      {"posix", *foreign.posix()},
      {"big_endian", *foreign.big_endian()},
      {"pointer_width", *foreign.pointer_width()},
  };

  for (bool const has_system : {true, false}) {
    SCOPED_TRACE(has_system);

    if (!has_system) {
      md.source_system().reset();
    }

    auto const [schema, data] = rebuild_metadata(
        lgr, md, fsopts.get(), fs,
        {.no_create_timestamp = true, .no_metadata_version_history = true});

    reader::internal::metadata_v2 mv2(lgr, schema.span(), data.span(), {});
    reader::internal::metadata_v2_utils const utils(mv2);
    auto const rebuilt = utils.thaw();

    EXPECT_EQ(md.source_system(), rebuilt->source_system());

    auto const info = utils.info_as_json({}, nullptr);

    ASSERT_TRUE(info.contains("source_system"));

    if (has_system) {
      EXPECT_EQ(expected, info["source_system"]);
    } else {
      EXPECT_TRUE(info["source_system"].is_null());
    }

    std::ostringstream oss;
    utils.dump(oss, {}, nullptr, {});
    EXPECT_THAT(oss.str(),
                ::testing::HasSubstr(has_system ? "source system: future-os, "
                                                : "source system: unknown\n"));
  }
}

TEST_F(metadata_test, initial_dwarfs_version_recovery) {
  reader::filesystem_v2 fs(lgr, *os, mm);
  auto const original = *fs.unpacked_metadata();
  auto const fsopts = fs.thawed_fs_options();

  using version = std::optional<std::string>;

  struct test_case {
    version initial;
    version current;
    std::vector<version> history;
    version expected;
  };

  for (auto const& tc : std::vector<test_case>{
           {"libdwarfs v0.16.0-123-gabcdef on branch main",
            "libdwarfs v0.12.4",
            {"libdwarfs v0.5.6"},
            "libdwarfs v0.16.0-123-gabcdef on branch main"},
           {std::nullopt, "libdwarfs v0.12.4", {}, "libdwarfs v0.12.4"},
           {std::nullopt,
            "libdwarfs v0.15.0",
            {"libdwarfs v0.5.6", "libdwarfs v0.13.0"},
            "libdwarfs v0.5.6"},
           {std::nullopt, "libdwarfs v0.13.0", {}, std::nullopt},
           {std::nullopt, "libdwarfs v0.15.0", {}, std::nullopt},
           {std::nullopt,
            "libdwarfs v0.12.4-123-gabcdef on branch main",
            {},
            std::nullopt},
           {std::nullopt, "libdwarfs v0.12.4-dirty", {}, std::nullopt},
           {std::nullopt, "libdwarfs v0.12.4+custom", {}, std::nullopt},
           {std::nullopt, "libdwarfs unknown", {}, std::nullopt},
           {std::nullopt,
            "libdwarfs v0.15.0",
            {"libdwarfs v0.13.0"},
            std::nullopt},
           {std::nullopt,
            "libdwarfs v0.15.0",
            {"libdwarfs v0.12.4-123-gabcdef on branch main"},
            std::nullopt},
           {std::nullopt,
            "libdwarfs v0.15.0",
            {std::nullopt, "libdwarfs v0.5.6"},
            std::nullopt},
           {std::nullopt, std::nullopt, {}, std::nullopt},
       }) {
    SCOPED_TRACE(tc.current.value_or("<no version>"));

    auto md = original;
    md.initial_dwarfs_version().reset();
    md.source_system().reset();
    md.dwarfs_version().reset();
    md.metadata_version_history().reset();

    if (tc.initial) {
      md.initial_dwarfs_version() = *tc.initial;
    }

    if (tc.current) {
      md.dwarfs_version() = *tc.current;
    } else {
      // Images old enough to have no version have no path separator either.
      md.preferred_path_separator().reset();
    }

    for (auto const& ver : tc.history) {
      auto& entry = md.metadata_version_history().ensure().emplace_back();
      entry.major() = fs.version().major;
      entry.minor() = fs.version().minor;
      entry.block_size() = md.block_size().value();
      if (ver) {
        entry.dwarfs_version() = *ver;
      }
    }

    auto const [schema, data] = rebuild_metadata(
        lgr, md, fsopts.get(), fs,
        {.no_create_timestamp = true, .no_metadata_version_history = true});
    reader::internal::metadata_v2 mv2(lgr, schema.span(), data.span(), {});
    auto rebuilt = reader::internal::metadata_v2_utils(mv2).thaw();

    EXPECT_EQ(tc.expected, rebuilt->initial_dwarfs_version().to_optional());
    EXPECT_EQ(original.dwarfs_version(), rebuilt->dwarfs_version());
    EXPECT_FALSE(rebuilt->metadata_version_history().has_value());
  }
}

TEST(metadata, initial_dwarfs_version_source_os) {
  test::test_logger lgr;
  test::os_access_mock os;
  auto const image_data =
      read_file(test_dir / "compat" /
                "dev-linux-0.5.6-win-0.13.0-no-history-no-meta-history.dwarfs");
  reader::filesystem_v2 fs(lgr, os, test::make_mock_file_view(image_data));
  auto md = *fs.unpacked_metadata();
  auto const fsopts = fs.thawed_fs_options();

  ASSERT_TRUE(md.devices_v1().has_value());
  ASSERT_FALSE(md.devices().has_value());

  md.initial_dwarfs_version() = "libdwarfs v0.5.6";

  auto const [schema, data] = rebuild_metadata(lgr, md, fsopts.get(), fs, {});
  reader::internal::metadata_v2 mv2(lgr, schema.span(), data.span(), {});
  auto rebuilt = reader::internal::metadata_v2_utils(mv2).thaw();

  EXPECT_FALSE(rebuilt->devices_v1().has_value());
  ASSERT_TRUE(rebuilt->devices().has_value());
  EXPECT_EQ(md.devices_v1()->size(), rebuilt->devices()->size());
  EXPECT_EQ(md.initial_dwarfs_version(), rebuilt->initial_dwarfs_version());
}

TEST(metadata, source_system_conflicts_with_legacy_devices) {
  test::test_logger lgr;
  test::os_access_mock os;
  auto const image_data =
      read_file(test_dir / "compat" /
                "dev-linux-0.5.6-win-0.13.0-no-history-no-meta-history.dwarfs");
  reader::filesystem_v2 fs(lgr, os, test::make_mock_file_view(image_data));
  auto md = *fs.unpacked_metadata();

  ASSERT_TRUE(md.devices_v1().has_value());
  ASSERT_FALSE(md.devices().has_value());
  ASSERT_FALSE(md.source_system().has_value());

  auto& system = md.source_system().ensure();
  system.os() = "linux";
  system.posix() = true;
  system.big_endian() = false;
  system.pointer_width() = 64;

  auto const [schema, data] =
      writer::internal::metadata_freezer(lgr).freeze(md);

  EXPECT_THAT(
      [&] {
        reader::internal::metadata_v2 mv2(lgr, schema.span(), data.span(),
                                          {.check_consistency = false});
      },
      ::testing::ThrowsMessage<dwarfs::error>(
          ::testing::HasSubstr("metadata inconsistency: both devices_v1 and "
                               "source_system are present")));
}

TEST(metadata, preferred_path_separator_hint) {
  test::test_logger lgr;
  test::os_access_mock os;
  reader::filesystem_v2 fs(
      lgr, os, test::make_real_file_view(test_dir / "winlink.dwarfs"));
  auto md = *fs.unpacked_metadata();
  ASSERT_EQ(md.preferred_path_separator(), static_cast<uint32_t>('\\'));

  for (auto const separator : {
           std::optional<uint32_t>{},
           std::optional<uint32_t>{'/'},
           std::optional<uint32_t>{'\\'},
       }) {
    SCOPED_TRACE(separator.value_or(0));

    md.preferred_path_separator().reset();

    if (separator) {
      md.preferred_path_separator() = *separator;
    }

    auto const [schema, data] =
        writer::internal::metadata_freezer(lgr).freeze(md);

    for (auto const hint :
         {std::optional<fs_source_os>{}, std::optional{fs_source_os::unknown},
          std::optional{fs_source_os::os_linux},
          std::optional{fs_source_os::os_windows},
          std::optional{fs_source_os::os_macos},
          std::optional{fs_source_os::os_freebsd}}) {
      SCOPED_TRACE(hint.value_or(fs_source_os::unknown));

      reader::internal::metadata_v2 mv2(lgr, schema.span(), data.span(),
                                        {.source_os_hint = hint});

      auto const link = mv2.find("link.txt");
      ASSERT_TRUE(link);
      ASSERT_TRUE(link->inode().is_symlink());

      bool const windows =
          hint == fs_source_os::os_windows ||
          (hint.value_or(fs_source_os::unknown) == fs_source_os::unknown &&
           separator == static_cast<uint32_t>('\\'));

      EXPECT_EQ(windows ? reader::path_style::windows
                        : reader::path_style::posix,
                mv2.source_path_style());

      std::error_code ec;
      EXPECT_EQ("subdir\\test.txt",
                mv2.readlink(link->inode(), reader::readlink_mode::raw, ec));
      EXPECT_FALSE(ec);
      EXPECT_EQ(windows ? "subdir/test.txt" : "subdir\\test.txt",
                mv2.readlink(link->inode(), reader::readlink_mode::posix, ec));
      EXPECT_FALSE(ec);
#ifdef _WIN32
      EXPECT_EQ(
          "subdir\\test.txt",
          mv2.readlink(link->inode(), reader::readlink_mode::preferred, ec));
#else
      EXPECT_EQ(
          windows ? "subdir/test.txt" : "subdir\\test.txt",
          mv2.readlink(link->inode(), reader::readlink_mode::preferred, ec));
#endif
      EXPECT_FALSE(ec);

      auto const thawed = reader::internal::metadata_v2_utils(mv2).thaw();
      EXPECT_EQ(md.preferred_path_separator(),
                thawed->preferred_path_separator());
    }
  }
}

TEST(metadata, source_system_skips_path_separator_repair) {
  test::test_logger lgr;
  test::os_access_mock os;
  auto const image_data = read_file(test_dir / "bugs" / "gh307-v0.15.dwarfs");
  reader::filesystem_v2 fs(lgr, os, test::make_mock_file_view(image_data));
  auto md = *fs.unpacked_metadata();
  auto const fsopts = fs.thawed_fs_options();

  // This legacy image normally has its preferred path separator repaired.
  ASSERT_EQ(md.preferred_path_separator(), static_cast<uint32_t>('/'));
  auto& system = md.source_system().ensure();
  system.os() = "windows";
  system.posix() = false;
  system.big_endian() = false;
  system.pointer_width() = 64;

  auto const [schema, data] = rebuild_metadata(lgr, md, fsopts.get(), fs,
                                               {.enable_sparse_files = true});
  reader::internal::metadata_v2 mv2(lgr, schema.span(), data.span(), {});
  auto const rebuilt = reader::internal::metadata_v2_utils(mv2).thaw();
  EXPECT_EQ(md.preferred_path_separator(), rebuilt->preferred_path_separator());
  EXPECT_EQ(md.source_system(), rebuilt->source_system());
}

TEST(metadata_options, output_stream) {
  using namespace dwarfs::writer;

  metadata_options opts;
  opts.uid = 1000;
  opts.gid = 1000;
  opts.timestamp = parsed_timestamp{std::chrono::seconds{1234567890}};
  opts.keep_all_times = true;
  opts.time_resolution = std::chrono::seconds(1);
  opts.pack_chunk_table = true;
  opts.pack_directories = true;
  opts.pack_shared_files_table = true;
  opts.plain_names_table = true;
  opts.pack_names = true;
  opts.pack_names_index = true;
  opts.plain_symlinks_table = true;
  opts.pack_symlinks = true;
  opts.pack_symlinks_index = true;
  opts.force_pack_string_tables = true;
  opts.no_create_timestamp = true;
  opts.inode_size_cache_min_chunk_count = 1000;

  std::ostringstream oss;
  oss << opts;

  EXPECT_EQ(
      oss.str(),
      "{uid: 1000, gid: 1000, timestamp: 1234567890, keep_all_times, "
      "time_resolution: 1s, pack_chunk_table, pack_directories, "
      "pack_shared_files_table, plain_names_table, pack_names, "
      "pack_names_index, plain_symlinks_table, pack_symlinks, "
      "pack_symlinks_index, force_pack_string_tables, no_create_timestamp, "
      "inode_size_cache_min_chunk_count: 1000}");
}

TEST(metadata_options, fractional_timestamp) {
  using namespace std::chrono_literals;
  using namespace dwarfs::writer;

  metadata_options opts;
  opts.timestamp = parsed_timestamp{123s, 456ns};
  EXPECT_NO_THROW(metadata_options::validate(opts));

  std::ostringstream oss;
  oss << opts;
  EXPECT_THAT(oss.str(), testing::HasSubstr("timestamp: 123.000000456"));

  opts.timestamp = parsed_timestamp{-1s, 999ms};
  EXPECT_THROW(metadata_options::validate(opts), dwarfs::runtime_error);

  opts.timestamp.reset();
  opts.max_file_timestamp = parsed_timestamp{0s, 1s};
  EXPECT_THROW(metadata_options::validate(opts), dwarfs::runtime_error);
}

TEST(metadata, handle_empty_named_dir_entries_gh370) {
  static constexpr std::array images = {
      "gh370.dwarfs"sv,
      "gh370-plain.dwarfs"sv,
  };

  test::test_logger lgr;
  test::os_access_mock os;

  std::set<fs::path> const expected = {
      "",        "bug",   "bug/a", "bug/a/1", "bug/a/1/hello",
      "bug/a/2", "bug/b", "bug/c",
  };

  for (auto const& image : images) {
    auto const image_data = read_file(test_dir / "bugs" / image);
    reader::filesystem_v2 fs(lgr, os, test::make_mock_file_view(image_data));

    std::set<fs::path> actual;
    fs.walk([&](auto const& e) { actual.insert(e.fs_path()); });

    EXPECT_EQ(expected, actual);

    auto dev = fs.find("/bug");
    ASSERT_TRUE(dev.has_value());

    auto dir = fs.opendir(dev->inode());
    ASSERT_TRUE(dir.has_value());

    auto const count = fs.dirsize(*dir);
    EXPECT_EQ(5, count);

    std::vector<std::string> names;

    for (size_t i = 0; i < count; ++i) {
      auto const e = fs.readdir(*dir, i);
      ASSERT_TRUE(e.has_value());
      names.push_back(e->name());
    }

    EXPECT_THAT(names, testing::ElementsAre(".", "..", "a", "b", "c"));

    if (image.contains("plain")) {
      auto meta = fs.info_as_json(
          {.features = {reader::fsinfo_feature::metadata_full_dump}});

      EXPECT_THAT(
          meta["full_metadata"]["names"],
          testing::ElementsAre("", "1", "2", "a", "b", "bug", "c", "hello"));
    }
  }
}
