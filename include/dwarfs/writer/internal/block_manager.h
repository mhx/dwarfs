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

#pragma once

#include <optional>
#include <utility>
#include <vector>

#include <dwarfs/synchronized.h>
#include <dwarfs/writer/fragment_category.h>

#include <dwarfs/writer/internal/inode_hole_mapper.h>

#include <dwarfs/gen-cpp-lite/metadata_types.h>

namespace dwarfs::writer::internal {

class block_manager {
 public:
  using chunks_type = thrift::metadata::metadata::chunks_member_type;

  size_t get_logical_block() const;
  void set_written_block(size_t logical_block, size_t written_block,
                         fragment_category category);
  void
  map_logical_blocks(chunks_type& vec,
                     std::optional<inode_hole_mapper> const& hole_mapper) const;
  std::vector<fragment_category> get_written_block_categories() const;
  size_t num_blocks() const;

 private:
  struct state_type {
    size_t num_blocks{0};
    std::vector<std::optional<std::pair<size_t, fragment_category>>> block_map;
  };

  dwarfs::synchronized<state_type> mutable state_{std::in_place};
};

} // namespace dwarfs::writer::internal
