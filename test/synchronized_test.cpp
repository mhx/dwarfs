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
#include <chrono>
#include <condition_variable>
#include <future>
#include <latch>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <dwarfs/synchronized.h>

#include "test_helpers.h"

using namespace std::chrono_literals;
using dwarfs::synchronized;

namespace {

struct widget {
  int value = 0;
  void bump() { ++value; }
};

} // namespace

static_assert(!std::is_copy_constructible_v<synchronized<int>>);
static_assert(!std::is_copy_assignable_v<synchronized<int>>);
static_assert(!std::is_move_constructible_v<synchronized<int>>);
static_assert(!std::is_move_assignable_v<synchronized<int>>);

template <typename Mutex>
class synchronized_scalar_test : public testing::Test {};

using scalar_mutex_types =
    testing::Types<std::mutex, std::shared_mutex, dwarfs::no_mutex>;
TYPED_TEST_SUITE(synchronized_scalar_test, scalar_mutex_types);

TYPED_TEST(synchronized_scalar_test, default_constructor_value_initializes) {
  synchronized<int, TypeParam> number;
  synchronized<bool, TypeParam> flag;
  synchronized<int*, TypeParam> pointer;

  EXPECT_EQ(number.load(), 0);
  EXPECT_FALSE(flag.load());
  EXPECT_EQ(pointer.load(), nullptr);
}

TYPED_TEST(synchronized_scalar_test, release_restores_value_initialized_state) {
  synchronized<int, TypeParam> number(42);
  synchronized<bool, TypeParam> flag(true);
  int value = 1;
  synchronized<int*, TypeParam> pointer(&value);

  EXPECT_EQ(number.release(), 42);
  EXPECT_EQ(number.load(), 0);
  EXPECT_TRUE(flag.release());
  EXPECT_FALSE(flag.load());
  EXPECT_EQ(pointer.release(), &value);
  EXPECT_EQ(pointer.load(), nullptr);
}

template <typename Sync>
concept can_lock_rvalue = requires(Sync&& s) { std::move(s).lock(); };

template <typename Sync>
concept can_wlock_rvalue = requires(Sync&& s) { std::move(s).wlock(); };

template <typename Sync>
concept can_rlock_rvalue = requires(Sync&& s) { std::move(s).rlock(); };

template <typename Ptr>
concept can_get_rvalue = requires(Ptr&& ptr) { std::move(ptr).get(); };

template <typename Ptr, typename Lock, typename Value>
constexpr bool safe_locked_ptr =
    !std::is_constructible_v<Ptr, Lock, Value*> &&
    !std::is_copy_constructible_v<Ptr> && !std::is_copy_assignable_v<Ptr> &&
    std::is_nothrow_move_constructible_v<Ptr> &&
    std::is_nothrow_move_assignable_v<Ptr> && !can_get_rvalue<Ptr> &&
    !can_get_rvalue<Ptr const>;

TYPED_TEST(synchronized_scalar_test, locked_ptr_safety_constraints) {
  using sync_type = synchronized<int, TypeParam>;

  static_assert(safe_locked_ptr<typename sync_type::write_locked_ptr,
                                typename sync_type::write_lock_type, int>);
  static_assert(safe_locked_ptr<typename sync_type::read_locked_ptr,
                                typename sync_type::read_lock_type, int const>);

  static_assert(!can_lock_rvalue<sync_type>);
  static_assert(!can_lock_rvalue<sync_type const>);
  static_assert(!can_wlock_rvalue<sync_type>);
  static_assert(!can_rlock_rvalue<sync_type>);
  static_assert(!can_rlock_rvalue<sync_type const>);
}

TYPED_TEST(synchronized_scalar_test, moving_locked_ptr_transfers_ownership) {
  using sync_type = synchronized<int, TypeParam>;

  auto check_moves = [](auto lock) {
    sync_type first(42), second(7);
    std::future<int> second_value;
    dwarfs::compat::jthread second_thread;

    {
      auto src = lock(first);
      auto moved = std::move(src);

      EXPECT_EQ(src.get(), nullptr);
      EXPECT_EQ(*moved, 42);

      auto dst = lock(second);
      dst = std::move(moved);

      EXPECT_EQ(moved.get(), nullptr);
      EXPECT_EQ(*dst, 42);

      // Move assignment must release the lock previously held by dst.
      second_value =
          dwarfs::test::run_async(second_thread, [&] { return second.load(); });
      EXPECT_EQ(second_value.wait_for(2s), std::future_status::ready);
    }

    EXPECT_EQ(second_value.get(), 7);
    EXPECT_EQ(first.load(), 42);
  };

  if constexpr (sync_type::is_shared) {
    check_moves([](auto& s) { return s.wlock(); });
    check_moves([](auto& s) { return s.rlock(); });
  } else {
    check_moves([](auto& s) { return s.lock(); });
    check_moves([](auto& s) { return std::as_const(s).lock(); });
  }
}

TYPED_TEST(synchronized_scalar_test, locked_ptr_ignores_overloaded_address_of) {
  struct address_overload {
    address_overload* operator&() { return nullptr; }
    address_overload const* operator&() const { return nullptr; }
    int value{42};
  };

  using sync_type = synchronized<address_overload, TypeParam>;
  sync_type s;

  auto check_address = [](auto ptr) {
    ASSERT_NE(ptr.get(), nullptr);
    EXPECT_EQ(ptr.get(), std::addressof(*ptr));
    EXPECT_EQ(ptr->value, 42);
  };

  if constexpr (sync_type::is_shared) {
    check_address(s.wlock());
    check_address(s.rlock());
  } else {
    check_address(s.lock());
    check_address(std::as_const(s).lock());
  }
}

#ifndef NDEBUG
TEST(synchronized_test, moved_from_locked_ptr_cannot_dereference_or_wait) {
  synchronized<int> s(42);
  auto src = s.lock();
  auto dst = std::move(src);
  std::condition_variable cv;

  EXPECT_DEATH_IF_SUPPORTED(static_cast<void>(*src), "");
  EXPECT_DEATH_IF_SUPPORTED(src.wait(cv, [] { return true; }), "");
  EXPECT_EQ(*dst, 42);
}
#endif

TEST(synchronized_test, default_constructor_value_initializes_aggregate) {
  struct explicit_member {
    explicit explicit_member() = default;
    int value{7};
  };

  struct aggregate {
    int number;
    bool flag;
    explicit_member member;
  };

  synchronized<aggregate> s;

  auto lk = s.lock();
  EXPECT_EQ(lk->number, 0);
  EXPECT_FALSE(lk->flag);
  EXPECT_EQ(lk->member.value, 7);
}

TEST(synchronized_test,
     in_place_constructor_accepts_non_default_constructible) {
  struct non_default_constructible {
    explicit non_default_constructible(int n)
        : value{n} {}

    int value;
  };

  static_assert(!std::is_default_constructible_v<
                synchronized<non_default_constructible>>);

  synchronized<non_default_constructible> s(std::in_place, 42);
  EXPECT_EQ(s.lock()->value, 42);
}

TEST(synchronized_test, lock_grants_mutable_access) {
  synchronized<widget> s(std::in_place);

  {
    auto lk = s.lock();
    lk->value = 41;
    lk->bump();
    EXPECT_EQ(lk->value, 42);

    (*lk).bump();
    EXPECT_EQ((*lk).value, 43);

    EXPECT_EQ(lk.get(), &(*lk));
  }

  auto v = s.with_lock([](widget& w) { return w.value; });
  EXPECT_EQ(v, 43);
}

TEST(synchronized_test, const_lock_grants_const_access) {
  synchronized<std::string> const s(std::in_place, "hello");

  auto lk = s.lock();

  static_assert(std::is_same_v<decltype(*lk), std::string const&>);
  static_assert(std::is_same_v<decltype(lk.get()), std::string const*>);

  EXPECT_EQ(lk->size(), 5u);
  EXPECT_EQ(*lk, "hello");
}

TEST(synchronized_test, with_lock_invokes_callable_and_can_mutate) {
  synchronized<std::vector<int>> s(std::in_place);

  testing::MockFunction<void(std::vector<int>&)> mock;
  EXPECT_CALL(mock, Call(testing::_))
      .Times(1)
      .WillOnce([](std::vector<int>& v) { v.push_back(7); });

  s.with_lock([&](auto& v) { mock.Call(v); });

  auto size = s.with_lock([](auto& v) { return v.size(); });
  EXPECT_EQ(size, 1u);

  EXPECT_EQ(7, s.lock()->front());
}

TEST(synchronized_test,
     with_lock_returns_by_value_even_if_callable_returns_reference) {
  synchronized<int> s(123);

  auto r = s.with_lock([](int& x) -> int& { return x; });
  static_assert(std::is_same_v<decltype(r), int>);
  EXPECT_EQ(r, 123);

  s.with_lock([](int& x) { x = 456; });

  auto r2 = s.with_lock([](int& x) -> int& { return x; });
  EXPECT_EQ(r2, 456);
}

TEST(synchronized_test,
     lock_holds_mutex_for_scope_other_thread_blocks_until_released) {
  synchronized<int> s;

  std::latch thread_started(1);
  std::atomic<bool> acquired{false};

  auto lk = std::make_optional(s.lock());

  std::thread t([&] {
    thread_started.count_down();
    s.with_lock([&](int& x) {
      acquired.store(true, std::memory_order_release);
      ++x;
    });
  });

  thread_started.wait();

  // Give the other thread a moment to attempt acquiring the lock.
  std::this_thread::sleep_for(20ms);

  // It should not have acquired yet because we still hold lk.
  EXPECT_FALSE(acquired.load(std::memory_order_acquire));

  // Release lock and let the other thread proceed.
  lk.reset();

  t.join();

  EXPECT_TRUE(acquired.load(std::memory_order_acquire));
  EXPECT_EQ(*s.lock(), 1);
}

TEST(synchronized_test, concurrent_with_lock_increments_are_correct) {
  synchronized<int> s;

  constexpr int num_threads = 8;
  constexpr int iters = 50'000;

  std::vector<std::thread> threads;
  threads.reserve(num_threads);

  for (int i = 0; i < num_threads; ++i) {
    if (i % 2 == 0) {
      threads.emplace_back([&] {
        for (int j = 0; j < iters; ++j) {
          ++(*s.lock());
        }
      });
    } else {
      threads.emplace_back([&] {
        for (int j = 0; j < iters; ++j) {
          s.with_lock([](int& x) { ++x; });
        }
      });
    }
  }

  for (auto& th : threads) {
    th.join();
  }

  EXPECT_EQ(num_threads * iters, *s.lock());
}

TEST(synchronized_test, store_and_load) {
  synchronized<int> s;

  s.store(42);
  EXPECT_EQ(s.load(), 42);
}

TEST(synchronized_test, release_moves_value_out) {
  synchronized<std::unique_ptr<int>> s(std::make_unique<int>(42));

  auto v = s.release();

  EXPECT_EQ(*v, 42);
  EXPECT_EQ(*s.lock(), nullptr);
}

using shared_sync_t = synchronized<int, std::shared_mutex>;

static_assert(shared_sync_t::is_shared);

static_assert(requires(shared_sync_t s) { s.wlock(); });
static_assert(requires(shared_sync_t s) { s.with_wlock([](int&) {}); });

static_assert(requires(shared_sync_t const s) { s.rlock(); });
static_assert(requires(shared_sync_t const s) {
  s.with_rlock([](int const&) {});
});

TEST(synchronized_shared_test,
     rlock_provides_const_access_even_on_non_const_object) {
  synchronized<int, std::shared_mutex> s(123);

  auto lk = s.rlock();
  static_assert(std::is_same_v<decltype(*lk), int const&>);
  static_assert(std::is_same_v<decltype(lk.get()), int const*>);

  EXPECT_EQ(*lk, 123);
}

TEST(synchronized_shared_test,
     with_rlock_returns_by_value_even_if_callable_returns_reference) {
  synchronized<int, std::shared_mutex> s(7);

  auto v = s.with_rlock([](int const& x) -> int const& { return x; });
  static_assert(std::is_same_v<decltype(v), int>);
  EXPECT_EQ(v, 7);
}

TEST(synchronized_shared_test, with_wlock_can_mutate_and_returns_by_value) {
  synchronized<int, std::shared_mutex> s(1);

  s.with_wlock([](int& x) { x = 42; });

  auto v = s.with_rlock([](int const& x) { return x; });
  EXPECT_EQ(v, 42);

  auto by_value = s.with_wlock([](int& x) -> int& { return x; });
  static_assert(std::is_same_v<decltype(by_value), int>);
  EXPECT_EQ(by_value, 42);
}

TEST(synchronized_shared_test, two_readers_can_acquire_concurrently) {
  synchronized<int, std::shared_mutex> s;

  std::promise<void> r1_acquired_p;
  std::promise<void> r2_acquired_p;
  std::promise<void> release_p;

  auto r1_acquired = r1_acquired_p.get_future();
  auto r2_acquired = r2_acquired_p.get_future();
  auto release_fut = release_p.get_future().share();

  std::thread t1([&] {
    auto lk = s.rlock();
    r1_acquired_p.set_value();
    release_fut.wait(); // keep rlock held
  });

  ASSERT_EQ(r1_acquired.wait_for(200ms), std::future_status::ready);

  std::thread t2([&] {
    auto lk = s.rlock(); // should be able to acquire while t1 holds rlock
    r2_acquired_p.set_value();
  });

  EXPECT_EQ(r2_acquired.wait_for(200ms), std::future_status::ready);

  release_p.set_value();
  t2.join();
  t1.join();
}

TEST(synchronized_shared_test, writer_blocks_reader_until_released) {
  synchronized<int, std::shared_mutex> s;

  // hold writer lock in main thread
  auto wlk = std::make_optional(s.wlock());

  std::promise<void> reader_acquired_p;
  auto reader_acquired = reader_acquired_p.get_future();

  std::thread reader([&] {
    auto rlk = s.rlock(); // should block until wlk is released
    reader_acquired_p.set_value();
  });

  // reader should not acquire while writer is held
  EXPECT_EQ(reader_acquired.wait_for(100ms), std::future_status::timeout);

  // release writer lock; reader should acquire soon after
  wlk.reset();
  ASSERT_EQ(reader_acquired.wait_for(2s), std::future_status::ready);

  reader.join();
}

TEST(synchronized_shared_test, writer_blocks_writer_until_released) {
  synchronized<int, std::shared_mutex> s;

  auto wlk1 = std::make_optional(s.wlock());

  std::promise<void> writer2_acquired_p;
  auto writer2_acquired = writer2_acquired_p.get_future();

  std::thread writer2([&] {
    auto wlk2 = s.wlock(); // should block until wlk1 released
    writer2_acquired_p.set_value();
  });

  EXPECT_EQ(writer2_acquired.wait_for(100ms), std::future_status::timeout);

  wlk1.reset();
  ASSERT_EQ(writer2_acquired.wait_for(2s), std::future_status::ready);

  writer2.join();
}

TEST(synchronized_shared_test, store_and_load) {
  synchronized<int, std::shared_mutex> s;

  s.store(42);
  EXPECT_EQ(s.load(), 42);
}

template <typename LockedPtr, typename CV>
concept can_wait = requires(LockedPtr& ptr, CV& cv) {
  ptr.wait(cv);
  ptr.wait(cv, [] { return true; });
  ptr.wait_for(cv, 1ms);
  ptr.wait_for(cv, 1ms, [] { return true; });
  ptr.wait_until(cv, std::chrono::steady_clock::now());
  ptr.wait_until(cv, std::chrono::steady_clock::now(), [] { return true; });
};

using mutex_sync_t = synchronized<int>;
using no_mutex_sync_t = synchronized<int, dwarfs::no_mutex>;

static_assert(
    can_wait<mutex_sync_t::write_locked_ptr, std::condition_variable>);
static_assert(can_wait<mutex_sync_t::read_locked_ptr, std::condition_variable>);
static_assert(
    can_wait<mutex_sync_t::write_locked_ptr, std::condition_variable_any>);
static_assert(
    can_wait<shared_sync_t::write_locked_ptr, std::condition_variable_any>);
static_assert(
    can_wait<shared_sync_t::read_locked_ptr, std::condition_variable_any>);
static_assert(
    !can_wait<shared_sync_t::write_locked_ptr, std::condition_variable>);
static_assert(
    !can_wait<shared_sync_t::read_locked_ptr, std::condition_variable>);
static_assert(
    !can_wait<no_mutex_sync_t::write_locked_ptr, std::condition_variable_any>);
static_assert(
    !can_wait<no_mutex_sync_t::read_locked_ptr, std::condition_variable_any>);
static_assert(
    !can_wait<no_mutex_sync_t::write_locked_ptr, std::condition_variable>);

TEST(synchronized_test, wait_releases_and_reacquires_lock) {
  synchronized<int> s;
  std::condition_variable cv;
  std::thread producer;

  {
    auto lk = s.lock();
    producer = std::thread([&] {
      s.store(42);
      cv.notify_one();
    });

    lk.wait(cv, [&] { return *lk == 42; });
    EXPECT_EQ(*lk, 42);
    ++*lk;
  }

  producer.join();
  EXPECT_EQ(s.load(), 43);
}

TEST(synchronized_test, wait_without_predicate) {
  synchronized<int> s;
  std::condition_variable cv;
  std::thread producer;

  {
    auto lk = s.lock();
    producer = std::thread([&] {
      s.store(42);
      cv.notify_one();
    });

    while (*lk == 0) {
      lk.wait(cv);
    }
    EXPECT_EQ(*lk, 42);
  }

  producer.join();
}

TEST(synchronized_test, timed_waits_return_status_and_predicate_result) {
  synchronized<int> s;
  std::condition_variable cv;
  auto lk = s.lock();
  auto deadline = [] { return std::chrono::steady_clock::now() + 10ms; };

  // Non-predicate waits can wake spuriously.
  while (lk.wait_for(cv, 10ms) != std::cv_status::timeout) {
  }
  auto const until = deadline();
  while (lk.wait_until(cv, until) != std::cv_status::timeout) {
  }
  EXPECT_FALSE(lk.wait_for(cv, 10ms, [&] { return *lk != 0; }));
  EXPECT_FALSE(lk.wait_until(cv, deadline(), [&] { return *lk != 0; }));
  EXPECT_TRUE(lk.wait_for(cv, 0ms, [&] { return *lk == 0; }));
  EXPECT_TRUE(lk.wait_until(cv, deadline(), [&] { return *lk == 0; }));
  EXPECT_EQ(*lk, 0);
}

TEST(synchronized_test, const_locked_ptr_can_wait) {
  synchronized<int> s;
  std::condition_variable cv;
  std::thread producer;

  {
    auto lk = std::as_const(s).lock();
    producer = std::thread([&] {
      s.store(1);
      cv.notify_one();
    });
    EXPECT_TRUE(lk.wait_for(cv, 5s, [&] { return *lk == 1; }));
  }

  producer.join();
}

TEST(synchronized_shared_test, read_locked_ptr_wait_allows_writer) {
  shared_sync_t s;
  std::condition_variable_any cv;
  std::thread producer;

  {
    auto lk = s.rlock();
    producer = std::thread([&] {
      s.store(1);
      cv.notify_one();
    });
    EXPECT_TRUE(lk.wait_until(cv, std::chrono::steady_clock::now() + 5s,
                              [&] { return *lk == 1; }));
  }

  producer.join();
}

TEST(synchronized_shared_test, write_locked_ptr_wait_allows_writer) {
  shared_sync_t s;
  std::condition_variable_any cv;
  std::thread producer;

  {
    auto lk = s.wlock();
    producer = std::thread([&] {
      s.store(1);
      cv.notify_one();
    });
    EXPECT_TRUE(lk.wait_for(cv, 5s, [&] { return *lk == 1; }));
    ++*lk;
  }

  producer.join();
  EXPECT_EQ(s.load(), 2);
}
