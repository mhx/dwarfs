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

#include <cassert>
#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <type_traits>
#include <utility>

namespace dwarfs {

struct no_mutex {};

namespace detail {

template <typename Mutex>
struct lock_policy;

template <>
struct lock_policy<no_mutex> {
  struct dummy_lock {
    explicit dummy_lock(no_mutex&) noexcept {}
  };

  using write_lock_type = dummy_lock;
  using read_lock_type = dummy_lock;
  static constexpr bool is_shared = false;
};

template <>
struct lock_policy<std::mutex> {
  using write_lock_type = std::unique_lock<std::mutex>;
  using read_lock_type = std::unique_lock<std::mutex>;
  static constexpr bool is_shared = false;
};

template <>
struct lock_policy<std::shared_mutex> {
  using write_lock_type = std::unique_lock<std::shared_mutex>;
  using read_lock_type = std::shared_lock<std::shared_mutex>;
  static constexpr bool is_shared = true;
};

} // namespace detail

template <typename T, typename Mutex = std::mutex>
class synchronized final {
 public:
  using value_type = T;
  using mutex_type = Mutex;
  using lock_policy = detail::lock_policy<mutex_type>;
  using read_lock_type = lock_policy::read_lock_type;
  using write_lock_type = lock_policy::write_lock_type;
  static constexpr bool is_shared = lock_policy::is_shared;

  synchronized()
    requires std::is_default_constructible_v<value_type>
  = default;

  template <typename... Args>
  explicit synchronized(std::in_place_t, Args&&... args)
      : value_(std::forward<Args>(args)...) {}

  explicit synchronized(value_type value)
      : value_(std::move(value)) {}

  synchronized(synchronized const&) = delete;
  synchronized& operator=(synchronized const&) = delete;
  synchronized(synchronized&&) = delete;
  synchronized& operator=(synchronized&&) = delete;

 private:
  template <typename Value, typename Lock>
  class locked_ptr {
    template <typename CV>
    static constexpr bool can_wait =
        (std::is_same_v<CV, std::condition_variable> &&
         std::is_same_v<Lock, std::unique_lock<std::mutex>>) ||
        (std::is_same_v<CV, std::condition_variable_any> &&
         !std::is_same_v<mutex_type, no_mutex>);

   public:
    locked_ptr(locked_ptr const&) = delete;
    locked_ptr& operator=(locked_ptr const&) = delete;

    locked_ptr(locked_ptr&& other) noexcept
        : lock_{std::move(other.lock_)}
        , ptr_{std::exchange(other.ptr_, nullptr)} {}

    locked_ptr& operator=(locked_ptr&& other) noexcept {
      if (this != &other) {
        lock_ = std::move(other.lock_);
        ptr_ = std::exchange(other.ptr_, nullptr);
      }
      return *this;
    }

    // Access is valid only while this pointer holds the lock and the
    // synchronized object is alive. A moved-from pointer is empty.
    Value* operator->() const noexcept {
      assert(ptr_);
      return ptr_;
    }

    Value& operator*() const noexcept { return *operator->(); }

    Value* get() const& noexcept { return ptr_; }
    Value* get() const&& = delete;

    // Waiting temporarily releases the lock and reacquires it before returning.
    // Predicates run with the lock held and can access the value through the
    // locked pointer.
    template <typename CV>
      requires can_wait<CV>
    void wait(CV& cv) {
      assert(ptr_ && lock_.owns_lock());
      cv.wait(lock_);
    }

    template <typename CV, typename Predicate>
      requires can_wait<CV>
    void wait(CV& cv, Predicate&& pred) {
      assert(ptr_ && lock_.owns_lock());
      cv.wait(lock_, std::forward<Predicate>(pred));
    }

    template <typename CV, typename Rep, typename Period>
      requires can_wait<CV>
    std::cv_status
    wait_for(CV& cv, std::chrono::duration<Rep, Period> const& duration) {
      assert(ptr_ && lock_.owns_lock());
      return cv.wait_for(lock_, duration);
    }

    template <typename CV, typename Rep, typename Period, typename Predicate>
      requires can_wait<CV>
    bool wait_for(CV& cv, std::chrono::duration<Rep, Period> const& duration,
                  Predicate&& pred) {
      assert(ptr_ && lock_.owns_lock());
      return cv.wait_for(lock_, duration, std::forward<Predicate>(pred));
    }

    template <typename CV, typename Clock, typename Duration>
      requires can_wait<CV>
    std::cv_status
    wait_until(CV& cv,
               std::chrono::time_point<Clock, Duration> const& deadline) {
      assert(ptr_ && lock_.owns_lock());
      return cv.wait_until(lock_, deadline);
    }

    template <typename CV, typename Clock, typename Duration,
              typename Predicate>
      requires can_wait<CV>
    bool
    wait_until(CV& cv, std::chrono::time_point<Clock, Duration> const& deadline,
               Predicate&& pred) {
      assert(ptr_ && lock_.owns_lock());
      return cv.wait_until(lock_, deadline, std::forward<Predicate>(pred));
    }

   private:
    friend class synchronized;

    locked_ptr(Lock lock, Value* ptr) noexcept
        : lock_{std::move(lock)}
        , ptr_{ptr} {}

    Lock lock_;
    Value* ptr_;
  };

 public:
  using write_locked_ptr = locked_ptr<value_type, write_lock_type>;
  using read_locked_ptr = locked_ptr<value_type const, read_lock_type>;

  [[nodiscard]] write_locked_ptr lock() &
    requires(!is_shared)
  {
    return write_locked_ptr(write_lock_type(mx_), std::addressof(value_));
  }

  [[nodiscard]] read_locked_ptr lock() const&
    requires(!is_shared)
  {
    return read_locked_ptr(read_lock_type(mx_), std::addressof(value_));
  }

  read_locked_ptr lock() const&&
    requires(!is_shared)
  = delete;

  // Callbacks execute with the lock held. Any returned pointers, views or
  // other borrowed handles must remain valid after the lock is released.
  template <typename F>
  auto with_lock(F&& f)
    requires(!is_shared)
  {
    write_lock_type lock(mx_);
    return std::forward<F>(f)(value_);
  }

  template <typename F>
  auto with_lock(F&& f) const
    requires(!is_shared)
  {
    read_lock_type lock(mx_);
    return std::forward<F>(f)(value_);
  }

  [[nodiscard]] write_locked_ptr wlock() &
    requires is_shared
  {
    return write_locked_ptr(write_lock_type(mx_), std::addressof(value_));
  }

  [[nodiscard]] read_locked_ptr rlock() const&
    requires is_shared
  {
    return read_locked_ptr(read_lock_type(mx_), std::addressof(value_));
  }

  read_locked_ptr rlock() const&&
    requires is_shared
  = delete;

  template <typename F>
  auto with_wlock(F&& f)
    requires is_shared
  {
    write_lock_type lock(mx_);
    return std::forward<F>(f)(value_);
  }

  template <typename F>
  auto with_rlock(F&& f) const
    requires is_shared
  {
    read_lock_type lock(mx_);
    return std::forward<F>(f)(value_);
  }

  value_type load() const {
    read_lock_type lock(mx_);
    return value_;
  }

  value_type release()
    requires std::is_default_constructible_v<value_type>
  {
    value_type value = value_type();
    {
      write_lock_type lock(mx_);
      using std::swap;
      swap(value, value_);
    }
    return value;
  }

  void store(value_type&& value) {
    write_lock_type lock(mx_);
    value_ = std::move(value);
  }

  void store(value_type const& value) {
    write_lock_type lock(mx_);
    value_ = value;
  }

 private:
  mutex_type mutable mx_;
  value_type value_ = value_type();
};

} // namespace dwarfs
