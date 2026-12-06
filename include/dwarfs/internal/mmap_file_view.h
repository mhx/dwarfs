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

#include <filesystem>
#include <optional>

#include <dwarfs/file_extent_mode.h>
#include <dwarfs/file_view.h>

namespace dwarfs::internal {

class io_ops;
class mappable_file;

struct mmap_file_view_options {
  std::optional<file_size_t> max_eager_map_size;
};

file_view create_mmap_file_view(internal::io_ops const& ops,
                                std::filesystem::path const& path);
file_view
create_mmap_file_view(internal::io_ops const& ops,
                      std::filesystem::path const& path,
                      mmap_file_view_options const& opts,
                      file_extent_mode extents = file_extent_mode::discover);

file_view
create_mmap_file_view(io_ops const& ops, std::filesystem::path const& path,
                      mmap_file_view_options const& opts,
                      file_extent_mode extents, mappable_file&& file);

} // namespace dwarfs::internal
