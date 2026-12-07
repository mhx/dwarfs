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
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <dwarfs/synchronized.h>
#include <dwarfs/terminal.h>
#include <dwarfs/types.h>

#include <dwarfs/writer/internal/progress_counter.h>
#include <dwarfs/writer/internal/sampled_current.h>
#include <dwarfs/writer/internal/speedometer.h>
#include <dwarfs/writer/writer_progress.h>

namespace dwarfs::writer {

class object;

namespace internal {

class progress {
 public:
  class context {
   public:
    struct status {
      termcolor color;
      std::string context;
      std::string status_string;
      std::optional<std::string> path{};
      // Counters are bytes unless a different unit is supplied.
      std::optional<uint64_t> processed{};
      std::optional<uint64_t> total{};
      std::optional<std::string> unit{};
    };

    virtual ~context() = default;

    virtual status get_status() const = 0;
    virtual int get_priority() const { return 0; }

    speedometer<uint64_t> speed{std::chrono::seconds(5)};
  };

  using status_function_type =
      std::function<std::string(progress const&, size_t)>;

  explicit progress(writer_progress_options const& options = {});
  ~progress();

  // A callback may still be invoked after it has been replaced.
  // It must own any state it captures.
  void set_status_function(status_function_type status_fun);

  std::string status(size_t max_len);

  bool tracks_current() const noexcept { return options_.track_current; }
  bool tracks_contexts() const noexcept { return options_.track_contexts; }

  // Returns an empty pointer when detailed contexts are disabled.
  template <typename T, typename... Args>
  std::shared_ptr<T> create_context(Args&&... args) const {
    std::shared_ptr<T> ctx;
    if (tracks_contexts()) {
      ctx = std::make_shared<T>(std::forward<Args>(args)...);
      add_context(ctx);
    }
    return ctx;
  }

  std::vector<std::shared_ptr<context>> get_active_contexts() const;

  enum class current_operation { scanning, writing };

  struct current_item {
    current_operation operation;
    std::string path;
  };

  static constexpr file_size_t kLargeFileSize = 1024 * 1024;

  template <typename F>
  void set_current(current_operation operation, F&& make_path,
                   bool important = false) {
    if (tracks_current()) {
      current_.update(
          [&] { return current_item{operation, std::forward<F>(make_path)()}; },
          important);
    }
  }

  std::optional<current_item> get_current() const {
    return tracks_current() ? current_.get() : std::nullopt;
  }

  void clear_current() {
    if (tracks_current()) {
      current_.clear();
    }
  }

  // NOLINTBEGIN(cppcoreguidelines-non-private-member-variables-in-classes)
  progress_counter<size_t> files_found{0};
  progress_counter<size_t> files_scanned{0};
  progress_counter<size_t> dirs_found{0};
  progress_counter<size_t> dirs_scanned{0};
  progress_counter<size_t> symlinks_found{0};
  progress_counter<size_t> symlinks_scanned{0};
  progress_counter<size_t> specials_found{0};
  progress_counter<size_t> duplicate_files{0};
  progress_counter<size_t> hardlinks{0};
  progress_counter<size_t> block_count{0};
  progress_counter<size_t> chunk_count{0};
  progress_counter<size_t> inodes_scanned{0};
  progress_counter<size_t> inodes_written{0};
  progress_counter<size_t> fragments_found{0};
  progress_counter<size_t> fragments_written{0};
  progress_counter<size_t> blocks_written{0};
  progress_counter<size_t> errors{0};
  progress_counter<uint64_t> original_size{0};
  progress_counter<uint64_t> hardlink_size{0};
  progress_counter<uint64_t> symlink_size{0};
  progress_counter<uint64_t> saved_by_deduplication{0};
  progress_counter<uint64_t> saved_by_segmentation{0};
  progress_counter<uint64_t> filesystem_size{0};
  progress_counter<uint64_t> compressed_size{0};
  progress_counter<uint64_t> allocated_original_size{0};
  progress_counter<uint64_t> allocated_hardlink_size{0};
  progress_counter<uint64_t> allocated_saved_by_deduplication{0};
  // NOLINTEND(cppcoreguidelines-non-private-member-variables-in-classes)

  struct scan_progress {
    static constexpr uint64_t kMinChunkSize = UINT64_C(1) << 15;

    bool is_large_file(file_size_t size) const noexcept {
      return std::cmp_greater_equal(size, 4 * kMinChunkSize) &&
             std::cmp_greater_equal(
                 size, 4 * chunk_size.load(std::memory_order_relaxed));
    }

    progress_counter<size_t> scans{0};
    progress_counter<uint64_t> bytes{0};
    progress_counter<uint64_t> usec{0};
    std::atomic<uint64_t> chunk_size{UINT64_C(1) << 20};
    progress_counter<uint64_t> bytes_per_sec{0};
  };

  class scan_updater {
   public:
    scan_updater(scan_progress& sp, file_size_t bytes)
        : sp_{sp}
        , bytes_{bytes}
        , start_{std::chrono::steady_clock::now()} {}

    ~scan_updater() {
      auto usec = std::chrono::duration_cast<std::chrono::microseconds>(
                      std::chrono::steady_clock::now() - start_)
                      .count();
      ++sp_.scans;
      sp_.bytes += bytes_;
      sp_.usec += usec;
    }

   private:
    scan_progress& sp_;
    file_size_t const bytes_;
    std::chrono::steady_clock::time_point const start_;
  };

  // NOLINTBEGIN(cppcoreguidelines-non-private-member-variables-in-classes)
  scan_progress similarity;
  scan_progress categorize;
  scan_progress hash;
  // NOLINTEND(cppcoreguidelines-non-private-member-variables-in-classes)

 private:
  void add_context(std::shared_ptr<context> const& ctx) const;

  writer_progress_options const options_;
  sampled_current<current_item> current_;
  dwarfs::synchronized<status_function_type> status_fun_;
  dwarfs::synchronized<std::vector<std::weak_ptr<context>>> mutable contexts_;
};

} // namespace internal

} // namespace dwarfs::writer
