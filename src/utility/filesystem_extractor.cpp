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

#include <atomic>
#include <cassert>
#include <future>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <string_view>
#include <utility>

#include <dwarfs/config.h>
#include <dwarfs/counting_semaphore.h>
#include <dwarfs/file_stat.h>
#include <dwarfs/glob_matcher.h>
#include <dwarfs/logger.h>
#include <dwarfs/portability/jthread.h>
#include <dwarfs/reader/detail/file_reader.h>
#include <dwarfs/reader/filesystem_v2.h>
#include <dwarfs/scope_exit.h>
#include <dwarfs/util.h>
#include <dwarfs/utility/detail/filesystem_writer.h>
#include <dwarfs/utility/filesystem_extractor.h>
#include <dwarfs/vfs_stat.h>

#ifndef DWARFS_FILESYSTEM_EXTRACTOR_NO_OPEN_FORMAT
#include <dwarfs/utility/internal/libarchive_writer.h>
#endif
#include <dwarfs/utility/internal/native_disk_writer.h>

namespace dwarfs::utility {
namespace internal {
namespace {

using namespace dwarfs::utility::detail;

#ifdef _WIN32
// Windows has different symbolic link types for files and directories.
// Resolve simple relative targets in the image, using source path semantics.
symlink_target_type
symlink_type_in_image(reader::filesystem_v2_lite const& fs,
                      reader::dir_entry_view link, std::string_view target,
                      reader::path_style style) {
  std::string next_target;

  for (int hops = 0; hops < 100; ++hops) {
    if (target.empty() || target.starts_with('/') ||
        (style == reader::path_style::windows && target.size() >= 2 &&
         target[1] == ':')) {
      break;
    }

    auto resolved = link.parent();
    auto remaining = target;

    while (resolved && !remaining.empty()) {
      auto const inode = resolved->inode();
      if (!inode.is_directory()) {
        return symlink_target_type::unknown;
      }

      auto const sep = remaining.find('/');
      auto const name = remaining.substr(0, sep);

      if (name == "..") {
        resolved = resolved->parent();
      } else if (!name.empty() && name != ".") {
        // find(inode, name) takes the externally visible inode number.
        auto const ino = fs.getattr(inode, {.no_size = true}).ino();
        if (!std::in_range<int>(ino)) {
          return symlink_target_type::unknown;
        }
        resolved = fs.find(static_cast<int>(ino), name);
      }

      if (sep == std::string_view::npos) {
        break;
      }
      remaining.remove_prefix(sep + 1);
      if (remaining.empty() && resolved && !resolved->inode().is_directory()) {
        return symlink_target_type::unknown;
      }
    }

    if (!resolved) {
      break;
    }

    auto const inode = resolved->inode();
    if (inode.is_directory()) {
      return symlink_target_type::directory;
    }
    if (!inode.is_symlink()) {
      return symlink_target_type::file;
    }

    std::error_code ec;
    next_target = fs.readlink(inode, reader::readlink_mode::posix, ec);
    if (ec) {
      break;
    }

    link = std::move(*resolved);
    target = next_target;
  }

  return symlink_target_type::unknown;
}
#endif

class extraction_data_cursor final : public file_data_cursor {
 public:
  extraction_data_cursor(reader::detail::block_range_iterable ranges,
                         std::vector<file_range> data_ranges)
      : ranges_{std::move(ranges)}
      , it_{ranges_.begin()}
      , data_ranges_{std::move(data_ranges)} {}

  std::optional<file_data_block> next() override {
    if (started_ && it_ != ranges_.end()) {
      ++it_;
    }

    started_ = true;

    if (it_ == ranges_.end()) {
      if (index_ != data_ranges_.size()) {
        DWARFS_THROW(runtime_error, "short sequential read");
      }
      return std::nullopt;
    }

    auto const& block = *it_;

    if (index_ >= data_ranges_.size()) {
      DWARFS_THROW(runtime_error, "unexpected sequential read");
    }

    auto& range = data_ranges_[index_];

    if (std::cmp_greater(block.size(), range.size())) {
      DWARFS_THROW(runtime_error, "sequential read crosses extent boundary");
    }

    file_data_block result{range.offset(), {block.data(), block.size()}};
    range.advance(block.size());

    if (range.empty()) {
      ++index_;
    }

    return result;
  }

 private:
  reader::detail::block_range_iterable ranges_;
  reader::detail::block_range_iterable::iterator it_;
  std::vector<file_range> data_ranges_;
  size_t index_{0};
  bool started_{false};
};

class extraction_data_source final : public file_data_source {
 public:
  extraction_data_source(reader::filesystem_v2_lite const& fs, size_t max_bytes)
      : fs_{fs}
      , max_bytes_{max_bytes} {
    if (!max_bytes ||
        std::cmp_greater(max_bytes, std::numeric_limits<int64_t>::max())) {
      DWARFS_THROW(runtime_error, "invalid extraction queue byte limit");
    }
    sem_.post(max_bytes);
  }

  prepared_file_data
  prepare_file(file_stat::ino_type inode, file_data_mode mode) override {
    if (!std::in_range<int>(inode)) {
      DWARFS_THROW(runtime_error, "invalid source inode");
    }
    auto iv = fs_.find(static_cast<int>(inode));
    if (!iv) {
      DWARFS_THROW(runtime_error, "find() failed for source inode");
    }
    reader::detail::file_reader fr(fs_, *iv);
    auto extents = fr.extents();
    std::vector<file_range> data_ranges;
    for (auto const& e : extents) {
      if (mode == file_data_mode::logical_contents ||
          e.kind == extent_kind::data) {
        data_ranges.push_back(e.range);
      }
    }
    auto ranges = fr.read_sequential(data_ranges, sem_, max_bytes_);
    return {std::move(extents), std::make_unique<extraction_data_cursor>(
                                    std::move(ranges), std::move(data_ranges))};
  }

 private:
  reader::filesystem_v2_lite const& fs_;
  size_t max_bytes_;
  counting_semaphore sem_;
};

bool skip_entry(posix_file_type::value type,
                filesystem_extractor_options const& opts) {
  switch (type) {
  case posix_file_type::block:
  case posix_file_type::character:
    return opts.skip_devices;
  case posix_file_type::socket:
  case posix_file_type::fifo:
    return opts.skip_specials;
  default:
    return false;
  }
}

} // namespace

template <typename LoggerPolicy>
class filesystem_extractor_ final : public filesystem_extractor::impl {
 public:
  filesystem_extractor_(logger& lgr, os_access const& os,
                        std::shared_ptr<file_access const> const& fa)
      : LOG_PROXY_INIT(lgr)
      , os_{os}
      , fa_{fa} {}

  ~filesystem_extractor_() override {
    try {
      close();
    } catch (std::exception const& e) {
      LOG_ERROR << "close() failed in destructor: "
                << error_cp_to_utf8(e.what());
    } catch (...) {
      LOG_ERROR << "close() failed in destructor";
    }
  }

  void open_archive(std::filesystem::path const& output [[maybe_unused]],
                    filesystem_extractor_archive_format const& format
                    [[maybe_unused]]) override {
    close();
#ifdef DWARFS_FILESYSTEM_EXTRACTOR_NO_OPEN_FORMAT
    DWARFS_THROW(runtime_error, "open_archive() not supported in this build");
#else
    writer_ = make_libarchive_archive_writer(LOG_GET_LOGGER, os_, fa_, output,
                                             format);
#endif
  }

  void open_stream(std::ostream& output [[maybe_unused]],
                   filesystem_extractor_archive_format const& format
                   [[maybe_unused]]) override {
    close();
#ifdef DWARFS_FILESYSTEM_EXTRACTOR_NO_OPEN_FORMAT
    DWARFS_THROW(runtime_error, "open_stream() not supported in this build");
#else
    writer_ =
        make_libarchive_stream_writer(LOG_GET_LOGGER, os_, output, format);
#endif
  }

  void open_disk(std::filesystem::path const& output,
                 size_t num_data_writers) override {
    close();
    writer_ =
        make_native_disk_writer(LOG_GET_LOGGER, os_, output, num_data_writers);
  }

  void open_writer(std::unique_ptr<filesystem_writer> writer) override {
    DWARFS_CHECK(writer, "missing filesystem writer");
    close();
    writer_ = std::move(writer);
  }

  void close() override {
    if (auto writer = std::move(writer_)) {
      writer->close();
    }
  }

  filesystem_extractor::progress_info get_progress() const override {
    std::lock_guard lock(progress_mx_);
    return {.extracted_bytes = bytes_written_.load(),
            .total_bytes = bytes_total_};
  }

  bool
  extract(reader::filesystem_v2_lite const& fs, glob_matcher const* matcher,
          filesystem_extractor_options const& opts) override;

 private:
  LOG_PROXY_DECL(LoggerPolicy);
  os_access const& os_;
  std::shared_ptr<file_access const> fa_;
  std::unique_ptr<filesystem_writer> writer_;
  std::atomic<uint64_t> bytes_written_{0};
  mutable std::mutex progress_mx_;
  std::optional<uint64_t> bytes_total_;
};

template <typename LoggerPolicy>
bool filesystem_extractor_<LoggerPolicy>::extract(
    reader::filesystem_v2_lite const& fs, glob_matcher const* matcher,
    filesystem_extractor_options const& opts) {
  DWARFS_CHECK(writer_, "filesystem not opened");
  {
    std::lock_guard lock(progress_mx_);
    bytes_written_ = 0;
    bytes_total_.reset();
  }
  extraction_data_source source(fs, opts.max_queued_bytes);
  // Keep this alive for delayed directory replay.
  auto directories = fs.directory_entries();
  // Hardlink jobs can refer to this range until all workers have joined.
  std::optional<reader::dir_entry_view_iterable> entries;
  bool finished = false;
  scope_exit cleanup([&] {
    if (!finished) {
      writer_->abort();
    }
  });
  filesystem_writer::progress_callback report;

  if (opts.enable_progress) {
    report = [this](uint64_t size) { bytes_written_ += size; };
  }

  auto const caps = writer_->begin(source, opts, std::move(report));

  // Asynchronously prepare walking all entries in data order
  std::packaged_task prepare_entries([&fs, matcher] {
    reader::dir_entry_predicate predicate;
    if (matcher) {
      predicate = [matcher](auto const& entry) {
        return matcher->match(entry.unix_path());
      };
    }
    return fs.entries_in_data_order(predicate);
  });
  auto ordered_entries = prepare_entries.get_future();
  compat::jthread prepare_thread(std::move(prepare_entries));

  size_t dir_count = directories.size();

  if (matcher) {
    // The ordered range contains only matching entries and their ancestors.
    entries.emplace(ordered_entries.get());
    dir_count = 0;

    while (dir_count < entries->size() &&
           entries->at(dir_count).inode().is_directory()) {
      ++dir_count;
    }

    if (opts.enable_progress) {
      uint64_t data_size{0};
      std::optional<uint32_t> counted_hardlink_inode;

      for (size_t i = dir_count; i < entries->size(); ++i) {
        auto const inode = entries->at(i).inode();

        if (inode.is_regular_file() || inode.is_symlink()) {
          auto const ino = inode.inode_num();

          if (!caps.supports_hardlinks || counted_hardlink_inode != ino) {
            auto const stat = fs.getattr(inode);
            bool const allocated =
                inode.is_regular_file() &&
                caps.data_mode == file_data_mode::data_extents_only;

            data_size += allocated ? stat.allocated_size() : stat.size();

            if (caps.supports_hardlinks && stat.nlink() > 1) {
              counted_hardlink_inode = ino;
            }
          }
        }
      }

      std::lock_guard lock(progress_mx_);
      bytes_total_ = data_size;
    }

    auto const match_count = entries->size() - dir_count;

    if (match_count == 0) {
      LOG_WARN << "no matching files found";
      writer_->submit_directories(0, {});
      auto const success = writer_->finish();
      finished = true;
      return success;
    }

    LOG_VERBOSE << "found " << match_count << " matching files";
  } else if (opts.enable_progress) {
    vfs_stat vfs;
    fs.statvfs(&vfs);

    bool const allocated = caps.data_mode == file_data_mode::data_extents_only;
    auto data_size =
        allocated ? vfs.total_allocated_fs_size : vfs.total_fs_size;

    if (!caps.supports_hardlinks) {
      data_size += allocated ? vfs.total_allocated_hardlink_size
                             : vfs.total_hardlink_size;
    }

    std::lock_guard lock(progress_mx_);
    bytes_total_ = data_size;
  }

  writer_->submit_directories(
      dir_count, [&](size_t index) -> std::optional<filesystem_entry> {
        auto const entry = matcher ? entries->at(index) : directories.at(index);
        if (entry.is_root()) {
          return std::nullopt;
        }
        return filesystem_entry{.path = entry.unix_path(),
                                .stat = fs.getattr(entry.inode())};
      });

  if (!entries) {
    entries.emplace(ordered_entries.get());
  }

  auto const count = entries->size();
  auto const source_style = fs.source_path_style();

  for (size_t i = matcher ? dir_count : 0; i < count; ++i) {
    auto const entry = entries->at(i);
    auto inode = entry.inode();

    if (inode.is_directory() || skip_entry(inode.type(), opts)) {
      continue;
    }

    filesystem_entry output{.path = entry.unix_path(),
                            .stat = fs.getattr(inode)};

    if (inode.is_symlink()) {
      std::error_code ec;
      output.symlink_target =
          fs.readlink(inode, reader::readlink_mode::posix, ec);
      output.symlink_target_style = source_style;

      if (ec) {
        LOG_ERROR << "readlink() failed: " << ec.message();
        throw std::system_error(ec);
      }

#ifdef _WIN32
      if (caps.needs_symlink_target_type) {
        output.symlink_type = symlink_type_in_image(
            fs, entry, *output.symlink_target, source_style);
      }
#endif
    }

    // Data order groups all selected names of an inode together. The first
    // name is the primary, remaining names are produced lazily.
    filesystem_writer::hardlink_source aliases;

    if (caps.supports_hardlinks && output.stat.nlink() > 1) {
      auto const ino = inode.inode_num();
      auto const first = i + 1;
      auto end = first;

      while (end < count && entries->at(end).inode().inode_num() == ino) {
        ++end;
      }

      if (first != end) {
        aliases = [range = &*entries, index = first,
                   end]() mutable -> std::optional<std::string> {
          if (index < end) {
            return range->at(index++).unix_path();
          }
          return std::nullopt;
        };

        i = end - 1;
      }
    }

    writer_->submit(std::move(output), std::move(aliases));
  }

  auto const success = writer_->finish();
  finished = true;

  if (success && opts.enable_progress) {
    auto const progress = get_progress();
    if (progress.extracted_bytes != progress.total_bytes.value()) {
      LOG_ERROR << "progress mismatch: " << progress.extracted_bytes
                << " (written) != " << progress.total_bytes.value()
                << " (total)";
      assert(false);
    }
  }

  if (success) {
    LOG_VERBOSE << "extraction finished without errors";
  }

  return success;
}

} // namespace internal

filesystem_extractor::filesystem_extractor(
    logger& lgr, os_access const& os,
    std::shared_ptr<file_access const> const& fa)
    : impl_(make_unique_logging_object<filesystem_extractor::impl,
                                       internal::filesystem_extractor_,
                                       default_logger_policy>(lgr, os, fa)) {}

void filesystem_extractor::open_writer(
    std::unique_ptr<detail::filesystem_writer> writer) {
  impl_->open_writer(std::move(writer));
}

void filesystem_extractor::add_library_dependencies(library_dependencies& deps
                                                    [[maybe_unused]]) {
#ifndef DWARFS_FILESYSTEM_EXTRACTOR_NO_OPEN_FORMAT
  internal::add_libarchive_dependencies(deps);
#endif
}

bool filesystem_extractor::supports_format(
    filesystem_extractor_archive_format const& format [[maybe_unused]]) {
#ifdef DWARFS_FILESYSTEM_EXTRACTOR_NO_OPEN_FORMAT
  return false;
#else
  return internal::libarchive_supports_format(format);
#endif
}

} // namespace dwarfs::utility
