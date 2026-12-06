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

#include <algorithm>

#include <dwarfs/util.h>

#include <dwarfs/internal/io_ops_helpers.h>

namespace dwarfs::internal {

opened_file
open_file_handle(io_ops const& ops, std::filesystem::path const& path) {
  std::error_code ec;
  auto handle = ops.open(path, ec);

  if (ec) {
    throw std::system_error(ec, "failed to open file: " +
                                    path_to_utf8_string_sanitized(path));
  }

  return opened_file{ops, std::move(handle)};
}

std::vector<dwarfs::detail::file_extent_info>
logical_data_extents(file_size_t size) {
  if (size > 0) {
    return {{extent_kind::data, file_range{0, size}}};
  }
  return {};
}

bool range_is_all_zero(
    std::vector<dwarfs::detail::file_extent_info> const& extents,
    file_range range) noexcept {
  auto const it =
      std::ranges::upper_bound(extents, range.offset(), {},
                               [](auto const& ei) { return ei.range.end(); });
  return it != extents.end() && it->kind == extent_kind::hole &&
         range.end() <= it->range.end();
}

std::vector<dwarfs::detail::file_extent_info>
get_file_extents_noexcept(io_ops const& ops, std::any const& handle) {
  std::vector<dwarfs::detail::file_extent_info> extents;

  std::error_code ec;
  extents = ops.get_extents(handle, ec);

  if (ec) {
    ec.clear();
    extents.clear();
    auto const size = ops.size(handle, ec);

    if (!ec && size > 0) {
      extents.emplace_back(extent_kind::data, file_range{0, size});
    }
  }

  return extents;
}

} // namespace dwarfs::internal
