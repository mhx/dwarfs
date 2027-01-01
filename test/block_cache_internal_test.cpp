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
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <future>
#include <latch>
#include <limits>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#if !(defined(_WIN32) || defined(__APPLE__))
#include <unistd.h>
#endif

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <dwarfs/checksum.h>
#include <dwarfs/error.h>
#include <dwarfs/fstypes.h>
#include <dwarfs/reader/block_cache_options.h>
#include <dwarfs/reader/cache_tidy_config.h>
#include <dwarfs/scope_exit.h>

#include <dwarfs/internal/fs_section.h>
#include <dwarfs/reader/internal/block_cache.h>
#include <dwarfs/reader/internal/block_cache_byte_buffer_factory.h>
#include <dwarfs/reader/internal/cached_block.h>

#include "mmap_mock.h"
#include "test_helpers.h"
#include "test_logger.h"

using namespace dwarfs;

namespace {

std::string
make_uncompressed_test_image(uint32_t num_blocks, size_t block_size) {
  std::string image;

  for (uint32_t i = 0; i < num_blocks; ++i) {
    section_header_v2 hdr{};
    std::memcpy(hdr.magic.data(), "DWARFS", hdr.magic.size());
    hdr.major = MAJOR_VERSION;
    hdr.minor = MINOR_VERSION_ACCEPTED;
    hdr.number = i;
    hdr.type = static_cast<uint16_t>(section_type::BLOCK);
    hdr.compression = static_cast<uint16_t>(compression_type::NONE);
    hdr.length = block_size;
    std::string const payload(block_size, static_cast<char>('a' + i));

    checksum xxh(checksum::xxh3_64);
    xxh.update(&hdr.number, sizeof(hdr) - offsetof(section_header_v2, number));
    xxh.update(payload);
    DWARFS_CHECK(xxh.finalize(&hdr.xxh3_64), "XXH3-64 checksum failed");

    image.append(reinterpret_cast<char const*>(&hdr), sizeof(hdr));
    image.append(payload);
  }

  return image;
}

class counting_allocation_os_access final : public test::os_access_mock {
 public:
  memory_mapping map_empty(size_t size) const override {
    allocations.fetch_add(1, std::memory_order_relaxed);
    return test::os_access_mock::map_empty(size);
  }

  mutable std::atomic<size_t> allocations{0};
};

class blocking_allocation_os_access final : public test::os_access_mock {
 public:
  memory_mapping map_empty(size_t size) const override {
    // Fail the second request.
    if (allocations.fetch_add(1, std::memory_order_relaxed) == 1) {
      entered.set_value();
      resume.wait();
      DWARFS_THROW(runtime_error, "test block allocation failed");
    }

    return test::os_access_mock::map_empty(size);
  }

  mutable std::atomic<size_t> allocations{0};
  mutable std::promise<void> entered;
  mutable std::latch resume{1};
};

using reader::block_cache_init_mode;

class initialization_mode_test
    : public ::testing::TestWithParam<block_cache_init_mode> {};

} // namespace

TEST_P(initialization_mode_test, concurrent_block_initialization_failure) {
  auto const mode = GetParam();
  auto const caller = mode == block_cache_init_mode::CALLER;
  constexpr size_t block_size{4096};
  constexpr auto timeout = std::chrono::seconds(10);

  auto mm =
      test::make_mock_file_view(make_uncompressed_test_image(3, block_size),
                                {.support_raw_bytes = false});
  blocking_allocation_os_access os;
  test::test_logger lgr;
  reader::internal::block_cache cache(
      lgr, os, mm,
      {.max_bytes = 3 * block_size,
       .num_workers = 1,
       .disable_block_integrity_check = true,
       .allocation_mode = reader::block_cache_allocation_mode::MMAP,
       .block_init_mode = mode},
      nullptr);

  cache.insert(internal::fs_section(mm, 0, mm.size(), 2));
  cache.insert(internal::fs_section(mm, sizeof(section_header_v2) + block_size,
                                    mm.size(), 2));
  cache.insert(internal::fs_section(
      mm, 2 * (sizeof(section_header_v2) + block_size), mm.size(), 2));
  cache.set_block_size(block_size);

  auto warm = cache.get(0, 0, block_size).get();
  ASSERT_EQ(warm.size(), block_size);

  using range_future = std::future<reader::block_range>;
  std::future<range_future> submit_first;
  std::future<std::pair<reader::block_range, range_future>> submit_more;
  std::future<range_future> submit_cold;
  range_future first, second, cold;
  auto entered = os.entered.get_future();
  compat::jthread first_thread, more_thread, cold_thread;

  {
    scope_exit unblock{[&] { os.resume.count_down(); }};

    submit_first =
        test::run_async(first_thread, [&] { return cache.get(1, 0, 16); });

    ASSERT_EQ(entered.wait_for(timeout), std::future_status::ready);

    if (caller) {
      // The caller itself is doing the initialization.
      EXPECT_EQ(submit_first.wait_for(std::chrono::seconds::zero()),
                std::future_status::timeout);
    } else {
      // Worker initialization must not delay returning the future.
      ASSERT_EQ(submit_first.wait_for(timeout), std::future_status::ready);
      first = submit_first.get();
      EXPECT_EQ(first.wait_for(std::chrono::seconds::zero()),
                std::future_status::timeout);
    }

    // Neither a warm hit nor another request for the initializing
    // block may wait for the stalled allocation.
    submit_more = test::run_async(more_thread, [&] {
      return std::pair{cache.get(0, 0, block_size).get(), cache.get(1, 16, 16)};
    });

    ASSERT_EQ(submit_more.wait_for(timeout), std::future_status::ready);
    auto [hit, pending] = submit_more.get();
    EXPECT_EQ(hit.data(), warm.data());
    second = std::move(pending);

    // An unrelated cold miss must be accepted in either mode.
    submit_cold = test::run_async(cold_thread,
                                  [&] { return cache.get(2, 0, block_size); });

    ASSERT_EQ(submit_cold.wait_for(timeout), std::future_status::ready);
    cold = submit_cold.get();

    if (caller) {
      // Caller initialization leaves the worker free to decompress
      // this block while the first allocation remains blocked.
      ASSERT_EQ(cold.wait_for(timeout), std::future_status::ready);
      EXPECT_EQ(submit_first.wait_for(std::chrono::seconds::zero()),
                std::future_status::timeout);
    } else {
      // The decompression worker is blocked in the first allocation.
      EXPECT_EQ(cold.wait_for(std::chrono::seconds::zero()),
                std::future_status::timeout);
    }

    EXPECT_EQ(second.wait_for(std::chrono::seconds::zero()),
              std::future_status::timeout);
  }

  // Both requests must receive the initialization error, and the
  // failed active entry must not prevent a later attempt.
  if (caller) {
    ASSERT_EQ(submit_first.wait_for(timeout), std::future_status::ready);
    first = submit_first.get();
  }

  ASSERT_EQ(first.wait_for(timeout), std::future_status::ready);
  ASSERT_EQ(second.wait_for(timeout), std::future_status::ready);

  auto throws_allocation_error =
      ::testing::ThrowsMessage<dwarfs::runtime_error>(
          ::testing::HasSubstr("test block allocation failed"));

  EXPECT_THAT([&] { static_cast<void>(first.get()); }, throws_allocation_error);
  EXPECT_THAT([&] { static_cast<void>(second.get()); },
              throws_allocation_error);
  ASSERT_EQ(cold.wait_for(timeout), std::future_status::ready);

  auto cold_block = cold.get();
  EXPECT_EQ(std::string_view(reinterpret_cast<char const*>(cold_block.data()),
                             cold_block.size()),
            std::string(block_size, 'c'));

  auto retry = cache.get(1, 0, block_size).get();
  EXPECT_EQ(std::string_view(reinterpret_cast<char const*>(retry.data()),
                             retry.size()),
            std::string(block_size, 'b'));
  EXPECT_EQ(os.allocations.load(std::memory_order_relaxed), 4);
}

TEST_P(initialization_mode_test, worker_submission_failure) {
  constexpr size_t block_size{4096};
  constexpr auto timeout = std::chrono::seconds(10);

  auto mm =
      test::make_mock_file_view(make_uncompressed_test_image(1, block_size),
                                {.support_raw_bytes = false});
  test::os_access_mock os;
  test::test_logger lgr;
  reader::internal::block_cache cache(
      lgr, os, mm,
      {.max_bytes = block_size,
       // Workers are initialized lazily, so we can simulate a submission
       // failure by setting an invalid number of workers.
       .num_workers = std::numeric_limits<size_t>::max(),
       .block_init_mode = GetParam()},
      nullptr);

  cache.insert(internal::fs_section(mm, 0, mm.size(), 2));
  cache.set_block_size(block_size);

  // Failed prefetch request must not leave stale active blocks.
  EXPECT_NO_THROW(cache.prefetch(0, 0, 16));

  for (int i = 0; i < 2; ++i) {
    auto failed = cache.get(0, 0, 16);
    ASSERT_EQ(failed.wait_for(std::chrono::seconds::zero()),
              std::future_status::ready);
    EXPECT_THROW(static_cast<void>(failed.get()), std::length_error);
  }

  cache.set_num_workers(1);
  auto retry = cache.get(0, 0, block_size);
  ASSERT_EQ(retry.wait_for(timeout), std::future_status::ready);
  auto range = retry.get();
  EXPECT_EQ(std::string_view(reinterpret_cast<char const*>(range.data()),
                             range.size()),
            std::string(block_size, 'a'));
}

TEST_P(initialization_mode_test, prefetch_worker_submission_failure) {
  constexpr size_t block_size{4096};
  constexpr size_t section_size = sizeof(section_header_v2) + block_size;

  auto mm = test::make_mock_file_view(
      make_uncompressed_test_image(2, block_size), {.support_raw_bytes = true});
  test::os_access_mock os;
  test::test_logger lgr;
  reader::internal::block_cache cache(
      lgr, os, mm,
      {.max_bytes = 2 * block_size,
       // Workers are initialized lazily, so we can simulate a submission
       // failure by setting an invalid number of workers.
       .num_workers = std::numeric_limits<size_t>::max(),
       .sequential_access_detector_threshold = 1,
       .block_init_mode = GetParam()},
      nullptr);

  cache.insert(internal::fs_section(mm, 0, mm.size(), 2));
  cache.insert(internal::fs_section(mm, section_size, mm.size(), 2));
  cache.set_block_size(block_size);

  // The foreground read bypasses the worker group. The speculative read
  // of the next block fails to start the worker group, but must not affect
  // the foreground read.
  auto range = cache.get(0, 0, 16).get();
  EXPECT_EQ(range.data(),
            mm.raw_bytes<uint8_t>().data() + sizeof(section_header_v2));
  EXPECT_EQ(range.size(), 16);
}

TEST_P(initialization_mode_test, prefetch_populates_cache) {
  constexpr size_t block_size{4096};
  constexpr size_t section_size = sizeof(section_header_v2) + block_size;

  auto mm =
      test::make_mock_file_view(make_uncompressed_test_image(2, block_size),
                                {.support_raw_bytes = false});
  counting_allocation_os_access os;
  test::test_logger lgr;
  reader::internal::block_cache cache(
      lgr, os, mm,
      {.max_bytes = 2 * block_size,
       .num_workers = 1,
       .sequential_access_detector_threshold = 1,
       .allocation_mode = reader::block_cache_allocation_mode::MMAP,
       .block_init_mode = GetParam()},
      nullptr);

  cache.insert(internal::fs_section(mm, 0, mm.size(), 2));
  cache.insert(internal::fs_section(mm, section_size, mm.size(), 2));
  cache.set_block_size(block_size);

  // The explicit prefetch of block 0 also triggers a sequential prefetch
  // of the entire next block.
  cache.prefetch(0, 0, block_size);

  // Join the outstanding jobs before checking that both blocks are cached.
  cache.set_num_workers(1);

  ASSERT_EQ(os.allocations.load(std::memory_order_relaxed), 2);

  for (size_t i = 0; i < 2; ++i) {
    auto range = cache.get(i, 0, block_size).get();
    EXPECT_EQ(std::string_view(reinterpret_cast<char const*>(range.data()),
                               range.size()),
              std::string(block_size, static_cast<char>('a' + i)));
  }

  EXPECT_EQ(os.allocations.load(std::memory_order_relaxed), 2);
}

TEST_P(initialization_mode_test, read_joins_failing_prefetch) {
  constexpr size_t block_size{4096};
  constexpr size_t section_size = sizeof(section_header_v2) + block_size;
  constexpr auto timeout = std::chrono::seconds(10);

  auto mm =
      test::make_mock_file_view(make_uncompressed_test_image(2, block_size),
                                {.support_raw_bytes = false});
  blocking_allocation_os_access os;
  test::test_logger lgr;
  reader::internal::block_cache cache(
      lgr, os, mm,
      {.max_bytes = 2 * block_size,
       .num_workers = 1,
       .allocation_mode = reader::block_cache_allocation_mode::MMAP,
       .block_init_mode = GetParam()},
      nullptr);

  cache.insert(internal::fs_section(mm, 0, mm.size(), 2));
  cache.insert(internal::fs_section(mm, section_size, mm.size(), 2));
  cache.set_block_size(block_size);

  ASSERT_EQ(cache.get(0, 0, block_size).get().size(), block_size);

  auto entered = os.entered.get_future();
  compat::jthread prefetch_thread, read_thread;
  std::future<void> submitted;
  std::future<reader::block_range> pending;

  {
    scope_exit unblock{[&] { os.resume.count_down(); }};

    submitted =
        test::run_async(prefetch_thread, [&] { cache.prefetch(1, 0, 16); });
    ASSERT_EQ(entered.wait_for(timeout), std::future_status::ready);

    // The real request must join the active prefetch request even if
    // prefetching isn't complete yet.
    auto read =
        test::run_async(read_thread, [&] { return cache.get(1, 16, 16); });

    ASSERT_EQ(read.wait_for(timeout), std::future_status::ready);
    pending = read.get();
    EXPECT_EQ(pending.wait_for(std::chrono::seconds::zero()),
              std::future_status::timeout);
  }

  ASSERT_EQ(submitted.wait_for(timeout), std::future_status::ready);
  EXPECT_NO_THROW(submitted.get());
  ASSERT_EQ(pending.wait_for(timeout), std::future_status::ready);
  EXPECT_THAT([&] { static_cast<void>(pending.get()); },
              ::testing::ThrowsMessage<dwarfs::runtime_error>(
                  ::testing::HasSubstr("test block allocation failed")));

  auto retry = cache.get(1, 0, block_size).get();
  EXPECT_EQ(std::string_view(reinterpret_cast<char const*>(retry.data()),
                             retry.size()),
            std::string(block_size, 'b'));
  EXPECT_EQ(os.allocations.load(std::memory_order_relaxed), 3);
}

INSTANTIATE_TEST_SUITE_P(block_cache, initialization_mode_test,
                         ::testing::Values(block_cache_init_mode::CALLER,
                                           block_cache_init_mode::WORKER));

TEST(block_cache, time_based_tidying_tracks_cache_hits) {
  using namespace std::chrono_literals;
  using reader::cache_tidy_strategy;

  constexpr size_t block_size{4096};
  constexpr auto expiry = 10s;
  auto now = std::chrono::steady_clock::time_point{} + 1h;

  auto mm =
      test::make_mock_file_view(make_uncompressed_test_image(2, block_size),
                                {.support_raw_bytes = false});
  counting_allocation_os_access os;
  test::test_logger lgr;
  reader::internal::block_cache cache(
      lgr, os, mm,
      {.max_bytes = 2 * block_size,
       .num_workers = 1,
       .disable_block_integrity_check = true,
       .allocation_mode = reader::block_cache_allocation_mode::MMAP},
      nullptr, [&] { return now; });

  cache.insert(internal::fs_section(mm, 0, mm.size(), 2));
  cache.insert(internal::fs_section(mm, sizeof(section_header_v2) + block_size,
                                    mm.size(), 2));
  cache.set_block_size(block_size);

  auto read = [&](size_t block_no) {
    // Don't hold on to the block_range across reads to prevent reinsertion.
    EXPECT_EQ(cache.get(block_no, 0, block_size).get().size(), block_size);

    // A ready future doesn't guarantee that the worker has published the
    // block yet. Replace the worker group to join the outstanding job.
    cache.set_num_workers(1);
  };

  auto allocations = [&] {
    return os.allocations.load(std::memory_order_relaxed);
  };

  reader::cache_tidy_config const time_config{
      .strategy = cache_tidy_strategy::EXPIRY_TIME, .expiry_time = expiry};

  // Populate the cache before enabling expiry.
  read(0);
  read(1);
  ASSERT_EQ(allocations(), 2);

  cache.set_tidy_config(time_config);
  cache.tidy_now();
  read(0);
  read(1);
  ASSERT_EQ(allocations(), 2);

  // Access one block halfway through the expiry period, then cross the
  // original expiry deadline. Only the idle block should be removed.
  now += expiry / 2;
  read(0);
  now += 3 * expiry / 4;
  cache.tidy_now();
  read(0);
  ASSERT_EQ(allocations(), 2);
  read(1);
  ASSERT_EQ(allocations(), 3);

  // Disabling expiry must prevent eviction even after the deadline.
  cache.set_tidy_config({.strategy = cache_tidy_strategy::NONE});
  now += 2 * expiry;
  cache.tidy_now();
  read(0);
  ASSERT_EQ(allocations(), 3);

  // Re-enabling expiry restarts expiry for all blocks.
  cache.set_tidy_config(time_config);
  cache.tidy_now();
  read(0);
  read(1);
  ASSERT_EQ(allocations(), 3);

  // Changing from swap-based to time-based tidying also resets timestamps.
  cache.set_tidy_config({.strategy = cache_tidy_strategy::BLOCK_SWAPPED_OUT});
  now += 2 * expiry;
  cache.set_tidy_config(time_config);
  cache.tidy_now();
  read(0);
  read(1);
  ASSERT_EQ(allocations(), 3);

  // Changing settings without leaving expiry mode must preserve timestamps.
  now += 2 * expiry;
  auto new_config = time_config;
  new_config.interval = 2s;
  cache.set_tidy_config(new_config);
  cache.tidy_now();
  read(0);
  read(1);
  EXPECT_EQ(allocations(), 5);
}

#if !(defined(_WIN32) || defined(__APPLE__))
TEST(block_cache, residency_check_uses_published_range) {
  using reader::block_cache_allocation_mode;
  using reader::internal::block_cache_byte_buffer_factory;
  using reader::internal::cached_block;

  auto const page_size = ::sysconf(_SC_PAGESIZE);
  ASSERT_GT(page_size, 0);
  auto const page = static_cast<size_t>(page_size);
  // NONE decompresses incrementally in BUFSIZ-sized chunks.
  auto const block_size = 3 * std::max(page, static_cast<size_t>(BUFSIZ));

  auto mm =
      test::make_mock_file_view(make_uncompressed_test_image(1, block_size),
                                {.support_raw_bytes = false});
  test::os_access_mock os;
  test::test_logger lgr;
  internal::fs_section section(mm, 0, mm.size(), 2);

  for (auto mode : {block_cache_allocation_mode::MALLOC,
                    block_cache_allocation_mode::MMAP}) {
    SCOPED_TRACE(mode == block_cache_allocation_mode::MALLOC ? "MALLOC"
                                                             : "MMAP");
    auto factory = block_cache_byte_buffer_factory::create(os, mode);
    auto block =
        cached_block::create(lgr, section, section.segment(mm), factory, true);

    std::vector<uint8_t> tmp;
    ASSERT_EQ(block->range_end(), 0);
    EXPECT_FALSE(block->any_pages_swapped_out(tmp));
    EXPECT_TRUE(tmp.empty());

    auto const offset = reinterpret_cast<uintptr_t>(block->data()) % page;
    auto pages = [&](size_t size) { return 1 + (offset + size - 1) / page; };

    block->decompress_until(1);
    auto const partial_size = block->range_end();
    ASSERT_GT(partial_size, 0);
    ASSERT_LT(partial_size, block_size);

    // Don't make assumptions about resident pages.
    static_cast<void>(block->any_pages_swapped_out(tmp));
    EXPECT_EQ(tmp.size(), pages(partial_size));

    // Exercise the residency check concurrently with decompression for TSan.
    std::latch start{2};
    compat::jthread worker;
    auto done = test::run_async(worker, [&] {
      start.arrive_and_wait();
      block->decompress_until(block_size);
    });

    start.arrive_and_wait();
    static_cast<void>(block->any_pages_swapped_out(tmp));
    EXPECT_GE(tmp.size(), pages(partial_size));
    EXPECT_LE(tmp.size(), pages(block_size));
    done.get();
    worker.join();

    ASSERT_EQ(block->range_end(), block_size);
    static_cast<void>(block->any_pages_swapped_out(tmp));
    EXPECT_EQ(tmp.size(), pages(block_size));
  }
}
#endif

TEST(fs_section, repeated_lazy_header_failure) {
  auto const image = make_uncompressed_test_image(1, 16);
  auto const mm = test::make_mock_file_view(image);
  // The index claims this block is a metadata section.
  internal::fs_section const section(mm, section_type::METADATA_V2, 0,
                                     image.size(), mm.size(), 2);

  for (int i = 0; i < 2; ++i) {
    EXPECT_THAT([&] { static_cast<void>(section.compression()); },
                ::testing::ThrowsMessage<dwarfs::runtime_error>(
                    ::testing::HasSubstr("section type mismatch")));
  }
}

TEST(block_cache, uncompressed_block_integrity) {
  constexpr size_t block_size{4096};
  constexpr size_t section_size = sizeof(section_header_v2) + block_size;
  constexpr size_t offset{7};
  constexpr size_t length{16};

  auto image = make_uncompressed_test_image(2, block_size);
  // Corrupt the second block.
  image.back() ^= 0x01;

  for (bool raw : {false, true}) {
    for (bool disable_check : {false, true}) {
      for (bool lazy : {false, true}) {
        SCOPED_TRACE(::testing::Message()
                     << "raw=" << raw << ", disable_check=" << disable_check
                     << ", lazy=" << lazy);

        auto mm = test::make_mock_file_view(image, {.support_raw_bytes = raw});
        test::os_access_mock os;
        test::test_logger lgr;
        reader::internal::block_cache cache(
            lgr, os, mm,
            {.max_bytes = 2 * block_size,
             .num_workers = 1,
             .disable_block_integrity_check = disable_check},
            nullptr);

        for (size_t pos : {size_t{0}, section_size}) {
          if (lazy) {
            cache.insert(internal::fs_section(mm, section_type::BLOCK, pos,
                                              section_size, mm.size(), 2));
          } else {
            cache.insert(internal::fs_section(mm, pos, mm.size(), 2));
          }
        }
        cache.set_block_size(block_size);

        auto read = [&](size_t block_no, char expected) {
          auto range = cache.get(block_no, offset, length).get();
          EXPECT_EQ(
              std::string_view(reinterpret_cast<char const*>(range.data()),
                               range.size()),
              std::string(length, expected));
          if (raw) {
            // Ensure this is zero-copy.
            EXPECT_EQ(range.data(), mm.raw_bytes<uint8_t>().data() +
                                        block_no * section_size +
                                        sizeof(section_header_v2) + offset);
          }
        };

        // Check repeated reads, including repeated checksum failures.
        for (int i = 0; i < 2; ++i) {
          ASSERT_NO_THROW(read(0, 'a'));
          if (disable_check) {
            ASSERT_NO_THROW(read(1, 'b'));
          } else {
            EXPECT_THAT(
                [&] { static_cast<void>(cache.get(1, offset, length).get()); },
                ::testing::ThrowsMessage<dwarfs::runtime_error>(
                    ::testing::HasSubstr("block data integrity check failed")));
          }
        }
      }
    }
  }
}
