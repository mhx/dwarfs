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

#include <utility>

#ifdef _WIN32
#include <dwarfs/portability/windows.h>
#else
#include <unistd.h>
#endif

namespace dwarfs::internal {

#ifdef _WIN32

class file_handle {
 public:
  explicit file_handle(HANDLE h = INVALID_HANDLE_VALUE) noexcept
      : h_{h} {}

  file_handle(file_handle const&) = delete;
  file_handle& operator=(file_handle const&) = delete;

  file_handle(file_handle&& other) noexcept
      : h_{std::exchange(other.h_, INVALID_HANDLE_VALUE)} {}

  file_handle& operator=(file_handle&& other) noexcept {
    if (this != &other) {
      reset();
      h_ = std::exchange(other.h_, INVALID_HANDLE_VALUE);
    }
    return *this;
  }

  ~file_handle() { reset(); }

  [[nodiscard]] bool valid() const noexcept {
    return h_ != nullptr && h_ != INVALID_HANDLE_VALUE;
  }

  [[nodiscard]] HANDLE get() const noexcept { return h_; }

  [[nodiscard]] bool close() noexcept {
    auto const h = std::exchange(h_, INVALID_HANDLE_VALUE);
    return h == nullptr || h == INVALID_HANDLE_VALUE || ::CloseHandle(h) != 0;
  }

  void reset(HANDLE h = INVALID_HANDLE_VALUE) noexcept {
    static_cast<void>(close());
    h_ = h;
  }

 private:
  HANDLE h_;
};

#else

class file_descriptor {
 public:
  explicit file_descriptor(int value = -1) noexcept
      : value_{value} {}

  file_descriptor(file_descriptor const&) = delete;
  file_descriptor& operator=(file_descriptor const&) = delete;

  file_descriptor(file_descriptor&& other) noexcept
      : value_{std::exchange(other.value_, -1)} {}

  file_descriptor& operator=(file_descriptor&& other) noexcept {
    if (this != &other) {
      reset();
      value_ = std::exchange(other.value_, -1);
    }
    return *this;
  }

  ~file_descriptor() { reset(); }

  [[nodiscard]] bool valid() const noexcept { return value_ >= 0; }

  [[nodiscard]] int get() const noexcept { return value_; }

  [[nodiscard]] bool close() noexcept {
    auto const value = std::exchange(value_, -1);
    return value < 0 || ::close(value) == 0;
  }

  void reset(int value = -1) noexcept {
    static_cast<void>(close());
    value_ = value;
  }

 private:
  int value_;
};

#endif

} // namespace dwarfs::internal
