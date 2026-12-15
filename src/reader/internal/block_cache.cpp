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
#include <atomic>
#include <cassert>
#include <chrono>
#include <exception>
#include <future>
#include <iterator>
#include <list>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <shared_mutex>
#include <utility>
#include <vector>

#include <fmt/format.h>

#include <parallel_hashmap/phmap.h>

#include <dwarfs/error_fmt.h>
#include <dwarfs/file_view.h>
#include <dwarfs/logger.h>
#include <dwarfs/performance_monitor.h>
#include <dwarfs/reader/block_cache_options.h>
#include <dwarfs/reader/cache_tidy_config.h>
#include <dwarfs/scope_exit.h>
#include <dwarfs/synchronized.h>
#include <dwarfs/util.h>

#include <dwarfs/internal/fs_section.h>
#include <dwarfs/internal/lru_cache.h>
#include <dwarfs/internal/worker_group.h>
#include <dwarfs/reader/internal/block_cache.h>
#include <dwarfs/reader/internal/block_cache_byte_buffer_factory.h>
#include <dwarfs/reader/internal/cached_block.h>
#include <dwarfs/reader/internal/periodic_executor.h>

namespace dwarfs::reader {

struct block_cache_pool::impl {
  using block_ptr = std::shared_ptr<internal::cached_block>;
  struct entry {
    internal::pool_member* owner;
    size_t number;
    block_ptr block;
  };

  explicit impl(size_t capacity)
      : max_bytes{capacity} {}

  size_t const max_bytes;
  size_t bytes{0};
  std::mutex mx;
  std::list<entry> lru;
};

block_cache_pool::block_cache_pool(size_t max_bytes)
    : impl_{std::make_shared<impl>(max_bytes)} {}

size_t block_cache_pool::max_bytes() const { return impl_->max_bytes; }

} // namespace dwarfs::reader

namespace dwarfs::reader::internal {

using namespace dwarfs::internal;

// One namespace per reader. The pool mutex protects both the LRU and all
// member indices. Callers may hold their own reader lock, but eviction never
// takes another reader lock or calls into another reader.
class pool_member {
  using block_ptr = std::shared_ptr<cached_block>;
  using iterator = std::list<block_cache_pool::impl::entry>::iterator;

 public:
  explicit pool_member(block_cache_pool const& pool)
      : pool_{pool.impl_} {}

  pool_member(pool_member const&) = delete;
  pool_member& operator=(pool_member const&) = delete;

  ~pool_member() { clear(); }

  void clear() {
    {
      std::lock_guard lock(pool_->mx);
      for (auto const& [no, pos] : index_) {
        pool_->bytes -= pos->block->uncompressed_size();
        retired_.splice(retired_.end(), pool_->lru, pos);
      }
      index_.clear();
    }
    retired_.clear();
  }

  block_ptr find(size_t no, bool promote) {
    std::lock_guard lock(pool_->mx);
    if (auto it = index_.find(no); it != index_.end()) {
      if (promote) {
        pool_->lru.splice(pool_->lru.begin(), pool_->lru, it->second);
      }
      return it->second->block;
    }
    if (auto it = evicted_.find(no); it != evicted_.end()) {
      auto block = it->second.lock();
      evicted_.erase(it);
      if (block) {
        insert(no, block);
        ++reinserted_;
        return block;
      }
    }
    return {};
  }

  void set(size_t no, block_ptr block) {
    std::lock_guard lock(pool_->mx);
    evicted_.erase(no);
    if (auto it = index_.find(no); it != index_.end()) {
      // A worker extended a partially decompressed resident block.
      assert(it->second->block == block);
      pool_->lru.splice(pool_->lru.begin(), pool_->lru, it->second);
    } else {
      insert(no, std::move(block));
    }
  }

  // Never run the residency check (mincore) under the pool lock.
  std::vector<std::pair<size_t, block_ptr>> snapshot() const {
    std::lock_guard lock(pool_->mx);
    std::vector<std::pair<size_t, block_ptr>> blocks;
    blocks.reserve(index_.size());
    for (auto const& [no, pos] : index_) {
      blocks.emplace_back(no, pos->block);
    }
    return blocks;
  }

  bool erase(size_t no) {
    std::lock_guard lock(pool_->mx);
    if (auto it = index_.find(no); it != index_.end()) {
      remove(it->second);
      return true;
    }
    return false;
  }

  size_t evictions() const { return evictions_; }
  size_t reinserted() const { return reinserted_; }

 private:
  void remember(size_t no, block_ptr const& block) {
    // Avoid rescanning all outstanding ranges on every eviction.
    if (evicted_.size() >= next_sweep_) {
      erase_if(evicted_, [](auto const& p) { return p.second.expired(); });
      next_sweep_ = 2 * evicted_.size() + 16;
    }
    evicted_.emplace(no, block);
  }

  void remove(iterator pos) {
    if (pos->block.use_count() > 1) {
      // Outstanding block_ranges can still supply the block on a later hit.
      remember(pos->number, pos->block);
    }
    index_.erase(pos->number);
    pool_->bytes -= pos->block->uncompressed_size();
    // Drop our reference before the owner can close and destroy its logger.
    pool_->lru.erase(pos);
  }

  void insert(size_t no, block_ptr block) {
    auto const size = block->uncompressed_size();
    if (size > pool_->max_bytes) {
      // Serve the request without displacing smaller blocks.
      remember(no, block);
      return;
    }
    while (pool_->bytes > pool_->max_bytes - size) {
      auto pos = std::prev(pool_->lru.end());
      auto& victim = *pos->owner;
      victim.remove(pos);
      ++victim.evictions_;
    }
    pool_->lru.emplace_front(this, no, std::move(block));
    try {
      index_.emplace(no, pool_->lru.begin());
    } catch (...) {
      pool_->lru.pop_front();
      throw;
    }
    pool_->bytes += size;
  }

  std::shared_ptr<block_cache_pool::impl> const pool_;
  // Construct the list up front: some implementations allocate a sentinel.
  // This lets us release blocks outside the pool lock without allocating at
  // shutdown.
  std::list<block_cache_pool::impl::entry> retired_;
  phmap::flat_hash_map<size_t, iterator> index_;
  phmap::flat_hash_map<size_t, std::weak_ptr<cached_block>> evicted_;
  size_t next_sweep_{16};
  size_t evictions_{0};
  size_t reinserted_{0};
};

namespace {

class sequential_access_detector {
 public:
  virtual ~sequential_access_detector() = default;

  virtual void set_block_count(size_t) = 0;
  virtual void touch(size_t block_no) = 0;
  virtual std::optional<size_t> prefetch() const = 0;
};

class no_sequential_access_detector : public sequential_access_detector {
 public:
  void set_block_count(size_t) override {}
  void touch(size_t) override {}
  std::optional<size_t> prefetch() const override { return std::nullopt; }
};

class lru_sequential_access_detector : public sequential_access_detector {
 public:
  explicit lru_sequential_access_detector(size_t seq_blocks)
      : state_{std::in_place, seq_blocks}
      , seq_blocks_{seq_blocks} {}

  void set_block_count(size_t num_blocks) override {
    auto state = state_.lock();
    state->num_blocks = num_blocks;
    state->lru.clear();
    state->is_sequential.reset();
  }

  void touch(size_t block_no) override {
    auto state = state_.lock();
    state->lru.set(
        block_no, block_no,
        // NOLINTNEXTLINE(cppcoreguidelines-rvalue-reference-param-not-moved)
        [&state](size_t, size_t&&) { state->is_sequential.reset(); });
  }

  std::optional<size_t> prefetch() const override {
    auto state = state_.lock();

    if (state->lru.size() < seq_blocks_) {
      return std::nullopt;
    }

    if (state->is_sequential.has_value()) {
      return std::nullopt;
    }

    auto minmax = std::ranges::minmax_element(
        state->lru,
        [](auto const& a, auto const& b) { return a.first < b.first; });

    auto min = minmax.min->first;
    auto max = minmax.max->first;

    state->is_sequential = max - min + 1 == seq_blocks_;

    if (*state->is_sequential && max + 1 < state->num_blocks) {
      return max + 1;
    }

    return std::nullopt;
  }

 private:
  using lru_type = lru_cache<size_t, size_t>;

  struct state_type {
    explicit state_type(size_t seq_blocks)
        : lru{seq_blocks} {}

    lru_type lru;
    std::optional<bool> is_sequential;
    size_t num_blocks{0};
  };

  synchronized<state_type> mutable state_;
  size_t const seq_blocks_;
};

// Prefetching doesn't need a shared future state.
using request_promise = std::optional<std::promise<block_range>>;

class block_request {
 public:
  block_request(size_t begin, size_t end, request_promise&& promise)
      : begin_(begin)
      , end_(end)
      , promise_(std::move(promise)) {
    DWARFS_CHECK(begin_ < end_, "invalid block_request");
  }

  block_request(block_request&&) = default;
  block_request& operator=(block_request&&) = default;

  bool operator<(block_request const& rhs) const { return end_ < rhs.end_; }

  size_t end() const { return end_; }

  void fulfill(std::shared_ptr<cached_block> const& block) {
    if (promise_) {
      promise_->set_value(block_range(block, begin_, end_ - begin_));
    }
  }

  void error(std::exception_ptr const& error) {
    if (promise_) {
      promise_->set_exception(error);
    }
  }

 private:
  size_t begin_{0};
  size_t end_{0};
  request_promise promise_;
};

class block_request_set {
 public:
  block_request_set(std::shared_ptr<cached_block> block, size_t block_no)
      : block_(std::move(block))
      , block_no_(block_no) {}

  ~block_request_set() { assert(queue_.empty()); }

  void add(size_t begin, size_t end, request_promise&& promise) {
    queue_.emplace_back(begin, end, std::move(promise));
    // NOLINTNEXTLINE(modernize-use-ranges)
    std::push_heap(queue_.begin(), queue_.end());
  }

  block_request get() {
    // NOLINTNEXTLINE(modernize-use-ranges)
    std::pop_heap(queue_.begin(), queue_.end());
    block_request tmp = std::move(queue_.back());
    queue_.pop_back();
    return tmp;
  }

  bool empty() const { return queue_.empty(); }

  std::vector<block_request> take_requests() {
    return std::exchange(queue_, {});
  }

  std::shared_ptr<cached_block> const& block() const { return block_; }

  void set_block(std::shared_ptr<cached_block> block) {
    assert(!block_ && block);
    block_ = std::move(block);
  }

  size_t block_no() const { return block_no_; }

 private:
  std::vector<block_request> queue_;
  std::shared_ptr<cached_block> block_;
  size_t const block_no_;
};

// Keep block stats separate from the cache itself
struct block_decompression_stats {
  void update(cached_block const& cb) {
    if (cb.range_end() < cb.uncompressed_size()) {
      partially_decompressed.fetch_add(1, std::memory_order_relaxed);
    }
    total_decompressed_bytes.fetch_add(cb.range_end(),
                                       std::memory_order_relaxed);
    total_block_bytes.fetch_add(cb.uncompressed_size(),
                                std::memory_order_relaxed);
  }

  std::atomic<size_t> partially_decompressed{0};
  std::atomic<size_t> total_block_bytes{0};
  std::atomic<size_t> total_decompressed_bytes{0};
};

// multi-threaded block cache
template <typename LoggerPolicy>
class block_cache_ final : public block_cache::impl {
 public:
  block_cache_(logger& lgr, os_access const& os, file_view const& mm,
               block_cache_options const& options,
               std::shared_ptr<performance_monitor const> const& perfmon
               [[maybe_unused]],
               block_cache::clock_function manual_tidy_clock)
      : cache_(0)
      , manual_tidy_clock_{std::move(manual_tidy_clock)}
      , tidy_runner_{mx_, {}, "tidy-blkcache", [this] { tidy_cache(); }}
      , mm_{mm}
      , buffer_factory_{block_cache_byte_buffer_factory::create(
            os, options.allocation_mode)}
      , LOG_PROXY_INIT(lgr)
      // clang-format off
      PERFMON_CLS_PROXY_INIT(perfmon, "block_cache")
      PERFMON_CLS_TIMER_INIT(get, "block_no", "offset", "size")
      PERFMON_CLS_TIMER_INIT(process, "block_no")
      PERFMON_CLS_TIMER_INIT(decompress, "range_end") // clang-format on
      , seq_access_detector_{create_seq_access_detector(
            options.sequential_access_detector_threshold)}
      , os_{os}
      , options_(options) {
    if (options.pool) {
      member_ = std::make_unique<pool_member>(*options.pool);
      return;
    }
    cache_.set_prune_hook(
        [this](size_t block_no, std::shared_ptr<cached_block>&& block) {
          on_block_removed("evicted", block_no, std::move(block));
          blocks_evicted_.fetch_add(1, std::memory_order_relaxed);
        });
  }

  ~block_cache_() noexcept override {
    LOG_DEBUG << "stopping cache workers";

    tidy_runner_.stop();

    {
      std::unique_lock lock(mx_wg_);

      if (wg_) {
        wg_.stop();
      }
    }

    if (!blocks_created_.load()) {
      return;
    }

    if (member_) {
      member_->clear();
      blocks_evicted_ = member_->evictions();
      blocks_reinserted_ = member_->reinserted();
    }

    LOG_DEBUG << "cached blocks:";

    for (auto const& cb : cache_) {
      LOG_DEBUG << "  block " << cb.first << ", decompression ratio = "
                << static_cast<double>(cb.second->range_end()) /
                       static_cast<double>(cb.second->uncompressed_size());
      block_stats_->update(*cb.second);
    }

    LOG_DEBUG << "evicted blocks:";

    for (auto const& cb : evicted_blocks_) {
      if (auto block = cb.second.lock()) {
        LOG_DEBUG << "  block " << cb.first << ", decompression ratio = "
                  << static_cast<double>(block->range_end()) /
                         static_cast<double>(block->uncompressed_size());
        block_stats_->update(*block);
      }
    }

    double fast_hit_rate =
        100.0 * (active_hits_fast_ + cache_hits_fast_) / range_requests_;
    double slow_hit_rate =
        100.0 * (active_hits_slow_ + cache_hits_slow_) / range_requests_;
    double miss_rate = 100.0 - (fast_hit_rate + slow_hit_rate);
    double avg_decompression = 100.0 * block_stats_->total_decompressed_bytes /
                               block_stats_->total_block_bytes;

    // The same block can be evicted multiple times. Active requests may hold
    // on to a block that has been evicted from the cache and re-insert the
    // block after the request is complete. So it's not a bug to see the
    // number of evicted blocks outgrow the number of created blocks.
    LOG_VERBOSE << "blocks created: " << blocks_created_.load();
    LOG_VERBOSE << "blocks evicted: " << blocks_evicted_.load();
    LOG_VERBOSE << "blocks reinserted: " << blocks_reinserted_.load();
    LOG_VERBOSE << "blocks tidied: " << blocks_tidied_.load();
    LOG_VERBOSE << "total requests: " << range_requests_.load();
    LOG_VERBOSE << "sequential prefetches: " << sequential_prefetches_.load();
    LOG_VERBOSE << "active hits (fast): " << active_hits_fast_.load();
    LOG_VERBOSE << "active hits (slow): " << active_hits_slow_.load();
    LOG_VERBOSE << "cache hits (fast): " << cache_hits_fast_.load();
    LOG_VERBOSE << "cache hits (slow): " << cache_hits_slow_.load();

    LOG_VERBOSE << "total bytes decompressed: "
                << block_stats_->total_decompressed_bytes;
    LOG_VERBOSE << "average block decompression: "
                << fmt::format("{:.1f}", avg_decompression) << "%";

    LOG_VERBOSE << "fast hit rate: " << fmt::format("{:.3f}", fast_hit_rate)
                << "%";
    LOG_VERBOSE << "slow hit rate: " << fmt::format("{:.3f}", slow_hit_rate)
                << "%";
    LOG_VERBOSE << "miss rate: " << fmt::format("{:.3f}", miss_rate) << "%";
  }

  size_t block_count() const override { return block_.size(); }

  void insert(fs_section const& section) override {
    block_.emplace_back(section);
    seq_access_detector_->set_block_count(block_.size());
  }

  void set_block_size(size_t size) override {
    DWARFS_CHECK(size > 0, "block size is zero");

    if (member_) {
      return;
    }

    auto max_blocks = std::max<size_t>(options_.max_bytes / size, 1);

    if (!block_.empty() && max_blocks > block_.size()) {
      max_blocks = block_.size();
    }

    std::lock_guard lock(mx_);
    cache_.set_max_size(max_blocks);
  }

  void set_num_workers(size_t num) override {
    auto tmp =
        worker_group(LOG_GET_LOGGER, os_, "blkcache", {.num_workers = num});
    {
      std::unique_lock lock(mx_wg_);
      std::swap(wg_, tmp);
    }
  }

  void set_tidy_config(cache_tidy_config const& cfg) override {
    if (cfg.strategy != cache_tidy_strategy::NONE &&
        cfg.interval == std::chrono::nanoseconds::zero()) {
      DWARFS_THROW(runtime_error, "tidy interval is zero");
    }

    // Serialize config changes, including starting and stopping the runner.
    // The runner itself uses mx_, so don't hold mx_ while stopping it.
    std::lock_guard config_lock(mx_tidy_config_);

    {
      std::lock_guard lock(mx_);

      if (cfg.strategy == cache_tidy_strategy::EXPIRY_TIME &&
          tidy_config_.strategy != cache_tidy_strategy::EXPIRY_TIME) {
        // Touch all blocks to start the expiry timer.
        auto const now = tidy_clock_now();
        for (auto const& entry : cache_) {
          entry.second->touch(now);
        }
        if (member_) {
          for (auto const& [no, block] : member_->snapshot()) {
            block->touch(now);
          }
        }
      }

      tidy_config_ = cfg;
    }

    if (manual_tidy_clock_) {
      return;
    }

    if (cfg.strategy == cache_tidy_strategy::NONE) {
      tidy_runner_.stop();
    } else {
      tidy_runner_.set_period(cfg.interval);

      if (!tidy_runner_.running()) {
        tidy_runner_.start();
      }
    }
  }

  void tidy_now() override {
    std::lock_guard lock(mx_);
    tidy_cache();
  }

  std::future<block_range>
  get(size_t block_no, size_t offset, size_t size) const override {
    request_promise promise{std::in_place};
    auto future = promise->get_future();
    request(block_no, offset, size, std::move(promise));
    return future;
  }

  void prefetch(size_t block_no, size_t offset,
                size_t size) const noexcept override {
    try {
      request(block_no, offset, size, std::nullopt);
    } catch (...) {
      // Prefetching is best-effort.
    }
  }

 private:
  void request(size_t block_no, size_t offset, size_t size,
               request_promise promise) const {
    PERFMON_CLS_SCOPED_SECTION(get)
    PERFMON_SET_CONTEXT(block_no, offset, size)

    seq_access_detector_->touch(block_no);

    scope_exit do_prefetch{[this] { try_prefetch(); }};

    range_requests_.fetch_add(1, std::memory_order_relaxed);

    // First, let's see if it's an uncompressed block, in which case we
    // can completely bypass the cache
    try {
      if (block_no >= block_.size()) {
        DWARFS_THROWF(runtime_error, "block number out of range {0} >= {1}",
                      block_no, block_.size());
      }

      // TODO: we probably want to change the interface for `section.data()`
      //       so that we don't need multiple different `data()` methods
      if (mm_.supports_raw_bytes()) {
        auto const& section = DWARFS_NOTHROW(block_.at(block_no));

        if (section.compression() == compression_type::NONE) {
          if (!options_.disable_block_integrity_check &&
              !section.check_fast_mm(mm_)) {
            DWARFS_THROW(runtime_error, "block data integrity check failed");
          }

          LOG_TRACE << "block " << block_no
                    << " is uncompressed, bypassing cache";
          if (promise) {
            promise->set_value(
                block_range(section.raw_bytes(mm_), offset, size));
          }
          return;
        }
      }
    } catch (...) {
      if (promise) {
        promise->set_exception(std::current_exception());
      }
      return;
    }

    if (size == 0 || size > std::numeric_limits<size_t>::max() - offset) {
      try {
        DWARFS_THROW(runtime_error, "invalid block request range");
      } catch (...) {
        if (promise) {
          promise->set_exception(std::current_exception());
        }
      }
      return;
    }

    std::unique_lock lock(mx_);

    auto const range_end = offset + size;

    // Each active block has exactly one request set and at most one worker job.
    if (auto ia = active_.find(block_no); ia != active_.end()) {
      LOG_TRACE << "block " << block_no << " found in active set";

      auto const& brs = ia->second;
      auto const& block = brs->block();

      if (block && range_end <= block->range_end()) {
        touch_if_expiry_time(*block);
        // We're done.
        if (promise) {
          promise->set_value(block_range(block, offset, size));
        }
        active_hits_fast_.fetch_add(1, std::memory_order_relaxed);
      } else {
        // Extend the existing set.
        brs->add(offset, range_end, std::move(promise));
        active_hits_slow_.fetch_add(1, std::memory_order_relaxed);
      }

      return;
    }

    // See if it's cached (fully or partially decompressed)
    if (auto block = find_block(block_no)) {
      // Nice, at least the block is already there.

      LOG_TRACE << "block " << block_no << " found in cache";

      touch_if_expiry_time(*block);

      if (range_end <= block->range_end()) {
        // We can immediately satisfy the promise
        if (promise) {
          promise->set_value(block_range(std::move(block), offset, size));
        }
        cache_hits_fast_.fetch_add(1, std::memory_order_relaxed);
      } else {
        cache_hits_slow_.fetch_add(1, std::memory_order_relaxed);
        start_request_set(lock, block_no, std::move(block), offset, range_end,
                          std::move(promise));
      }

      return;
    }

    // Bummer. We don't know anything about the block.

    LOG_TRACE << "block " << block_no << " not found";

    if (!member_) {
      cleanup_evicted_blocks();
    }

    start_request_set(lock, block_no, {}, offset, range_end,
                      std::move(promise));
  }

  void try_prefetch() const noexcept {
    try {
      if (auto next = seq_access_detector_->prefetch()) {
        std::unique_lock lock(mx_);

        if (active_.find(*next) == active_.end() && !find_block(*next, false)) {
          sequential_prefetches_.fetch_add(1, std::memory_order_relaxed);
          LOG_TRACE << "prefetching block " << *next;
          start_request_set(lock, *next, {}, 0,
                            std::numeric_limits<size_t>::max(), std::nullopt);
        }
      }
    } catch (...) {
      // Prefetching is best-effort.
    }
  }

  // Requires mx_.
  std::chrono::steady_clock::time_point tidy_clock_now() const {
    return manual_tidy_clock_ ? manual_tidy_clock_()
                              : std::chrono::steady_clock::now();
  }

  // Requires mx_.
  void touch_if_expiry_time(cached_block& block) const {
    if (tidy_config_.strategy == cache_tidy_strategy::EXPIRY_TIME) {
      block.touch(tidy_clock_now());
    }
  }

  // NOLINTBEGIN(cppcoreguidelines-rvalue-reference-param-not-moved)
  void on_block_removed(std::string_view action, size_t block_no,
                        std::shared_ptr<cached_block>&& block) {
    // NOLINTEND(cppcoreguidelines-rvalue-reference-param-not-moved)
    LOG_DEBUG << "block " << block_no << " " << action
              << " from cache, decompression ratio = "
              << static_cast<double>(block->range_end()) /
                     static_cast<double>(block->uncompressed_size());
    std::weak_ptr<cached_block> weak_block(block);
    block.reset();
    if (!weak_block.expired()) {
      LOG_TRACE << "block " << block_no << " still has "
                << weak_block.use_count()
                << " references, keeping weak pointer";
      evicted_blocks_.emplace(block_no, std::move(weak_block));
    }
  }

  void cleanup_evicted_blocks() const {
    auto const before = evicted_blocks_.size();
    erase_if(evicted_blocks_, [](auto const& p) { return p.second.expired(); });
    auto const after = evicted_blocks_.size();
    if (before != after) {
      LOG_TRACE << "cleaned up " << (before - after)
                << " expired evicted blocks";
    }
  }

  std::shared_ptr<cached_block>
  find_block(size_t block_no, bool promote = true) const {
    if (member_) {
      return member_->find(block_no, promote);
    }
    if (auto it = evicted_blocks_.find(block_no); it != evicted_blocks_.end()) {
      if (auto block = it->second.lock()) {
        LOG_TRACE << "re-inserting previously evicted block " << block_no
                  << " into cache";
        // Erase before re-adding, since the cache will likely evict another
        // block, invalidating the iterator.
        evicted_blocks_.erase(it);
        cache_.set(block_no, std::move(block));
        blocks_reinserted_.fetch_add(1, std::memory_order_relaxed);
      }
    }
    auto it = cache_.find(block_no, promote);
    return it == cache_.end() ? nullptr : it->second;
  }

  static std::unique_ptr<sequential_access_detector>
  create_seq_access_detector(size_t threshold) {
    if (threshold == 0) {
      return std::make_unique<no_sequential_access_detector>();
    }

    return std::make_unique<lru_sequential_access_detector>(threshold);
  }

  std::shared_ptr<cached_block> create_cached_block(size_t block_no) const {
    auto const& section = DWARFS_NOTHROW(block_.at(block_no));

    auto unique = cached_block::create(LOG_GET_LOGGER, section,
                                       section.segment(mm_), buffer_factory_,
                                       options_.disable_block_integrity_check);

    std::shared_ptr<cached_block> block{
        unique.release(),
        [stats = std::weak_ptr<block_decompression_stats>{block_stats_},
         deleter = std::move(unique.get_deleter())](auto* p) {
          if (auto locked = stats.lock()) {
            locked->update(*p);
          }
          deleter(p);
        }};

    blocks_created_.fetch_add(1, std::memory_order_relaxed);
    return block;
  }

  // Must be called while holding mx_, but may release the lock before
  // returning.
  void start_request_set(std::unique_lock<std::mutex>& lock, size_t block_no,
                         std::shared_ptr<cached_block> block, size_t offset,
                         size_t range_end, request_promise&& promise) const {
    assert(lock.owns_lock());

    std::shared_ptr<block_request_set> brs;

    try {
      brs = std::make_shared<block_request_set>(block, block_no);
      brs->add(offset, range_end, std::move(promise));

      auto const inserted = active_.emplace(block_no, brs).second;
      DWARFS_CHECK(inserted, "block already active");
    } catch (...) {
      // No other request can have joined this set yet.
      if (brs && !brs->empty()) {
        brs->get().error(std::current_exception());
      } else if (promise) {
        promise->set_exception(std::current_exception());
      }
      return;
    }

    try {
      // The active entry reserves this block. Other readers can join the
      // request set while we initialize the block or submit the job.
      lock.unlock();

      if (!block && options_.block_init_mode == block_cache_init_mode::CALLER) {
        block = create_cached_block(block_no);
      }

      enqueue_job(brs, std::move(block));
    } catch (...) {
      fail_request_set(lock, *brs, std::current_exception());
    }
  }

  // Initialization or submission failed. Remove the active entry before
  // notifying every joined request.
  void
  fail_request_set(std::unique_lock<std::mutex>& lock, block_request_set& brs,
                   std::exception_ptr const& error) const {
    if (!lock.owns_lock()) {
      lock.lock();
    }

    auto requests = brs.take_requests();
    active_.erase(brs.block_no());
    lock.unlock();

    for (auto& req : requests) {
      req.error(error);
    }
  }

  void init_worker_group() const {
    std::unique_lock lock(mx_wg_);

    if (!wg_) {
      wg_ = worker_group(LOG_GET_LOGGER, os_, "blkcache",
                         {.num_workers = std::max(options_.num_workers > 0
                                                      ? options_.num_workers
                                                      : hardware_concurrency(),
                                                  static_cast<size_t>(1))});
    }
  }

  void enqueue_job(std::shared_ptr<block_request_set> brs,
                   std::shared_ptr<cached_block> block) const {
    std::shared_lock lock(mx_wg_);

    // The exclusive lock in init_worker_group() serializes initialization.
    if (!wg_) {
      lock.unlock();
      init_worker_group();
      lock.lock();
    }

    if (!wg_.add_job(
            [this, brs = std::move(brs), block = std::move(block)]() mutable {
              process_job(*brs, std::move(block));
            })) {
      DWARFS_THROW(runtime_error, "block cache worker group is stopped");
    }
  }

  void process_job(block_request_set& brs,
                   std::shared_ptr<cached_block> block) const {
    PERFMON_CLS_SCOPED_SECTION(process)

    auto block_no = brs.block_no();
    PERFMON_SET_CONTEXT(block_no)

    LOG_TRACE << "processing block " << block_no;

    // A new request in WORKER mode must create the block first.
    if (!block) {
      try {
        block = create_cached_block(block_no);
      } catch (...) {
        std::unique_lock lock(mx_);
        fail_request_set(lock, brs, std::current_exception());
        return;
      }
    }

    std::unique_lock lock(mx_);

    if (!brs.block()) {
      brs.set_block(block);
    }

    for (;;) {
      if (brs.empty()) {
        // Publish the completed block and remove the request set.
        touch_if_expiry_time(*block);

        LOG_DEBUG << "inserting block " << block_no << " into cache";

        if (member_) {
          member_->set(block_no, std::move(block));
        } else {
          cache_.set(block_no, std::move(block));
          evicted_blocks_.erase(block_no);
        }
        active_.erase(block_no);
        return;
      }

      {
        auto req = brs.get();
        bool const is_last_req = brs.empty();

        // Leave the set active and allow readers to extend it.
        lock.unlock();

        // Process this request!

        size_t range_end = req.end();
        auto max_end = block->uncompressed_size();

        if (range_end == std::numeric_limits<size_t>::max()) {
          range_end = max_end;
        }

        if (is_last_req) {
          double ratio =
              static_cast<double>(range_end) / static_cast<double>(max_end);
          if (ratio > options_.decompress_ratio) {
            LOG_TRACE << "block " << block_no << " over ratio: " << ratio
                      << " > " << options_.decompress_ratio;
            range_end = max_end;
          }
        }

        try {
          if (range_end > block->range_end()) {
            PERFMON_CLS_SCOPED_SECTION(decompress)
            PERFMON_SET_CONTEXT(range_end)

            LOG_TRACE << "decompressing block " << block_no
                      << " until position " << range_end;

            block->decompress_until(range_end);
          }

          req.fulfill(block);
        } catch (...) {
          req.error(std::current_exception());
        }
      }

      lock.lock();
    }
  }

  template <typename Pred>
  void remove_block_if(Pred const& predicate) {
    if (member_) {
      for (auto const& [no, block] : member_->snapshot()) {
        if (!active_.contains(no) && predicate(*block) && member_->erase(no)) {
          ++blocks_tidied_;
        }
      }
      return;
    }
    auto it = cache_.begin();

    while (it != cache_.end()) {
      // A partially decompressed block may still be cached while a worker
      // extends it, so leave active blocks alone.
      if (active_.find(it->first) == active_.end() && predicate(*it->second)) {
        LOG_TRACE << "tidying block " << it->first;
        it = cache_.erase(
            it, [this](size_t block_no, std::shared_ptr<cached_block>&& block) {
              on_block_removed("tidied", block_no, std::move(block));
              blocks_tidied_.fetch_add(1, std::memory_order_relaxed);
            });
      } else {
        LOG_TRACE << "keeping block " << it->first;
        ++it;
      }
    }
  }

  void tidy_cache() {
    switch (tidy_config_.strategy) {
    case cache_tidy_strategy::EXPIRY_TIME:
      LOG_DEBUG << "tidying cache by expiry time";
      remove_block_if([tp = tidy_clock_now() -
                            tidy_config_.expiry_time](cached_block const& blk) {
        return blk.last_used_before(tp);
      });
      break;

    case cache_tidy_strategy::BLOCK_SWAPPED_OUT: {
      LOG_DEBUG << "tidying cache by swapped out blocks";
      std::vector<uint8_t> tmp;
      remove_block_if([&tmp](cached_block const& blk) {
        return blk.any_pages_swapped_out(tmp);
      });
    } break;

    default:
      break;
    }
  }

  using lru_type = lru_cache<size_t, std::shared_ptr<cached_block>>;
  template <typename Key, typename Value>
  using fast_map_type = phmap::flat_hash_map<Key, Value>;

  mutable std::mutex mx_;
  mutable lru_type cache_;
  std::unique_ptr<pool_member> member_;
  mutable fast_map_type<size_t, std::weak_ptr<cached_block>> evicted_blocks_;
  mutable fast_map_type<size_t, std::shared_ptr<block_request_set>> active_;
  std::mutex mx_tidy_config_;
  block_cache::clock_function const manual_tidy_clock_;
  periodic_executor tidy_runner_;

  mutable std::atomic<size_t> blocks_created_{0};
  mutable std::atomic<size_t> blocks_evicted_{0};
  mutable std::atomic<size_t> blocks_reinserted_{0};
  mutable std::atomic<size_t> range_requests_{0};
  mutable std::atomic<size_t> active_hits_fast_{0};
  mutable std::atomic<size_t> active_hits_slow_{0};
  mutable std::atomic<size_t> cache_hits_fast_{0};
  mutable std::atomic<size_t> cache_hits_slow_{0};
  std::shared_ptr<block_decompression_stats> block_stats_{
      std::make_shared<block_decompression_stats>()};
  mutable std::atomic<size_t> blocks_tidied_{0};
  mutable std::atomic<size_t> sequential_prefetches_{0};

  mutable std::shared_mutex mx_wg_;
  mutable worker_group wg_;
  std::vector<fs_section> block_;
  file_view mm_;
  byte_buffer_factory buffer_factory_;
  LOG_PROXY_DECL(LoggerPolicy);
  PERFMON_CLS_PROXY_DECL
  PERFMON_CLS_TIMER_DECL(get)
  PERFMON_CLS_TIMER_DECL(process)
  PERFMON_CLS_TIMER_DECL(decompress)
  std::unique_ptr<sequential_access_detector> seq_access_detector_;
  os_access const& os_;
  block_cache_options const options_;
  cache_tidy_config tidy_config_;
};

} // namespace

block_cache::block_cache(
    logger& lgr, os_access const& os, file_view const& mm,
    block_cache_options const& options,
    std::shared_ptr<performance_monitor const> const& perfmon,
    clock_function manual_tidy_clock)
    : impl_{
          make_unique_logging_object<impl, block_cache_, default_logger_policy>(
              lgr, os, mm, options, perfmon, std::move(manual_tidy_clock))} {}

} // namespace dwarfs::reader::internal
