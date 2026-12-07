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
#include <optional>
#include <utility>

#include <dwarfs/synchronized.h>

namespace dwarfs::writer::internal {

/**
 * Thread-safe container for a value that is only updated when requested.
 */
template <typename T>
class sampled_current {
 public:
  template <typename F>
  bool update(F&& make_value, bool important = false) {
    // Avoid atomic RMW for the common (unrequested) case.
    auto const requested =
        requested_.load(std::memory_order_relaxed) &&
        requested_.exchange(false, std::memory_order_relaxed);

    if (!requested && !important) {
      return false;
    }

    value_.store(std::forward<F>(make_value)());

    return true;
  }

  std::optional<T> get() const {
    requested_.store(true, std::memory_order_relaxed);
    return value_.load();
  }

  void clear() {
    value_.store(std::nullopt);
    requested_.store(true, std::memory_order_relaxed);
  }

 private:
  // This flag is only a sampling hint.
  mutable std::atomic<bool> requested_{true};
  dwarfs::synchronized<std::optional<T>> value_;
};

} // namespace dwarfs::writer::internal
