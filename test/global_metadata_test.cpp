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
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <dwarfs/metadata_defs.h>

#include <dwarfs/internal/features.h>
#include <dwarfs/internal/string_table.h>
#include <dwarfs/reader/metadata_options.h>

#include <dwarfs/reader/internal/metadata_analyzer.h>
#include <dwarfs/reader/internal/metadata_types.h>
#include <dwarfs/reader/internal/metadata_v2.h>
#include <dwarfs/writer/internal/metadata_freezer.h>

#include <dwarfs/gen-cpp-lite/metadata_layouts.h>

#include "test_logger.h"

using namespace dwarfs::reader::internal;
using namespace dwarfs::thrift::metadata;
using namespace apache::thrift::frozen;
using namespace dwarfs::test;

namespace {

using metadata_thrift_string_table = dwarfs::thrift::metadata::string_table;

// A minimal but fully consistent metadata object, matching the end state
// of the `check_metadata` test below. Used as a base for tests that only
// want to violate a single invariant.
metadata make_valid_metadata() {
  metadata raw;
  raw.directories()->resize(2);
  raw.chunk_table()->push_back(1);
  raw.chunk_table()->push_back(2);
  raw.chunks()->emplace_back().size() = 1;
  raw.chunks()->emplace_back().size() = 1;
  raw.inodes()->resize(2);
  raw.uids()->resize(1);
  raw.gids()->resize(1);
  raw.names()->resize(1);
  raw.dir_entries().emplace();
  raw.dir_entries()->resize(2);
  raw.block_size() = 1024;
  raw.options().emplace();

  auto& ds = *raw.directories();
  ds[0].first_entry() = 1;
  ds[1].first_entry() = 2; // sentinel covers all dir_entries

  raw.modes()->push_back(dwarfs::posix_file_type::directory);
  raw.modes()->push_back(dwarfs::posix_file_type::regular);
  raw.inodes()->at(0).mode_index() = 0;
  raw.inodes()->at(1).mode_index() = 1;

  return raw;
}

// Consistent metadata with a second (empty) directory, so that
// `self_entry` is actually populated and `dir_has_self_entry()` is true.
//
//   dir_entries[0] -> inode 0 (root dir)
//   dir_entries[1] -> inode 1 (sub dir, empty)
//   dir_entries[2] -> inode 2 (regular file)
metadata make_valid_metadata_with_subdir() {
  metadata raw;
  raw.directories()->resize(3);
  raw.chunk_table()->push_back(1);
  raw.chunk_table()->push_back(2);
  raw.chunks()->emplace_back().size() = 1;
  raw.chunks()->emplace_back().size() = 1;
  raw.inodes()->resize(3);
  raw.uids()->resize(1);
  raw.gids()->resize(1);
  raw.names()->resize(1);
  raw.dir_entries().emplace();
  raw.dir_entries()->resize(3);
  raw.block_size() = 1024;
  raw.options().emplace();

  raw.modes()->push_back(dwarfs::posix_file_type::directory);
  raw.modes()->push_back(dwarfs::posix_file_type::regular);
  raw.inodes()->at(0).mode_index() = 0;
  raw.inodes()->at(1).mode_index() = 0;
  raw.inodes()->at(2).mode_index() = 1;

  auto& des = *raw.dir_entries();
  des[0].inode_num() = 0;
  des[1].inode_num() = 1;
  des[2].inode_num() = 2;

  auto& ds = *raw.directories();
  // root directory
  ds[0].first_entry() = 1;
  ds[0].parent_entry() = 0;
  ds[0].self_entry() = 0;
  // sub directory (empty)
  ds[1].first_entry() = 3;
  ds[1].parent_entry() = 0;
  ds[1].self_entry() = 1;
  // sentinel
  ds[2].first_entry() = 3;
  ds[2].parent_entry() = 0;
  ds[2].self_entry() = 0;

  return raw;
}

// Consistent metadata with a second (empty) directory, but *without* any
// self_entry bits, so that global_metadata has to recover them:
//
//   dir_entries[0] -> inode 0 (root dir)
//   dir_entries[1] -> inode 1 (sub dir, empty)
//   dir_entries[2] -> inode 2 (regular file)
metadata make_valid_metadata_without_self_entry() {
  auto raw = make_valid_metadata_with_subdir();
  for (auto&& d : *raw.directories()) {
    d.self_entry() = 0;
  }
  return raw;
}

metadata make_valid_packed_directories() {
  auto raw = make_valid_metadata_without_self_entry();
  raw.options()->packed_directories() = true;
  auto& ds = *raw.directories();
  ds[0].first_entry() = 1;
  ds[1].first_entry() = 2;
  ds[2].first_entry() = 0;
  return raw;
}

// Produce a genuine FSST-compressed string table, so that the dictionary
// passes fsst_decoder::is_valid_dictionary().
metadata_thrift_string_table
pack_compressed_names(std::vector<std::string> const& names,
                      bool const pack_index) {
  using dwarfs::internal::string_table;
  auto st = string_table::pack(
      std::span<std::string const>{names},
      string_table::pack_options{/*pack_data=*/true, pack_index,
                                 /*force_pack_data=*/true});
  EXPECT_TRUE(st.symtab().has_value())
      << "expected the test string table to be FSST-compressed";
  return st;
}

} // namespace

TEST(generated_metadata_packed_vectors, frozen_bulk_thaw_round_trip) {
  static_assert(apache::thrift::frozen::detail::is_bulk_thaw_packed_vector_v<
                inode_data_segmented_packed_vector>);
  static_assert(apache::thrift::frozen::detail::is_bulk_thaw_packed_vector_v<
                dir_entry_segmented_packed_vector>);
  static_assert(apache::thrift::frozen::detail::is_bulk_thaw_packed_vector_v<
                directory_segmented_packed_vector>);
  static_assert(apache::thrift::frozen::detail::is_bulk_thaw_packed_vector_v<
                chunk_segmented_packed_vector>);

  inode_data_segmented_packed_vector inodes;
  dir_entry_segmented_packed_vector entries;
  directory_segmented_packed_vector directories;
  chunk_segmented_packed_vector chunks;

  for (uint32_t i = 0; i < 2051; ++i) {
    inode_data inode;
    inode.mode_index() = i == 1023 ? 0x80000000 : i % 3;
    inode.atime_offset() = i == 1025 ? (uint64_t{1} << 45) : i;
    inode.inode_v2_2() = i;
    inodes.push_back(inode);

    dir_entry entry;
    entry.name_index() = i;
    entry.inode_num() = i == 2048 ? 0x40000000 : i % 31;
    entries.push_back(entry);

    directory dir;
    dir.parent_entry() = i;
    dir.first_entry() = i * 7;
    directories.push_back(dir);

    chunk ch;
    ch.block() = i % 47;
    ch.offset() = i == 2000 ? 0x80000000 : i;
    chunks.push_back(ch);
  }

  auto const round_trip = [](auto const& original) {
    auto frozen = freeze(original);
    EXPECT_EQ(frozen.thaw(), original);
  };

  round_trip(inodes);
  round_trip(entries);
  round_trip(directories);
  round_trip(chunks);
}

class global_metadata_test : public ::testing::Test {
 public:
  void
  check(metadata const& raw,
        std::span<std::optional<std::size_t> const> uncompressed_block_size) {
    auto meta = freeze(raw);
    global_metadata::check_consistency(lgr, meta, uncompressed_block_size);
  }

  void check(metadata const& raw) {
    std::vector<std::optional<std::size_t>> uncompressed_block_size;
    uncompressed_block_size.push_back(1);
    check(raw, uncompressed_block_size);
  }

  static auto throws_error(std::string_view msg) {
    return testing::ThrowsMessage<dwarfs::error>(testing::HasSubstr(msg));
  };

  test_logger lgr;
};

TEST_F(global_metadata_test, check_empty_tables) {
  metadata raw;
  EXPECT_THAT([&] { check(raw); }, throws_error("empty inodes table"));

  raw.inodes()->resize(1);
  EXPECT_THAT([&] { check(raw); }, throws_error("empty directories table"));

  raw.directories()->resize(1);
  EXPECT_THAT([&] { check(raw); }, throws_error("empty chunk_table table"));

  raw.chunk_table()->resize(1);
  EXPECT_THAT([&] { check(raw); },
              throws_error("empty entry_table_v2_2 table"));

  raw.dir_entries().emplace();
  EXPECT_THAT([&] { check(raw); }, throws_error("empty dir_entries table"));

  raw.dir_entries()->resize(1);
  EXPECT_THAT([&] { check(raw); }, throws_error("empty modes table"));
}

// On aarch64, Clang will wrongly optimize away some of the assignments
// in this test, leading to false positives. I'm pretty sure this is a bug
// in Clang, need to reproduce it and file a bug report.
#if defined(__clang__) && defined(__aarch64__)
#pragma clang optimize off
#endif

TEST_F(global_metadata_test, check_index_range) {
  metadata raw;
  raw.directories()->resize(1);
  raw.chunk_table()->resize(1);
  raw.modes()->resize(2);
  raw.uids()->resize(2);
  raw.gids()->resize(2);
  raw.names()->resize(2);
  raw.inodes()->resize(1);
  raw.dir_entries().emplace();
  raw.dir_entries()->resize(1);

  EXPECT_THAT([&] { check(raw); }, throws_error("invalid number of modes"));
  raw.modes()->resize(1);

  EXPECT_THAT([&] { check(raw); }, throws_error("invalid number of uids"));
  raw.uids()->resize(1);

  EXPECT_THAT([&] { check(raw); }, throws_error("invalid number of gids"));
  raw.gids()->resize(1);

  EXPECT_THAT([&] { check(raw); }, throws_error("invalid number of names"));
  raw.names()->resize(1);

  raw.inodes()->resize(2);
  EXPECT_THAT([&] { check(raw); }, throws_error("invalid number of inodes"));

  raw.dir_entries().reset();
  raw.inodes()->clear();
  auto&& ino = raw.inodes()->emplace_back();
  raw.entry_table_v2_2()->push_back(1);

  ino.mode_index() = 1;
  EXPECT_THAT([&] { check(raw); }, throws_error("mode_index out of range"));
  ino.mode_index() = 0;

  ino.owner_index() = 1;
  EXPECT_THAT([&] { check(raw); }, throws_error("owner_index out of range"));
  ino.owner_index() = 0;

  ino.group_index() = 1;
  EXPECT_THAT([&] { check(raw); }, throws_error("group_index out of range"));
  ino.group_index() = 0;

  ino.name_index_v2_2() = 1;
  EXPECT_THAT([&] { check(raw); },
              throws_error("name_index_v2_2 out of range"));
  ino.name_index_v2_2() = 0;

  EXPECT_THAT([&] { check(raw); },
              throws_error("entry_table_v2_2 value out of range"));

  // make this metadata v2.3+
  raw.entry_table_v2_2()->clear();
  raw.dir_entries().emplace();

  EXPECT_THAT([&] { check(raw); }, throws_error("empty dir_entries table"));

  auto&& de = raw.dir_entries()->emplace_back();

  raw.compact_names().emplace();
  EXPECT_THAT([&] { check(raw); }, throws_error("empty compact_names index"));
  raw.compact_names().reset();

  de.name_index() = 1;
  EXPECT_THAT([&] { check(raw); }, throws_error("name_index out of range"));
  de.name_index() = 0;

  de.inode_num() = 1;
  EXPECT_THAT([&] { check(raw); },
              throws_error("root inode number out of range"));
  de.inode_num() = 0;

  auto&& de2 = raw.dir_entries()->emplace_back();
  de2.name_index() = 0;
  de2.inode_num() = 1;
  EXPECT_THAT([&] { check(raw); }, throws_error("inode_num out of range"));
}

#if defined(__clang__) && defined(__aarch64__)
#pragma clang optimize on
#endif

TEST_F(global_metadata_test, check_packed_tables) {
  metadata raw;
  raw.inodes()->resize(2);
  raw.directories()->resize(4);
  raw.chunk_table()->resize(3);
  raw.chunks()->resize(1);
  raw.modes()->resize(1);
  raw.uids()->resize(1);
  raw.gids()->resize(1);
  raw.names()->resize(1);
  auto& des = raw.dir_entries().emplace();
  des.resize(2);

  EXPECT_THAT([&] { check(raw); },
              throws_error("invalid number of directories"));

  auto& ds = *raw.directories();
  ds.resize(2);

  EXPECT_THAT([&] { check(raw); },
              throws_error("invalid number of chunk_table entries"));

  raw.chunk_table()->resize(1);

  ds[0].first_entry() = 1;
  ds[1].first_entry() = 0;
  EXPECT_THAT([&] { check(raw); },
              throws_error("first_entry values not sorted"));

  ds[0].first_entry() = 1;
  ds[1].first_entry() = 3; // sentinel value may be equal to entry count
  EXPECT_THAT([&] { check(raw); },
              throws_error("[1] first_entry out of range"));

  ds[1].first_entry() = 2;
  ds[1].parent_entry() = 2;
  EXPECT_THAT([&] { check(raw); },
              throws_error("[1] parent_entry out of range"));
  ds[1].parent_entry() = 0;

  auto& ct = *raw.chunk_table();
  ct.resize(2);
  ct[0] = 1;
  ct[1] = 0;
  EXPECT_THAT([&] { check(raw); },
              throws_error("chunk_table values not sorted"));
  ct[0] = 0;
  EXPECT_THAT([&] { check(raw); },
              throws_error("chunk_table end value mismatch"));

  auto& opts = raw.options().emplace();
  opts.packed_directories() = true;
  ds[1].parent_entry() = 1;
  EXPECT_THAT([&] { check(raw); },
              throws_error("parent_entry set in packed directory"));
  ds[1].parent_entry() = 0;
  ds[1].first_entry() = 0;
  EXPECT_THAT([&] { check(raw); },
              throws_error("first_entry inconsistency in packed directories"));
  ds[1].first_entry() = 1;

  opts.packed_chunk_table() = true;
  EXPECT_THAT([&] { check(raw); },
              throws_error("packed chunk_table inconsistency"));
}

TEST_F(global_metadata_test, check_string_tables) {
  metadata raw;
  raw.inodes()->resize(2);
  raw.directories()->resize(2);
  raw.chunk_table()->push_back(1);
  raw.chunks()->resize(1);
  raw.modes()->resize(1);
  raw.uids()->resize(1);
  raw.gids()->resize(1);
  raw.dir_entries().emplace();
  raw.dir_entries()->resize(2);

  auto& ds = *raw.directories();
  ds[0].first_entry() = 1;
  ds[1].first_entry() = 2; // sentinel covers all dir_entries

  raw.names()->resize(2);
  EXPECT_THAT([&] { check(raw); }, throws_error("unexpected number of names"));
  raw.names()->clear();

  raw.names()->push_back(std::string(513, 'a'));
  EXPECT_THAT([&] { check(raw); },
              throws_error("invalid item length in names"));

  auto& cn = raw.compact_names().emplace();
  cn.index()->resize(3);
  EXPECT_THAT([&] { check(raw); },
              throws_error("both compact and plain names tables populated"));
  raw.names()->clear();

  EXPECT_THAT([&] { check(raw); },
              throws_error("unexpected number of compact names"));

  raw.dir_entries()->at(0).name_index() = 1;

  cn.index()[0] = 1;
  EXPECT_THAT([&] { check(raw); },
              throws_error("invalid first compact names index"));
  cn.index()[0] = 0;

  cn.index()[1] = 2;
  EXPECT_THAT([&] { check(raw); },
              throws_error("compact names index not sorted"));

  cn.index()[0] = 0;
  cn.index()[2] = 10;
  EXPECT_THAT([&] { check(raw); },
              throws_error("data size mismatch for compact names"));

  cn.index()[2] = 515;
  cn.buffer()->resize(515);
  EXPECT_THAT([&] { check(raw); },
              throws_error("invalid item length in compact names"));

  cn.packed_index() = true;
  cn.index()->resize(2);
  cn.index()[0] = 1;
  cn.index()[1] = 513;
  EXPECT_THAT([&] { check(raw); },
              throws_error("data size mismatch for compact names"));

  cn.buffer()->resize(514);
  EXPECT_THAT([&] { check(raw); },
              throws_error("invalid item length in compact names"));
  cn.index()[1] = 512;
  cn.buffer()->resize(513);

  raw.symlinks()->resize(1);
  raw.compact_symlinks().emplace();
  EXPECT_THAT([&] { check(raw); },
              throws_error("both compact and plain symlinks tables populated"));
}

TEST_F(global_metadata_test, check_chunks) {
  metadata raw;
  raw.inodes()->resize(2);
  raw.directories()->resize(2);
  raw.chunk_table()->push_back(1);
  raw.modes()->resize(1);
  raw.uids()->resize(1);
  raw.gids()->resize(1);
  raw.names()->resize(1);
  raw.dir_entries().emplace();
  raw.dir_entries()->resize(2);
  auto&& c = raw.chunks()->emplace_back();

  auto& ds = *raw.directories();
  ds[0].first_entry() = 1;
  ds[1].first_entry() = 2; // sentinel covers all dir_entries

  raw.block_size() = 3;
  EXPECT_THAT([&] { check(raw); }, throws_error("invalid block size"));
  raw.block_size() = 65536;

  c.offset() = 65536;
  EXPECT_THAT([&] { check(raw); }, throws_error("chunk offset out of range"));

  c.offset() = 0;
  c.size() = 65537;
  EXPECT_THAT([&] { check(raw); }, throws_error("chunk size out of range"));

  c.offset() = 32768;
  c.size() = 32769;
  EXPECT_THAT([&] { check(raw); }, throws_error("chunk end outside of block"));
  c.size() = 32768;
}

TEST_F(global_metadata_test, check_partitioning) {
  metadata raw;
  raw.directories()->resize(2);
  raw.chunk_table()->push_back(1);
  raw.chunks()->emplace_back().size() = 1;
  raw.uids()->resize(1);
  raw.gids()->resize(1);
  raw.names()->resize(1);
  raw.block_size() = 1024;

  auto& ds = *raw.directories();
  ds[0].first_entry() = 1;
  ds[1].first_entry() = 2; // sentinel covers all dir_entries

  raw.modes()->push_back(dwarfs::posix_file_type::regular);
  raw.modes()->push_back(dwarfs::posix_file_type::directory);
  raw.inodes()->resize(2);
  raw.inodes()->at(0).mode_index() = 0;
  raw.inodes()->at(1).mode_index() = 1;
  raw.entry_table_v2_2()->push_back(0);
  raw.entry_table_v2_2()->push_back(1);

  EXPECT_THAT([&] { check(raw); },
              throws_error("entry_table_v2_2 is not partitioned"));

  raw.entry_table_v2_2()->clear();
  raw.dir_entries().emplace();
  raw.dir_entries()->resize(2);

  EXPECT_THAT([&] { check(raw); },
              throws_error("inode table is not partitioned"));
}

TEST_F(global_metadata_test, check_metadata) {
  metadata raw;
  raw.directories()->resize(2);
  raw.chunk_table()->push_back(1);
  raw.chunks()->emplace_back().size() = 1;
  raw.inodes()->resize(2);
  raw.uids()->resize(1);
  raw.gids()->resize(1);
  raw.names()->resize(1);
  raw.block_size() = 1024;

  auto& ds = *raw.directories();
  ds[0].first_entry() = 1;
  ds[1].first_entry() = 2; // sentinel covers all dir_entries

  raw.modes()->push_back(dwarfs::posix_file_type::directory);
  raw.modes()->push_back(dwarfs::posix_file_type::regular);
  raw.inodes()->resize(2);
  raw.inodes()->at(0).mode_index() = 0;
  raw.inodes()->at(1).mode_index() = 0;

  raw.entry_table_v2_2()->push_back(0);
  raw.timestamp_base_subsec() = 0;

  EXPECT_THAT(
      [&] { check(raw); },
      throws_error("timestamp_base_subsec present but options missing"));

  raw.entry_table_v2_2()->clear();
  raw.timestamp_base_subsec().reset();

  raw.dir_entries().emplace();
  raw.dir_entries()->resize(2);

  EXPECT_THAT([&] { check(raw); },
              throws_error("dir_entries present but options missing"));

  raw.shared_files_table().emplace();

  EXPECT_THAT([&] { check(raw); },
              throws_error("shared_files_table present but options missing"));

  raw.options().emplace();

  raw.shared_files_table()->push_back(1);
  raw.shared_files_table()->push_back(0);
  EXPECT_THAT([&] { check(raw); },
              throws_error("unpacked shared_files_table is not sorted"));
  raw.shared_files_table().reset();

  EXPECT_THAT([&] { check(raw); }, throws_error("wrong number of directories"));
  raw.inodes()->at(1).mode_index() = 1;

  raw.symlink_table()->resize(1);
  raw.symlinks()->resize(1);
  EXPECT_THAT([&] { check(raw); },
              throws_error("empty item in symlink strings is not allowed"));
  raw.symlinks()->at(0) = "a";
  EXPECT_THAT([&] { check(raw); }, throws_error("wrong number of links"));
  raw.symlink_table()->clear();
  raw.symlinks()->clear();

  EXPECT_THAT([&] { check(raw); }, throws_error("wrong number of files"));
  raw.chunk_table()->push_back(2);
  raw.chunks()->emplace_back().size() = 1;

  raw.devices_v1().emplace();
  raw.devices_v1()->resize(1);
  EXPECT_THAT([&] { check(raw); }, throws_error("wrong number of devices"));

  raw.devices().emplace();
  EXPECT_THAT([&] { check(raw); },
              throws_error(
                  "devices_v1 and devices cannot be present at the same time"));

  raw.devices_v1().reset();
  raw.devices()->resize(1);
  EXPECT_THAT([&] { check(raw); }, throws_error("wrong number of devices"));
  raw.devices().reset();

  EXPECT_NO_THROW(check(raw));
}

TEST_F(global_metadata_test, check_valid_metadata_baselines) {
  EXPECT_NO_THROW(check(make_valid_metadata()));
  EXPECT_NO_THROW(check(make_valid_metadata_with_subdir()));
}

TEST_F(global_metadata_test, check_source_system_and_devices) {
  auto raw = make_valid_metadata();

  raw.devices_v1().emplace();
  EXPECT_NO_THROW(check(raw));

  auto& system = raw.source_system().ensure();
  system.os() = "linux";
  system.posix() = true;
  system.big_endian() = false;
  system.pointer_width() = 64;

  // Even an empty legacy device table must not coexist with source_system.
  EXPECT_THAT([&] { check(raw); },
              throws_error("devices_v1 and source_system cannot be present at "
                           "the same time"));

  raw.devices_v1().reset();
  EXPECT_NO_THROW(check(raw));

  raw.devices().emplace();
  EXPECT_NO_THROW(check(raw));
}

TEST_F(global_metadata_test, check_chunks_sparse_features) {
  using dwarfs::internal::feature;
  using dwarfs::internal::feature_set;

  {
    auto raw = make_valid_metadata();
    feature_set fs;
    fs.add(feature::sparsefiles_new_lhm);
    raw.features() = fs.get();
    EXPECT_THAT(
        [&] { check(raw); },
        throws_error("sparsefiles_new_lhm feature implies sparsefiles"));
  }

  {
    auto raw = make_valid_metadata();
    raw.hole_block_index() = 1;
    EXPECT_THAT(
        [&] { check(raw); },
        throws_error("hole_block_index set but sparsefiles feature missing"));
  }

  {
    auto raw = make_valid_metadata();
    feature_set fs;
    fs.add(feature::sparsefiles);
    raw.features() = fs.get();
    EXPECT_THAT(
        [&] { check(raw); },
        throws_error("sparsefiles feature set but hole_block_index missing"));
  }
}

namespace {

// Sparse-capable metadata: block 0 is a real block, block 1 is the hole
// block. The second chunk (the only one referenced by the single regular
// file) is turned into a hole chunk by the individual tests.
metadata make_sparse_metadata(bool new_hole_marker) {
  using dwarfs::internal::feature;
  using dwarfs::internal::feature_set;

  auto raw = make_valid_metadata();

  feature_set fs;
  fs.add(feature::sparsefiles);
  if (new_hole_marker) {
    fs.add(feature::sparsefiles_new_lhm);
  }
  raw.features() = fs.get();
  raw.hole_block_index() = 1;

  return raw;
}

} // namespace

TEST_F(global_metadata_test, check_chunks_hole_remainder_out_of_range) {
  auto raw = make_sparse_metadata(false);
  auto&& c = raw.chunks()->at(1);
  c.block() = 1;
  c.offset() = 1024; // == block_size, and not the legacy marker
  c.size() = 0;
  EXPECT_THAT([&] { check(raw); },
              throws_error("hole chunk size remainder exceeds block size"));
}

TEST_F(global_metadata_test, check_chunks_large_hole_list_missing) {
  auto raw = make_sparse_metadata(true);
  auto&& c = raw.chunks()->at(1);
  c.block() = 1;
  c.offset() = 1023; // block_size - 1 == large hole marker
  c.size() = 0;
  EXPECT_THAT([&] { check(raw); },
              throws_error("large hole chunk but no large_hole_size set"));
}

TEST_F(global_metadata_test, check_chunks_large_hole_index_out_of_range) {
  auto raw = make_sparse_metadata(true);
  auto&& c = raw.chunks()->at(1);
  c.block() = 1;
  c.offset() = 1023;
  c.size() = 1; // only one entry in large_hole_size
  raw.large_hole_size().emplace().push_back(4096);
  EXPECT_THAT([&] { check(raw); },
              throws_error("large hole chunk size index out of range"));
}

TEST_F(global_metadata_test, check_chunks_large_hole_size_out_of_range) {
  auto raw = make_sparse_metadata(true);
  auto&& c = raw.chunks()->at(1);
  c.block() = 1;
  c.offset() = 1023;
  c.size() = 0;
  raw.large_hole_size().emplace().push_back(dwarfs::kChunkBitsSizeMask + 1);
  EXPECT_THAT([&] { check(raw); },
              throws_error("large hole chunk size out of range"));
}

TEST_F(global_metadata_test, check_chunks_zero_size_large_hole) {
  auto raw = make_sparse_metadata(true);
  auto&& c = raw.chunks()->at(1);
  c.block() = 1;
  c.offset() = 1023;
  c.size() = 0;
  raw.large_hole_size().emplace().push_back(0);
  EXPECT_THAT([&] { check(raw); }, throws_error("chunk size is zero"));
}

TEST_F(global_metadata_test, check_chunks_valid_large_hole) {
  auto raw = make_sparse_metadata(true);
  auto&& c = raw.chunks()->at(1);
  c.block() = 1;
  c.offset() = 1023;
  c.size() = 0;
  raw.large_hole_size().emplace().push_back(1 << 20);
  EXPECT_NO_THROW(check(raw));
}

TEST_F(global_metadata_test, check_chunks_uncompressed_block_size) {
  auto raw = make_valid_metadata();
  raw.chunks()->at(1).size() = 2; // block 0 is only one byte

  EXPECT_THAT([&] { check(raw); },
              throws_error("chunk end outside of uncompressed block"));

  {
    // an unknown uncompressed block size (unsupported compression in this
    // build) relaxes the check
    std::vector<std::optional<std::size_t>> ubs;
    ubs.push_back(std::nullopt);
    EXPECT_NO_THROW(check(raw, ubs));
  }

  {
    std::vector<std::optional<std::size_t>> ubs;
    ubs.push_back(4096); // > block_size
    EXPECT_THAT([&] { check(raw, ubs); },
                throws_error("invalid uncompressed block size for block"));
  }
}

TEST_F(global_metadata_test, check_categories) {
  {
    auto raw = make_valid_metadata();
    raw.block_categories().emplace().push_back(0);
    EXPECT_THAT([&] { check(raw); },
                throws_error("categories and category_names must be both "
                             "present or both absent"));
  }

  {
    auto raw = make_valid_metadata();
    raw.category_names().emplace().push_back("pcmaudio");
    EXPECT_THAT([&] { check(raw); },
                throws_error("categories and category_names must be both "
                             "present or both absent"));
  }

  {
    auto raw = make_valid_metadata();
    raw.category_names().emplace().push_back("pcmaudio");
    raw.block_categories().emplace().push_back(1);
    EXPECT_THAT([&] { check(raw); },
                throws_error("category index out of range"));
  }

  {
    auto raw = make_valid_metadata();
    raw.category_names().emplace().push_back("pcmaudio");
    raw.block_categories().emplace().push_back(0);
    EXPECT_NO_THROW(check(raw));
  }

  {
    auto raw = make_valid_metadata();
    raw.category_metadata_json().emplace().push_back("{\"a\":1}");
    raw.block_category_metadata().emplace()[0] = 1;
    EXPECT_THAT([&] { check(raw); },
                throws_error("category metadata index out of range"));
  }

  {
    auto raw = make_valid_metadata();
    raw.category_metadata_json().emplace().push_back("{not json");
    raw.block_category_metadata().emplace()[0] = 0;
    EXPECT_THAT([&] { check(raw); },
                throws_error("invalid category metadata JSON"));
  }
}

TEST_F(global_metadata_test, check_options_subsecond_resolution) {
  {
    auto raw = make_valid_metadata();
    raw.options()->subsecond_resolution_nsec_multiplier() = 0;
    EXPECT_THAT(
        [&] { check(raw); },
        throws_error("subsecond_resolution_nsec_multiplier out of range"));
  }

  {
    auto raw = make_valid_metadata();
    raw.options()->subsecond_resolution_nsec_multiplier() = 1'000'000'000;
    EXPECT_THAT(
        [&] { check(raw); },
        throws_error("subsecond_resolution_nsec_multiplier out of range"));
  }

  {
    auto raw = make_valid_metadata();
    raw.options()->subsecond_resolution_nsec_multiplier() = 1'000'000;
    EXPECT_NO_THROW(check(raw));
  }
}

TEST(generated_metadata_packed_vectors, analyzer_field_details) {
  auto raw = make_valid_metadata();
  raw.inodes()->at(0).mtime_subsec() = 7;
  raw.inodes()->at(1).atime_subsec() = 3;
  auto meta = freeze(raw);
  std::span<uint8_t const> data(meta.getPosition().start,
                                frozenSize(raw) + LayoutRoot::kPaddingBytes);
  metadata_analyzer analyzer(meta, data);
  for (bool verbose : {false, true}) {
    std::ostringstream os;
    analyzer.print_frozen(os, verbose);
    EXPECT_THAT(
        os.str(),
        testing::AllOf(testing::HasSubstr("mtime_subsec [3]"),
                       testing::HasSubstr("atime_subsec [2]"),
                       testing::HasSubstr("dir_entries"),
                       testing::Not(testing::HasSubstr("ctime_subsec [")),
                       testing::Not(testing::HasSubstr("category_names"))));
  }
}

TEST(generated_metadata_packed_vectors, common_timestamp_base_subsec) {
  metadata raw;
  raw.options().emplace().subsecond_resolution_nsec_multiplier() = 1;
  raw.timestamp_base() = 123;
  raw.inodes()->resize(1024);

  for (auto&& inode : *raw.inodes()) {
    inode.mtime_subsec() = 123456789;
    inode.atime_subsec() = 123456789;
    inode.ctime_subsec() = 123456789;
  }

  auto const size_with_inode_subsec = frozenSize(raw);

  raw.timestamp_base_subsec() = 123456789;

  for (auto&& inode : *raw.inodes()) {
    inode.mtime_subsec() = 0;
    inode.atime_subsec() = 0;
    inode.ctime_subsec() = 0;
  }

  auto frozen = freeze(raw);
  auto const& inode_layout = frozen.inodes().itemLayout();
  EXPECT_EQ(0, inode_layout.mtime_subsec_layout().bits);
  EXPECT_EQ(0, inode_layout.atime_subsec_layout().bits);
  EXPECT_EQ(0, inode_layout.ctime_subsec_layout().bits);
  EXPECT_EQ(0, inode_layout.btime_subsec_layout().bits);
  EXPECT_LT(frozenSize(raw), size_with_inode_subsec);
  EXPECT_EQ(raw, frozen.thaw());
}

TEST_F(global_metadata_test, check_timestamp_base_subsec) {
  auto raw = make_valid_metadata();
  raw.timestamp_base_subsec() = 123;
  EXPECT_THAT([&] { check(raw); },
              throws_error("timestamp_base_subsec requires a valid "
                           "subsecond resolution"));

  raw.options()->subsecond_resolution_nsec_multiplier() = 3;
  EXPECT_THAT([&] { check(raw); },
              throws_error("timestamp_base_subsec requires a valid "
                           "subsecond resolution"));

  raw.options()->subsecond_resolution_nsec_multiplier() = 1'000'000;
  EXPECT_NO_THROW(check(raw));

  raw.options()->time_resolution_sec() = 2;
  EXPECT_THAT([&] { check(raw); },
              throws_error("timestamp_base_subsec requires a valid "
                           "subsecond resolution"));
  raw.options()->time_resolution_sec().reset();

  raw.timestamp_base_subsec() = 999;
  EXPECT_NO_THROW(check(raw));
  raw.timestamp_base_subsec() = 1000;
  EXPECT_THAT([&] { check(raw); },
              throws_error("timestamp_base_subsec out of range"));
  raw.timestamp_base_subsec() = std::numeric_limits<uint64_t>::max();
  EXPECT_THAT([&] { check(raw); },
              throws_error("timestamp_base_subsec out of range"));

  raw.timestamp_base_subsec() = 123;
  auto inode = raw.inodes()->at(0);
  inode.mtime_subsec() = 1;
  EXPECT_THAT([&] { check(raw); },
              throws_error("allocated inode subsecond field with "
                           "timestamp_base_subsec"));
  inode.mtime_subsec() = 0;
  inode.atime_subsec() = 1;
  EXPECT_THAT([&] { check(raw); },
              throws_error("allocated inode subsecond field with "
                           "timestamp_base_subsec"));
  inode.atime_subsec() = 0;
  inode.ctime_subsec() = 1;
  EXPECT_THAT([&] { check(raw); },
              throws_error("allocated inode subsecond field with "
                           "timestamp_base_subsec"));
  inode.ctime_subsec() = 0;
  EXPECT_NO_THROW(check(raw));
}

TEST_F(global_metadata_test,
       check_timestamp_base_subsec_allocated_zero_values) {
  auto raw = make_valid_metadata();
  raw.options()->subsecond_resolution_nsec_multiplier() = 1;
  raw.timestamp_base_subsec() = 123;
  raw.inodes()->at(0).mtime_subsec() = 1;

  Layout<metadata> layout;
  std::vector<uint8_t> data(LayoutRoot::layout(raw, layout));
  raw.inodes()->at(0).mtime_subsec() = 0;

  auto write = std::span(data);
  global_metadata::Meta meta(ByteRangeFreezer::freeze(layout, raw, write));
  ASSERT_EQ(1, meta.inodes().itemLayout().mtime_subsec_layout().bits);

  for (auto const& inode : meta.inodes()) {
    ASSERT_EQ(0, inode.mtime_subsec());
  }

  std::array<std::optional<size_t>, 1> block_sizes{1};
  EXPECT_THAT(
      [&] { global_metadata::check_consistency(lgr, meta, block_sizes); },
      throws_error(
          "allocated inode subsecond field with timestamp_base_subsec"));
}

TEST_F(global_metadata_test, check_options_in_history) {
  auto raw = make_valid_metadata();
  auto& hist = raw.metadata_version_history().emplace().emplace_back();
  hist.options().emplace().time_resolution_sec() = 0;
  EXPECT_THAT([&] { check(raw); },
              throws_error("time_resolution_sec out of range"));
}

TEST_F(global_metadata_test, check_self_entry) {
  {
    auto raw = make_valid_metadata_with_subdir();
    raw.options()->packed_directories() = true;
    EXPECT_THAT([&] { check(raw); },
                throws_error("self_entry set in packed directory"));
  }

  {
    auto raw = make_valid_metadata_with_subdir();
    raw.directories()->at(1).self_entry() = 4; // > dir_entries.size()
    EXPECT_THAT([&] { check(raw); },
                throws_error("[1] self_entry out of range"));
  }

  {
    auto raw = make_valid_metadata_with_subdir();
    raw.directories()->at(0).self_entry() = 1;
    EXPECT_THAT([&] { check(raw); },
                throws_error("[0] self_entry 1 != 0 for root directory"));
  }

  {
    auto raw = make_valid_metadata_with_subdir();
    raw.directories()->at(1).self_entry() =
        raw.directories()->at(1).first_entry().value();
    EXPECT_THAT([&] { check(raw); },
                throws_error("[1] first_entry == self_entry"));
  }

  {
    auto raw = make_valid_metadata_with_subdir();
    // keep self_entry bits allocated via the sentinel (which only warns)
    raw.directories()->at(2).self_entry() = 1;
    raw.directories()->at(1).self_entry() = 0;
    raw.directories()->at(1).parent_entry() = 0;
    EXPECT_THAT([&] { check(raw); },
                throws_error("[1] self_entry == parent_entry"));
  }

  {
    // sentinel self_entry is only a warning
    auto raw = make_valid_metadata_with_subdir();
    raw.directories()->at(2).self_entry() = 2;
    EXPECT_NO_THROW(check(raw));
  }
}

TEST_F(global_metadata_test, check_root_parent_entry) {
  auto raw = make_valid_metadata_with_subdir();
  auto& ds = *raw.directories();
  ds[0].first_entry() = 2; // must differ from parent_entry
  ds[0].parent_entry() = 1;
  EXPECT_THAT([&] { check(raw); },
              throws_error("[0] parent_entry 1 != 0 for root directory"));
}

TEST_F(global_metadata_test, check_unpacked_shared_files_table) {
  auto raw = make_valid_metadata();
  // num_reg_unique is 1, so a shared file group index of 1 is one too many
  raw.shared_files_table().emplace().push_back(1);
  EXPECT_THAT([&] { check(raw); },
              throws_error("too many shared files in shared_files_table"));
}

TEST_F(global_metadata_test, check_inode_v2_2_out_of_range) {
  metadata raw;
  raw.directories()->resize(2);
  raw.chunk_table()->push_back(1);
  raw.chunk_table()->push_back(2);
  raw.chunks()->emplace_back().size() = 1;
  raw.chunks()->emplace_back().size() = 1;
  raw.inodes()->resize(2);
  raw.uids()->resize(1);
  raw.gids()->resize(1);
  raw.names()->resize(1);
  raw.block_size() = 1024;

  auto& ds = *raw.directories();
  ds[0].first_entry() = 1;
  ds[1].first_entry() = 2; // sentinel covers all entries

  raw.modes()->push_back(dwarfs::posix_file_type::directory);
  raw.modes()->push_back(dwarfs::posix_file_type::regular);
  raw.inodes()->at(0).mode_index() = 0;
  raw.inodes()->at(1).mode_index() = 1;
  raw.inodes()->at(0).inode_v2_2() = 0;
  raw.inodes()->at(1).inode_v2_2() = 1;

  raw.entry_table_v2_2()->push_back(0);
  raw.entry_table_v2_2()->push_back(1);

  EXPECT_NO_THROW(check(raw));

  raw.inodes()->at(1).inode_v2_2() = 5;
  EXPECT_THAT([&] { check(raw); }, throws_error("inode_v2_2 out of range"));
}

TEST_F(global_metadata_test, check_compact_names_invalid_dictionary) {
  auto raw = make_valid_metadata();
  raw.names()->clear();

  auto& cn = raw.compact_names().emplace();
  cn.index()->push_back(0);
  cn.index()->push_back(1);
  cn.buffer() = "a";
  cn.symtab() = std::string(16, '\0'); // not a valid fsst dictionary

  EXPECT_THAT([&] { check(raw); },
              throws_error("invalid dictionary for compact names"));
}

TEST_F(global_metadata_test, check_sentinel_first_entry) {
  auto raw = make_valid_metadata();
  raw.directories()->at(1).first_entry() = 1; // < dir_entries.size()
  EXPECT_THAT([&] { check(raw); },
              throws_error("sentinel first_entry mismatch"));
}

TEST_F(global_metadata_test, check_hole_block_index_aliases_real_block) {
  using dwarfs::internal::feature;
  using dwarfs::internal::feature_set;

  auto raw = make_valid_metadata();
  feature_set fs;
  fs.add(feature::sparsefiles);
  raw.features() = fs.get();
  raw.hole_block_index() = 0; // block 0 is a real block

  EXPECT_THAT([&] { check(raw); },
              throws_error("hole_block_index 0 references a real block"));
}

// ---------------------------------------------------------------------------
// global_metadata construction (unpack_directories)
// ---------------------------------------------------------------------------

class global_metadata_unpack_test : public ::testing::Test {
 public:
  static auto throws_error(std::string_view msg) {
    return testing::ThrowsMessage<dwarfs::error>(testing::HasSubstr(msg));
  }

  // Assert that the metadata passes the consistency check, so that any
  // failure below is genuinely *not* covered by check_consistency().
  void expect_consistent(metadata const& raw) {
    std::vector<std::optional<std::size_t>> ubs;
    ubs.push_back(1);
    auto meta = freeze(raw);
    EXPECT_NO_THROW(global_metadata::check_consistency(lgr, meta, ubs));
  }

  test_logger lgr;
};

TEST_F(global_metadata_unpack_test, recovers_self_entries) {
  auto raw = make_valid_metadata_without_self_entry();
  expect_consistent(raw);

  auto meta = freeze(raw);
  EXPECT_NO_THROW(global_metadata(lgr, meta));

  global_metadata const gm{lgr, meta};
  EXPECT_EQ(0, gm.self_dir_entry(0)); // root
  EXPECT_EQ(1, gm.self_dir_entry(1)); // sub directory
}

TEST_F(global_metadata_unpack_test, unreferenced_directory_inode) {
  // Directory inode 1 is never referenced by a dir_entry; the second and
  // third entries both refer to the regular file inode instead. This is
  // NOT caught by check_consistency().
  auto raw = make_valid_metadata_without_self_entry();
  raw.dir_entries()->at(1).inode_num() = 2;
  raw.dir_entries()->at(2).inode_num() = 2;
  expect_consistent(raw);

  auto meta = freeze(raw);
  EXPECT_THAT([&] { global_metadata gm(lgr, meta); },
              throws_error("could not recover all self entries"));
}

TEST_F(global_metadata_unpack_test, duplicate_directory_inode) {
  // Directory inode 1 is referenced twice. This is NOT caught by
  // check_consistency() either.
  auto raw = make_valid_metadata_without_self_entry();
  raw.dir_entries()->at(2).inode_num() = 1;
  expect_consistent(raw);

  auto meta = freeze(raw);
  EXPECT_THAT(
      [&] { global_metadata gm(lgr, meta); },
      throws_error(
          "could not recover all self entries: duplicate directory inode"));
}

TEST_F(global_metadata_unpack_test, cyclic_packed_directory) {
  auto raw = make_valid_packed_directories();
  raw.dir_entries()->at(1).inode_num() = 0;

  auto meta = freeze(raw);
  EXPECT_THAT([&] { global_metadata gm(lgr, meta); },
              throws_error("cycle or duplicate inode in packed directories"));
}

TEST_F(global_metadata_unpack_test, invalid_parent_inode_when_packed) {
  auto raw = make_valid_packed_directories();

  // the root entry must reference a directory inode
  raw.dir_entries()->at(0).inode_num() = 2;

  auto meta = freeze(raw);
  EXPECT_THAT([&] { global_metadata gm(lgr, meta); },
              throws_error("invalid parent inode number"));
}

TEST_F(global_metadata_unpack_test, recovers_self_entries_without_options) {
  auto raw = make_valid_metadata_without_self_entry();
  raw.options().reset();

  auto meta = freeze(raw);
  global_metadata const gm{lgr, meta};
  EXPECT_EQ(0, gm.self_dir_entry(0));
  EXPECT_EQ(1, gm.self_dir_entry(1));
}

TEST_F(global_metadata_unpack_test, recovers_packed_directories) {
  auto raw = make_valid_packed_directories();
  auto meta = freeze(raw);
  global_metadata const gm{lgr, meta};
  EXPECT_EQ(1, gm.first_dir_entry(0));
  EXPECT_EQ(3, gm.first_dir_entry(1));
  EXPECT_EQ(3, gm.first_dir_entry(2));
  EXPECT_EQ(0, gm.self_dir_entry(0));
  EXPECT_EQ(1, gm.self_dir_entry(1));
  EXPECT_EQ(0, gm.parent_dir_entry(1));
}

TEST_F(global_metadata_unpack_test, packed_directories_missing_dir_entries) {
  auto raw = make_valid_packed_directories();
  raw.dir_entries().reset();
  auto meta = freeze(raw);
  EXPECT_THAT([&] { global_metadata gm(lgr, meta); },
              throws_error("missing directory entries or directory table"));
}

TEST_F(global_metadata_unpack_test, empty_dir_entries) {
  for (bool packed : {false, true}) {
    SCOPED_TRACE(packed);

    auto raw = packed ? make_valid_packed_directories()
                      : make_valid_metadata_without_self_entry();
    raw.dir_entries()->clear();
    auto meta = freeze(raw);
    EXPECT_THAT([&] { global_metadata gm(lgr, meta); },
                throws_error("missing directory entries or directory table"));
  }
}

TEST_F(global_metadata_unpack_test, missing_root_or_sentinel) {
  for (size_t count : {0, 1}) {
    SCOPED_TRACE(count);

    auto raw = make_valid_packed_directories();
    raw.directories()->resize(count);
    auto meta = freeze(raw);
    EXPECT_THAT([&] { global_metadata gm(lgr, meta); },
                throws_error("missing directory entries or directory table"));
  }
}

TEST_F(global_metadata_unpack_test, packed_directory_first_entry_out_of_range) {
  auto raw = make_valid_packed_directories();
  raw.directories()->at(0).first_entry() = 4;
  auto meta = freeze(raw);
  EXPECT_THAT([&] { global_metadata gm(lgr, meta); },
              throws_error("packed directory first_entry out of range"));
}

TEST_F(global_metadata_unpack_test, packed_directory_delta_out_of_range) {
  auto raw = make_valid_packed_directories();
  raw.directories()->at(1).first_entry() = 3; // 1 + 3 > 3 dir_entries
  auto meta = freeze(raw);
  EXPECT_THAT([&] { global_metadata gm(lgr, meta); },
              throws_error("packed directory first_entry out of range"));
}

TEST_F(global_metadata_unpack_test, packed_directory_delta_overflow) {
  auto raw = make_valid_packed_directories();
  raw.directories()->at(1).first_entry() = std::numeric_limits<uint32_t>::max();
  auto meta = freeze(raw);
  EXPECT_THAT([&] { global_metadata gm(lgr, meta); },
              throws_error("packed directory first_entry out of range"));
}

TEST_F(global_metadata_unpack_test, duplicate_packed_directory_inode) {
  auto raw = make_valid_packed_directories();
  // root directory refers to the same subdirectory twice
  raw.dir_entries()->at(2).inode_num() = 1;
  auto meta = freeze(raw);
  EXPECT_THAT([&] { global_metadata gm(lgr, meta); },
              throws_error("cycle or duplicate inode in packed directories"));
}

// ---------------------------------------------------------------------------
// metadata_v2 directory traversal (without optional consistency checking)
// ---------------------------------------------------------------------------

class metadata_v2_walk_test : public ::testing::Test {
 protected:
  static auto throws_error(std::string_view msg) {
    return testing::ThrowsMessage<dwarfs::error>(testing::HasSubstr(msg));
  }

  static metadata make_metadata() {
    auto raw = make_valid_metadata_with_subdir();
    raw.options()->inodes_have_nlink() = true;
    raw.names()->at(0) = "entry";
    return raw;
  }

  template <typename F>
  void with_metadata(metadata const& raw, F&& func) {
    auto [schema, data] =
        dwarfs::writer::internal::metadata_freezer(lgr).freeze(raw);
    metadata_v2 mv2(lgr, schema.span(), data.span(), {});
    std::forward<F>(func)(mv2);
  }

  test_logger lgr;
};

TEST_F(metadata_v2_walk_test, valid_tree) {
  auto raw = make_metadata();

  with_metadata(raw, [](metadata_v2 const& mv2) {
    std::vector<uint32_t> walked;
    mv2.walk([&](auto const& entry) {
      walked.push_back(entry.inode().inode_num());
    });

    EXPECT_THAT(walked, testing::ElementsAre(0, 1, 2));

    std::vector<uint32_t> ordered;
    for (auto const& entry : mv2.entries_in_data_order()) {
      ordered.push_back(entry.inode().inode_num());
    }

    EXPECT_THAT(ordered, testing::ElementsAre(0, 1, 2));
  });
}

TEST_F(metadata_v2_walk_test, unix_path_preserves_backslash) {
  auto raw = make_metadata();
  raw.names()->at(0) = "a\\b";

  with_metadata(raw, [](metadata_v2 const& mv2) {
    mv2.walk([](auto const& entry) {
      if (!entry.is_root()) {
        EXPECT_EQ("a\\b", entry.unix_path());
      }
    });
  });
}

TEST_F(metadata_v2_walk_test, cyclic_directory) {
  auto raw = make_metadata();
  raw.dir_entries()->at(1).inode_num() = 0;

  with_metadata(raw, [](metadata_v2 const& mv2) {
    std::vector<uint32_t> walked;
    EXPECT_THAT(
        [&] {
          mv2.walk([&](auto const& entry) {
            walked.push_back(entry.inode().inode_num());
          });
        },
        throws_error("cycle detected during directory walk"));
    EXPECT_THAT(walked, testing::ElementsAre(0));
    EXPECT_THAT([&] { mv2.entries_in_data_order(); },
                throws_error("cycle detected during directory walk"));
  });
}

TEST_F(metadata_v2_walk_test, duplicate_directory_inode) {
  auto raw = make_metadata();
  raw.dir_entries()->at(2).inode_num() = 1;

  with_metadata(raw, [](metadata_v2 const& mv2) {
    std::vector<uint32_t> walked;
    EXPECT_THAT(
        [&] {
          mv2.walk([&](auto const& entry) {
            walked.push_back(entry.inode().inode_num());
          });
        },
        throws_error("duplicate directory inode"));
    EXPECT_THAT(walked, testing::ElementsAre(0, 1));
    EXPECT_THAT([&] { (void)mv2.entries_in_data_order(); },
                throws_error("duplicate directory inode"));
  });
}

TEST_F(metadata_v2_walk_test, too_few_entries_in_data_order) {
  auto raw = make_metadata();
  // subdir is unreachable from the root
  raw.directories()->at(0).first_entry() = 2;
  with_metadata(raw, [](metadata_v2 const& mv2) {
    EXPECT_THAT([&] { (void)mv2.entries_in_data_order(); },
                throws_error("unexpected number of directories"));
  });
}

TEST_F(metadata_v2_walk_test, too_many_entries_in_data_order) {
  auto raw = make_metadata();
  // The root [1, 4) and directory inode 2 [2, 4) have overlapping
  // ranges. Inode 1 is unreachable, and its descending range [4, 2)
  // is never visited. Both directories are visited only once, but
  // their common file entries would overrun the result vector.
  raw.inodes()->resize(4);
  raw.inodes()->at(2).mode_index() = 0;
  raw.inodes()->at(3).mode_index() = 1;
  raw.dir_entries()->resize(4);
  raw.dir_entries()->at(1).inode_num() = 2;
  raw.dir_entries()->at(2).inode_num() = 3;
  raw.dir_entries()->at(3).inode_num() = 3;

  auto& ds = *raw.directories();
  ds.resize(4);
  ds[0].first_entry() = 1;
  ds[1].first_entry() = 4;
  ds[2].first_entry() = 2;
  ds[2].self_entry() = 1;
  ds[3].first_entry() = 4;

  with_metadata(raw, [](metadata_v2 const& mv2) {
    std::vector<uint32_t> walked;
    mv2.walk([&](auto const& entry) {
      walked.push_back(entry.inode().inode_num());
    });
    EXPECT_THAT(walked, testing::ElementsAre(0, 2, 3, 3, 3, 3));
    EXPECT_THAT([&] { (void)mv2.entries_in_data_order(); },
                throws_error("invalid directory traversal: too many entries"));
  });
}

// ---------------------------------------------------------------------------
// compressed string tables
// ---------------------------------------------------------------------------

TEST_F(global_metadata_test, check_compact_names_empty_compressed_string) {
  auto raw = make_valid_metadata();
  raw.names()->clear();
  raw.compact_names() = pack_compressed_names({"hello"}, /*pack_index=*/false);

  auto&& cn = raw.compact_names().value();
  // shrink the single string to zero length
  *std::next(cn.index()->begin()) = 0;
  cn.buffer()->clear();

  EXPECT_THAT([&] { check(raw); }, throws_error("empty compressed string"));
}

TEST_F(global_metadata_test,
       check_compact_names_empty_compressed_string_packed) {
  auto raw = make_valid_metadata();
  raw.names()->clear();
  raw.compact_names() = pack_compressed_names({"hello"}, /*pack_index=*/true);

  auto&& cn = raw.compact_names().value();
  *cn.index()->begin() = 0;
  cn.buffer()->clear();

  EXPECT_THAT([&] { check(raw); }, throws_error("empty compressed string"));
}

TEST_F(global_metadata_test, check_compact_names_invalid_compressed_string) {
  auto raw = make_valid_metadata();
  raw.names()->clear();
  raw.compact_names() = pack_compressed_names({"hello"}, /*pack_index=*/false);

  auto&& cn = raw.compact_names().value();
  // a trailing escape byte cannot be decoded
  cn.buffer()->back() = static_cast<char>(0xff);

  EXPECT_THAT([&] { check(raw); }, throws_error("invalid compressed string"));
}

TEST_F(global_metadata_test, check_compact_names_valid_compressed) {
  auto raw = make_valid_metadata();
  raw.names()->clear();
  raw.compact_names() = pack_compressed_names({"hello"}, /*pack_index=*/false);
  EXPECT_NO_THROW(check(raw));
}
