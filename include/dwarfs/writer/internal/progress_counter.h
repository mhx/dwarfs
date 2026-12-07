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

#include <atomic>
#include <concepts>

namespace dwarfs::writer::internal {

template <std::unsigned_integral T>
  requires(!std::same_as<T, bool>)
class progress_counter {
 public:
  explicit constexpr progress_counter(T initial = 0) noexcept
      : value_{initial} {}

  T load() const noexcept { return value_.load(std::memory_order_relaxed); }

  void store(T value) noexcept {
    value_.store(value, std::memory_order_relaxed);
  }

  operator T() const noexcept { return load(); }

  // Preserve std::atomic assignment semantics.
  // NOLINTNEXTLINE(cppcoreguidelines-c-copy-assignment-signature)
  T operator=(T value) noexcept {
    store(value);
    return value;
  }

  T operator+=(T value) noexcept {
    return value_.fetch_add(value, std::memory_order_relaxed) + value;
  }

  T operator-=(T value) noexcept {
    return value_.fetch_sub(value, std::memory_order_relaxed) - value;
  }

  T operator++() noexcept { return *this += 1; }

  T operator--() noexcept { return *this -= 1; }

  T operator++(int) noexcept {
    return value_.fetch_add(1, std::memory_order_relaxed);
  }

  T operator--(int) noexcept {
    return value_.fetch_sub(1, std::memory_order_relaxed);
  }

 private:
  std::atomic<T> value_;
};

} // namespace dwarfs::writer::internal
