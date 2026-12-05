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
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include <dwarfs/detail/file_extent_info.h>
#include <dwarfs/file_stat.h>
#include <dwarfs/reader/metadata_types.h>

namespace dwarfs::utility {

struct filesystem_extractor_options;

namespace detail {

enum class symlink_target_type { unknown, file, directory };
enum class file_data_mode { logical_contents, data_extents_only };

template <typename Path>
struct basic_filesystem_entry {
  // relative to the extraction root
  Path path;
  // stat.ino() is used to identify source data
  file_stat stat;
  // target in readlink_mode::posix format
  std::optional<std::string> symlink_target{};
  reader::path_style symlink_target_style{reader::path_style::posix};
  symlink_target_type symlink_type{symlink_target_type::unknown};
};

// Writer input paths are UTF-8, with POSIX path separators.
using filesystem_entry = basic_filesystem_entry<std::string>;

struct file_data_block {
  file_off_t offset;
  std::span<uint8_t const> bytes;
};

class file_data_cursor {
 public:
  virtual ~file_data_cursor() = default;

  // The returned block's bytes are valid only until the next call to next()
  // or destruction of this cursor, whichever comes first.
  virtual std::optional<file_data_block> next() = 0;
};

struct prepared_file_data {
  std::vector<dwarfs::detail::file_extent_info> extents;
  std::unique_ptr<file_data_cursor> contents;
};

class file_data_source {
 public:
  virtual ~file_data_source() = default;

  // Called serially on the submitting thread, in data order where possible.
  // The returned cursor may be consumed on a writer thread.
  virtual prepared_file_data
  prepare_file(file_stat::ino_type inode, file_data_mode mode) = 0;
};

struct filesystem_writer_capabilities {
  bool supports_hardlinks{false};
  bool needs_symlink_target_type{false};
  file_data_mode data_mode{file_data_mode::logical_contents};
};

class filesystem_writer {
 public:
  // May be invoked concurrently by disk writer threads.
  using progress_callback = std::function<void(uint64_t)>;

  // Indexed, repeatable directory traversal in parent-before-child order.
  // A std::nullopt entry is skipped. The source and its captures must remain
  // valid until after finish() or abort().
  using directory_source =
      std::function<std::optional<filesystem_entry>(size_t)>;

  // Lazy stream of selected hardlink paths, all relative to the root.
  // The aliases share the primary entry's inode and metadata. The stream may
  // be consumed by a worker, concurrently with other hardlink groups.
  // Its captures must remain valid until after finish() or abort().
  // std::nullopt indicates the end of the stream.
  using hardlink_source = std::function<std::optional<std::string>()>;

  virtual ~filesystem_writer() = default;

  virtual filesystem_writer_capabilities
  begin(file_data_source& source, filesystem_extractor_options const& opts,
        progress_callback progress) = 0;

  // Submit the directory phase before submitting non-directory entries.
  // This preserves creation order but need not wait for directory jobs.
  virtual void submit_directories(size_t count, directory_source source) = 0;
  virtual void submit(filesystem_entry entry, hardlink_source aliases) = 0;
  virtual bool finish() = 0;
  virtual void abort() noexcept = 0;
  virtual void close() = 0;
};

} // namespace detail
} // namespace dwarfs::utility
