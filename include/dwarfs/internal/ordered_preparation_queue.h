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
#include <deque>
#include <functional>
#include <future>
#include <iterator>
#include <optional>
#include <stdexcept>
#include <type_traits>
#include <utility>

#include <dwarfs/internal/worker_group.h>

namespace dwarfs::internal {

template <typename T>
class ordered_preparation_queue final {
  static_assert(!std::is_void_v<T>);

 public:
  ordered_preparation_queue(worker_group& workers, size_t capacity)
      : workers_{workers}
      , capacity_{capacity} {
    if (capacity == 0) {
      throw std::invalid_argument("ordered preparation queue capacity is zero");
    }
  }

  ~ordered_preparation_queue() {
    // Futures from packaged tasks do not wait on destruction.
    for (auto& future : jobs_) {
      future.wait();
    }
  }

  ordered_preparation_queue(ordered_preparation_queue const&) = delete;
  ordered_preparation_queue&
  operator=(ordered_preparation_queue const&) = delete;

  bool empty() const noexcept { return jobs_.empty(); }
  bool full() const noexcept { return jobs_.size() == capacity_; }
  size_t size() const noexcept { return jobs_.size(); }
  size_t capacity() const noexcept { return capacity_; }

  template <typename F>
  void submit(F&& fn) {
    if (full()) {
      throw std::logic_error("ordered preparation queue is full");
    }

    std::packaged_task<T()> task(std::forward<F>(fn));
    jobs_.push_back(task.get_future());

    try {
      if (!workers_.add_job(std::move(task))) {
        throw std::runtime_error("file preparation worker group stopped");
      }
    } catch (...) {
      jobs_.pop_back();
      throw;
    }
  }

  T pop() {
    if (empty()) {
      throw std::logic_error("ordered preparation queue is empty");
    }

    auto future = std::move(jobs_.front());
    jobs_.pop_front();
    return future.get();
  }

 private:
  worker_group& workers_;
  size_t const capacity_;
  std::deque<std::future<T>> jobs_;
};

template <typename Range, typename Prepare>
class prepared_range {
  using source_iterator = decltype(std::begin(std::declval<Range&>()));
  using input_type =
      std::remove_cvref_t<decltype(*std::declval<source_iterator&>())>;
  using result_type = std::invoke_result_t<Prepare&, input_type>;
  using pair_type = std::pair<input_type, result_type>;

 public:
  prepared_range(Range& source, worker_group* workers, size_t capacity,
                 Prepare prepare)
      : next_{std::begin(source)}
      , end_{std::end(source)}
      , prepare_{std::move(prepare)} {
    if (workers) {
      pending_.emplace(*workers, capacity);
    }
  }

  prepared_range(prepared_range const&) = delete;
  prepared_range& operator=(prepared_range const&) = delete;

  class iterator {
   public:
    using iterator_concept = std::input_iterator_tag;
    using iterator_category = std::input_iterator_tag;
    using difference_type = std::ptrdiff_t;
    using value_type = pair_type;

    iterator() = default;
    explicit iterator(prepared_range* owner)
        : owner_{owner} {}

    pair_type& operator*() const { return *owner_->current_; }

    iterator& operator++() {
      owner_->advance();
      return *this;
    }

    void operator++(int) { ++*this; }

    friend bool operator==(iterator const& it, std::default_sentinel_t) {
      return it.at_end();
    }

   private:
    bool at_end() const noexcept { return !owner_ || !owner_->current_; }

    prepared_range* owner_{nullptr};
  };

  iterator begin() {
    if (!started_) {
      started_ = true;
      advance();
    }

    return iterator{this};
  }

  std::default_sentinel_t end() const noexcept { return {}; }

 private:
  void fill() {
    while (next_ != end_ && !pending_->full()) {
      auto input = *next_++;
      pending_->submit(
          [input = std::move(input), prepare = prepare_]() mutable {
            auto output = std::invoke(prepare, input);
            return pair_type{std::move(input), std::move(output)};
          });
    }
  }

  void advance() {
    current_.reset();

    if (pending_) {
      fill();

      if (!pending_->empty()) {
        current_.emplace(pending_->pop());
        fill();
      }
    } else if (next_ != end_) {
      auto input = *next_++;
      auto output = std::invoke(prepare_, input);
      current_.emplace(std::move(input), std::move(output));
    }
  }

  source_iterator next_;
  source_iterator end_;
  Prepare prepare_;
  std::optional<pair_type> current_;
  std::optional<ordered_preparation_queue<pair_type>> pending_;
  bool started_{false};
};

template <typename Range, typename Prepare>
auto prepare_ordered(Range& source, worker_group* workers, size_t capacity,
                     Prepare&& prepare) {
  return prepared_range<Range, std::decay_t<Prepare>>(
      source, workers, capacity, std::forward<Prepare>(prepare));
}

} // namespace dwarfs::internal
