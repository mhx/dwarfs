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
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <optional>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <dwarfs/binary_literals.h>
#include <dwarfs/file_util.h>

#include <dwarfs/internal/io_ops.h>
#include <dwarfs/internal/mappable_file.h>

#include "sparse_file_builder.h"
#include "test_helpers.h"

using namespace dwarfs;
using namespace dwarfs::binary_literals;
using namespace dwarfs::internal;
using namespace dwarfs::test;
using dwarfs::detail::file_extent_info;

namespace {

constexpr size_t kGranularity{64_KiB};

std::string_view to_sv(std::span<std::byte const> s) {
  return std::string_view(reinterpret_cast<char const*>(s.data()), s.size());
}

} // namespace

class map_read_tests : public ::testing::Test {
 protected:
  void SetUp() override {
    total_size_ = 5 * kGranularity + 123;

    data_ = create_random_string(total_size_, 0xC0FFEE);

    p_ = tmp_.path() / "map_read_test.bin";

    {
      std::ofstream os(p_, std::ios::binary);
      ASSERT_TRUE(os.is_open()) << "failed to open " << p_;
      os.write(data_.data(), static_cast<std::streamsize>(data_.size()));
      ASSERT_TRUE(os.good()) << "failed writing to " << p_;
    }

    auto const& ops = internal::get_native_memory_mapping_ops();

    std::error_code ec;
    mf_ = mappable_file::create(ops, p_, ec);
    ASSERT_FALSE(ec) << "mappable_file::create: " << ec.message();

    auto sz = mf_.size(ec);
    ASSERT_FALSE(ec) << "mappable_file::size: " << ec.message();
    ASSERT_EQ(sz, static_cast<file_size_t>(total_size_));
  }

  std::string_view expect_slice(size_t off, size_t sz) const {
    return std::string_view(data_).substr(off, sz);
  }

  temporary_directory tmp_;
  std::filesystem::path p_;
  size_t total_size_{};
  std::string data_;
  mappable_file mf_;
};

// --- tests -------------------------------------------------------------------

TEST_F(map_read_tests, map_whole_file_default_range) {
  std::error_code ec;
  auto mm = mf_.map_readonly(ec);
  ASSERT_FALSE(ec) << "mappable_file::map_readonly: " << ec.message();

  EXPECT_EQ(mm.range(), file_range(0, static_cast<file_size_t>(total_size_)));
  EXPECT_EQ(mm.size(), total_size_);

  EXPECT_EQ(to_sv(mm.const_span()), expect_slice(0, total_size_));
}

TEST_F(map_read_tests, map_unaligned_spans_multiple_granules) {
  size_t const off = (kGranularity / 2) + 37; // intentionally unaligned
  size_t const sz = (3 * kGranularity) + 10;  // crosses several granules
  ASSERT_LE(off + sz, total_size_);

  std::error_code ec;
  auto mm = mf_.map_readonly(static_cast<file_off_t>(off), sz, ec);
  ASSERT_FALSE(ec) << "mappable_file::map_readonly: " << ec.message();

  EXPECT_EQ(mm.range(), file_range(static_cast<file_off_t>(off),
                                   static_cast<file_size_t>(sz)));
  EXPECT_EQ(mm.size(), sz);
  EXPECT_EQ(to_sv(mm.const_span()), expect_slice(off, sz));
}

TEST_F(map_read_tests, map_boundary_cross_with_unaligned_offset) {
  size_t const off = 2 * kGranularity + (kGranularity / 2) + 7;
  size_t const sz = kGranularity + 91;
  ASSERT_LE(off + sz, total_size_);

  std::error_code ec;
  auto mm = mf_.map_readonly(static_cast<file_off_t>(off), sz, ec);
  ASSERT_FALSE(ec) << "mappable_file::map_readonly: " << ec.message();

  EXPECT_EQ(mm.range(), file_range(static_cast<file_off_t>(off),
                                   static_cast<file_size_t>(sz)));
  EXPECT_EQ(to_sv(mm.const_span()), expect_slice(off, sz));
}

TEST_F(map_read_tests, map_small_prefix) {
  size_t const off = 0;
  size_t const sz = 7;

  std::error_code ec;
  auto mm = mf_.map_readonly(static_cast<file_off_t>(off), sz, ec);
  ASSERT_FALSE(ec) << "mappable_file::map_readonly: " << ec.message();

  EXPECT_EQ(mm.range(), file_range(0, static_cast<file_size_t>(sz)));
  EXPECT_EQ(to_sv(mm.const_span()), expect_slice(off, sz));
}

TEST_F(map_read_tests, map_small_tail) {
  size_t const sz = 9;
  size_t const off = total_size_ - sz;

  std::error_code ec;
  auto mm = mf_.map_readonly(static_cast<file_off_t>(off), sz, ec);
  ASSERT_FALSE(ec) << "mappable_file::map_readonly: " << ec.message();

  EXPECT_EQ(mm.range(), file_range(static_cast<file_off_t>(off),
                                   static_cast<file_size_t>(sz)));
  EXPECT_EQ(to_sv(mm.const_span()), expect_slice(off, sz));
}

TEST_F(map_read_tests, map_zero_size_is_empty_with_precise_range) {
  size_t const off = (kGranularity / 2) + 1;
  size_t const sz = 0;

  std::error_code ec;
  auto mm = mf_.map_readonly(static_cast<file_off_t>(off), sz, ec);
  ASSERT_FALSE(ec) << "mappable_file::map_readonly: " << ec.message();

  EXPECT_EQ(mm.range(), file_range(static_cast<file_off_t>(off), 0));
  EXPECT_TRUE(mm.const_span().empty());
  EXPECT_EQ(mm.size(), 0u);
  EXPECT_EQ(to_sv(mm.const_span()), std::string_view{});
}

TEST_F(map_read_tests, read_span_unaligned_offset_and_size) {
  size_t const off = (kGranularity / 3) + 55;
  size_t const sz = (2 * kGranularity) + 17;
  ASSERT_LE(off + sz, total_size_);

  std::vector<std::byte> buf(sz);
  std::error_code ec;
  auto n =
      mf_.read(std::span<std::byte>(buf), static_cast<file_off_t>(off), ec);
  ASSERT_FALSE(ec) << "mappable_file::read: " << ec.message();
  ASSERT_EQ(n, sz);

  EXPECT_EQ(std::string_view(reinterpret_cast<char const*>(buf.data()), n),
            expect_slice(off, sz));
}

TEST_F(map_read_tests, read_void_ptr_small_slice) {
  size_t const off = 13;
  size_t const sz = 31;

  std::vector<std::byte> buf(sz);
  std::error_code ec;
  auto n = mf_.read(buf.data(), static_cast<file_off_t>(off), sz, ec);
  ASSERT_FALSE(ec) << "mappable_file::read: " << ec.message();
  ASSERT_EQ(n, sz);

  EXPECT_EQ(std::string_view(reinterpret_cast<char const*>(buf.data()), n),
            expect_slice(off, sz));
}

TEST_F(map_read_tests, read_short_when_request_crosses_eof) {
  size_t const off = total_size_ - 10;
  size_t const req = 50; // extends past EOF by 40 bytes

  std::vector<std::byte> buf(req);
  std::error_code ec;
  auto n = mf_.read(buf.data(), static_cast<file_off_t>(off), req, ec);
  ASSERT_FALSE(ec) << "mappable_file::read: " << ec.message();
  ASSERT_EQ(n, 10u);

  EXPECT_EQ(std::string_view(reinterpret_cast<char const*>(buf.data()), n),
            expect_slice(off, n));
}

TEST_F(map_read_tests, read_at_eof_returns_zero) {
  size_t const off = total_size_;
  std::vector<std::byte> buf(8);

  std::error_code ec;
  auto n =
      mf_.read(std::span<std::byte>(buf), static_cast<file_off_t>(off), ec);
  ASSERT_FALSE(ec) << "mappable_file::read: " << ec.message();
  EXPECT_EQ(n, 0u);
}

TEST_F(map_read_tests, lock_mapping) {
  {
    auto mm = mf_.map_readonly();
    std::error_code ec;
    mm.lock(ec);
    if (ec == std::errc::operation_not_permitted) {
      GTEST_SKIP() << "mlock not permitted";
    } else if (ec == kMlockQuotaError) {
      GTEST_SKIP() << "mlock quota exceeded";
    }
    EXPECT_FALSE(ec) << "mapped_memory::lock: " << ec.message() << "/"
                     << ec.value();
  }

  {
    auto mm = mf_.map_readonly();
    EXPECT_NO_THROW(mm.lock());
  }

  {
    auto mm = mf_.map_readonly();
    std::error_code ec;
    mm.lock(123, 456, ec);
    EXPECT_FALSE(ec) << "mapped_memory::lock: " << ec.message();
  }

  {
    auto mm = mf_.map_readonly();
    EXPECT_NO_THROW(mm.lock(123, 456));
  }
}

TEST_F(map_read_tests, lock_mapping_errors) {
  auto mm = mf_.map_readonly();

  EXPECT_NO_THROW(mm.lock(0, 0));

  EXPECT_THAT([&] { mm.lock(mm.size() + 1, 1); },
              ::testing::Throws<std::system_error>(::testing::Property(
                  &std::system_error::code, std::errc::invalid_argument)));
}

TEST_F(map_read_tests, advise_mapping) {
  std::error_code ec;
  auto mm = mf_.map_readonly(ec);
  ASSERT_FALSE(ec) << "mappable_file::map_readonly: " << ec.message();

  ec.clear();
  mm.advise(io_advice::willneed, ec);
  EXPECT_FALSE(ec) << "mapped_memory::advise: " << ec.message();

  EXPECT_NO_THROW(mm.advise(io_advice::normal));

  ec.clear();
  mm.advise(io_advice::dontneed, 123, 456, ec);
  EXPECT_FALSE(ec) << "mapped_memory::advise: " << ec.message();

  EXPECT_NO_THROW(mm.advise(io_advice::sequential, 123, 456));

  ec.clear();
  mm.advise(io_advice::random, 123, kGranularity + 456,
            io_advice_range::exclude_partial, ec);
  EXPECT_FALSE(ec) << "mapped_memory::advise: " << ec.message();

  EXPECT_NO_THROW(mm.advise(io_advice::random, 123, kGranularity + 456,
                            io_advice_range::include_partial));
}

TEST(map_empty, read_only) {
  readonly_memory_mapping zeroes;

  EXPECT_FALSE(zeroes);
  EXPECT_FALSE(zeroes.valid());

  auto const& ops = internal::get_native_memory_mapping_ops();
  zeroes = mappable_file::map_empty_readonly(ops, 8_MiB);
  auto span = zeroes.const_span<uint8_t>();

  EXPECT_TRUE(zeroes);
  EXPECT_TRUE(zeroes.valid());

  EXPECT_EQ(zeroes.size(), 8_MiB);
  EXPECT_EQ(span.size(), 8_MiB);
  EXPECT_TRUE(std::ranges::all_of(span, [](auto b) { return b == 0; }));

  zeroes.reset();

  EXPECT_FALSE(zeroes);
  EXPECT_FALSE(zeroes.valid());
}

TEST(map_empty, read_write) {
  memory_mapping mem;

  EXPECT_FALSE(mem);
  EXPECT_FALSE(mem.valid());

  auto const& ops = internal::get_native_memory_mapping_ops();
  mem = mappable_file::map_empty(ops, 8_MiB);
  auto span = mem.span<uint8_t>();

  EXPECT_TRUE(mem);
  EXPECT_TRUE(mem.valid());

  EXPECT_EQ(mem.size(), 8_MiB);
  EXPECT_EQ(span.size(), 8_MiB);
  EXPECT_TRUE(std::ranges::all_of(span, [](auto b) { return b == 0; }));

  std::ranges::fill(span, 0xAB);
  EXPECT_TRUE(std::ranges::all_of(span, [](auto b) { return b == 0xAB; }));

  auto bytespan = mem.span();
  EXPECT_EQ(bytespan.size(), 8_MiB);
  EXPECT_EQ(bytespan.data(), reinterpret_cast<std::byte*>(span.data()));

  mem.reset();

  EXPECT_FALSE(mem);
  EXPECT_FALSE(mem.valid());
}

class sparse_file_test : public ::testing::Test {
 protected:
  void SetUp() override {
    td.emplace();
    granularity = sparse_file_builder::hole_granularity(td->path());

    if (!granularity) {
      GTEST_SKIP() << "filesystem does not support sparse files";
    }
  }

  void TearDown() override { td.reset(); }

  std::mt19937_64 rng{42};
  std::optional<temporary_directory> td;
  std::optional<size_t> granularity;
};

TEST_F(sparse_file_test, basic) {
  auto path = td->path() / "sparse.bin";
  auto sfb = sparse_file_builder::create(path);
  sfb.truncate(3 * granularity.value());
  sfb.write_data(0, create_random_string(granularity.value(), rng));
  sfb.write_data(2 * granularity.value(),
                 create_random_string(granularity.value(), rng));
  // Holes *must* be punched after all data is written, at least on macOS.
  sfb.punch_hole(granularity.value(), granularity.value());
  sfb.commit();

  auto const& ops = internal::get_native_memory_mapping_ops();
  auto mf = mappable_file::create(ops, path);
  EXPECT_EQ(mf.size(), 3 * granularity.value());

  std::vector<file_extent_info> const expected_extents = {
      {extent_kind::data,
       file_range(0, static_cast<file_size_t>(granularity.value()))},
      {extent_kind::hole,
       file_range(static_cast<file_off_t>(granularity.value()),
                  static_cast<file_size_t>(granularity.value()))},
      {extent_kind::data,
       file_range(static_cast<file_off_t>(2 * granularity.value()),
                  static_cast<file_size_t>(granularity.value()))},
  };

  auto const actual_extents = mf.get_extents();
  EXPECT_EQ(3, actual_extents.size());
  EXPECT_EQ(expected_extents, actual_extents);
}

TEST_F(sparse_file_test, hole_at_start) {
  auto path = td->path() / "sparse.bin";
  auto sfb = sparse_file_builder::create(path);
  sfb.truncate(granularity.value() + 1);
  sfb.write_data(granularity.value(), create_random_string(1, rng));
  // Holes *must* be punched after all data is written, at least on macOS.
  sfb.punch_hole(0, granularity.value());
  sfb.commit();

  std::vector<file_extent_info> const expected_extents = {
      {extent_kind::hole,
       file_range(0, static_cast<file_size_t>(granularity.value()))},
      {extent_kind::data,
       file_range(static_cast<file_off_t>(granularity.value()), 1)},
  };

  auto const& ops = internal::get_native_memory_mapping_ops();
  auto mf = mappable_file::create(ops, path);
  EXPECT_EQ(mf.size(), granularity.value() + 1);

  auto const actual_extents = mf.get_extents();
  EXPECT_EQ(expected_extents, actual_extents);
}

TEST_F(sparse_file_test, hole_at_end) {
  auto path = td->path() / "sparse.bin";
  auto sfb = sparse_file_builder::create(path);
  sfb.truncate(2 * granularity.value());
  sfb.write_data(0, create_random_string(granularity.value(), rng));
  sfb.punch_hole(granularity.value(), granularity.value());
  sfb.commit();

  std::vector<file_extent_info> const expected_extents = {
      {extent_kind::data,
       file_range(0, static_cast<file_size_t>(granularity.value()))},
      {extent_kind::hole,
       file_range(static_cast<file_off_t>(granularity.value()),
                  static_cast<file_size_t>(granularity.value()))},
  };

  auto const& ops = internal::get_native_memory_mapping_ops();
  auto mf = mappable_file::create(ops, path);
  EXPECT_EQ(mf.size(), 2 * granularity.value());

  auto const actual_extents = mf.get_extents();
  EXPECT_EQ(expected_extents, actual_extents);
}

TEST_F(sparse_file_test, hole_only) {
  auto path = td->path() / "sparse.bin";
  auto sfb = sparse_file_builder::create(path);
  sfb.truncate(granularity.value());
  sfb.punch_hole(0, granularity.value());
  sfb.commit();

  std::vector<file_extent_info> const expected_extents = {
      {extent_kind::hole,
       file_range(0, static_cast<file_size_t>(granularity.value()))},
  };

  auto const& ops = internal::get_native_memory_mapping_ops();
  auto mf = mappable_file::create(ops, path);
  EXPECT_EQ(mf.size(), granularity.value());

  auto const actual_extents = mf.get_extents();
  EXPECT_EQ(1, actual_extents.size());
  EXPECT_EQ(expected_extents, actual_extents);
}

TEST_F(sparse_file_test, multiple_holes_and_data_blocks) {
  auto path = td->path() / "sparse.bin";
  auto sfb = sparse_file_builder::create(path);
  sfb.truncate(6 * granularity.value());
  sfb.write_data(0, create_random_string(granularity.value(), rng));
  sfb.write_data(2 * granularity.value(),
                 create_random_string(granularity.value(), rng));
  sfb.write_data(5 * granularity.value(),
                 create_random_string(granularity.value(), rng));
  // Holes *must* be punched after all data is written, at least on macOS.
  sfb.punch_hole(granularity.value(), granularity.value());
  sfb.punch_hole(3 * granularity.value(), 2 * granularity.value());
  sfb.commit();

  std::vector<file_extent_info> const expected_extents = {
      {extent_kind::data,
       file_range(0, static_cast<file_size_t>(granularity.value()))},
      {extent_kind::hole,
       file_range(static_cast<file_off_t>(granularity.value()),
                  static_cast<file_size_t>(granularity.value()))},
      {extent_kind::data,
       file_range(static_cast<file_off_t>(2 * granularity.value()),
                  static_cast<file_size_t>(granularity.value()))},
      {extent_kind::hole,
       file_range(static_cast<file_off_t>(3 * granularity.value()),
                  static_cast<file_size_t>(2 * granularity.value()))},
      {extent_kind::data,
       file_range(static_cast<file_off_t>(5 * granularity.value()),
                  static_cast<file_size_t>(granularity.value()))},
  };

  auto const& ops = internal::get_native_memory_mapping_ops();
  auto mf = mappable_file::create(ops, path);
  EXPECT_EQ(mf.size(), 6 * granularity.value());

  auto const actual_extents = mf.get_extents();
  EXPECT_EQ(5, actual_extents.size());
  EXPECT_EQ(expected_extents, actual_extents);
}

TEST_F(sparse_file_test, dense_and_empty) {
  auto const& ops = internal::get_native_memory_mapping_ops();
  auto const path = td->path() / "dense.bin";

  {
    std::ofstream os(path, std::ios::binary);
    ASSERT_TRUE(os.good());
    os << "dense";
    ASSERT_TRUE(os.good());
  }

  {
    auto mf = mappable_file::create(ops, path);
    std::vector<file_extent_info> const expected = {
        {extent_kind::data, file_range{0, 5}},
    };
    EXPECT_EQ(expected, mf.get_extents());
  }

  std::filesystem::resize_file(path, 0);
  auto mf = mappable_file::create(ops, path);
  EXPECT_TRUE(mf.get_extents().empty());
}

#ifndef _WIN32
TEST_F(sparse_file_test, truncated_after_open) {
  auto const& ops = internal::get_native_memory_mapping_ops();
  auto const path = td->path() / "dense.bin";

  {
    std::ofstream os(path, std::ios::binary);
    ASSERT_TRUE(os.good());
    os << "dense";
    ASSERT_TRUE(os.good());
  }

  auto mf = mappable_file::create(ops, path);
  std::filesystem::resize_file(path, 1);

  std::error_code ec;
  EXPECT_TRUE(mf.get_extents(ec).empty());
  EXPECT_TRUE(ec);
}
#endif

TEST_F(sparse_file_test, many_extents_with_trailing_hole) {
  // More than one batch of allocated ranges on Windows.
  constexpr size_t kNumDataRanges{260};
  auto const block_size = granularity.value();
  auto path = td->path() / "sparse.bin";
  auto sfb = sparse_file_builder::create(path);
  sfb.truncate(2 * kNumDataRanges * block_size);

  auto const data = create_random_string(block_size, rng);

  for (size_t i = 0; i < kNumDataRanges; ++i) {
    sfb.write_data(2 * i * block_size, data);
  }

  std::vector<file_extent_info> expected;

  for (size_t i = 0; i < kNumDataRanges; ++i) {
    auto const offset = 2 * i * block_size;
    sfb.punch_hole(offset + block_size, block_size);
    expected.emplace_back(
        extent_kind::data,
        file_range{static_cast<file_off_t>(offset), block_size});
    expected.emplace_back(
        extent_kind::hole,
        file_range{static_cast<file_off_t>(offset + block_size), block_size});
  }

  sfb.commit();

  auto const& ops = internal::get_native_memory_mapping_ops();
  auto mf = mappable_file::create(ops, path);

  EXPECT_EQ(expected, mf.get_extents());
}

TEST(extent_kind_test, ostream_operator) {
  std::ostringstream oss;
  oss << extent_kind::data << " and " << extent_kind::hole << " and "
      << static_cast<extent_kind>(42);
  EXPECT_EQ(oss.str(), "data and hole and <42>");
}

TEST(file_extent_info_test, ostream_operator) {
  std::ostringstream oss;
  oss << file_extent_info{extent_kind::data, file_range{123, 456}};
  EXPECT_EQ(oss.str(), "file_extent_info{kind=data, range=[123, 456]}");
}

TEST(mappable_file, map_empty_error) {
  auto const& ops = internal::get_native_memory_mapping_ops();

  EXPECT_THAT(
      [&] {
        mappable_file::map_empty(ops, std::numeric_limits<size_t>::max());
      },
      ::testing::Throws<std::system_error>());

  EXPECT_THAT(
      [&] {
        mappable_file::map_empty_readonly(ops,
                                          std::numeric_limits<size_t>::max());
      },
      ::testing::Throws<std::system_error>());
}

TEST(mappable_file, create_nonexistent_file) {
  temporary_directory td;
  auto const& ops = internal::get_native_memory_mapping_ops();

  EXPECT_THAT(
      [&] { mappable_file::create(ops, td.path() / "nonexistent.bin"); },
      ::testing::Throws<std::system_error>());
}
