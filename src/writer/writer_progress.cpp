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

#include <fmt/format.h>

#include <dwarfs/portability/windows.h>

#include <dwarfs/error.h>
#include <dwarfs/util.h>
#include <dwarfs/writer/writer_progress.h>

#include <dwarfs/internal/thread_util.h>
#include <dwarfs/writer/internal/progress.h>

namespace dwarfs::writer {

using namespace dwarfs::internal;

writer_progress::writer_progress()
    : writer_progress(writer_progress_options{}) {}

writer_progress::writer_progress(writer_progress_options const& options)
    : prog_{std::make_unique<internal::progress>(options)} {}

writer_progress::writer_progress(update_function_type func,
                                 std::chrono::microseconds interval)
    : writer_progress(std::move(func), interval, writer_progress_options{}) {}

writer_progress::writer_progress(update_function_type func,
                                 std::chrono::microseconds interval,
                                 writer_progress_options const& options)
    : prog_{std::make_unique<internal::progress>(options)}
    , running_(true)
    , thread_([this, interval, func = std::move(func)] mutable {
      set_thread_name("progress");
#ifdef _WIN32
      ::SetThreadPriority(::GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
#endif
      auto running = running_.lock();
      while (*running) {
        func(*this, false);
        running.wait_for(cond_, interval);
      }
      func(*this, true);
    }) {
}

writer_progress::~writer_progress() noexcept {
  if (thread_.joinable()) {
    try {
      running_.store(false);
      cond_.notify_all();
      thread_.join();
    } catch (...) {
      DWARFS_PANIC(
          fmt::format("exception thrown in writer_progress destructor: {}",
                      exception_str(std::current_exception())));
    }
  }
}

size_t writer_progress::errors() const { return prog_->errors; }

} // namespace dwarfs::writer
