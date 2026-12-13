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
#include <cstddef>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>

#include <dwarfs/file_extent_mode.h>
#include <dwarfs/file_view.h>

#include "test_file_data.h"

namespace dwarfs::test {

// TODO: see which of those we actually need

struct mock_file_view_options {
  std::optional<bool> support_raw_bytes{};
  file_extent_mode extents{file_extent_mode::discover};
  // If set, this will be incremented for every created segment.
  std::shared_ptr<std::atomic<size_t>> segment_count{};
};

file_view
make_mock_file_view(std::string data, mock_file_view_options const& opts = {});

file_view
make_mock_file_view(std::string data, detail::file_extent_vector extents,
                    mock_file_view_options const& opts = {});

file_view
make_mock_file_view(std::string data, std::filesystem::path const& path,
                    mock_file_view_options const& opts = {});

file_view
make_mock_file_view(test_file_data data, std::filesystem::path const& path,
                    mock_file_view_options const& opts = {});

file_view make_mock_file_view(test_file_data data,
                              mock_file_view_options const& opts = {});

} // namespace dwarfs::test
