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

#include <chrono>
#include <latch>
#include <sstream>
#include <string_view>
#include <system_error>
#include <thread>

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <dwarfs/block_compressor.h>
#include <dwarfs/config.h>
#include <dwarfs/malloc_byte_buffer.h>
#include <dwarfs/thread_pool.h>
#include <dwarfs/writer/filesystem_writer.h>
#include <dwarfs/writer/writer_progress.h>

#include <dwarfs/writer/internal/filesystem_writer_detail.h>

#include "test_helpers.h"
#include "test_logger.h"

using namespace dwarfs;

namespace fs = std::filesystem;

namespace {

shared_byte_buffer history_data() {
  return malloc_byte_buffer::create(std::string_view{"x"}).share();
}

} // namespace

TEST(filesystem_writer, flush_reports_block_error) {
  test::test_logger lgr;
  auto os = test::os_access_mock::create_test_instance();
  writer::writer_progress prog;
  thread_pool pool(lgr, *os, "worker", 1);
  std::ostringstream out;
  writer::filesystem_writer fsw(out, lgr, pool, prog);
  fsw.add_default_compressor(block_compressor("null"));
  auto& writer = fsw.get_internal();

  // Hold back the first block until both blocks are queued. Otherwise, the
  // writer may already have failed, and queueing the second block would throw.
  // With a single worker, the second block can't be processed before that.
  std::latch both_queued{1};

  writer.rewrite_block(
      [&both_queued]()
          -> std::pair<shared_byte_buffer, std::optional<std::string>> {
        both_queued.wait();
        throw std::runtime_error("first");
      },
      1, std::nullopt);

  writer.rewrite_block(
      []() -> std::pair<shared_byte_buffer, std::optional<std::string>> {
        throw std::runtime_error("second");
      },
      1, std::nullopt);

  both_queued.count_down();

  EXPECT_THAT([&] { writer.flush(); },
              testing::ThrowsMessage<std::runtime_error>(testing::Eq("first")));
  EXPECT_TRUE(writer.failed());
  EXPECT_TRUE(out.str().empty());
}

TEST(filesystem_writer, flush_reports_stream_error) {
  for (bool const enable_exceptions : {true, false}) {
    test::test_logger lgr;
    auto os = test::os_access_mock::create_test_instance();
    writer::writer_progress prog;
    thread_pool pool(lgr, *os, "worker", 1);
    struct failing_buffer : std::streambuf {
    } buf;
    std::ostream out(&buf);
    if (enable_exceptions) {
      out.exceptions(std::ios::badbit);
    }
    writer::filesystem_writer fsw(out, lgr, pool, prog);
    fsw.add_default_compressor(block_compressor("null"));
    auto& writer = fsw.get_internal();
    writer.write_history(history_data());

    if (enable_exceptions) {
      EXPECT_THROW(writer.flush(), std::ios_base::failure);
    } else {
      EXPECT_THAT([&] { writer.flush(); },
                  testing::ThrowsMessage<std::system_error>(
                      testing::HasSubstr("failed to write filesystem image")));
    }
  }
}

TEST(filesystem_writer, rejects_work_after_failure) {
  test::test_logger lgr;
  auto os = test::os_access_mock::create_test_instance();
  writer::writer_progress prog;
  thread_pool pool(lgr, *os, "worker", 1);
  std::ostringstream out;
  writer::filesystem_writer fsw(out, lgr, pool, prog);
  fsw.add_default_compressor(block_compressor("null"));
  auto& writer = fsw.get_internal();

  writer.rewrite_block(
      []() -> std::pair<shared_byte_buffer, std::optional<std::string>> {
        throw std::runtime_error("block failed");
      },
      1, std::nullopt);

  auto const deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(10);

  while (!writer.failed() && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }

  ASSERT_TRUE(writer.failed());

  EXPECT_THAT(
      [&] { writer.write_history(history_data()); },
      testing::ThrowsMessage<std::runtime_error>(testing::Eq("block failed")));
  EXPECT_THAT(
      [&] { writer.flush(); },
      testing::ThrowsMessage<std::runtime_error>(testing::Eq("block failed")));
  EXPECT_TRUE(out.str().empty());
}

TEST(filesystem_writer, flush_reports_failed_flush) {
  test::test_logger lgr;
  auto os = test::os_access_mock::create_test_instance();
  writer::writer_progress prog;
  thread_pool pool(lgr, *os, "worker", 1);
  // Accepts all writes, but fails when flushed, like buffered stdout on a
  // full disk.
  struct failing_sync_buffer : std::stringbuf {
    int sync() override { return -1; }
  } buf;
  std::ostream out(&buf);
  writer::filesystem_writer fsw(out, lgr, pool, prog);
  fsw.add_default_compressor(block_compressor("null"));
  auto& writer = fsw.get_internal();
  writer.write_history(history_data());

  EXPECT_THAT([&] { writer.flush(); },
              testing::ThrowsMessage<std::system_error>(
                  testing::HasSubstr("failed to flush filesystem image")));
  EXPECT_FALSE(buf.str().empty());
}

TEST(filesystem_writer, compression_metadata_requirements) {
  using writer::filesystem_writer;

  test::test_logger lgr;
  auto os = test::os_access_mock::create_test_instance();
  writer::writer_progress prog;
  thread_pool pool(lgr, *os, "worker", 1);
  std::ostringstream devnull;

  block_compressor bcnull("null");

  EXPECT_NO_THROW(filesystem_writer(devnull, lgr, pool, prog));

#ifdef DWARFS_HAVE_FLAC
  block_compressor bcflac("flac:level=1");

  EXPECT_THAT(
      [&] {
        auto fsw = filesystem_writer(devnull, lgr, pool, prog);
        fsw.add_section_compressor(section_type::METADATA_V2_SCHEMA, bcflac);
      },
      testing::ThrowsMessage<dwarfs::runtime_error>(testing::HasSubstr(
          "cannot use 'flac [level=1]' for schema compression because "
          "compression metadata requirements are not met: missing requirement "
          "'bits_per_sample'")));

  EXPECT_THAT(
      [&] {
        auto fsw = filesystem_writer(devnull, lgr, pool, prog);
        fsw.add_section_compressor(section_type::METADATA_V2, bcflac);
      },
      testing::ThrowsMessage<dwarfs::runtime_error>(testing::HasSubstr(
          "cannot use 'flac [level=1]' for metadata compression because "
          "compression metadata requirements are not met: missing requirement "
          "'bits_per_sample'")));

  EXPECT_THAT(
      [&] {
        auto fsw = filesystem_writer(devnull, lgr, pool, prog);
        fsw.add_section_compressor(section_type::HISTORY, bcflac);
      },
      testing::ThrowsMessage<dwarfs::runtime_error>(testing::HasSubstr(
          "cannot use 'flac [level=1]' for history compression because "
          "compression metadata requirements are not met: missing requirement "
          "'bits_per_sample'")));
#endif

#ifdef DWARFS_HAVE_RICEPP
  block_compressor bcrice("ricepp");

  EXPECT_THAT(
      [&] {
        auto fsw = filesystem_writer(devnull, lgr, pool, prog);
        fsw.add_section_compressor(section_type::METADATA_V2_SCHEMA, bcrice);
      },
      testing::ThrowsMessage<dwarfs::runtime_error>(testing::HasSubstr(
          "cannot use 'ricepp [block_size=128]' for schema compression because "
          "compression metadata requirements are not met: missing requirement "
          "'bytes_per_sample'")));

  EXPECT_THAT(
      [&] {
        auto fsw = filesystem_writer(devnull, lgr, pool, prog);
        fsw.add_section_compressor(section_type::METADATA_V2, bcrice);
      },
      testing::ThrowsMessage<dwarfs::runtime_error>(testing::HasSubstr(
          "cannot use 'ricepp [block_size=128]' for metadata compression "
          "because "
          "compression metadata requirements are not met: missing requirement "
          "'bytes_per_sample'")));

  EXPECT_THAT(
      [&] {
        auto fsw = filesystem_writer(devnull, lgr, pool, prog);
        fsw.add_section_compressor(section_type::HISTORY, bcrice);
      },
      testing::ThrowsMessage<dwarfs::runtime_error>(testing::HasSubstr(
          "cannot use 'ricepp [block_size=128]' for history compression "
          "because "
          "compression metadata requirements are not met: missing requirement "
          "'bytes_per_sample'")));
#endif
}
