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

#pragma once

#include <any>
#include <filesystem>
#include <utility>
#include <vector>

#include <dwarfs/detail/file_extent_info.h>

#include <dwarfs/internal/io_ops.h>

namespace dwarfs::internal {

class opened_file {
 public:
  opened_file(io_ops const& ops, std::any handle) noexcept
      : ops_{ops}
      , handle_{std::move(handle)} {}

  opened_file(opened_file&& other) noexcept
      : ops_{other.ops_}
      , handle_{std::exchange(other.handle_, std::any{})} {}

  opened_file(opened_file const&) = delete;
  opened_file& operator=(opened_file const&) = delete;

  ~opened_file() {
    std::error_code ec;
    close(ec);
  }

  io_ops const& ops() const noexcept { return ops_; }
  std::any const& get() const noexcept { return handle_; }

  void close(std::error_code& ec) {
    if (handle_.has_value()) {
      ops_.close(handle_, ec);
      handle_.reset();
    }
  }

 private:
  friend class mappable_file;

  void prepare_mapping(std::error_code& ec) {
    ops_.prepare_mapping(handle_, ec);
  }

  io_ops const& ops_;
  std::any handle_;
};

opened_file
open_file_handle(io_ops const& ops, std::filesystem::path const& path);

std::vector<dwarfs::detail::file_extent_info>
logical_data_extents(file_size_t size);

bool range_is_all_zero(
    std::vector<dwarfs::detail::file_extent_info> const& extents,
    file_range range) noexcept;

std::vector<dwarfs::detail::file_extent_info>
get_file_extents_noexcept(io_ops const& ops, std::any const& handle);

} // namespace dwarfs::internal
