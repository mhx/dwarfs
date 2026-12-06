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

#include <cassert>

#include <dwarfs/writer/internal/block_manager.h>

namespace dwarfs::writer::internal {

size_t block_manager::get_logical_block() const {
  return state_.lock()->num_blocks++;
}

void block_manager::set_written_block(size_t logical_block,
                                      size_t written_block,
                                      fragment_category category) {
  auto state = state_.lock();
  assert(logical_block < state->num_blocks);
  if (state->block_map.size() < state->num_blocks) {
    state->block_map.resize(state->num_blocks);
  }
  state->block_map[logical_block] = std::make_pair(written_block, category);
}

void block_manager::map_logical_blocks(
    chunks_type& vec,
    std::optional<inode_hole_mapper> const& hole_mapper) const {
  auto state = std::as_const(state_).lock();
  for (auto&& c : vec) {
    if (hole_mapper && hole_mapper->is_hole(c)) {
      continue;
    }
    size_t block = c.block().value();
    assert(block < state->num_blocks);
    c.block() = state->block_map.at(block).value().first;
  }
}

std::vector<fragment_category>
block_manager::get_written_block_categories() const {
  std::vector<fragment_category> result;

  {
    auto state = std::as_const(state_).lock();

    result.resize(state->num_blocks);

    for (auto& b : state->block_map) {
      auto& mapping = b.value();
      result[mapping.first] = mapping.second;
    }
  }

  return result;
}

size_t block_manager::num_blocks() const { return state_.lock()->num_blocks; }

} // namespace dwarfs::writer::internal
