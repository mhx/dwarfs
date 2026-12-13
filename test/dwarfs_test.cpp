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
#include <array>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <map>
#include <optional>
#include <random>
#include <regex>
#include <set>
#include <sstream>
#include <system_error>
#include <vector>

#include <gmock/gmock.h>
#include <gtest/gtest.h>

// This needs to be included *after* gtest.h
#include <dwarfs/portability/unistd.h>

#include <fmt/format.h>

#include <dwarfs/block_compressor.h>
#include <dwarfs/block_decompressor.h>
#include <dwarfs/checksum.h>
#include <dwarfs/config.h>
#include <dwarfs/error.h>
#include <dwarfs/file_access.h>
#include <dwarfs/file_stat.h>
#include <dwarfs/file_type.h>
#include <dwarfs/logger.h>
#include <dwarfs/malloc_byte_buffer.h>
#include <dwarfs/reader/filesystem_options.h>
#include <dwarfs/reader/filesystem_v2.h>
#include <dwarfs/reader/fsinfo_options.h>
#include <dwarfs/reader/getattr_options.h>
#include <dwarfs/reader/internal/block_cache_byte_buffer_factory.h>
#include <dwarfs/reader/iovec_read_buf.h>
#include <dwarfs/thread_pool.h>
#include <dwarfs/varint.h>
#include <dwarfs/vfs_stat.h>
#include <dwarfs/writer/categorizer.h>
#include <dwarfs/writer/filesystem_writer.h>
#include <dwarfs/writer/filesystem_writer_options.h>
#include <dwarfs/writer/filter_debug.h>
#include <dwarfs/writer/fragment_order_options.h>
#include <dwarfs/writer/input_entry_reader.h>
#include <dwarfs/writer/internal/entry_storage.h>
#include <dwarfs/writer/internal/provisional_entry.h>
#include <dwarfs/writer/rule_based_entry_filter.h>
#include <dwarfs/writer/scanner.h>
#include <dwarfs/writer/scanner_options.h>
#include <dwarfs/writer/segmenter_factory.h>
#include <dwarfs/writer/writer_progress.h>

#include <dwarfs/internal/fs_section.h>
#include <dwarfs/writer/internal/progress.h>

#include "filter_test_data.h"
#include "loremipsum.h"
#include "mmap_mock.h"
#include "test_helpers.h"
#include "test_logger.h"

using namespace dwarfs;

namespace fs = std::filesystem;

namespace {

using test::kNoRdev;

// TODO: jeeeez, this is ugly :/
std::string
build_dwarfs(logger& lgr, std::shared_ptr<test::os_access_mock> input,
             std::string const& compression,
             writer::segmenter::config const& cfg = writer::segmenter::config(),
             writer::scanner_options const& options = writer::scanner_options(),
             writer::filesystem_writer_options const& writer_opts =
                 writer::filesystem_writer_options(),
             writer::writer_progress* prog = nullptr,
             std::shared_ptr<test::filter_transformer_data> ftd = nullptr,
             std::istream* input_list = nullptr,
             std::unique_ptr<writer::entry_filter> filter = nullptr,
             std::optional<writer::scan_request> request = std::nullopt) {
  // force multithreading
  thread_pool pool(lgr, *input, "worker", 4);

  std::unique_ptr<writer::writer_progress> local_prog;
  if (!prog) {
    local_prog = std::make_unique<writer::writer_progress>();
    prog = local_prog.get();
  }

  // TODO: ugly hack :-)
  writer::segmenter_factory::config sf_cfg;
  sf_cfg.block_size_bits = cfg.block_size_bits;
  sf_cfg.blockhash_window_size.set_default(cfg.blockhash_window_size);
  sf_cfg.window_increment_shift.set_default(cfg.window_increment_shift);
  sf_cfg.max_active_blocks.set_default(cfg.max_active_blocks);
  sf_cfg.bloom_filter_size.set_default(cfg.bloom_filter_size);

  writer::segmenter_factory sf(lgr, *prog, sf_cfg);

  writer::scanner s(lgr, pool, sf, *input, options);

  if (ftd) {
    s.add_filter(std::make_unique<test::mock_filter>(ftd));
  }

  if (filter) {
    s.add_filter(std::move(filter));
  }

  std::ostringstream oss;

  block_compressor bc(compression);
  writer::filesystem_writer fsw(oss, lgr, pool, *prog, writer_opts);
  fsw.add_default_compressor(bc);

  if (request) {
    s.scan(fsw, *request, *prog);
  } else {
    writer::scan_request default_request;
    default_request.sources.push_back({
        .path = "/",
        .input_entries = input_list
                             ? writer::input_entry_reader_factory::create(
                                   "plain", lgr, *input, input_list, "/")
                             : nullptr,
    });
    s.scan(fsw, default_request, *prog);
  }

  return oss.str();
}

void basic_end_to_end_test(std::string const& compressor,
                           unsigned block_size_bits,
                           writer::fragment_order_mode file_order,
                           bool with_devices, bool with_specials, bool set_uid,
                           bool set_gid, bool set_time, bool keep_all_times,
                           bool pack_chunk_table, bool pack_directories,
                           bool pack_shared_files_table, bool pack_names,
                           bool pack_names_index, bool pack_symlinks,
                           bool pack_symlinks_index, bool plain_names_table,
                           bool plain_symlinks_table, bool open_fail,
                           size_t readahead, bool hash_files) {
  writer::segmenter::config cfg;
  writer::scanner_options options;

  cfg.blockhash_window_size = 10;
  cfg.block_size_bits = block_size_bits;

  writer::fragment_order_options order_opts;
  order_opts.mode = file_order;

  options.hash_files = hash_files;
  options.with_devices = with_devices;
  options.with_specials = with_specials;
  options.inode.fragment_order.set_default(order_opts);
  options.metadata.keep_all_times = keep_all_times;
  options.metadata.pack_chunk_table = pack_chunk_table;
  options.metadata.pack_directories = pack_directories;
  options.metadata.pack_shared_files_table = pack_shared_files_table;
  options.metadata.pack_names = pack_names;
  options.metadata.pack_names_index = pack_names_index;
  options.metadata.pack_symlinks = pack_symlinks;
  options.metadata.pack_symlinks_index = pack_symlinks_index;
  options.metadata.force_pack_string_tables = true;
  options.metadata.plain_names_table = plain_names_table;
  options.metadata.plain_symlinks_table = plain_symlinks_table;

  if (set_uid) {
    options.metadata.uid = 0;
  }

  if (set_gid) {
    options.metadata.gid = 0;
  }

  if (set_time) {
    options.metadata.timestamp = parsed_timestamp{std::chrono::seconds{4711}};
  }

  test::test_logger lgr;

  auto input = test::os_access_mock::create_test_instance();

  if (open_fail) {
    input->set_open_fail("/somedir/ipsum.py");
  }

  writer::writer_progress wprog;

  auto ftd = std::make_shared<test::filter_transformer_data>();

  auto fsimage =
      build_dwarfs(lgr, input, compressor, cfg, options, {}, &wprog, ftd);

  EXPECT_EQ(14, ftd->filter_calls.size());

  auto image_size = fsimage.size();
  auto mm = test::make_mock_file_view(std::move(fsimage));

  bool similarity = file_order == writer::fragment_order_mode::SIMILARITY ||
                    file_order == writer::fragment_order_mode::NILSIMSA;

  size_t const num_fail_empty = open_fail ? 1 : 0;
  size_t const failed_file_size = open_fail ? 10000 : 0;

  auto& prog = wprog.get_internal();

  EXPECT_EQ(8, prog.files_found);
  EXPECT_EQ(8, prog.files_scanned);
  EXPECT_EQ(2, prog.dirs_found);
  EXPECT_EQ(2, prog.dirs_scanned);
  EXPECT_EQ(2, prog.symlinks_found);
  EXPECT_EQ(2, prog.symlinks_scanned);
  EXPECT_EQ(2 * with_devices + with_specials, prog.specials_found);
  EXPECT_EQ(hash_files ? 3 : 0, prog.duplicate_files);
  EXPECT_EQ(1, prog.hardlinks);
  EXPECT_GE(prog.block_count, 1);
  EXPECT_GE(prog.chunk_count, 100);
  EXPECT_EQ(7 - prog.duplicate_files, prog.inodes_scanned);
  EXPECT_EQ(hash_files ? 4 : 7, prog.inodes_written);
  EXPECT_EQ(prog.files_found - prog.duplicate_files - prog.hardlinks,
            prog.inodes_written);
  EXPECT_EQ(prog.block_count, prog.blocks_written);
  EXPECT_EQ(num_fail_empty, prog.errors);
  EXPECT_EQ(2056934, prog.original_size);
  EXPECT_EQ(23456, prog.hardlink_size);
  EXPECT_EQ(hash_files ? 23456 : 0, prog.saved_by_deduplication);
  EXPECT_GE(prog.saved_by_segmentation, block_size_bits == 12 ? 0 : 1000000);
  EXPECT_EQ(prog.original_size -
                (prog.saved_by_deduplication + prog.saved_by_segmentation +
                 prog.symlink_size + failed_file_size),
            prog.filesystem_size);
  // TODO:
  // EXPECT_EQ(prog.similarity_scans, similarity ? prog.inodes_scanned.load() :
  // 0);
  EXPECT_EQ(prog.similarity.bytes,
            similarity ? prog.original_size -
                             (prog.saved_by_deduplication + prog.symlink_size)
                       : 0);
  EXPECT_EQ(prog.hash.scans, hash_files ? 5 : 0);
  EXPECT_EQ(prog.hash.bytes, hash_files ? 46912 : 0);
  EXPECT_EQ(image_size, prog.compressed_size);

  reader::filesystem_options opts;
  opts.block_cache.max_bytes = 1 << 20;
  opts.metadata.check_consistency = true;
  opts.inode_reader.readahead = readahead;

  reader::filesystem_v2 fs(lgr, *input, mm, opts);

  // fs.dump(std::cerr, 9);

  vfs_stat vfsbuf;
  fs.statvfs(&vfsbuf);

  EXPECT_EQ(1, vfsbuf.bsize);
  EXPECT_EQ(1, vfsbuf.frsize);
  EXPECT_EQ(open_fail ? 2046934 : 2056934, vfsbuf.blocks);
  EXPECT_EQ(11 + 2 * with_devices + with_specials, vfsbuf.files);
  EXPECT_TRUE(vfsbuf.readonly);
  EXPECT_GT(vfsbuf.namemax, 0);

  std::ostringstream dumpss;

  fs.dump(dumpss, {.features = reader::fsinfo_features::all()});

  EXPECT_GT(dumpss.str().size(), 1000) << dumpss.str();

  auto dev = fs.find("/foo.pl");
  ASSERT_TRUE(dev);
  auto iv = dev->inode();

  auto st = fs.getattr(iv);
  EXPECT_EQ(st.size(), 23456);
  EXPECT_EQ(st.uid(), set_uid ? 0 : 1337);
  EXPECT_EQ(st.gid(), 0);
  EXPECT_EQ(st.atime(), set_time ? 4711 : keep_all_times ? 4001 : 4002);
  EXPECT_EQ(st.mtime(), set_time ? 4711 : 4002);
  EXPECT_EQ(st.ctime(), set_time ? 4711 : keep_all_times ? 4003 : 4002);

  {
    std::error_code ec;
    auto st2 = fs.getattr(iv, {.no_size = true}, ec);
    EXPECT_FALSE(ec);
    EXPECT_THROW(st2.size(), runtime_error);
    EXPECT_EQ(st2.uid(), st.uid());
    EXPECT_EQ(st2.gid(), st.gid());
    EXPECT_EQ(st2.atime(), st.atime());
    EXPECT_EQ(st2.mtime(), st.mtime());
    EXPECT_EQ(st2.ctime(), st.ctime());
  }

  {
    auto st3 = fs.getattr(iv, {.no_size = true});
    EXPECT_THROW(st3.size(), runtime_error);
    EXPECT_EQ(st3.uid(), st.uid());
    EXPECT_EQ(st3.gid(), st.gid());
    EXPECT_EQ(st3.atime(), st.atime());
    EXPECT_EQ(st3.mtime(), st.mtime());
    EXPECT_EQ(st3.ctime(), st.ctime());
  }

  int inode = fs.open(iv);
  EXPECT_GE(inode, 0);

  std::error_code ec;
  std::vector<char> buf(st.size());
  auto rv = fs.read(inode, &buf[0], st.size(), ec);
  EXPECT_FALSE(ec);
  EXPECT_EQ(rv, st.size());
  EXPECT_EQ(std::string(buf.begin(), buf.end()), test::loremipsum(st.size()));

  dev = fs.find("/somelink");
  ASSERT_TRUE(dev);
  iv = dev->inode();

  st = fs.getattr(iv);
  EXPECT_EQ(st.size(), 16);
  EXPECT_EQ(st.uid(), set_uid ? 0 : 1000);
  EXPECT_EQ(st.gid(), set_gid ? 0 : 100);
  EXPECT_EQ(st.rdev(), 0);
  EXPECT_EQ(st.atime(), set_time ? 4711 : keep_all_times ? 2001 : 2002);
  EXPECT_EQ(st.mtime(), set_time ? 4711 : 2002);
  EXPECT_EQ(st.ctime(), set_time ? 4711 : keep_all_times ? 2003 : 2002);

  auto link = fs.readlink(iv);
  EXPECT_EQ(std::filesystem::path{link},
            std::filesystem::path{"somedir"} / "ipsum.py");

  EXPECT_FALSE(fs.find("/somedir/nope"));

  dev = fs.find("/somedir/bad");
  ASSERT_TRUE(dev);
  iv = dev->inode();

  st = fs.getattr(iv);
  EXPECT_EQ(st.size(), 6);

  link = fs.readlink(iv);
  EXPECT_EQ(std::filesystem::path{link}, std::filesystem::path{".."} / "foo");

  dev = fs.find("/somedir/pipe");

  if (with_specials) {
    ASSERT_TRUE(dev);
    st = fs.getattr(dev->inode());
    EXPECT_EQ(st.size(), 0);
    EXPECT_EQ(st.uid(), set_uid ? 0 : 1000);
    EXPECT_EQ(st.gid(), set_gid ? 0 : 100);
    EXPECT_EQ(st.type(), posix_file_type::fifo);
    EXPECT_EQ(st.rdev(), 0);
    EXPECT_EQ(st.atime(), set_time ? 4711 : keep_all_times ? 8001 : 8002);
    EXPECT_EQ(st.mtime(), set_time ? 4711 : 8002);
    EXPECT_EQ(st.ctime(), set_time ? 4711 : keep_all_times ? 8003 : 8002);
    std::error_code ec;
    auto di [[maybe_unused]] = fs.get_device(dev->inode(), ec);
    EXPECT_EQ(ec, std::errc::invalid_argument);
    ec.clear();
    auto dup [[maybe_unused]] = fs.get_duplication_info(dev->inode(), ec);
    EXPECT_EQ(ec, std::errc::invalid_argument);
  } else {
    EXPECT_FALSE(dev);
  }

  dev = fs.find("/somedir/null");

  if (with_devices) {
    ASSERT_TRUE(dev);
    st = fs.getattr(dev->inode());
    EXPECT_EQ(st.size(), 0);
    EXPECT_EQ(st.uid(), 0);
    EXPECT_EQ(st.gid(), 0);
    EXPECT_EQ(st.type(), posix_file_type::character);
    std::error_code ec;
    EXPECT_EQ(device_number(st.rdev(), ec), device_number(1, 3));
    EXPECT_FALSE(ec);
    auto di = fs.get_device(dev->inode(), ec);
    EXPECT_FALSE(ec);
    EXPECT_EQ(di, device_number(1, 3));
  } else {
    EXPECT_FALSE(dev);
  }

  dev = fs.find("/somedir/zero");

  if (with_devices) {
    ASSERT_TRUE(dev);
    st = fs.getattr(dev->inode());
    EXPECT_EQ(st.size(), 0);
    EXPECT_EQ(st.uid(), 0);
    EXPECT_EQ(st.gid(), 0);
    EXPECT_EQ(st.type(), posix_file_type::character);
    std::error_code ec;
    EXPECT_EQ(device_number(st.rdev(), ec), device_number(1, 5));
    EXPECT_FALSE(ec);
    EXPECT_EQ(st.atime(), set_time         ? 4711
                          : keep_all_times ? 4000010001
                                           : 4000020002);
    EXPECT_EQ(st.mtime(), set_time ? 4711 : 4000020002);
    EXPECT_EQ(st.ctime(), set_time         ? 4711
                          : keep_all_times ? 4000030003
                                           : 4000020002);
  } else {
    EXPECT_FALSE(dev);
  }

  dev = fs.find("/");
  ASSERT_TRUE(dev);

  auto dir = fs.opendir(dev->inode());
  ASSERT_TRUE(dir);
  EXPECT_EQ(10, fs.dirsize(*dir));

  dev = fs.find("/somedir");
  ASSERT_TRUE(dev);

  dir = fs.opendir(dev->inode());
  ASSERT_TRUE(dir);
  EXPECT_EQ(5 + 2 * with_devices + with_specials, fs.dirsize(*dir));

  std::vector<std::string> names;
  for (size_t i = 0; i < fs.dirsize(*dir); ++i) {
    auto r = fs.readdir(*dir, i);
    ASSERT_TRUE(r);
    names.emplace_back(r->name());
  }

  std::vector<std::string> expected{
      ".", "..", "bad", "empty", "ipsum.py",
  };

  if (with_devices) {
    expected.emplace_back("null");
  }

  if (with_specials) {
    expected.emplace_back("pipe");
  }

  if (with_devices) {
    expected.emplace_back("zero");
  }

  EXPECT_EQ(expected, names);

  dev = fs.find("/foo.pl");
  ASSERT_TRUE(dev);
  iv = dev->inode();

  auto dev2 = fs.find("/bar.pl");
  ASSERT_TRUE(dev2);
  auto iv2 = dev2->inode();

  EXPECT_EQ(iv.inode_num(), iv2.inode_num());

  auto st1 = fs.getattr(iv);
  auto st2 = fs.getattr(iv2);

  EXPECT_EQ(st1.ino(), st2.ino());
  EXPECT_EQ(2, st1.nlink());
  EXPECT_EQ(2, st2.nlink());

  dev = fs.find("/");
  ASSERT_TRUE(dev);
  iv = dev->inode();
  EXPECT_EQ(0, iv.inode_num());
  auto root = fs.find(0);
  ASSERT_TRUE(root);
  iv2 = *root;
  EXPECT_EQ(iv2.inode_num(), 0);
  dev = fs.find(0, "baz.pl");
  ASSERT_TRUE(dev);
  iv = dev->inode();
  EXPECT_GT(iv.inode_num(), 0);
  st1 = fs.getattr(iv);
  EXPECT_EQ(23456, st1.size());
  dev2 = fs.find(0, "somedir");
  ASSERT_TRUE(dev2);
  iv2 = dev2->inode();
  st2 = fs.getattr(iv2);
  dev = fs.find(st2.ino(), "ipsum.py");
  ASSERT_TRUE(dev);
  iv = dev->inode();
  st1 = fs.getattr(iv);
  EXPECT_EQ(open_fail ? 0 : 10000, st1.size());
  EXPECT_TRUE(fs.access(iv, R_OK, 1000, 100));
  dev = fs.find(0, "baz.pl");
  ASSERT_TRUE(dev);
  iv = dev->inode();
  fs.access(iv, R_OK, 1337, 0, ec);
  EXPECT_EQ(set_uid ? EACCES : 0, ec.value());
  EXPECT_EQ(set_uid, !fs.access(iv, R_OK, 1337, 0));

  using walk_fn = decltype(&reader::filesystem_v2::walk_data_order);

  for (auto mp : std::array<walk_fn, 2>{
           &reader::filesystem_v2::walk,
           &reader::filesystem_v2::walk_data_order,
       }) {
    std::map<std::string, file_stat> entries;
    std::vector<int> inodes;

    (fs.*mp)([&](reader::dir_entry_view e) {
      auto stbuf = fs.getattr(e.inode());
      inodes.push_back(stbuf.ino());
      auto path = e.path();
      if (!path.empty()) {
        path = "/" + path;
      }
      EXPECT_TRUE(entries.emplace(path, stbuf).second);
    });

    EXPECT_EQ(entries.size(),
              input->size() + 2 * with_devices + with_specials - 3);

    for (auto const& [p, st] : entries) {
      auto ref = input->symlink_info(p);
      EXPECT_EQ(ref.mode(), st.mode()) << p;
      EXPECT_EQ(set_uid ? 0 : ref.uid(), st.uid()) << p;
      EXPECT_EQ(set_gid ? 0 : ref.gid(), st.gid()) << p;
      if (!st.is_directory()) {
        if (input->access(p, R_OK) == 0 && !input->is_open_fail(p)) {
          EXPECT_EQ(ref.size(), st.size()) << p;
        } else {
          EXPECT_EQ(0, st.size()) << p;
        }
      }
    }
  }

  auto dyn = fs.metadata_as_json();

  EXPECT_TRUE(dyn.is_object());

  {
    std::ostringstream oss;
    fs.serialize_metadata_as_json(oss, true);
    EXPECT_GT(oss.str().size(), 1000) << oss.str();
  }

  {
    std::ostringstream oss;
    fs.serialize_metadata_as_json(oss, false);
    EXPECT_GT(oss.str().size(), 1000) << oss.str();
  }

  for (int detail = 0; detail <= 5; ++detail) {
    auto info = fs.info_as_json(
        {.features = reader::fsinfo_features::for_level(detail)});

    if (detail >= 1) {
      ASSERT_TRUE(info.count("version"));
      ASSERT_TRUE(info.count("image_offset"));
      ASSERT_TRUE(info.count("created_on"));
      ASSERT_TRUE(info.count("created_by"));

      ASSERT_TRUE(info.count("block_count"));
      ASSERT_TRUE(info.count("block_size"));
      ASSERT_TRUE(info.count("compressed_block_size"));
      ASSERT_TRUE(info.count("compressed_metadata_size"));
      ASSERT_TRUE(info.count("inode_count"));
      ASSERT_TRUE(info.count("options"));
      ASSERT_TRUE(info.count("original_filesystem_size"));
      ASSERT_TRUE(info.count("preferred_path_separator"));
      ASSERT_TRUE(info.count("uncompressed_block_size"));
      ASSERT_TRUE(info.count("uncompressed_metadata_size"));
    }

    if (detail >= 2) {
      ASSERT_TRUE(info.count("history"));
    }

    if (detail >= 3) {
      ASSERT_TRUE(info.count("meta"));
      ASSERT_TRUE(info.count("sections"));
    }

    if (detail >= 4) {
      ASSERT_TRUE(info.count("root"));
    }
  }

  {
    auto dev = fs.find("somedir/ipsum.py");
    ASSERT_TRUE(dev);
    EXPECT_EQ("ipsum.py", dev->name());
    EXPECT_EQ("somedir/ipsum.py", dev->unix_path());
    EXPECT_FALSE(dev->is_root());
    EXPECT_TRUE(dev->inode().is_regular_file());
    dev = dev->parent();
    EXPECT_EQ("somedir", dev->name());
    EXPECT_FALSE(dev->is_root());
    EXPECT_TRUE(dev->inode().is_directory());
    dev = dev->parent();
    ASSERT_TRUE(dev);
    EXPECT_EQ("", dev->name());
    EXPECT_TRUE(dev->is_root());
    EXPECT_TRUE(dev->inode().is_directory());
    EXPECT_FALSE(dev->parent());
  }
}

std::vector<std::string> const kCompressionOpts{
    "null",
#ifdef DWARFS_HAVE_LIBLZ4
    "lz4",
    "lz4hc:level=4",
#endif
#ifdef DWARFS_HAVE_LIBZSTD
    "zstd:level=1",
#endif
#ifdef DWARFS_HAVE_LIBLZMA
    "lzma:level=1",
#endif
#ifdef DWARFS_HAVE_LIBBROTLI
    "brotli:quality=2",
#endif
#ifdef DWARFS_HAVE_LIBZXC
    "zxc:level=1",
    "zxc:level=3",
#endif
};

} // namespace

#ifdef DWARFS_HAVE_LIBLZMA
TEST(lzma_compressor, advanced_options_round_trip) {
  block_compressor comp(
      "lzma:level=3:extreme:binary=x86:dict_size=20:mode=fast:mf=hc4:"
      "nice=64:depth=16");

  EXPECT_EQ(compression_type::LZMA, comp.type());
  EXPECT_THAT(comp.describe(), testing::HasSubstr("extreme"));
  EXPECT_THAT(comp.describe(), testing::HasSubstr("binary=x86"));
  EXPECT_THAT(comp.describe(), testing::HasSubstr("depth=16"));
  EXPECT_GT(comp.estimate_memory_usage(65536), 65536);

  auto const input = malloc_byte_buffer::create_zeroed(65536).share();
  auto const compressed = comp.compress(input);
  EXPECT_LT(compressed.size(), input.size());
  EXPECT_EQ(input, block_decompressor::decompress(compression_type::LZMA,
                                                  compressed.span()));
}

TEST(lzma_compressor, rejects_invalid_options) {
  EXPECT_THAT([] { (void)block_compressor{"lzma:binary=bogus"}; },
              testing::ThrowsMessage<dwarfs::runtime_error>(
                  testing::HasSubstr("unknown binary mode 'bogus'")));
  EXPECT_THAT([] { (void)block_compressor{"lzma:mode=bogus"}; },
              testing::ThrowsMessage<dwarfs::runtime_error>(
                  testing::HasSubstr("unknown compression mode 'bogus'")));
  EXPECT_THAT([] { (void)block_compressor{"lzma:mf=bogus"}; },
              testing::ThrowsMessage<dwarfs::runtime_error>(
                  testing::HasSubstr("unknown match finder 'bogus'")));
  EXPECT_THAT([] { (void)block_compressor{"lzma:level=999"}; },
              testing::ThrowsMessage<dwarfs::runtime_error>(
                  testing::HasSubstr("unsupported preset")));
}
#endif

#ifdef DWARFS_HAVE_LIBBROTLI
TEST(brotli_compressor, options_and_incremental_decompression) {
  block_compressor comp("brotli:quality=2:lgwin=20");
  EXPECT_THAT(comp.describe(), testing::HasSubstr("quality=2"));
  EXPECT_THAT(comp.describe(), testing::HasSubstr("lgwin=20"));
  EXPECT_GT(comp.estimate_memory_usage(65536), 65536);

  auto const input = malloc_byte_buffer::create_zeroed(65536).share();
  auto const compressed = comp.compress(input);
  block_decompressor dec(compression_type::BROTLI, compressed.span());
  EXPECT_EQ(compression_type::BROTLI, dec.type());

  auto target = malloc_byte_buffer::create_reserve(dec.uncompressed_size());
  dec.start_decompression(target);
  EXPECT_THAT([&] { dec.decompress_frame(0); },
              testing::ThrowsMessage<runtime_error>(
                  testing::HasSubstr("frame size must be greater than zero")));
  EXPECT_TRUE(dec.decompress_frame(dec.uncompressed_size()));
}

TEST(brotli_compressor, malformed_stream_is_rejected) {
  std::vector<uint8_t> data(varint::max_size + 4);
  auto const prefix_size = varint::encode(128, data.data());
  data.resize(prefix_size + 4);
  std::fill(data.begin() + prefix_size, data.end(), 0xff);

  block_decompressor dec(compression_type::BROTLI, data);
  auto target = malloc_byte_buffer::create_reserve(dec.uncompressed_size());
  dec.start_decompression(target);
  EXPECT_THAT([&] { dec.decompress_frame(128); },
              testing::ThrowsMessage<runtime_error>(
                  testing::HasSubstr("brotli error:")));
}
#endif

#ifdef DWARFS_HAVE_LIBZXC
namespace {

// The zxc block size the compressor picks for inputs of at least this size.
constexpr size_t kZxcBlockSize{512 * 1024};
constexpr size_t kZxcInputSize{6 * kZxcBlockSize + 12345};

// Each chunk is random and stored twice, so that every zxc block compresses
// to about half its size.
shared_byte_buffer make_zxc_input() {
  constexpr size_t kChunkSize{4096};
  std::mt19937_64 rng{42};
  std::string data;
  data.reserve(kZxcInputSize + 2 * kChunkSize);
  while (data.size() < kZxcInputSize) {
    auto const chunk = test::create_random_string(kChunkSize, rng);
    data += chunk;
    data += chunk;
  }
  data.resize(kZxcInputSize);
  return malloc_byte_buffer::create(data).share();
}

bool is_prefix_of(mutable_byte_buffer const& prefix,
                  shared_byte_buffer const& data) {
  return prefix.size() <= data.size() &&
         std::ranges::equal(prefix.span(), data.span().first(prefix.size()));
}

} // namespace

TEST(zxc_compressor, partial_decompression) {
  auto const input = make_zxc_input();
  auto const compressed = block_compressor("zxc").compress(input);
  block_decompressor dec(compression_type::ZXC, compressed.span());
  ASSERT_EQ(input.size(), dec.uncompressed_size());

  auto target = malloc_byte_buffer::create_reserve(dec.uncompressed_size());
  dec.start_decompression(target);

  size_t frames{0};

  for (bool done = false; !done; ++frames) {
    auto const before = target.size();
    ASSERT_LT(before, input.size());
    done = dec.decompress_frame(1);
    ASSERT_GT(target.size(), before);
    if (!done) {
      EXPECT_EQ(0, target.size() % kZxcBlockSize);
    }
    ASSERT_TRUE(is_prefix_of(target, input));
  }

  EXPECT_GT(frames, 1);
  EXPECT_EQ(input.size(), target.size());
}

TEST(zxc_compressor, frame_size_is_honored) {
  auto const input = make_zxc_input();
  auto const compressed = block_compressor("zxc").compress(input);

  {
    block_decompressor dec(compression_type::ZXC, compressed.span());
    auto target = malloc_byte_buffer::create_reserve(dec.uncompressed_size());
    dec.start_decompression(target);

    EXPECT_FALSE(dec.decompress_frame(kZxcBlockSize + 1));
    EXPECT_EQ(2 * kZxcBlockSize, target.size());
    EXPECT_TRUE(is_prefix_of(target, input));

    // the rest of the block, after a partial read
    EXPECT_TRUE(dec.decompress_frame(dec.uncompressed_size()));
    EXPECT_EQ(input, target.share());
  }

  {
    block_decompressor dec(compression_type::ZXC, compressed.span());
    auto target = malloc_byte_buffer::create_reserve(dec.uncompressed_size());
    dec.start_decompression(target);

    EXPECT_TRUE(dec.decompress_frame(dec.uncompressed_size()));
    EXPECT_EQ(input, target.share());
  }

  EXPECT_EQ(input, block_decompressor::decompress(compression_type::ZXC,
                                                  compressed.span()));
}

TEST(zxc_compressor, corrupt_block_is_rejected) {
  auto const input = make_zxc_input();
  auto const compressed = block_compressor("zxc").compress(input);

  // Keep the first blocks and the footer intact.
  std::vector<uint8_t> data(compressed.span().begin(), compressed.span().end());
  std::fill(data.begin() + data.size() / 2, data.end() - 32, 0xff);

  test::os_access_mock os;
  auto const mmap_factory =
      reader::internal::block_cache_byte_buffer_factory::create(
          os, reader::block_cache_allocation_mode::MMAP);

  for (auto const& target :
       {malloc_byte_buffer::create_reserve(input.size()),
        mmap_factory.create_mutable_fixed_reserve(input.size())}) {
    block_decompressor dec(compression_type::ZXC, data);
    dec.start_decompression(target);

    EXPECT_FALSE(dec.decompress_frame(1));
    EXPECT_TRUE(is_prefix_of(target, input));

    auto const read_all = [&] {
      while (!dec.decompress_frame(1)) {
      }
    };

    EXPECT_THAT(read_all, testing::ThrowsMessage<runtime_error>(
                              testing::HasSubstr("ZXC: decompression failed")));

    // the error is sticky and what was decoded before it is kept
    EXPECT_THAT([&] { dec.decompress_frame(1); },
                testing::ThrowsMessage<runtime_error>(
                    testing::HasSubstr("ZXC: decompression failed")));
    EXPECT_GT(target.size(), 0);
    EXPECT_LT(target.size(), input.size());
    EXPECT_TRUE(is_prefix_of(target, input));
  }
}

TEST(zxc_compressor, rejects_invalid_level) {
  for (auto const* spec : {"zxc:level=0", "zxc:level=-1", "zxc:level=99"}) {
    EXPECT_THAT([&] { (void)block_compressor{spec}; },
                testing::ThrowsMessage<runtime_error>(
                    testing::HasSubstr("ZXC: invalid compression level")))
        << spec;
  }
}
#endif

class compression_test
    : public testing::TestWithParam<
          std::tuple<std::string, unsigned, writer::fragment_order_mode>> {
  DWARFS_SLOW_FIXTURE
};

class scanner_test
    : public testing::TestWithParam<
          std::tuple<bool, bool, bool, bool, bool, bool, bool, bool>> {};

class packing_test : public testing::TestWithParam<
                         std::tuple<bool, bool, bool, bool, bool, bool, bool>> {
};

class plain_tables_test
    : public testing::TestWithParam<std::tuple<bool, bool>> {};

TEST_P(compression_test, end_to_end) {
  auto [compressor, block_size_bits, file_order] = GetParam();

  size_t readahead = 0;

  if (block_size_bits < 20) {
    readahead = static_cast<size_t>(4) << block_size_bits;
  }

  basic_end_to_end_test(compressor, block_size_bits, file_order, true, true,
                        false, false, false, false, true, true, true, true,
                        true, true, true, false, false, false, readahead, true);
}

TEST_P(scanner_test, end_to_end) {
  auto [with_devices, with_specials, set_uid, set_gid, set_time, keep_all_times,
        open_fail, hash_files] = GetParam();

  basic_end_to_end_test(
      kCompressionOpts[0], 15, writer::fragment_order_mode::NONE, with_devices,
      with_specials, set_uid, set_gid, set_time, keep_all_times, true, true,
      true, true, true, true, true, false, false, open_fail, 0, hash_files);
}

TEST_P(packing_test, end_to_end) {
  auto [pack_chunk_table, pack_directories, pack_shared_files_table, pack_names,
        pack_names_index, pack_symlinks, pack_symlinks_index] = GetParam();

  basic_end_to_end_test(
      kCompressionOpts[0], 15, writer::fragment_order_mode::NONE, true, true,
      false, false, false, false, pack_chunk_table, pack_directories,
      pack_shared_files_table, pack_names, pack_names_index, pack_symlinks,
      pack_symlinks_index, false, false, false, 0, true);
}

TEST_P(plain_tables_test, end_to_end) {
  auto [plain_names_table, plain_symlinks_table] = GetParam();

  basic_end_to_end_test(
      kCompressionOpts[0], 15, writer::fragment_order_mode::NONE, true, true,
      false, false, false, false, false, false, false, false, false, false,
      false, plain_names_table, plain_symlinks_table, false, 0, true);
}

TEST_P(packing_test, regression_empty_fs) {
  auto [pack_chunk_table, pack_directories, pack_shared_files_table, pack_names,
        pack_names_index, pack_symlinks, pack_symlinks_index] = GetParam();

  writer::segmenter::config cfg;
  writer::scanner_options options;

  cfg.blockhash_window_size = 8;
  cfg.block_size_bits = 10;

  options.metadata.pack_chunk_table = pack_chunk_table;
  options.metadata.pack_directories = pack_directories;
  options.metadata.pack_shared_files_table = pack_shared_files_table;
  options.metadata.pack_names = pack_names;
  options.metadata.pack_names_index = pack_names_index;
  options.metadata.pack_symlinks = pack_symlinks;
  options.metadata.pack_symlinks_index = pack_symlinks_index;
  options.metadata.force_pack_string_tables = true;

  test::test_logger lgr;

  auto input = std::make_shared<test::os_access_mock>();

  input->add_dir("");

  auto mm =
      test::make_mock_file_view(build_dwarfs(lgr, input, "null", cfg, options));

  reader::filesystem_options opts;
  opts.block_cache.max_bytes = 1 << 20;
  opts.metadata.check_consistency = true;

  reader::filesystem_v2 fs(lgr, *input, mm, opts);

  vfs_stat vfsbuf;
  fs.statvfs(&vfsbuf);

  EXPECT_EQ(1, vfsbuf.files);
  EXPECT_EQ(0, vfsbuf.blocks);

  size_t num = 0;

  fs.walk([&](reader::dir_entry_view e) {
    ++num;
    auto stbuf = fs.getattr(e.inode());
    EXPECT_TRUE(stbuf.is_directory());
  });

  EXPECT_EQ(1, num);
}

INSTANTIATE_TEST_SUITE_P(
    dwarfs, compression_test,
    ::testing::Combine(
        ::testing::ValuesIn(kCompressionOpts), ::testing::Values(12, 20, 27),
        ::testing::Values(writer::fragment_order_mode::NONE,
                          writer::fragment_order_mode::PATH,
                          writer::fragment_order_mode::REVPATH,
                          writer::fragment_order_mode::NILSIMSA,
                          writer::fragment_order_mode::SIMILARITY)));

INSTANTIATE_TEST_SUITE_P(
    dwarfs, scanner_test,
    ::testing::Combine(::testing::Bool(), ::testing::Bool(), ::testing::Bool(),
                       ::testing::Bool(), ::testing::Bool(), ::testing::Bool(),
                       ::testing::Bool(), ::testing::Bool()));

INSTANTIATE_TEST_SUITE_P(
    dwarfs, packing_test,
    ::testing::Combine(::testing::Bool(), ::testing::Bool(), ::testing::Bool(),
                       ::testing::Bool(), ::testing::Bool(), ::testing::Bool(),
                       ::testing::Bool()));

INSTANTIATE_TEST_SUITE_P(dwarfs, plain_tables_test,
                         ::testing::Combine(::testing::Bool(),
                                            ::testing::Bool()));

TEST(segmenter, regression_block_boundary) {
  writer::segmenter::config cfg;

  // make sure we don't actually segment anything
  cfg.blockhash_window_size = 12;
  cfg.block_size_bits = 10;

  reader::filesystem_options opts;
  opts.block_cache.max_bytes = 1 << 20;
  opts.metadata.check_consistency = true;

  test::test_logger lgr;

  std::vector<size_t> fs_blocks;

  for (auto size : {1023, 1024, 1025}) {
    auto input = std::make_shared<test::os_access_mock>();

    input->add_dir("");
    input->add_file("test", size);

    auto fsdata = build_dwarfs(lgr, input, "null", cfg);

    auto mm = test::make_mock_file_view(fsdata);

    reader::filesystem_v2 fs(lgr, *input, mm, opts);

    vfs_stat vfsbuf;
    fs.statvfs(&vfsbuf);

    EXPECT_EQ(2, vfsbuf.files);
    EXPECT_EQ(size, vfsbuf.blocks);

    fs_blocks.push_back(fs.num_blocks());
  }

  std::vector<size_t> const fs_blocks_expected{1, 1, 2};

  EXPECT_EQ(fs_blocks_expected, fs_blocks);
}

class compression_regression : public testing::TestWithParam<std::string> {};

TEST_P(compression_regression, github45) {
  auto compressor = GetParam();

  writer::segmenter::config cfg;

  constexpr size_t block_size_bits = 18;
  constexpr size_t file_size = 1 << block_size_bits;

  cfg.blockhash_window_size = 0;
  cfg.block_size_bits = block_size_bits;

  reader::filesystem_options opts;
  opts.block_cache.max_bytes = 1 << 20;
  opts.metadata.check_consistency = true;

  test::test_logger lgr;

  std::independent_bits_engine<std::mt19937_64,
                               std::numeric_limits<uint8_t>::digits, uint16_t>
      rng;

  std::string random;
  random.resize(file_size);
  std::ranges::generate(random, std::ref(rng));

  auto input = std::make_shared<test::os_access_mock>();

  input->add_dir("");
  input->add_file("random", random);
  input->add_file("test", file_size);

  auto fsdata = build_dwarfs(lgr, input, compressor, cfg);

  auto mm = test::make_mock_file_view(fsdata);

  std::stringstream idss;
  reader::filesystem_v2::identify(lgr, *input, mm, idss, 3);

  std::string line;
  std::regex const re(
      "^SECTION \\[[^\\]]+\\] num=\\d+, type=BLOCK, compression=(\\w+).*");
  std::set<std::string> compressions;
  while (std::getline(idss, line)) {
    std::smatch m;
    if (std::regex_match(line, m, re)) {
      compressions.emplace(m[1]);
    }
  }

  if (compressor == "null") {
    EXPECT_EQ(1, compressions.size());
  } else {
    EXPECT_EQ(2, compressions.size());
  }
  EXPECT_EQ(1, compressions.count("NONE"));

  reader::filesystem_v2 fs(lgr, *input, mm, opts);

  vfs_stat vfsbuf;
  fs.statvfs(&vfsbuf);

  EXPECT_EQ(3, vfsbuf.files);
  EXPECT_EQ(2 * file_size, vfsbuf.blocks);

  auto check_file = [&](char const* name, std::string const& contents) {
    auto dev = fs.find(name);
    ASSERT_TRUE(dev);
    auto iv = dev->inode();

    auto st = fs.getattr(iv);
    EXPECT_EQ(st.size(), file_size);

    int inode = fs.open(iv);
    EXPECT_GE(inode, 0);

    auto buf = fs.read_string(inode);
    EXPECT_EQ(buf, contents);
  };

  check_file("random", random);
  check_file("test", test::loremipsum(file_size));
}

INSTANTIATE_TEST_SUITE_P(dwarfs, compression_regression,
                         ::testing::ValuesIn(kCompressionOpts));

class file_scanner : public testing::TestWithParam<
                         std::tuple<writer::fragment_order_mode, bool>> {
  DWARFS_SLOW_FIXTURE
};

TEST_P(file_scanner, inode_ordering) {
  auto [order_mode, hash_files] = GetParam();

  test::test_logger lgr;

  auto bmcfg = writer::segmenter::config();
  auto opts = writer::scanner_options();
  auto fsw_opts = writer::filesystem_writer_options();

  writer::fragment_order_options order_opts;
  order_opts.mode = order_mode;

  opts.hash_files = hash_files;
  opts.inode.fragment_order.set_default(order_opts);
  opts.metadata.no_create_timestamp = true;

  auto input = std::make_shared<test::os_access_mock>();
#if defined(DWARFS_TEST_RUNNING_ON_ASAN) ||                                    \
    defined(DWARFS_TEST_RUNNING_ON_TSAN) || defined(DWARFS_TEST_CROSS_COMPILE)
  static constexpr int dim{7};
#else
  static constexpr int dim{14};
#endif
#ifdef NDEBUG
  static constexpr int repetitions{50};
#else
  static constexpr int repetitions{10};
#endif

  input->add_dir("");

  for (int x = 0; x < dim; ++x) {
    input->add_dir(fmt::format("{}", x));
    for (int y = 0; y < dim; ++y) {
      input->add_dir(fmt::format("{}/{}", x, y));
      for (int z = 0; z < dim; ++z) {
        input->add_file(fmt::format("{}/{}/{}", x, y, z),
                        (x + 1) * (y + 1) * (z + 1), true);
      }
    }
  }

  auto ref = build_dwarfs(lgr, input, "null", bmcfg, opts, fsw_opts);

  for (int i = 0; i < repetitions; ++i) {
    auto fs = build_dwarfs(lgr, input, "null", bmcfg, opts, fsw_opts);
    EXPECT_EQ(ref, fs);
    // if (ref != fs) {
    //   dwarfs::write_file(ref, "ref.dwarfs");
    //   dwarfs::write_file(fs, fmt::format("test{}.dwarfs", i).c_str());
    // }
  }
}

INSTANTIATE_TEST_SUITE_P(
    dwarfs, file_scanner,
    ::testing::Combine(
        ::testing::Values(writer::fragment_order_mode::PATH,
                          writer::fragment_order_mode::REVPATH,
                          writer::fragment_order_mode::SIMILARITY,
                          writer::fragment_order_mode::NILSIMSA),
        ::testing::Bool()));

TEST(rule_based_entry_filter, logical_paths) {
  test::test_logger lgr;
  auto fa = std::make_shared<test::test_file_access>();
  auto os = std::make_shared<test::os_access_mock>();
  auto const root_path = std::filesystem::path(std::string(
                             1, std::filesystem::path::preferred_separator)) /
                         "physical-source";
  os->add_dir(root_path.root_path());
  os->add_dir(root_path);
  os->add_dir(root_path / "nested");
  os->add_file(root_path / "nested" / "file.txt", "contents");

  // provisional_entry retains a reference to its path; these must outlive
  // the uncommitted entries below.
  auto const nested_path = root_path / "nested";
  auto const file_path = nested_path / "file.txt";

  writer::internal::entry_storage tree;
  auto root =
      writer::internal::provisional_entry(*os, root_path).commit(tree).as_dir();
  auto dir = writer::internal::provisional_entry(*os, nested_path, root)
                 .commit(tree)
                 .as_dir();
  auto file = writer::internal::provisional_entry(*os, file_path, dir);

  writer::rule_based_entry_filter anchored(lgr, fa);
  anchored.add_rule("- /nested/file.txt");
  EXPECT_EQ(writer::filter_action::remove, anchored.filter(file));

  writer::rule_based_entry_filter floating(lgr, fa);
  floating.add_rule("- *.txt");
  EXPECT_EQ(writer::filter_action::remove, floating.filter(file));

  writer::rule_based_entry_filter physical_only(lgr, fa);
  physical_only.add_rule("- physical-source/**");
  EXPECT_EQ(writer::filter_action::keep, physical_only.filter(file));

  writer::rule_based_entry_filter directory(lgr, fa);
  directory.add_rule("- /nested/");
  auto dir_candidate =
      writer::internal::provisional_entry(*os, nested_path, root);
  EXPECT_EQ(writer::filter_action::remove, directory.filter(dir_candidate));
}

class filter_test
    : public testing::TestWithParam<dwarfs::test::filter_test_data> {
 public:
  test::test_logger lgr;
  std::unique_ptr<writer::rule_based_entry_filter> rbf;
  std::shared_ptr<test::test_file_access> tfa;
  std::shared_ptr<test::os_access_mock> input;

  void SetUp() override {
    tfa = std::make_shared<test::test_file_access>();

    rbf = std::make_unique<writer::rule_based_entry_filter>(lgr, tfa);

    input = std::make_shared<test::os_access_mock>();

    for (auto const& [stat, name] : dwarfs::test::test_dirtree()) {
      auto path = name.substr(name.size() == 5 ? 5 : 6);

      switch (stat.type()) {
      case posix_file_type::regular:
        input->add(path, stat,
                   [size = stat.size] { return test::loremipsum(size); });
        break;
      case posix_file_type::symlink:
        input->add(path, stat, test::loremipsum(stat.size));
        break;
      default:
        input->add(path, stat);
        break;
      }
    }
  }

  void set_filter_rules(test::filter_test_data const& spec) {
    std::istringstream iss(spec.filter());
    rbf->add_rules(iss);
  }

  std::string get_filter_debug_output(test::filter_test_data const& spec,
                                      writer::debug_filter_mode mode) {
    set_filter_rules(spec);

    std::vector<dwarfs::writer::debug_filter_entry> debug_filter_entries;

    writer::scanner_options options;
    options.remove_empty_dirs = false;
    options.debug_filter_function = [&](bool exclude,
                                        writer::entry_interface const& ei) {
      auto& ent = debug_filter_entries.emplace_back();
      ent.exclude = exclude;
      ent.is_directory = ei.is_directory();
      ent.path = ei.unix_dpath();
    };

    writer::writer_progress prog;
    thread_pool pool(lgr, *input, "worker", 1);
    writer::segmenter_factory sf(lgr, prog);
    writer::scanner s(lgr, pool, sf, *input, options);

    s.add_filter(std::move(rbf));

    block_compressor bc("null");
    std::ostringstream null;
    writer::filesystem_writer fsw(null, lgr, pool, prog);
    fsw.add_default_compressor(bc);
    writer::scan_request request;
    request.sources.push_back({.path = "/"});
    s.scan(fsw, request, prog);

    std::ostringstream oss;

    std::ranges::sort(debug_filter_entries, {},
                      &dwarfs::writer::debug_filter_entry::path);
    for (auto const& entry : debug_filter_entries) {
      debug_filter_output(oss, entry, mode);
    }

    return oss.str();
  }

  void TearDown() override {
    rbf.reset();
    input.reset();
    tfa.reset();
  }
};

TEST_P(filter_test, filesystem) {
  auto spec = GetParam();

  set_filter_rules(spec);

  writer::segmenter::config cfg;

  writer::scanner_options options;
  options.remove_empty_dirs = true;

  auto fsimage = build_dwarfs(lgr, input, "null", cfg, options, {}, nullptr,
                              nullptr, nullptr, std::move(rbf));

  auto mm = test::make_mock_file_view(std::move(fsimage));

  reader::filesystem_options opts;
  opts.block_cache.max_bytes = 1 << 20;
  opts.metadata.check_consistency = true;

  reader::filesystem_v2 fs(lgr, *input, mm, opts);

  std::unordered_set<std::string> got;

  fs.walk([&got](reader::dir_entry_view e) { got.emplace(e.unix_path()); });

  EXPECT_EQ(spec.expected_files(), got);
}

TEST_P(filter_test, debug_filter_function_included) {
  auto spec = GetParam();
  auto output =
      get_filter_debug_output(spec, writer::debug_filter_mode::INCLUDED);
  auto expected =
      spec.get_expected_filter_output(writer::debug_filter_mode::INCLUDED);
  EXPECT_EQ(expected, output);
}

TEST_P(filter_test, debug_filter_function_included_files) {
  auto spec = GetParam();
  auto output =
      get_filter_debug_output(spec, writer::debug_filter_mode::INCLUDED_FILES);
  auto expected = spec.get_expected_filter_output(
      writer::debug_filter_mode::INCLUDED_FILES);
  EXPECT_EQ(expected, output);
}

TEST_P(filter_test, debug_filter_function_excluded) {
  auto spec = GetParam();
  auto output =
      get_filter_debug_output(spec, writer::debug_filter_mode::EXCLUDED);
  auto expected =
      spec.get_expected_filter_output(writer::debug_filter_mode::EXCLUDED);
  EXPECT_EQ(expected, output);
}

TEST_P(filter_test, debug_filter_function_excluded_files) {
  auto spec = GetParam();
  auto output =
      get_filter_debug_output(spec, writer::debug_filter_mode::EXCLUDED_FILES);
  auto expected = spec.get_expected_filter_output(
      writer::debug_filter_mode::EXCLUDED_FILES);
  EXPECT_EQ(expected, output);
}

TEST_P(filter_test, debug_filter_function_all) {
  auto spec = GetParam();
  auto output = get_filter_debug_output(spec, writer::debug_filter_mode::ALL);
  auto expected =
      spec.get_expected_filter_output(writer::debug_filter_mode::ALL);
  EXPECT_EQ(expected, output);
}

TEST_P(filter_test, debug_filter_function_files) {
  auto spec = GetParam();
  auto output = get_filter_debug_output(spec, writer::debug_filter_mode::FILES);
  auto expected =
      spec.get_expected_filter_output(writer::debug_filter_mode::FILES);
  EXPECT_EQ(expected, output);
}

INSTANTIATE_TEST_SUITE_P(dwarfs, filter_test,
                         ::testing::ValuesIn(dwarfs::test::get_filter_tests()));

TEST(file_scanner, scan_request_requires_at_least_one_source) {
  test::test_logger lgr;
  auto input = test::os_access_mock::create_test_instance();
  writer::writer_progress prog;
  thread_pool pool(lgr, *input, "worker", 1);
  writer::segmenter_factory sf(lgr, prog);
  writer::scanner_options options;
  writer::scanner s(lgr, pool, sf, *input, options);

  std::ostringstream out;
  writer::filesystem_writer fsw(out, lgr, pool, prog);

  EXPECT_THROW(s.scan(fsw, {}, prog), runtime_error);
}

TEST(file_scanner, failed_category_setup_does_not_hang) {
  test::test_logger lgr;
  auto input = std::make_shared<test::os_access_mock>();
  input->add_dir("/");
  input->add_file("/file.txt", "non-empty file contents");

  writer::writer_progress prog;
  thread_pool pool(lgr, *input, "worker", 1);
  writer::segmenter_factory sf(lgr, prog);
  writer::scanner_options options;
  writer::scanner s(lgr, pool, sf, *input, options);

  std::ostringstream out;
  writer::filesystem_writer fsw(out, lgr, pool, prog);

  // No default compressor: get_compression_constraints() throws after the
  // similarity-data cleanup thread has started, but before any category job
  // can count down the latch. Unwinding must not block in jthread::join().
  writer::scan_request request;
  request.sources.push_back({.path = "/"});
  EXPECT_THROW(s.scan(fsw, request, prog), std::bad_optional_access);
}

TEST(file_path_info, logical_path_is_independent_of_physical_root) {
  fs::path const physical_root{"/source-one"};
  fs::path const physical_file{"/source-two/sub/file.txt"};
  fs::path const logical_file{"/sub/file.txt"};

  writer::file_path_info legacy{physical_root, physical_file};
  writer::file_path_info mapped{physical_root, physical_file, &logical_file};

  EXPECT_EQ(physical_file, mapped.full_path());
  EXPECT_EQ(physical_root, mapped.root_path());
  EXPECT_EQ(fs::path("sub/file.txt"), mapped.relative_path());
  EXPECT_NE(mapped.relative_path(), legacy.relative_path());
}

class logical_path_probe_categorizer
    : public writer::random_access_categorizer {
 public:
  std::span<std::string_view const> categories() const override {
    static constexpr std::array<std::string_view, 1> names{"probe"};
    return names;
  }

  writer::inode_fragments
  categorize(writer::file_path_info const& path, file_view const&,
             writer::category_mapper const&) const override {
    auto const& physical = path.full_path();
    auto const logical = path.relative_path();
    if ((physical == "/first/a.txt" && logical == "a.txt") ||
        (physical == "/second/b.txt" && logical == "b.txt")) {
      ++matched;
    } else {
      ++mismatched;
    }
    return {};
  }

  bool subcategory_less(writer::fragment_category,
                        writer::fragment_category) const override {
    return false;
  }

  std::atomic<unsigned> mutable matched{0};
  std::atomic<unsigned> mutable mismatched{0};
};

TEST(file_scanner, reports_background_scan_errors) {
  struct failing_categorizer final : logical_path_probe_categorizer {
    writer::inode_fragments
    categorize(writer::file_path_info const&, file_view const&,
               writer::category_mapper const&) const override {
      throw std::runtime_error("scan failed");
    }
  };

  test::test_logger lgr;
  auto input = std::make_shared<test::os_access_mock>();
  input->add_dir("/");
  input->add_file("/first", "data");
  input->add_file("/second", "more data");
  writer::scanner_options options;
  options.inode.categorizer_mgr =
      std::make_shared<writer::categorizer_manager>(lgr, "/");
  options.inode.categorizer_mgr->add(std::make_shared<failing_categorizer>());

  EXPECT_THAT([&] { build_dwarfs(lgr, input, "null", {}, options); },
              testing::ThrowsMessage<runtime_error>(
                  testing::HasSubstr("inode scan errors: 2")));
  for (auto const* path : {"first", "second"}) {
    EXPECT_TRUE(std::ranges::any_of(lgr.get_log(), [path](auto const& e) {
      return e.level == logger::ERROR && e.output.contains(path) &&
             e.output.contains("scan failed");
    })) << path;
  }
}

TEST(scanner, stops_on_filesystem_writer_error) {
  // Puts every other file in a second category, so that there are multiple
  // producers.
  struct parity_categorizer final : writer::random_access_categorizer {
    std::span<std::string_view const> categories() const override {
      static constexpr std::array<std::string_view, 1> names{"odd"};
      return names;
    }

    writer::inode_fragments
    categorize(writer::file_path_info const& path, file_view const& mm,
               writer::category_mapper const& mapper) const override {
      writer::inode_fragments frags;
      if (path.full_path().filename().string().back() % 2 != 0) {
        frags.emplace_back(writer::fragment_category(mapper("odd")), mm.size());
      }
      return frags;
    }

    bool subcategory_less(writer::fragment_category,
                          writer::fragment_category) const override {
      return false;
    }
  };

  // Accepts the first few blocks, then fails like a full disk.
  struct failing_buffer final : std::streambuf {
    std::streamsize xsputn(char const*, std::streamsize n) override {
      if (written + n > 16384) {
        return 0;
      }
      written += n;
      return n;
    }

    std::streamsize written{0};
  };

  static constexpr int kNumFiles{64};
  static constexpr unsigned kBlockSizeBits{12};

  test::test_logger lgr;
  auto input = std::make_shared<test::os_access_mock>();
  input->add_dir("/");
  std::mt19937_64 rng{42};
  for (int i = 0; i < kNumFiles; ++i) {
    input->add_file(fmt::format("/file{}", i),
                    test::create_random_string(64 * 1024, rng));
  }

  thread_pool pool(lgr, *input, "worker", 4);
  writer::writer_progress prog;

  writer::segmenter::config const seg_cfg;
  writer::segmenter_factory::config sf_cfg;
  sf_cfg.block_size_bits = kBlockSizeBits;
  sf_cfg.blockhash_window_size.set_default(seg_cfg.blockhash_window_size);
  sf_cfg.window_increment_shift.set_default(seg_cfg.window_increment_shift);
  sf_cfg.max_active_blocks.set_default(seg_cfg.max_active_blocks);
  sf_cfg.bloom_filter_size.set_default(seg_cfg.bloom_filter_size);
  writer::segmenter_factory sf(lgr, prog, sf_cfg);

  writer::scanner_options options;
  options.inode.categorizer_mgr =
      std::make_shared<writer::categorizer_manager>(lgr, "/");
  options.inode.categorizer_mgr->add(std::make_shared<parity_categorizer>());
  writer::scanner s(lgr, pool, sf, *input, options);

  failing_buffer buf;
  std::ostream out(&buf);
  // Keep the queue small, so producers are blocked waiting for the writer.
  writer::filesystem_writer_options fsw_opts;
  fsw_opts.worst_case_block_size = size_t{1} << kBlockSizeBits;
  fsw_opts.max_queue_size = 2 * fsw_opts.worst_case_block_size;
  writer::filesystem_writer fsw(out, lgr, pool, prog, fsw_opts);
  fsw.add_default_compressor(block_compressor("null"));

  writer::scan_request request;
  request.sources.push_back({.path = "/"});

  std::exception_ptr error;
  try {
    s.scan(fsw, request, prog);
  } catch (...) {
    error = std::current_exception();
  }

  ASSERT_TRUE(error);
  EXPECT_THAT([&] { std::rethrow_exception(error); },
              testing::ThrowsMessage<std::system_error>(
                  testing::HasSubstr("failed to write filesystem image")));

  // Nothing else should have gone wrong.
  EXPECT_FALSE(std::ranges::any_of(
      lgr.get_log(), [](auto const& e) { return e.level <= logger::ERROR; }));

  // Producers should stop shortly after the failure.
  EXPECT_LT(prog.get_internal().fragments_written.load(), kNumFiles);
}

TEST(file_scanner, categorizer_scans_before_inode_finalization) {
  test::test_logger lgr;
  auto input = std::make_shared<test::os_access_mock>();
  input->add_dir("/");
  input->add_dir("/first");
  input->add_dir("/second");
  input->add_file("/first/a.txt", "first");
  input->add_file("/second/b.txt", "second");

  writer::scanner_options options;
  options.inode.categorizer_mgr =
      std::make_shared<writer::categorizer_manager>(lgr, "/first");
  auto probe = std::make_shared<logical_path_probe_categorizer>();
  options.inode.categorizer_mgr->add(probe);

  std::vector<writer::scan_source> sources;
  sources.push_back({.path = "/first"});
  sources.push_back({.path = "/second"});
  writer::scan_request request{.sources = std::move(sources)};

  auto image = build_dwarfs(lgr, input, "null", {}, options, {}, nullptr,
                            nullptr, nullptr, nullptr, std::move(request));
  auto mm = test::make_mock_file_view(std::move(image));
  reader::filesystem_v2 fs(lgr, *input, mm);
  EXPECT_TRUE(fs.find("/a.txt"));
  EXPECT_TRUE(fs.find("/b.txt"));
  EXPECT_EQ(2u, probe->matched.load());
  EXPECT_EQ(0u, probe->mismatched.load());
}

TEST(file_scanner, fractional_maximum_timestamp) {
  using namespace std::chrono_literals;
  test::test_logger lgr;
  auto input = std::make_shared<test::os_access_mock>();
  input->add_dir("/", {
                          .atim = {{99, 999999999}},
                          .mtim = {{100, 123456788}},
                          .ctim = {{100, 123456789}},
                      });
  input->add_file(
      "/file", "data",
      {.atim = {{101, 0}}, .mtim = {{100, 123456790}}, .ctim = {{99, 1}}});

  writer::scanner_options opts;
  opts.metadata.keep_all_times = true;
  opts.metadata.time_resolution = 1ns;
  opts.metadata.max_file_timestamp = parsed_timestamp{100s, 123456789ns};

  auto image = build_dwarfs(lgr, input, "null", {}, opts);
  auto mm = test::make_mock_file_view(std::move(image));
  reader::filesystem_v2 fs(lgr, *input, mm);

  auto root = fs.find("/");
  auto file = fs.find("/file");
  ASSERT_TRUE(root);
  ASSERT_TRUE(file);

  auto const rst = fs.getattr(root->inode());
  auto const fst = fs.getattr(file->inode());
  EXPECT_EQ((file_stat::timespec_type{99, 999999999}), rst.atimespec());
  EXPECT_EQ((file_stat::timespec_type{100, 123456788}), rst.mtimespec());
  EXPECT_EQ((file_stat::timespec_type{100, 123456789}), rst.ctimespec());
  EXPECT_EQ((file_stat::timespec_type{100, 123456789}), fst.atimespec());
  EXPECT_EQ((file_stat::timespec_type{100, 123456789}), fst.mtimespec());
  EXPECT_EQ((file_stat::timespec_type{99, 1}), fst.ctimespec());
}

TEST(file_scanner, multiple_sources_merge_and_keep_first) {
  test::test_logger lgr;
  auto input = std::make_shared<test::os_access_mock>();

  input->add_dir("/");
  input->add_dir("/one");
  input->add_dir("/two");
  input->add_dir("/third");
  input->add_dir("/one/shared");
  input->add("/two/shared", {100, 040711, 1, 777, 778, 0, kNoRdev});
  input->add_dir("/third/named");
  input->add_dir("/one/blocked");
  input->add_file("/one/shared/a.txt", "first");
  input->add_file("/one/shared/duplicate.txt", "one");
  input->add_file("/two/shared/b.txt", "second");
  input->add_file("/two/shared/duplicate.txt", "second wins?");
  input->add_file("/two/blocked", "ignored");
  input->add_file("/third/named/child.txt", "child");
  input->add_file("/third/loose.txt", "loose");

  std::vector<writer::scan_source> sources;
  sources.push_back({.path = "/one"});
  sources.push_back({.path = "/two"});
  sources.push_back(
      {.path = "/third/named", .mode = writer::scan_source_mode::entry});
  sources.push_back(
      {.path = "/third/loose.txt", .mode = writer::scan_source_mode::entry});
  writer::scan_request request{.sources = std::move(sources)};

  auto image = build_dwarfs(lgr, input, "null", {}, {}, {}, nullptr, nullptr,
                            nullptr, nullptr, std::move(request));
  auto mm = test::make_mock_file_view(std::move(image));
  reader::filesystem_v2 fs(lgr, *input, mm);

  auto a = fs.find("/shared/a.txt");
  auto b = fs.find("/shared/b.txt");
  auto duplicate = fs.find("/shared/duplicate.txt");
  auto shared = fs.find("/shared");
  auto blocked = fs.find("/blocked");
  ASSERT_TRUE(a);
  ASSERT_TRUE(b);
  ASSERT_TRUE(duplicate);
  ASSERT_TRUE(shared);
  ASSERT_TRUE(blocked);
  EXPECT_EQ(3, fs.getattr(duplicate->inode()).size());
  EXPECT_EQ(0755, fs.getattr(shared->inode()).mode() & 0777);
  EXPECT_EQ(1000, fs.getattr(shared->inode()).uid());
  EXPECT_EQ(posix_file_type::directory, fs.getattr(blocked->inode()).type());
  EXPECT_FALSE(fs.find("/blocked/ignored"));
  EXPECT_TRUE(fs.find("/named/child.txt"));
  EXPECT_TRUE(fs.find("/loose.txt"));
  EXPECT_FALSE(fs.find("/one"));
  EXPECT_FALSE(fs.find("/two"));

  auto const warnings = std::ranges::count_if(
      lgr.get_log(), [](auto const& e) { return e.level == logger::WARN; });
  EXPECT_GE(warnings, 3); // shared, duplicate.txt, blocked
}

TEST(file_scanner, explicit_synthetic_root_metadata) {
  test::test_logger lgr;
  auto input = std::make_shared<test::os_access_mock>();
  input->add_dir("/");
  input->add_dir("/staging");
  input->add_file("/staging/file.txt", "content");

  auto root_stat = input->symlink_info("/staging");
  root_stat.set_mode(posix_file_type::directory | 0700);
  root_stat.set_uid(4242);
  root_stat.set_gid(4243);
  root_stat.set_mtime(1234567);

  std::vector<writer::scan_source> sources;
  sources.push_back(
      {.path = "/staging/file.txt", .mode = writer::scan_source_mode::entry});
  writer::scan_request request{
      .sources = std::move(sources),
      .root_metadata = root_stat,
  };
  auto image = build_dwarfs(lgr, input, "null", {}, {}, {}, nullptr, nullptr,
                            nullptr, nullptr, std::move(request));
  auto mm = test::make_mock_file_view(std::move(image));
  reader::filesystem_v2 fs(lgr, *input, mm);
  auto root = fs.find("/");
  ASSERT_TRUE(root);
  auto st = fs.getattr(root->inode());
  EXPECT_EQ(0700, st.mode() & 0777);
  EXPECT_EQ(4242, st.uid());
  EXPECT_EQ(4243, st.gid());
  EXPECT_EQ(1234567, st.mtime());
  EXPECT_TRUE(fs.find("/file.txt"));
}

TEST(file_scanner, plain_input_entry_reader_is_single_pass) {
  auto os = std::make_shared<test::os_access_mock>();
  test::test_logger lgr;
  os->add_dir("/");
  std::istringstream list{"./file\ndir/\nfile\nfile\n\n"};
  auto reader =
      writer::input_entry_reader_factory::create("plain", lgr, *os, &list, "/");

  // Construction must not consume any input.
  EXPECT_EQ(0, list.tellg());

  auto root = reader->implicit_root();
  ASSERT_TRUE(root);
  EXPECT_EQ(fs::path("."), root->path);
  EXPECT_EQ(fs::path("/"), root->source);
  EXPECT_EQ(std::streampos(0), list.tellg());

  auto first = reader->next();
  ASSERT_TRUE(first);
  EXPECT_EQ(fs::path("file"), first->path);
  ASSERT_TRUE(first->source);
  EXPECT_EQ(fs::path("/file"), *first->source);

  // Only the first entry should have been consumed.
  EXPECT_EQ(std::streampos(7), list.tellg());

  std::vector<fs::path> const expected{"dir", "file", "file"};
  for (auto const& path : expected) {
    auto entry = reader->next();
    ASSERT_TRUE(entry);
    EXPECT_EQ(path, entry->path);
  }

  EXPECT_FALSE(reader->next());
  EXPECT_FALSE(reader->next());
  EXPECT_EQ(1, reader->error_count()); // Empty line is invalid.
}

TEST(file_scanner, plain_input_entry_reader_owns_input_stream) {
  class owned_list_stream final : public input_stream {
   public:
    explicit owned_list_stream(int& destroyed)
        : stream_("first\nsecond\n")
        , destroyed_(destroyed) {}

    ~owned_list_stream() override { ++destroyed_; }

    std::istream& is() override { return stream_; }
    void close() override {}
    void close(std::error_code& ec) override { ec.clear(); }

   private:
    std::istringstream stream_;
    int& destroyed_;
  };

  auto os = std::make_shared<test::os_access_mock>();
  test::test_logger lgr;
  os->add_dir("/");
  int destroyed = 0;
  std::unique_ptr<input_stream> stream =
      std::make_unique<owned_list_stream>(destroyed);
  auto reader = writer::input_entry_reader_factory::create(
      "plain", lgr, *os, std::move(stream), "/");

  EXPECT_EQ(0, destroyed);
  auto root = reader->implicit_root();
  ASSERT_TRUE(root);
  EXPECT_EQ(fs::path("."), root->path);
  auto first = reader->next();
  ASSERT_TRUE(first);
  EXPECT_EQ(fs::path("first"), first->path);
  auto second = reader->next();
  ASSERT_TRUE(second);
  EXPECT_EQ(fs::path("second"), second->path);
  EXPECT_FALSE(reader->next());
  EXPECT_EQ(0, destroyed);

  reader.reset();
  EXPECT_EQ(1, destroyed);
}

TEST(file_scanner, plain_input_entry_reader_rebases_only_root_prefix) {
  auto os = std::make_shared<test::os_access_mock>();
  test::test_logger lgr;
  os->add_dir("/");
  os->add_dir("/real");
  os->add_dir("/real/src");
  os->add_dir("/real/src/subdir");
  os->add_file("/real/src/subdir/file", "file");
  os->add_symlink("/alias", "/real");
  os->add_symlink("/real/src/link", "subdir/file");

  auto const root = os->canonical("/alias/src");
  ASSERT_EQ(fs::path("/real/src"), root);

  std::istringstream list{
      "/alias/src/subdir/file\n"
      "/alias/./src/subdir/../link\n"
      "/real/src/link\n"
      "subdir/file\n"
      "/outside/file\n"
      "subdir/file\n"
      "\n",
  };

  auto reader = writer::input_entry_reader_factory::create("plain", lgr, *os,
                                                           &list, root);

  // The scanner uses the source-backed implicit root if no root is listed.
  auto implicit_root = reader->implicit_root();
  ASSERT_TRUE(implicit_root);
  EXPECT_EQ(fs::path("."), implicit_root->path);
  EXPECT_EQ(root, implicit_root->source);

  std::vector<fs::path> const expected{
      "subdir", "subdir/file", "link", "link", "subdir/file", "subdir/file",
  };

  for (auto const& path : expected) {
    auto entry = reader->next();
    ASSERT_TRUE(entry);
    EXPECT_EQ(path, entry->path);
  }

  EXPECT_FALSE(reader->next());
  EXPECT_EQ(2, reader->error_count()); // Outside root and empty line.
}

TEST(file_scanner, input_list_interleaved_and_chained_hardlinks) {
  class vector_reader final : public writer::input_entry_reader {
   public:
    explicit vector_reader(std::vector<writer::input_entry> entries)
        : entries_{std::move(entries)} {}

    std::optional<writer::input_entry> next() override {
      if (index_ == entries_.size()) {
        return std::nullopt;
      }
      return entries_[index_++];
    }

    std::optional<writer::input_entry> implicit_root() const override {
      return std::nullopt;
    }

    std::size_t error_count() const noexcept override { return 0; }

   private:
    std::vector<writer::input_entry> entries_;
    std::size_t index_{0};
  };

  for (bool const dedupe : {true, false}) {
    SCOPED_TRACE(dedupe);

    test::test_logger lgr;
    auto os = std::make_shared<test::os_access_mock>();
    os->add_dir("/");
    os->add_dir("/staging");
    os->add_file("/staging/a", "alpha contents");
    os->add_file("/staging/b", "beta contents");
    os->add_file("/staging/c", "gamma contents",
                 {
                     .atim = file_stat::timespec_type{101, 1001},
                     .mtim = file_stat::timespec_type{102, 2002},
                     .ctim = file_stat::timespec_type{103, 3003},
                 });

    using spec = writer::input_entry_spec;
    spec file_a{
        .content = spec::file{"/staging/a", {}},
        .attributes = {.permissions = 0640, .uid = 123, .gid = 456},
    };
    spec file_b{
        .content = spec::file{"/staging/b", {}},
        .attributes = {.permissions = 0640, .uid = 123, .gid = 456},
    };
    spec file_c{
        .content = spec::file{"/staging/c", {}},
        .attributes = {.mtime = file_stat::timespec_type{777, 123456789}},
    };
    spec dir_spec{
        .content = spec::directory{},
        .attributes =
            {
                .permissions = 0755,
                .atime = file_stat::timespec_type{111, 1111},
                .ctime = file_stat::timespec_type{333, 3333},
            },
    };
    spec symlink_spec{
        .content = spec::symlink{"a"},
        .attributes = {.permissions = 0777},
    };
    spec device_spec{
        .content = spec::device{posix_file_type::character, 1, 3},
        .attributes = {.permissions = 0644},
    };
    spec fifo_spec{
        .content = spec::special{posix_file_type::fifo},
        .attributes = {.permissions = 0644},
    };
    spec socket_spec{
        .content = spec::special{posix_file_type::socket},
        .attributes = {.permissions = 0644},
    };

    auto alias = [](fs::path path, fs::path target) {
      return writer::input_entry{
          std::move(path), std::nullopt,
          spec{.content = spec::hardlink{std::move(target)}}};
    };

    std::vector<writer::input_entry> entries{
        {".", std::nullopt,
         spec{
             .content = spec::directory{},
             .attributes = {.mtime = file_stat::timespec_type{5151, 51515}},
         }},
        {"a", std::nullopt, file_a},
        {"b", std::nullopt, file_b},
        {"c", std::nullopt, file_c},
        {"nested", std::nullopt, dir_spec},
        alias("a-link", "a"),
        alias("b-link", "b"),
        alias("a-chain", "a-link"),
        alias("nested/a-link", "a-chain"),
        {"sym", std::nullopt, symlink_spec},
        {"dev", std::nullopt, device_spec},
        {"fifo", std::nullopt, fifo_spec},
        {"socket", std::nullopt, socket_spec},
    };

    writer::scan_request request;
    request.sources.push_back({
        .path = "/staging",
        .input_entries = std::make_unique<vector_reader>(std::move(entries)),
        .synthetic_time = parsed_timestamp{std::chrono::seconds{4242},
                                           std::chrono::nanoseconds{123456789}},
    });

    writer::scanner_options opts;
    opts.hash_files = dedupe;
    opts.with_devices = true;
    opts.with_specials = true;
    opts.metadata.chmod_specifiers = "g=u,u=o";
    opts.metadata.keep_all_times = true;
    opts.metadata.time_resolution = std::chrono::nanoseconds(1);
    writer::writer_progress prog;
    auto image = build_dwarfs(lgr, os, "null", {}, opts, {}, &prog, nullptr,
                              nullptr, nullptr, std::move(request));
    EXPECT_EQ(0, prog.errors());
    EXPECT_EQ(2, prog.get_internal().dirs_found.load()); // Root + nested

    auto mm = test::make_mock_file_view(std::move(image));
    reader::filesystem_v2 fs(lgr, *os, mm);

    auto a = fs.find("/a");
    auto b = fs.find("/b");
    auto c = fs.find("/c");
    ASSERT_TRUE(a);
    ASSERT_TRUE(b);
    ASSERT_TRUE(c);
    auto const a_ino = a->inode().inode_num();
    auto const b_ino = b->inode().inode_num();
    EXPECT_NE(a_ino, b_ino);
    for (auto const& name : {"/a-link", "/a-chain", "/nested/a-link"}) {
      auto link = fs.find(name);
      ASSERT_TRUE(link) << name;
      EXPECT_EQ(a_ino, link->inode().inode_num());
      EXPECT_EQ("alpha contents", fs.read_string(fs.open(link->inode())));
    }
    auto b_link = fs.find("/b-link");
    ASSERT_TRUE(b_link);
    EXPECT_EQ(b_ino, b_link->inode().inode_num());
    EXPECT_EQ(4, fs.getattr(a->inode()).nlink());
    EXPECT_EQ(2, fs.getattr(b->inode()).nlink());
    EXPECT_EQ(1, fs.getattr(c->inode()).nlink());
    auto const st = fs.getattr(a->inode());
    EXPECT_EQ(0060, st.mode() & 07777);
    EXPECT_EQ(123, st.uid());
    EXPECT_EQ(456, st.gid());

    auto const cst = fs.getattr(c->inode());
    EXPECT_EQ(0464, cst.mode() & 07777);
    EXPECT_EQ(1000, cst.uid());
    EXPECT_EQ(100, cst.gid());
    EXPECT_EQ((file_stat::timespec_type{101, 1001}), cst.atimespec());
    EXPECT_EQ((file_stat::timespec_type{777, 123456789}), cst.mtimespec());
    EXPECT_EQ((file_stat::timespec_type{103, 3003}), cst.ctimespec());

    auto root = fs.find("/");
    ASSERT_TRUE(root);
    auto const root_st = fs.getattr(root->inode());
    EXPECT_EQ((file_stat::timespec_type{4242, 123456789}), root_st.atimespec());
    EXPECT_EQ((file_stat::timespec_type{5151, 51515}), root_st.mtimespec());
    EXPECT_EQ((file_stat::timespec_type{4242, 123456789}), root_st.ctimespec());

    auto nested = fs.find("/nested");
    ASSERT_TRUE(nested);
    auto const nested_st = fs.getattr(nested->inode());
    EXPECT_EQ((file_stat::timespec_type{111, 1111}), nested_st.atimespec());
    EXPECT_EQ((file_stat::timespec_type{4242, 123456789}),
              nested_st.mtimespec());
    EXPECT_EQ((file_stat::timespec_type{333, 3333}), nested_st.ctimespec());

    auto sym = fs.find("/sym");
    ASSERT_TRUE(sym);
    EXPECT_EQ("a", fs.readlink(sym->inode()));

    auto dev = fs.find("/dev");

    ASSERT_TRUE(dev);
    std::error_code ec;
    EXPECT_EQ(device_number(fs.getattr(dev->inode()).rdev(), ec),
              device_number(1, 3));
    EXPECT_FALSE(ec);
  }
}

TEST(file_scanner, input_list) {
  test::test_logger lgr;

  auto bmcfg = writer::segmenter::config();
  auto opts = writer::scanner_options();

  writer::fragment_order_options order_opts;
  opts.inode.fragment_order.set_default(order_opts);

  auto input = test::os_access_mock::create_test_instance();

  std::istringstream input_list{"/somedir/ipsum.py\n/foo.pl\n"};

  auto fsimage = build_dwarfs(lgr, input, "null", bmcfg, opts, {}, nullptr,
                              nullptr, &input_list);

  auto mm = test::make_mock_file_view(std::move(fsimage));

  reader::filesystem_v2 fs(lgr, *input, mm);

  std::unordered_set<std::string> got;

  fs.walk([&got](reader::dir_entry_view e) { got.emplace(e.unix_path()); });

  std::unordered_set<std::string> expected{
      "",
      "somedir",
      "somedir/ipsum.py",
      "foo.pl",
  };

  EXPECT_EQ(expected, got);
}

TEST(filesystem, uid_gid_32bit) {
  test::test_logger lgr;

  auto input = std::make_shared<test::os_access_mock>();

  input->add("", {1, 040755, 1, 0, 0, 10, kNoRdev, 0, 0, 0});
  input->add("foo16.txt", {2, 0100755, 1, 60000, 65535, 5, kNoRdev, 0, 0, 0},
             "hello");
  input->add("foo32.txt",
             {3, 0100755, 1, 65536, 4294967295, 5, kNoRdev, 0, 0, 0}, "world");

  auto fsimage = build_dwarfs(lgr, input, "null");

  auto mm = test::make_mock_file_view(std::move(fsimage));

  reader::filesystem_v2 fs(lgr, *input, mm);

  auto dev16 = fs.find("/foo16.txt");
  auto dev32 = fs.find("/foo32.txt");

  ASSERT_TRUE(dev16);
  ASSERT_TRUE(dev32);

  auto st16 = fs.getattr(dev16->inode());
  auto st32 = fs.getattr(dev32->inode());

  EXPECT_EQ(60000, st16.uid());
  EXPECT_EQ(65535, st16.gid());
  EXPECT_EQ(65536, st32.uid());
  EXPECT_EQ(4294967295, st32.gid());
}

TEST(filesystem, uid_gid_count) {
  DWARFS_SLOW_TEST();

  test::test_logger lgr;

  auto input = std::make_shared<test::os_access_mock>();

  input->add("", {1, 040755, 1, 0, 0, 0, kNoRdev, 0, 0, 0});

  for (uint32_t i = 0; i < 70000; ++i) {
    input->add(fmt::format("foo{:05d}.txt", i),
               {2 + i, 0100644, 1, 50000 + i, 250000 + i, 10, kNoRdev, 0, 0, 0},
               fmt::format("hello{:05d}", i));
  }

  auto fsimage = build_dwarfs(lgr, input, "null");

  auto mm = test::make_mock_file_view(std::move(fsimage));

  reader::filesystem_v2 fs(lgr, *input, mm);

  auto dev00000 = fs.find("/foo00000.txt");
  auto dev50000 = fs.find("/foo50000.txt");
  auto dev69999 = fs.find("/foo69999.txt");

  ASSERT_TRUE(dev00000);
  ASSERT_TRUE(dev50000);
  ASSERT_TRUE(dev69999);

  auto st00000 = fs.getattr(dev00000->inode());
  auto st50000 = fs.getattr(dev50000->inode());
  auto st69999 = fs.getattr(dev69999->inode());

  EXPECT_EQ(50000, st00000.uid());
  EXPECT_EQ(250000, st00000.gid());
  EXPECT_EQ(100000, st50000.uid());
  EXPECT_EQ(300000, st50000.gid());
  EXPECT_EQ(119999, st69999.uid());
  EXPECT_EQ(319999, st69999.gid());
}

TEST(filesystem, uid_gid_override) {
  test::test_logger lgr;

  auto input = std::make_shared<test::os_access_mock>();

  input->add("", {1, 040755, 1, 0, 0, 10, kNoRdev, 0, 0, 0});
  input->add("foo16.txt", {2, 0100755, 1, 60000, 65535, 5, kNoRdev, 0, 0, 0},
             "hello");
  input->add("foo32.txt",
             {3, 0100755, 1, 65536, 4294967295, 5, kNoRdev, 0, 0, 0}, "world");

  auto fsimage = build_dwarfs(lgr, input, "null");

  auto mm = test::make_mock_file_view(std::move(fsimage));

  {
    reader::filesystem_options opts{.metadata = {
                                        .fs_uid = 99999,
                                        .fs_gid = 80000,
                                    }};

    reader::filesystem_v2 fs(lgr, *input, mm, opts);

    auto dev16 = fs.find("/foo16.txt");
    auto dev32 = fs.find("/foo32.txt");

    ASSERT_TRUE(dev16);
    ASSERT_TRUE(dev32);

    auto st16 = fs.getattr(dev16->inode());
    auto st32 = fs.getattr(dev32->inode());

    EXPECT_EQ(99999, st16.uid());
    EXPECT_EQ(80000, st16.gid());
    EXPECT_EQ(99999, st32.uid());
    EXPECT_EQ(80000, st32.gid());
  }

  {
    reader::filesystem_v2 fs(lgr, *input, mm);

    auto dev16 = fs.find("/foo16.txt");
    auto dev32 = fs.find("/foo32.txt");

    ASSERT_TRUE(dev16);
    ASSERT_TRUE(dev32);

    auto st16 = fs.getattr(dev16->inode());
    auto st32 = fs.getattr(dev32->inode());

    EXPECT_EQ(60000, st16.uid());
    EXPECT_EQ(65535, st16.gid());
    EXPECT_EQ(65536, st32.uid());
    EXPECT_EQ(4294967295, st32.gid());
  }
}

TEST(section_index_regression, github183) {
  static constexpr uint64_t section_offset_mask{(UINT64_C(1) << 48) - 1};

  test::test_logger lgr;
  writer::segmenter::config cfg{
      .block_size_bits = 10,
  };
  auto input = test::os_access_mock::create_test_instance();

  auto fsimage = build_dwarfs(lgr, input, "null", cfg);

  std::vector<uint64_t> index;

  {
    uint64le_t index_pos_le;

    ::memcpy(&index_pos_le,
             fsimage.data() + (fsimage.size() - sizeof(uint64_t)),
             sizeof(uint64_t));

    uint64_t index_pos = index_pos_le.load();

    ASSERT_EQ((index_pos >> 48),
              static_cast<uint16_t>(section_type::SECTION_INDEX));
    index_pos &= section_offset_mask;

    ASSERT_LT(index_pos, fsimage.size());

    auto mm = test::make_mock_file_view(fsimage);
    auto section = internal::fs_section(mm, index_pos, mm.size(), 2);

    EXPECT_TRUE(section.check_fast_mm(mm));

    auto const num_entries{section.length() / sizeof(uint64_t)};
    std::vector<uint64le_t> tmp(num_entries);
    auto const segment = section.segment(mm);
    auto const data = section.data(segment);
    ::memcpy(tmp.data(), data.data(), data.size());
    index.resize(num_entries);
    std::ranges::transform(tmp, begin(index),
                           [](auto const& v) { return v.load(); });
  }

  ASSERT_GT(index.size(), 10);

  auto is_block = [](auto v) {
    return v >> 48 == static_cast<uint16_t>(section_type::BLOCK);
  };
  auto const first_block = std::ranges::find_if(index, is_block);
  auto const first_non_block =
      std::ranges::find_if_not(first_block, end(index), is_block);

  ASSERT_NE(first_block, end(index));
  ASSERT_NE(first_non_block, end(index));

  // maybe a superblock
  EXPECT_LE(std::distance(begin(index), first_block), 1);
  // metadata, schema, history, padding, index
  EXPECT_LE(std::distance(first_non_block, end(index)), 5);
  // there should be a decent amount of blocks in the middle
  EXPECT_GT(std::distance(first_block, first_non_block), 100);

  auto const first_block_start = (*first_block) & section_offset_mask;
  auto const last_block_end = (*first_non_block) & section_offset_mask;

  auto fsimage2 = fsimage;

  ::memset(fsimage2.data() + first_block_start + 8, 0xff,
           last_block_end - (first_block_start + 8));

  auto mm = test::make_mock_file_view(fsimage2);

  for (auto const init_mode : {
           reader::block_cache_init_mode::CALLER,
           reader::block_cache_init_mode::WORKER,
       }) {
    SCOPED_TRACE(init_mode == reader::block_cache_init_mode::CALLER ? "CALLER"
                                                                    : "WORKER");

    reader::filesystem_v2 fs;

    ASSERT_NO_THROW(
        fs = reader::filesystem_v2(
            lgr, *input, mm, {.block_cache = {.block_init_mode = init_mode}}));
    EXPECT_NO_THROW(fs.walk([](auto) {}));

    auto dev = fs.find("/foo.pl");
    ASSERT_TRUE(dev);
    auto iv = dev->inode();

    auto st = fs.getattr(iv);

    int inode{-1};

    EXPECT_NO_THROW(inode = fs.open(iv));

    std::error_code ec;
    std::vector<char> buf(st.size());
    auto rv = fs.read(inode, &buf[0], st.size(), ec);

    EXPECT_TRUE(ec);
    EXPECT_EQ(rv, 0);
    EXPECT_EQ(ec.value(), EIO);

    std::stringstream idss;
    EXPECT_THROW(reader::filesystem_v2::identify(lgr, *input, mm, idss, 3),
                 dwarfs::runtime_error);
  }
}

TEST(filesystem, find_by_path) {
  test::test_logger lgr;
  auto input = test::os_access_mock::create_test_instance();
  auto fsimage = build_dwarfs(lgr, input, "null");
  auto mm = test::make_mock_file_view(std::move(fsimage));

  reader::filesystem_v2 fs(lgr, *input, mm);

  std::vector<std::string> paths;
  fs.walk([&](auto e) { paths.emplace_back(e.unix_path()); });

  EXPECT_GT(paths.size(), 10);

  for (auto const& p : paths) {
    auto dev = fs.find(p);
    ASSERT_TRUE(dev) << p;
    EXPECT_FALSE(fs.find(dev->inode().inode_num(), "desktop.ini")) << p;
    EXPECT_FALSE(fs.find(p + "/desktop.ini")) << p;
  }
}

TEST(file_scanner, file_start_hash) {
  test::test_logger lgr;

  auto input = std::make_shared<test::os_access_mock>();
  static constexpr size_t const kSize{1 << 20};

  input->add("", {1, 040755, 1, 0, 0, 10, kNoRdev, 0, 0, 0});
  input->add("hardlink1", {42, 0100755, 2, 1000, 100, kSize, kNoRdev, 0, 0, 0},
             [] { return test::loremipsum(kSize); });
  input->add("hardlink2", {42, 0100755, 2, 1000, 100, kSize, kNoRdev, 0, 0, 0});

  auto fsimage = build_dwarfs(lgr, input, "null");

  auto mm = test::make_mock_file_view(std::move(fsimage));

  reader::filesystem_v2 fs(lgr, *input, mm);

  auto link1 = fs.find("/hardlink1");
  auto link2 = fs.find("/hardlink2");

  ASSERT_TRUE(link1);
  ASSERT_TRUE(link2);

  auto st1 = fs.getattr(link1->inode());
  auto st2 = fs.getattr(link2->inode());

  EXPECT_EQ(st1.ino(), st2.ino());
  EXPECT_EQ(st1.nlink(), 2);
  EXPECT_EQ(st2.nlink(), 2);
}

TEST(filesystem, root_access_github204) {
  test::test_logger lgr;

  auto input = std::make_shared<test::os_access_mock>();
  input->add("", {1, 040755, 1, 1000, 100, 10, kNoRdev, 0, 0, 0});
  input->add("other", {2, 040755, 1, 1000, 100, 10, kNoRdev, 0, 0, 0});
  input->add("group", {3, 040750, 1, 1000, 100, 10, kNoRdev, 0, 0, 0});
  input->add("user", {4, 040700, 1, 1000, 100, 10, kNoRdev, 0, 0, 0});
  input->add("other/file", {5, 0100644, 1, 1000, 100, 5, kNoRdev, 0, 0, 0},
             "other");
  input->add("group/file", {6, 0100640, 1, 1000, 100, 5, kNoRdev, 0, 0, 0},
             "group");
  input->add("user/file", {7, 0100600, 1, 1000, 100, 4, kNoRdev, 0, 0, 0},
             "user");

  auto fsimage = build_dwarfs(lgr, input, "null");

  auto mm = test::make_mock_file_view(std::move(fsimage));

  reader::filesystem_v2 fs(lgr, *input, mm);

  auto other = fs.find("/other");
  auto group = fs.find("/group");
  auto user = fs.find("/user");

  ASSERT_TRUE(other);
  ASSERT_TRUE(group);
  ASSERT_TRUE(user);

  auto iv_other = other->inode();
  auto iv_group = group->inode();
  auto iv_user = user->inode();

#ifdef _WIN32
  static constexpr int const x_ok{1};
#else
  static constexpr int const x_ok{X_OK};
#endif

  EXPECT_TRUE(fs.access(iv_other, R_OK, 1000, 100));
  EXPECT_TRUE(fs.access(iv_group, R_OK, 1000, 100));
  EXPECT_TRUE(fs.access(iv_user, R_OK, 1000, 100));

  EXPECT_TRUE(fs.access(iv_other, W_OK, 1000, 100));
  EXPECT_TRUE(fs.access(iv_group, W_OK, 1000, 100));
  EXPECT_TRUE(fs.access(iv_user, W_OK, 1000, 100));

  EXPECT_TRUE(fs.access(iv_other, x_ok, 1000, 100));
  EXPECT_TRUE(fs.access(iv_group, x_ok, 1000, 100));
  EXPECT_TRUE(fs.access(iv_user, x_ok, 1000, 100));

  EXPECT_TRUE(fs.access(iv_other, R_OK, 1000, 0));
  EXPECT_TRUE(fs.access(iv_group, R_OK, 1000, 0));
  EXPECT_TRUE(fs.access(iv_user, R_OK, 1000, 0));

  EXPECT_TRUE(fs.access(iv_other, W_OK, 1000, 0));
  EXPECT_TRUE(fs.access(iv_group, W_OK, 1000, 0));
  EXPECT_TRUE(fs.access(iv_user, W_OK, 1000, 0));

  EXPECT_TRUE(fs.access(iv_other, x_ok, 1000, 0));
  EXPECT_TRUE(fs.access(iv_group, x_ok, 1000, 0));
  EXPECT_TRUE(fs.access(iv_user, x_ok, 1000, 0));

  EXPECT_TRUE(fs.access(iv_other, R_OK, 2000, 100));
  EXPECT_TRUE(fs.access(iv_group, R_OK, 2000, 100));
  EXPECT_FALSE(fs.access(iv_user, R_OK, 2000, 100));

  EXPECT_FALSE(fs.access(iv_other, W_OK, 2000, 100));
  EXPECT_FALSE(fs.access(iv_group, W_OK, 2000, 100));
  EXPECT_FALSE(fs.access(iv_user, W_OK, 2000, 100));

  EXPECT_TRUE(fs.access(iv_other, x_ok, 2000, 100));
  EXPECT_TRUE(fs.access(iv_group, x_ok, 2000, 100));
  EXPECT_FALSE(fs.access(iv_user, x_ok, 2000, 100));

  EXPECT_TRUE(fs.access(iv_other, R_OK, 2000, 200));
  EXPECT_FALSE(fs.access(iv_group, R_OK, 2000, 200));
  EXPECT_FALSE(fs.access(iv_user, R_OK, 2000, 200));

  EXPECT_FALSE(fs.access(iv_other, W_OK, 2000, 200));
  EXPECT_FALSE(fs.access(iv_group, W_OK, 2000, 200));
  EXPECT_FALSE(fs.access(iv_user, W_OK, 2000, 200));

  EXPECT_TRUE(fs.access(iv_other, x_ok, 2000, 200));
  EXPECT_FALSE(fs.access(iv_group, x_ok, 2000, 200));
  EXPECT_FALSE(fs.access(iv_user, x_ok, 2000, 200));

  EXPECT_TRUE(fs.access(iv_other, R_OK, 0, 0));
  EXPECT_TRUE(fs.access(iv_group, R_OK, 0, 0));
  EXPECT_TRUE(fs.access(iv_user, R_OK, 0, 0));

  EXPECT_TRUE(fs.access(iv_other, W_OK, 0, 0));
  EXPECT_TRUE(fs.access(iv_group, W_OK, 0, 0));
  EXPECT_TRUE(fs.access(iv_user, W_OK, 0, 0));

  EXPECT_TRUE(fs.access(iv_other, x_ok, 0, 0));
  EXPECT_TRUE(fs.access(iv_group, x_ok, 0, 0));
  EXPECT_TRUE(fs.access(iv_user, x_ok, 0, 0));

  other = fs.find("/other/file");
  group = fs.find("/group/file");
  user = fs.find("/user/file");

  ASSERT_TRUE(other);
  ASSERT_TRUE(group);
  ASSERT_TRUE(user);

  iv_other = other->inode();
  iv_group = group->inode();
  iv_user = user->inode();

  EXPECT_TRUE(fs.access(iv_other, R_OK, 1000, 100));
  EXPECT_TRUE(fs.access(iv_group, R_OK, 1000, 100));
  EXPECT_TRUE(fs.access(iv_user, R_OK, 1000, 100));

  EXPECT_TRUE(fs.access(iv_other, W_OK, 1000, 100));
  EXPECT_TRUE(fs.access(iv_group, W_OK, 1000, 100));
  EXPECT_TRUE(fs.access(iv_user, W_OK, 1000, 100));

  EXPECT_FALSE(fs.access(iv_other, x_ok, 1000, 100));
  EXPECT_FALSE(fs.access(iv_group, x_ok, 1000, 100));
  EXPECT_FALSE(fs.access(iv_user, x_ok, 1000, 100));

  EXPECT_TRUE(fs.access(iv_other, R_OK, 1000, 0));
  EXPECT_TRUE(fs.access(iv_group, R_OK, 1000, 0));
  EXPECT_TRUE(fs.access(iv_user, R_OK, 1000, 0));

  EXPECT_TRUE(fs.access(iv_other, W_OK, 1000, 0));
  EXPECT_TRUE(fs.access(iv_group, W_OK, 1000, 0));
  EXPECT_TRUE(fs.access(iv_user, W_OK, 1000, 0));

  EXPECT_FALSE(fs.access(iv_other, x_ok, 1000, 0));
  EXPECT_FALSE(fs.access(iv_group, x_ok, 1000, 0));
  EXPECT_FALSE(fs.access(iv_user, x_ok, 1000, 0));

  EXPECT_TRUE(fs.access(iv_other, R_OK, 2000, 100));
  EXPECT_TRUE(fs.access(iv_group, R_OK, 2000, 100));
  EXPECT_FALSE(fs.access(iv_user, R_OK, 2000, 100));

  EXPECT_FALSE(fs.access(iv_other, W_OK, 2000, 100));
  EXPECT_FALSE(fs.access(iv_group, W_OK, 2000, 100));
  EXPECT_FALSE(fs.access(iv_user, W_OK, 2000, 100));

  EXPECT_FALSE(fs.access(iv_other, x_ok, 2000, 100));
  EXPECT_FALSE(fs.access(iv_group, x_ok, 2000, 100));
  EXPECT_FALSE(fs.access(iv_user, x_ok, 2000, 100));

  EXPECT_TRUE(fs.access(iv_other, R_OK, 2000, 200));
  EXPECT_FALSE(fs.access(iv_group, R_OK, 2000, 200));
  EXPECT_FALSE(fs.access(iv_user, R_OK, 2000, 200));

  EXPECT_FALSE(fs.access(iv_other, W_OK, 2000, 200));
  EXPECT_FALSE(fs.access(iv_group, W_OK, 2000, 200));
  EXPECT_FALSE(fs.access(iv_user, W_OK, 2000, 200));

  EXPECT_FALSE(fs.access(iv_other, x_ok, 2000, 200));
  EXPECT_FALSE(fs.access(iv_group, x_ok, 2000, 200));
  EXPECT_FALSE(fs.access(iv_user, x_ok, 2000, 200));

  EXPECT_TRUE(fs.access(iv_other, R_OK, 0, 0));
  EXPECT_TRUE(fs.access(iv_group, R_OK, 0, 0));
  EXPECT_TRUE(fs.access(iv_user, R_OK, 0, 0));

  EXPECT_TRUE(fs.access(iv_other, W_OK, 0, 0));
  EXPECT_TRUE(fs.access(iv_group, W_OK, 0, 0));
  EXPECT_TRUE(fs.access(iv_user, W_OK, 0, 0));

  EXPECT_FALSE(fs.access(iv_other, x_ok, 0, 0));
  EXPECT_FALSE(fs.access(iv_group, x_ok, 0, 0));
  EXPECT_FALSE(fs.access(iv_user, x_ok, 0, 0));
}

TEST(filesystem, read) {
  test::test_logger lgr;
  std::independent_bits_engine<std::mt19937_64,
                               std::numeric_limits<uint8_t>::digits, uint16_t>
      rng;

  std::string contents;
  contents.resize(76543);
  std::ranges::generate(contents, std::ref(rng));

  auto input = std::make_shared<test::os_access_mock>();

  input->add_dir("");
  input->add_file("random", contents);

  auto fsimage = build_dwarfs(lgr, input, "null", {.block_size_bits = 8});

  auto mm = test::make_mock_file_view(std::move(fsimage));

  reader::filesystem_v2 fs(lgr, *input, mm,
                           {.inode_reader = {.readahead = 64}});

  auto dev = fs.find("/random");
  EXPECT_TRUE(dev);

  auto fh = fs.open(dev->inode());
  uint32_t fh_invalid = 66666;

  std::error_code ec;
  std::vector<char> tmp(contents.size());
  reader::iovec_read_buf iov;
  std::string_view cview(contents);

  auto iov_to_str = [](reader::iovec_read_buf const& iov) {
    std::string result;
    for (auto const& i : iov.buf) {
      result.append(reinterpret_cast<char const*>(i.iov_base), i.iov_len);
    }
    return result;
  };

  auto fut_to_str = [](std::vector<std::future<reader::block_range>>&& futs) {
    std::string result;
    for (auto& f : futs) {
      auto br = f.get();
      result.append(reinterpret_cast<char const*>(br.data()), br.size());
    }
    return result;
  };

  // --- read_string ---

  EXPECT_EQ(fs.read_string(fh), cview);
  EXPECT_EQ(fs.read_string(fh, ec), cview);
  EXPECT_FALSE(ec);

  EXPECT_THROW(fs.read_string(fh_invalid), std::system_error);
  fs.read_string(fh_invalid, ec);
  EXPECT_TRUE(ec);
  EXPECT_EQ(ec.value(), EINVAL);

  // --- read ---

  std::ranges::fill(tmp, 0);
  EXPECT_EQ(fs.read(fh, tmp.data(), tmp.size()), cview.size());
  EXPECT_EQ(std::string_view(tmp.data(), tmp.size()), cview);

  std::ranges::fill(tmp, 0);
  EXPECT_EQ(fs.read(fh, tmp.data(), tmp.size(), ec), cview.size());
  EXPECT_EQ(std::string_view(tmp.data(), tmp.size()), cview);
  EXPECT_FALSE(ec);

  EXPECT_THROW(fs.read(fh_invalid, tmp.data(), tmp.size()), std::system_error);
  fs.read(fh_invalid, tmp.data(), tmp.size(), ec);
  EXPECT_TRUE(ec);
  EXPECT_EQ(ec.value(), EINVAL);

  // --- readv ---

  iov.clear();
  EXPECT_EQ(fs.readv(fh, iov), cview.size());
  EXPECT_EQ(iov_to_str(iov), cview);

  iov.clear();
  EXPECT_EQ(fs.readv(fh, iov, ec), cview.size());
  EXPECT_EQ(iov_to_str(iov), cview);
  EXPECT_FALSE(ec);

  EXPECT_THROW(fs.readv(fh_invalid, iov), std::system_error);
  fs.readv(fh_invalid, iov, ec);
  EXPECT_TRUE(ec);
  EXPECT_EQ(ec.value(), EINVAL);

  // --- readv (async) ---

  EXPECT_EQ(fut_to_str(fs.readv(fh)), cview);

  EXPECT_EQ(fut_to_str(fs.readv(fh, ec)), cview);
  EXPECT_FALSE(ec);

  EXPECT_THROW(fs.readv(fh_invalid), std::system_error);
  fs.readv(fh_invalid, ec);
  EXPECT_TRUE(ec);
  EXPECT_EQ(ec.value(), EINVAL);

  for (size_t size : {0, 1, 2, 3, 512, 555, 33333}) {
    // --- read_string ---

    EXPECT_EQ(fs.read_string(fh, size), cview.substr(0, size)) << size;
    EXPECT_EQ(fs.read_string(fh, size, ec), cview.substr(0, size)) << size;
    EXPECT_FALSE(ec) << size;

    EXPECT_THROW(fs.read_string(fh_invalid, size), std::system_error) << size;
    fs.read_string(fh_invalid, size, ec);
    EXPECT_TRUE(ec) << size;
    EXPECT_EQ(ec.value(), EINVAL) << size;

    // --- read ---

    tmp.resize(size);
    std::ranges::fill(tmp, 0);
    EXPECT_EQ(fs.read(fh, tmp.data(), tmp.size()), size) << size;
    EXPECT_EQ(std::string_view(tmp.data(), tmp.size()), cview.substr(0, size))
        << size;

    std::ranges::fill(tmp, 0);
    EXPECT_EQ(fs.read(fh, tmp.data(), tmp.size(), ec), size) << size;
    EXPECT_EQ(std::string_view(tmp.data(), tmp.size()), cview.substr(0, size))
        << size;
    EXPECT_FALSE(ec) << size;

    EXPECT_THROW(fs.read(fh_invalid, tmp.data(), tmp.size()), std::system_error)
        << size;
    fs.read(fh_invalid, tmp.data(), tmp.size(), ec);
    EXPECT_TRUE(ec) << size;
    EXPECT_EQ(ec.value(), EINVAL) << size;

    // --- readv ---

    iov.clear();
    EXPECT_EQ(fs.readv(fh, iov, size), size) << size;
    EXPECT_EQ(iov_to_str(iov), cview.substr(0, size)) << size;

    iov.clear();
    EXPECT_EQ(fs.readv(fh, iov, size, ec), size) << size;
    EXPECT_EQ(iov_to_str(iov), cview.substr(0, size)) << size;
    EXPECT_FALSE(ec) << size;

    EXPECT_THROW(fs.readv(fh_invalid, iov, size), std::system_error) << size;
    fs.readv(fh_invalid, iov, size, ec);
    EXPECT_TRUE(ec) << size;
    EXPECT_EQ(ec.value(), EINVAL) << size;

    // --- readv (async) ---

    EXPECT_EQ(fut_to_str(fs.readv(fh, size)), cview.substr(0, size)) << size;

    EXPECT_EQ(fut_to_str(fs.readv(fh, size, ec)), cview.substr(0, size))
        << size;
    EXPECT_FALSE(ec) << size;

    EXPECT_THROW(fs.readv(fh_invalid, size), std::system_error) << size;
    fs.readv(fh_invalid, size, ec);
    EXPECT_TRUE(ec) << size;
    EXPECT_EQ(ec.value(), EINVAL) << size;

    for (file_off_t off : {0, 1, 2, 3, 255, 256, 257, 33333}) {
      // --- read_string ---

      EXPECT_EQ(fs.read_string(fh, size, off), cview.substr(off, size))
          << size << ":" << off;
      EXPECT_EQ(fs.read_string(fh, size, off, ec), cview.substr(off, size))
          << size << ":" << off;
      EXPECT_FALSE(ec) << size << ":" << off;

      EXPECT_THROW(fs.read_string(fh_invalid, size, off), std::system_error)
          << size << ":" << off;
      fs.read_string(fh_invalid, size, off, ec);
      EXPECT_TRUE(ec) << size << ":" << off;
      EXPECT_EQ(ec.value(), EINVAL) << size << ":" << off;

      // --- read ---

      std::ranges::fill(tmp, 0);
      EXPECT_EQ(fs.read(fh, tmp.data(), tmp.size(), off), size)
          << size << ":" << off;
      EXPECT_EQ(std::string_view(tmp.data(), tmp.size()),
                cview.substr(off, size))
          << size << ":" << off;

      std::ranges::fill(tmp, 0);
      EXPECT_EQ(fs.read(fh, tmp.data(), tmp.size(), off, ec), size)
          << size << ":" << off;
      EXPECT_EQ(std::string_view(tmp.data(), tmp.size()),
                cview.substr(off, size))
          << size << ":" << off;
      EXPECT_FALSE(ec) << size << ":" << off;

      EXPECT_THROW(fs.read(fh_invalid, tmp.data(), tmp.size(), off),
                   std::system_error)
          << size << ":" << off;
      fs.read(fh_invalid, tmp.data(), tmp.size(), off, ec);
      EXPECT_TRUE(ec) << size << ":" << off;
      EXPECT_EQ(ec.value(), EINVAL) << size << ":" << off;

      // --- readv ---

      iov.clear();
      EXPECT_EQ(fs.readv(fh, iov, size, off), size) << size << ":" << off;
      EXPECT_EQ(iov_to_str(iov), cview.substr(off, size)) << size << ":" << off;

      EXPECT_GE(iov.buf.size(), size / 256) << size << ":" << off;

      iov.clear();
      {
        auto nread = fs.readv(fh, iov, size, off, 2);
        EXPECT_LE(iov.buf.size(), 2) << size << ":" << off;
        EXPECT_LE(nread, size) << size << ":" << off;
        EXPECT_GE(nread, std::min<size_t>(size, 256)) << size << ":" << off;
        EXPECT_EQ(iov_to_str(iov), cview.substr(off, nread))
            << size << ":" << off;
      }

      iov.clear();
      EXPECT_EQ(fs.readv(fh, iov, size, off, ec), size) << size << ":" << off;
      EXPECT_EQ(iov_to_str(iov), cview.substr(off, size)) << size << ":" << off;
      EXPECT_FALSE(ec) << size << ":" << off;

      iov.clear();
      {
        auto nread = fs.readv(fh, iov, size, off, 3, ec);
        EXPECT_FALSE(ec) << size << ":" << off;
        EXPECT_LE(iov.buf.size(), 3) << size << ":" << off;
        EXPECT_LE(nread, size) << size << ":" << off;
        EXPECT_GE(nread, std::min<size_t>(size, 512)) << size << ":" << off;
        EXPECT_EQ(iov_to_str(iov), cview.substr(off, nread))
            << size << ":" << off;
      }

      EXPECT_THROW(fs.readv(fh_invalid, iov, size, off), std::system_error)
          << size << ":" << off;
      fs.readv(fh_invalid, iov, size, off, ec);
      EXPECT_TRUE(ec) << size << ":" << off;
      EXPECT_EQ(ec.value(), EINVAL) << size << ":" << off;

      EXPECT_THROW(fs.readv(fh_invalid, iov, size, off, 1), std::system_error)
          << size << ":" << off;
      fs.readv(fh_invalid, iov, size, off, 0, ec);
      EXPECT_TRUE(ec) << size << ":" << off;
      EXPECT_EQ(ec.value(), EINVAL) << size << ":" << off;

      // --- readv (async) ---

      EXPECT_EQ(fut_to_str(fs.readv(fh, size, off)), cview.substr(off, size))
          << size << ":" << off;

      {
        auto brs = fs.readv(fh, size, off, 2);
        EXPECT_LE(brs.size(), 2) << size << ":" << off;
        auto res = fut_to_str(std::move(brs));
        EXPECT_LE(res.size(), size) << size << ":" << off;
        EXPECT_GE(res.size(), std::min<size_t>(size, 256))
            << size << ":" << off;
        EXPECT_EQ(res, cview.substr(off, res.size())) << size << ":" << off;
      }

      EXPECT_EQ(fut_to_str(fs.readv(fh, size, off, ec)),
                cview.substr(off, size))
          << size << ":" << off;
      EXPECT_FALSE(ec) << size << ":" << off;

      EXPECT_THROW(fs.readv(fh_invalid, size, off), std::system_error)
          << size << ":" << off;
      fs.readv(fh_invalid, size, off, ec);
      EXPECT_TRUE(ec) << size << ":" << off;
      EXPECT_EQ(ec.value(), EINVAL) << size << ":" << off;

      {
        auto brs = fs.readv(fh, size, off, 3, ec);
        EXPECT_FALSE(ec) << size << ":" << off;
        EXPECT_LE(brs.size(), 3) << size << ":" << off;
        auto res = fut_to_str(std::move(brs));
        EXPECT_LE(res.size(), size) << size << ":" << off;
        EXPECT_GE(res.size(), std::min<size_t>(size, 512))
            << size << ":" << off;
        EXPECT_EQ(res, cview.substr(off, res.size())) << size << ":" << off;
      }

      EXPECT_THROW(fs.readv(fh_invalid, size, off, 1), std::system_error)
          << size << ":" << off;
      fs.readv(fh_invalid, size, off, 0, ec);
      EXPECT_TRUE(ec) << size << ":" << off;
      EXPECT_EQ(ec.value(), EINVAL) << size << ":" << off;
    }
  }

  // --- error/non-error cases ---

  // read past end of file
  EXPECT_EQ(fs.read_string(fh, 42, 76530), cview.substr(76530));
  iov.clear();
  EXPECT_EQ(fs.readv(fh, iov, 42, 76530), 13);
  EXPECT_EQ(iov_to_str(iov), cview.substr(76530));

  // offset past end of file
  EXPECT_EQ(fs.read_string(fh, 42, 80000), std::string());
  iov.clear();
  EXPECT_EQ(fs.readv(fh, iov, 42, 80000), 0);
  EXPECT_EQ(iov_to_str(iov), std::string());

  // negative offset
  fs.read_string(fh, 42, -1, ec);
  EXPECT_TRUE(ec);
  EXPECT_EQ(ec.value(), EINVAL);
  iov.clear();
  EXPECT_EQ(fs.readv(fh, iov, 42, -1, ec), 0);
  EXPECT_TRUE(ec);
  EXPECT_EQ(ec.value(), EINVAL);
}

TEST(filesystem, inode_size_cache) {
  std::mt19937_64 rng;
  constexpr size_t kNumFragments{1000};
  constexpr size_t kNumFiles{100};
  std::uniform_int_distribution<size_t> file_fragments(1, 1024);
  std::uniform_int_distribution<size_t> file_dist(0, kNumFiles - 1);

  std::vector<std::string> fragments;
  fragments.reserve(kNumFragments);
  for (size_t i = 0; i < kNumFragments; ++i) {
    fragments.emplace_back(test::create_random_string(256, rng));
  }

  std::vector<std::string> files;
  files.reserve(kNumFiles);
  for (size_t i = 0; i < kNumFiles; ++i) {
    std::string file;
    auto num_fragments = file_fragments(rng);
    for (size_t j = 0; j < num_fragments; ++j) {
      file.append(fragments[rng() % kNumFragments]);
    }
    files.emplace_back(std::move(file));
  }

  test::test_logger lgr;
  auto input = std::make_shared<test::os_access_mock>();
  input->add_dir("");
  input->add_dir("a");
  input->add_dir("b");
  input->add_dir("c");

  std::map<std::string, size_t> file_sizes;

  auto add_file = [&](std::string const& path) {
    auto const& content = files[file_dist(rng)];
    file_sizes[path] = content.size();
    input->add_file(path, content);
  };

  for (size_t i = 0; i < kNumFiles / 2; ++i) {
    add_file(fmt::format("a/file{}", i));
    add_file(fmt::format("b/file{}", i));
    add_file(fmt::format("c/file{}", i));
  }

  writer::scanner_options options;
  options.metadata.inode_size_cache_min_chunk_count = 32;

  writer::segmenter::config cfg;
  cfg.block_size_bits = 16;
  cfg.blockhash_window_size = 7;

  auto fsimage = build_dwarfs(lgr, input, "null", cfg, options);
  auto mm = test::make_mock_file_view(std::move(fsimage));

  reader::filesystem_options fsopts = {.metadata = {.check_consistency = true}};

  reader::filesystem_v2 fs(lgr, *input, mm, fsopts);

  // fs.dump(std::cout, {.features = reader::fsinfo_features::for_level(2)});

  EXPECT_NO_THROW(fs.check(reader::filesystem_check_level::FULL));

  for (auto const& [path, size] : file_sizes) {
    auto dev = fs.find(path);
    ASSERT_TRUE(dev);
    auto iv = dev->inode();
    auto st = fs.getattr(iv);
    EXPECT_EQ(st.size(), size);
  }
}

TEST(filesystem, multi_image) {
  test::test_logger lgr;
  std::string data("header");
  std::vector<std::pair<file_off_t, file_off_t>> images;

  for (std::string str : {"foo", "bar", "baz"}) {
    auto input = std::make_shared<test::os_access_mock>();
    input->add_dir("");
    input->add_file(str, str);
    auto img = build_dwarfs(lgr, input, "null", {}, {},
                            {.no_section_index = str == "bar"});
    images.emplace_back(data.size(), img.size());
    data += img;
    data += "filler";
  }

  auto mm = test::make_mock_file_view(std::move(data));
  auto os = std::make_shared<test::os_access_mock>();

  std::vector<reader::filesystem_v2> fss;

  for (size_t i = 0; i < images.size(); ++i) {
    fss.emplace_back(
        lgr, *os, mm,
        reader::filesystem_options{.image_offset = images[i].first,
                                   .image_size = images[i].second});
  }

  ASSERT_EQ(3, fss.size());

  {
    auto& fs = fss[0];
    auto foo = fs.find("/foo");
    auto bar = fs.find("/bar");
    auto baz = fs.find("/baz");

    ASSERT_TRUE(foo);
    EXPECT_FALSE(bar);
    EXPECT_FALSE(baz);

    EXPECT_EQ("foo", fs.read_string(fs.open(foo->inode())));
  }

  {
    auto& fs = fss[1];
    auto foo = fs.find("/foo");
    auto bar = fs.find("/bar");
    auto baz = fs.find("/baz");

    EXPECT_FALSE(foo);
    ASSERT_TRUE(bar);
    EXPECT_FALSE(baz);

    EXPECT_EQ("bar", fs.read_string(fs.open(bar->inode())));
  }

  {
    auto& fs = fss[2];
    auto foo = fs.find("/foo");
    auto bar = fs.find("/bar");
    auto baz = fs.find("/baz");

    EXPECT_FALSE(foo);
    EXPECT_FALSE(bar);
    ASSERT_TRUE(baz);

    EXPECT_EQ("baz", fs.read_string(fs.open(baz->inode())));
  }
}

TEST(filesystem, case_insensitive_lookup) {
  auto input = std::make_shared<test::os_access_mock>();

  input->add_dir("");
  input->add_dir(u8"hEllÖwÖrLD");
  input->add_dir(u8"FÜñKÿStrÍñg");
  input->add_dir(u8"unícødérøcks");
  input->add_dir(u8"JÄLAPEÑOPEPPÉR");
  input->add_dir(u8"SpIcYsÜsHiRoLL");
  input->add_dir(u8"CAFÉMØCHAlatte");
  input->add_dir(u8"ČhàŧGƤŦ");
  input->add_dir(u8"lõREMÏpSüM");
  input->add_dir(u8"ŠåmpŁËŠTrInG");
  input->add_dir(u8"pythonprogramming");
  input->add_dir(u8"DÃTâScïÊNcË");
  input->add_dir(u8"AIISFÛTÛRË");
  input->add_dir(u8"readability");
  input->add_file(u8"TëStCãSeSçÉNâRïÖ", "testcasescenario");
  input->add_file(u8"lõREMÏpSüM/ÆSTHETÎCcøding", "aestheticcoding");
  input->add_file(u8"lõREMÏpSüM/smîLëyFÀÇë😊", "smileyface");
  input->add_file(u8"lõREMÏpSüM/NØRTHèast", "northeast");
  input->add_file(u8"lõREMÏpSüM/SPACEadventure", "spaceadventure");
  input->add_file(u8"lõREMÏpSüM/cõMPLEXïTy🚀", "complexity");
  input->add_file(u8"lõREMÏpSüM/thisisatest", "thisisatest");
  input->add_file(u8"lõREMÏpSüM/thisISaTEST", "thisisatest");

  std::vector<std::u8string> case_sensitive_dirs{
      u8"/hEllÖwÖrLD",        u8"/FÜñKÿStrÍñg",    u8"/unícødérøcks",
      u8"/JÄLAPEÑOPEPPÉR",    u8"/SpIcYsÜsHiRoLL", u8"/CAFÉMØCHAlatte",
      u8"/ČhàŧGƤŦ",           u8"/lõREMÏpSüM",     u8"/ŠåmpŁËŠTrInG",
      u8"/pythonprogramming", u8"/DÃTâScïÊNcË",    u8"/AIISFÛTÛRË",
      u8"/readability",
  };

  std::vector<std::pair<std::u8string, std::string>> case_sensitive_files{
      {u8"/TëStCãSeSçÉNâRïÖ", "testcasescenario"},
      {u8"/lõREMÏpSüM/ÆSTHETÎCcøding", "aestheticcoding"},
      {u8"/lõREMÏpSüM/smîLëyFÀÇë😊", "smileyface"},
      {u8"/lõREMÏpSüM/NØRTHèast", "northeast"},
      {u8"/lõREMÏpSüM/SPACEadventure", "spaceadventure"},
      {u8"/lõREMÏpSüM/cõMPLEXïTy🚀", "complexity"},
      {u8"/lõREMÏpSüM/thisisatest", "thisisatest"},
      {u8"/lõREMÏpSüM/thisISaTEST", "thisisatest"},
  };

  std::vector<std::u8string> case_insensitive_dirs{
      u8"/HELlÖwÖRLD",        u8"/FÜÑKÿSTríÑg",    u8"/uNÍcødéRøcks",
      u8"/JÄLApeñOPePPÉR",    u8"/SpiCysÜshiRoLL", u8"/CAféMØchAlatte",
      u8"/čhàŧgƥŧ",           u8"/lõremÏpsüM",     u8"/šåmpŁëšTrInG",
      u8"/pyTHonproGRamming", u8"/DãtÂScïêNcË",    u8"/AiisFÛTÛRË",
      u8"/reADabiLIty",
  };

  std::vector<std::pair<std::u8string, std::string>> case_insensitive_files{
      {u8"/TësTcãSeSçéNâRïÖ", "testcasescenario"},
      {u8"/lõRemïpSüM/ÆstHETÎCcØDing", "aestheticcoding"},
      {u8"/lõremïPSüM/smîlËYfàÇë😊", "smileyface"},
      {u8"/lõREMÏPsÜM/NØRthÈAst", "northeast"},
      {u8"/lõRemïPsüM/SPACEadvENTure", "spaceadventure"},
      {u8"/LÕREMÏpSüM/CõMPlexïTy🚀", "complexity"},
      {u8"/lõrEMÏpSüM/thiSISatest", "thisisatest"},
  };

  std::vector<std::u8string> non_matching_entries{
      u8"/HELlÖwÖRLDx",
      u8"/FÜÑKÿSTríÑj",
      u8"/uNÍcødéRcks",
      u8"/JÄLApeñOPePPÉ",
      u8"/SpiCysÜshiRoLLx",
      u8"/CAféMØchAltte",
      u8"/čhàŧgƥŧx",
      u8"/lõremÏpsü",
      u8"/šåmpŁëšTrnG",
      u8"/pyTHonproGRammin",
      u8"/DãtÂScïêNcËx",
      u8"/AiisFÛTÛTË",
      u8"/reADabiLItx",
      u8"/TësRcãSeSçéNâRïÖ",
      u8"/lõRemïpüM/ÆstHETÎCcØDing",
      u8"/lõremïPSüM/mîlËYfàÇë😊",
      u8"/lõRMÏPsÜM/NØRthÈAst",
      u8"/lõRemïPsüM/SPACEadvENTurex",
      u8"/LÕREMÏpSüM/CõMPexïTy🚀",
      u8"/lõrEMÏpSüM/thiSISatesy",
  };

  test::test_logger lgr;
  auto fsimage = build_dwarfs(lgr, input, "null");

  auto mm = test::make_mock_file_view(std::move(fsimage));

  lgr.clear();

  {
    reader::filesystem_v2 fs(lgr, *input, mm,
                             {.metadata = {.case_insensitive_lookup = false}});

    EXPECT_TRUE(lgr.empty());

    for (auto const& dir : case_sensitive_dirs) {
      auto name = u8string_to_string(dir);
      auto dev = fs.find(name);
      EXPECT_TRUE(dev) << name;
    }

    for (auto const& [file, content] : case_sensitive_files) {
      auto name = u8string_to_string(file);
      auto dev = fs.find(name);
      EXPECT_TRUE(dev) << name;
      EXPECT_EQ(content, fs.read_string(fs.open(dev->inode()))) << name;
    }

    for (auto const& dir : case_insensitive_dirs) {
      auto name = u8string_to_string(dir);
      auto dev = fs.find(name);
      EXPECT_FALSE(dev) << name;
    }

    for (auto const& [file, content] : case_insensitive_files) {
      auto name = u8string_to_string(file);
      auto dev = fs.find(name);
      EXPECT_FALSE(dev) << name;
    }

    for (auto const& ent : non_matching_entries) {
      auto name = u8string_to_string(ent);
      auto dev = fs.find(name);
      EXPECT_FALSE(dev) << name;
    }
  }

  lgr.clear();

  {
    reader::filesystem_v2 fs(lgr, *input, mm,
                             {.metadata = {.case_insensitive_lookup = true}});

    EXPECT_THAT(
        lgr.get_log(),
        testing::Contains(testing::ResultOf(
            [](auto const& entry) { return entry.output; },
            testing::AllOf(testing::HasSubstr(u8string_to_string(
                               u8"case-insensitive collision in directory "
                               u8"\"lõREMÏpSüM\" (inode=")),
                           testing::HasSubstr("thisISaTEST, thisisatest")))));

    for (auto const& dir : case_sensitive_dirs) {
      auto name = u8string_to_string(dir);
      auto dev = fs.find(name);
      EXPECT_TRUE(dev) << name;
    }

    for (auto const& [file, content] : case_sensitive_files) {
      auto name = u8string_to_string(file);
      auto dev = fs.find(name);
      EXPECT_TRUE(dev) << name;
      EXPECT_EQ(content, fs.read_string(fs.open(dev->inode()))) << name;
    }

    for (auto const& dir : case_insensitive_dirs) {
      auto name = u8string_to_string(dir);
      auto dev = fs.find(name);
      EXPECT_TRUE(dev) << name;
    }

    for (auto const& [file, content] : case_insensitive_files) {
      auto name = u8string_to_string(file);
      auto dev = fs.find(name);
      EXPECT_TRUE(dev) << name;
      EXPECT_EQ(content, fs.read_string(fs.open(dev->inode()))) << name;
    }

    for (auto const& ent : non_matching_entries) {
      auto name = u8string_to_string(ent);
      auto dev = fs.find(name);
      EXPECT_FALSE(dev) << name;
    }
  }
}

TEST(fragment_order_options, explicit_mode_streaming) {
  std::ostringstream os;
  os << writer::fragment_order_mode::EXPLICIT;
  EXPECT_EQ(os.str(), "explicit");
}
