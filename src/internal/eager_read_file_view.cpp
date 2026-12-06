/* vim:set ts=2 sw=2 sts=2 et: */
/**
 * \author     Marcus Holland-Moritz (github@mhxnet.de)
 * \copyright  Copyright (c) Marcus Holland-Moritz
 *
 * This file is part of dwarfs.
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the “Software”), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED “AS IS”, WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 * SOFTWARE.
 *
 * SPDX-License-Identifier: MIT
 */

#include <cassert>
#include <cstring>
#include <memory>
#include <utility>

#include <dwarfs/binary_literals.h>
#include <dwarfs/util.h>

#include <dwarfs/internal/eager_read_file_view.h>
#include <dwarfs/internal/io_ops_helpers.h>

namespace dwarfs::internal {

namespace {

using namespace binary_literals;

// NOLINTNEXTLINE(cppcoreguidelines-avoid-c-arrays)
std::unique_ptr<std::byte[]>
read_all(opened_file const& file, std::filesystem::path const& path,
         file_size_t size) {
  // NOLINTNEXTLINE(cppcoreguidelines-avoid-c-arrays)
  std::unique_ptr<std::byte[]> buffer;

  if (size == 0) {
    return buffer;
  }

  auto const n = static_cast<size_t>(size);
  // NOLINTNEXTLINE(cppcoreguidelines-avoid-c-arrays)
  buffer = std::make_unique_for_overwrite<std::byte[]>(n);

  std::error_code ec;
  auto const actual = file.ops().pread(file.get(), buffer.get(), n, 0, ec);

  if (!ec && actual != n) {
    ec = make_error_code(std::errc::io_error);
  }

  if (ec) {
    throw std::system_error(ec, "failed to eagerly read file: " +
                                    path_to_utf8_string_sanitized(path));
  }

  return buffer;
}

class eager_read_file_view final
    : public detail::file_view_impl,
      public std::enable_shared_from_this<eager_read_file_view> {
 public:
  eager_read_file_view(opened_file const& file,
                       std::filesystem::path const& path, file_size_t size,
                       file_extent_mode extents)
      : size_{size}
      , path_{path}
      , extents_{extents == file_extent_mode::discover
                     ? get_file_extents_noexcept(file.ops(), file.get())
                     : logical_data_extents(size)}
      , bytes_{read_all(file, path, size)} {}

  file_size_t size() const override { return size_; }

  std::filesystem::path const& path() const override { return path_; }

  file_segment segment_at(file_range range) const override;

  file_extents_iterable
  extents(std::optional<file_range> range) const override {
    return {shared_from_this(), extents_, range.value_or(file_range{0, size_})};
  }

  bool supports_raw_bytes() const noexcept override { return true; }

  std::span<std::byte const> raw_bytes() const override {
    return {bytes_.get(), static_cast<size_t>(size_)};
  }

  void
  copy_bytes(void* dest, file_range range, std::error_code& ec) const override {
    auto const offset = range.offset();
    auto const size = range.size();

    ec.clear();

    if (size == 0) {
      return;
    }

    if (dest == nullptr || offset < 0 || size < 0) {
      ec = make_error_code(std::errc::invalid_argument);
      return;
    }

    if (offset > size_ || size > size_ - offset) {
      ec = make_error_code(std::errc::result_out_of_range);
      return;
    }

    std::memcpy(dest, bytes_.get() + offset, static_cast<size_t>(size));
  }

  size_t default_segment_size() const override { return 1_MiB; }

  void
  release_until(file_off_t /*offset*/, std::error_code& ec) const override {
    ec.clear();
  }

  void advise(io_advice /*adv*/, file_range range,
              std::error_code& ec) const override {
    ec.clear();

    if (range.offset() < 0 || range.size() < 0 || range.offset() > size_ ||
        range.size() > size_ - range.offset()) {
      ec = make_error_code(std::errc::invalid_argument);
    }
  }

 private:
  file_size_t const size_;
  std::filesystem::path const path_;
  std::vector<detail::file_extent_info> const extents_;
  // NOLINTNEXTLINE(cppcoreguidelines-avoid-c-arrays)
  std::unique_ptr<std::byte[]> const bytes_;
};

class eager_read_file_segment final : public detail::file_segment_impl {
 public:
  eager_read_file_segment(std::shared_ptr<eager_read_file_view const> view,
                          file_range range, bool is_zero)
      : view_{std::move(view)}
      , range_{range}
      , is_zero_{is_zero} {}

  file_off_t offset() const noexcept override { return range_.offset(); }

  file_size_t size() const noexcept override { return range_.size(); }

  file_range range() const noexcept override { return range_; }

  bool is_zero() const noexcept override { return is_zero_; }

  std::span<std::byte const> raw_bytes() const override {
    return view_->raw_bytes().subspan(range_.offset(), range_.size());
  }

  void advise(io_advice /*adv*/, std::error_code& ec) const override {
    ec.clear();
  }

  void lock(std::error_code& ec) const override { ec.clear(); }

 private:
  std::shared_ptr<eager_read_file_view const> view_;
  file_range const range_;
  bool const is_zero_;
};

file_segment eager_read_file_view::segment_at(file_range range) const {
  auto const offset = range.offset();
  auto const size = range.size();

  if (offset < 0 || size <= 0 || offset > size_ || size > size_ - offset) {
    return {};
  }

  return file_segment(std::make_shared<eager_read_file_segment>(
      shared_from_this(), range, range_is_all_zero(extents_, range)));
}

} // namespace

file_view
create_eager_read_file_view(opened_file file, std::filesystem::path const& path,
                            file_size_t size, file_extent_mode extents) {
  assert(size >= 0 && size <= kMaxEagerReadSize);
  // The native handle is closed at the end of this function, before the view
  // is published. The view and all derived segments own only memory.
  return file_view(
      std::make_shared<eager_read_file_view>(file, path, size, extents));
}

} // namespace dwarfs::internal
