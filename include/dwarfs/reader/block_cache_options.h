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

#include <cstddef>
#include <iosfwd>
#include <memory>
#include <optional>

namespace dwarfs::reader {

namespace internal {
class pool_member;
}

/**
 * Copies of this handle share one byte budget across independent filesystems.
 * Only eviction is shared: block numbers and outstanding reads are local to
 * each filesystem. A reader that is idle need not retain any blocks.
 *
 * The limit covers uncompressed block capacity, not outstanding requests,
 * references held by callers, or decompressor state.
 */
class block_cache_pool {
 public:
  explicit block_cache_pool(size_t max_bytes);
  block_cache_pool(block_cache_pool const&) = default;
  block_cache_pool& operator=(block_cache_pool const&) = default;

  size_t max_bytes() const;

 private:
  friend class internal::pool_member;
  struct impl;
  std::shared_ptr<impl> impl_;
};

enum class block_cache_allocation_mode {
  MALLOC,
  MMAP,
};

/**
 * Select which thread initializes new blocks in the block cache.
 *
 * In general, initializing new blocks from the calling thread is faster in
 * FUSE-like scenarios. Most other workloads benefit from initializing blocks
 * in a worker thread.
 */
enum class block_cache_init_mode {
  CALLER, // The calling thread initializes new blocks.
  WORKER, // A worker thread initializes new blocks.
};

struct block_cache_options {
  size_t max_bytes{static_cast<size_t>(512) << 20};
  size_t num_workers{0};
  double decompress_ratio{1.0};
  bool disable_block_integrity_check{false};
  size_t sequential_access_detector_threshold{0};
  block_cache_allocation_mode allocation_mode{
      block_cache_allocation_mode::MALLOC};
  block_cache_init_mode block_init_mode{block_cache_init_mode::CALLER};

  // When supplied, this replaces the private cache and its max_bytes limit.
  std::optional<block_cache_pool> pool{};

  size_t capacity() const { return pool ? pool->max_bytes() : max_bytes; }
};

std::ostream& operator<<(std::ostream& os, block_cache_options const& opts);

} // namespace dwarfs::reader
