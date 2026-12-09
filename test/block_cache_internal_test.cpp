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

#include <atomic>
#include <chrono>
#include <cstring>
#include <future>
#include <latch>
#include <string>
#include <string_view>
#include <utility>

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <dwarfs/fstypes.h>
#include <dwarfs/reader/block_cache_options.h>
#include <dwarfs/scope_exit.h>

#include <dwarfs/internal/fs_section.h>
#include <dwarfs/reader/internal/block_cache.h>

#include "mmap_mock.h"
#include "test_helpers.h"
#include "test_logger.h"

using namespace dwarfs;

namespace {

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

  std::string image;
  for (uint32_t i = 0; i < 3; ++i) {
    section_header_v2 hdr{};
    std::memcpy(hdr.magic.data(), "DWARFS", hdr.magic.size());
    hdr.major = MAJOR_VERSION;
    hdr.minor = MINOR_VERSION_ACCEPTED;
    hdr.number = i;
    hdr.type = static_cast<uint16_t>(section_type::BLOCK);
    hdr.compression = static_cast<uint16_t>(compression_type::NONE);
    hdr.length = block_size;
    image.append(reinterpret_cast<char const*>(&hdr), sizeof(hdr));
    image.append(block_size, static_cast<char>('a' + i));
  }

  auto mm =
      test::make_mock_file_view(std::move(image), {.support_raw_bytes = false});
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

INSTANTIATE_TEST_SUITE_P(block_cache, initialization_mode_test,
                         ::testing::Values(block_cache_init_mode::CALLER,
                                           block_cache_init_mode::WORKER));
