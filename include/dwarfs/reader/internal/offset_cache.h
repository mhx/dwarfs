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

#include <algorithm>
#include <cassert>
#include <memory>
#include <ostream>
#include <span>
#include <vector>

#include <dwarfs/container/small_vector.h>
#include <dwarfs/synchronized.h>

#include <dwarfs/internal/lru_cache.h>

namespace dwarfs::reader::internal {

template <typename InodeT, typename FileOffsetT, typename ChunkIndexT,
          size_t ChunkIndexInterval, size_t UpdaterMaxInlineOffsets>
class basic_offset_cache {
 public:
  using inode_type = InodeT;
  using file_offset_type = FileOffsetT;
  using chunk_index_type = ChunkIndexT;

  static constexpr size_t const chunk_index_interval = ChunkIndexInterval;

  class updater;

  class chunk_offsets {
   public:
    explicit chunk_offsets(chunk_index_type total_chunks)
        : state_{std::in_place, total_chunks} {}

    void update(chunk_index_type first_index,
                std::span<file_offset_type const> offsets,
                chunk_index_type chunk_index, file_offset_type file_offset,
                file_offset_type chunk_size) {
      auto state = state_.lock();

      state->last_chunk_index = chunk_index;
      state->last_file_offset = file_offset;
      state->last_chunk_size = chunk_size;

      if (first_index + offsets.size() > state->offsets.size()) {
        assert(first_index <= state->offsets.size());
        auto new_offsets = offsets.subspan(state->offsets.size() - first_index);
        std::ranges::copy(new_offsets, std::back_inserter(state->offsets));
      }
    }

    void update(updater const& upd, chunk_index_type chunk_index,
                file_offset_type file_offset, file_offset_type chunk_size) {
      update(upd.first_index(), upd.offsets(), chunk_index, file_offset,
             chunk_size);
    }

    std::pair<chunk_index_type, file_offset_type>
    find(file_offset_type offset, updater& upd) {
      auto state = state_.lock();
      auto const& offsets = state->offsets;

      upd.set_first_index(offsets.size());

      if (state->last_file_offset <= offset &&
          offset <= state->last_file_offset + state->last_chunk_size) {
        // this is likely a sequential read
        return {state->last_chunk_index, state->last_file_offset};
      }

      if (!offsets.empty()) {
        chunk_index_type best_index = offsets.size();

        if (offset < offsets.back()) {
          auto it = std::lower_bound(offsets.begin(), offsets.end(), offset);

          if (it != offsets.end()) {
            best_index = std::distance(offsets.begin(), it);
          }
        }

        if (best_index > 0) {
          return {chunk_index_interval * best_index, offsets[best_index - 1]};
        }
      }

      return {0, 0};
    }

    void dump(std::ostream& os) const {
      auto offsets =
          state_.with_lock([](auto const& state) { return state.offsets; });
      for (auto off : offsets) {
        os << "  " << off << "\n";
      }
    }

   private:
    struct state_type {
      explicit state_type(chunk_index_type total_chunks) {
        offsets.reserve(total_chunks / chunk_index_interval - 1);
      }

      chunk_index_type last_chunk_index{0};
      file_offset_type last_file_offset{0};
      file_offset_type last_chunk_size{0};
      std::vector<file_offset_type> offsets;
    };

    dwarfs::synchronized<state_type> state_;
  };

  using value_type = std::shared_ptr<chunk_offsets>;

  class updater {
   public:
    static constexpr size_t const max_inline_offsets = UpdaterMaxInlineOffsets;

    void set_first_index(chunk_index_type first_ix) { first_index_ = first_ix; }

    void add_offset(chunk_index_type index, file_offset_type offset) {
      if (index < chunk_index_interval || index % chunk_index_interval != 0)
          [[likely]] {
        return;
      }

      auto ix = index / chunk_index_interval - 1;
      assert(ix <= first_index_ + offsets_.size());

      if (ix == first_index_ + offsets_.size()) {
        offsets_.push_back(offset);
      }
    }

    chunk_index_type first_index() const { return first_index_; }

    std::span<file_offset_type const> offsets() const {
      // TODO: workaround for older boost small_vector
      return std::span(offsets_.data(), offsets_.size());
    }

   private:
    container::small_vector<file_offset_type, max_inline_offsets> offsets_;
    chunk_index_type first_index_{0};
  };

  explicit basic_offset_cache(size_t cache_size)
      : cache_{std::in_place, cache_size} {}

  value_type find(inode_type inode, chunk_index_type num_chunks) const {
    {
      auto cache = cache_.lock();

      if (auto it = cache->find(inode); it != cache->end()) {
        return it->second;
      }
    }

    return std::make_shared<chunk_offsets>(num_chunks);
  }

  void set(inode_type inode, value_type value) {
    cache_.lock()->set(inode, std::move(value));
  }

  void dump(std::ostream& os) const {
    std::vector<std::pair<typename cache_type::key_type,
                          typename cache_type::mapped_type>>
        contents;

    {
      auto cache = cache_.lock();
      std::ranges::copy(*cache, std::back_inserter(contents));
    }

    for (auto const& [inode, ent] : contents) {
      os << "inode " << inode << ":\n";
      ent->dump(os);
    }
  }

 private:
  using cache_type = dwarfs::internal::lru_cache<inode_type, value_type>;

  dwarfs::synchronized<cache_type> mutable cache_;
};

} // namespace dwarfs::reader::internal
