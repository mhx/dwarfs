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

#include <fmt/format.h>

#include <stdexcept>

#include <dwarfs/binary_literals.h>
#include <dwarfs/platform.h>
#include <dwarfs/util.h>

#include <dwarfs/internal/eager_read_file_view.h>
#include <dwarfs/internal/option_parser.h>
#include <dwarfs/internal/os_access_generic_data.h>

using namespace dwarfs::binary_literals;

namespace dwarfs::internal {

namespace {

constexpr auto kIolayerOptsVar = "DWARFS_IOLAYER_OPTS";
constexpr auto kMaxEagerMapSizeOpt = "max_eager_map_size";
constexpr auto kMaxEagerReadSizeOpt = "max_eager_read_size";
constexpr auto kOpenModeOpt = "open_mode";

} // namespace

os_access_generic_data::os_access_generic_data(std::ostream& err,
                                               get_env_func const& get_env)
    : mm_ops_{get_native_memory_mapping_ops()} {
  fv_opts_.max_eager_map_size.emplace(kIs32BitArch ? 32_MiB : 1_TiB);

  if (auto const value = get_env(kIolayerOptsVar)) {
    option_parser parser{value};

    if (auto const max_eager = parser.get(kMaxEagerMapSizeOpt)) {
      if (*max_eager == "unlimited") {
        fv_opts_.max_eager_map_size.reset();
      } else {
        try {
          fv_opts_.max_eager_map_size.emplace(
              parse_size_with_unit(std::string{*max_eager}));
        } catch (std::exception const& e) {
          err << fmt::format("warning: ignoring invalid {} option '{}': {}\n",
                             kIolayerOptsVar, kMaxEagerMapSizeOpt,
                             exception_str(e));
        }
      }
    }

    if (auto const max_eager = parser.get(kMaxEagerReadSizeOpt)) {
      try {
        auto const size = parse_size_with_unit(std::string{*max_eager});
        if (size < 0 || size > kMaxEagerReadSize) {
          throw std::out_of_range("expected a size between 0 and 1 MiB");
        }
        max_eager_read_size_ = size;
      } catch (std::exception const& e) {
        err << fmt::format("warning: ignoring invalid {} option '{}': {}\n",
                           kIolayerOptsVar, kMaxEagerReadSizeOpt,
                           exception_str(e));
      }
    }

    if (auto const open_mode = parser.get(kOpenModeOpt)) {
      if (*open_mode == "mmap") {
        open_mode_ = open_file_mode::mmap;
      } else if (*open_mode == "read") {
        open_mode_ = open_file_mode::read;
      } else {
        err << fmt::format("warning: ignoring invalid {} option '{}': "
                           "expected 'mmap' or 'read'\n",
                           kIolayerOptsVar, kOpenModeOpt);
      }
    }

    parser.report_unused(
        [&err](std::string_view key, std::string_view /*value*/) {
          err << fmt::format("warning: ignoring unknown {} option '{}'\n",
                             kIolayerOptsVar, key);
        });
  }
}

} // namespace dwarfs::internal
