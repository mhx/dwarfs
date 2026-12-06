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

#include <functional>

#include <dwarfs/internal/io_ops.h>
#include <dwarfs/internal/mmap_file_view.h>

namespace dwarfs::internal {

enum class open_file_mode {
  mmap,
  read,
};

class os_access_generic_data {
 public:
  using get_env_func = std::function<char const*(char const*)>;

  os_access_generic_data(std::ostream& err, get_env_func const& get_env);

  mmap_file_view_options const& fv_opts() const { return fv_opts_; }
  io_ops const& mm_ops() const { return mm_ops_; }
  file_size_t max_eager_read_size() const { return max_eager_read_size_; }
  open_file_mode open_mode() const { return open_mode_; }

 private:
  mmap_file_view_options fv_opts_;
  io_ops const& mm_ops_;
  file_size_t max_eager_read_size_{64 * 1024};
  open_file_mode open_mode_{open_file_mode::mmap};
};

} // namespace dwarfs::internal
