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

#include <array>
#include <atomic>
#include <cstring>
#include <exception>
#include <memory>
#include <string_view>
#include <thread>
#include <utility>

#include <fcntl.h>

// Include the portability header before libarchive on Windows.
#include <dwarfs/portability/windows.h>

#include <archive.h>
#include <archive_entry.h>

#include <fmt/format.h>

#include <dwarfs/portability/unistd.h>

#include <dwarfs/config.h>
#include <dwarfs/file_access.h>
#include <dwarfs/library_dependencies.h>
#include <dwarfs/logger.h>
#include <dwarfs/os_access.h>
#include <dwarfs/sys_string.h>
#include <dwarfs/util.h>
#include <dwarfs/utility/detail/filesystem_writer.h>
#include <dwarfs/utility/filesystem_extractor.h>
#include <dwarfs/utility/filesystem_extractor_archive_format.h>

#include <dwarfs/internal/thread_util.h>
#include <dwarfs/internal/worker_group.h>
#include <dwarfs/utility/internal/libarchive_writer.h>

namespace dwarfs::utility::internal {

namespace {

using namespace dwarfs::internal;
using namespace dwarfs::utility::detail;

class archive_error : public std::runtime_error {
 public:
  using std::runtime_error::runtime_error;
};

enum class sparse_file_mode {
  auto_detect,
  no_sparse,
  sparse_archive,
  sparse_disk,
};

sparse_file_mode get_sparse_file_mode_for_format(int format) {
  switch (format) {
  case ARCHIVE_FORMAT_TAR_PAX_INTERCHANGE:
  case ARCHIVE_FORMAT_TAR_PAX_RESTRICTED:
    // I *think* these are the only formats that support sparse files.
    return sparse_file_mode::sparse_archive;

  default:
    break;
  }

  return sparse_file_mode::no_sparse;
}

bool format_supports_hardlinks(int const format) {
  switch (format) {
  case ARCHIVE_FORMAT_CPIO_SVR4_NOCRC:
  case ARCHIVE_FORMAT_CPIO_SVR4_CRC:
    return true;

  default:
    break;
  }

  int const fmtbase = format & ARCHIVE_FORMAT_BASE_MASK;

  switch (fmtbase) {
  case ARCHIVE_FORMAT_ISO9660:
  case ARCHIVE_FORMAT_SHAR:
  case ARCHIVE_FORMAT_TAR:
  case ARCHIVE_FORMAT_XAR:
    return true;

  default:
    break;
  }

  return false;
}

la_ssize_t write_range_data(sparse_file_mode mode, struct archive* a,
                            void const* data, size_t size, la_int64_t offset) {
  if (mode == sparse_file_mode::sparse_disk) {
    auto const rv = ::archive_write_data_block(a, data, size, offset);
    if (rv == ARCHIVE_OK) {
      return static_cast<la_ssize_t>(size);
    }
    return rv;
  }

  return ::archive_write_data(a, data, size);
}

class libarchive_writer final : public filesystem_writer {
 public:
  using archive_ptr =
      std::unique_ptr<struct ::archive, decltype(&::archive_write_free)>;

  explicit libarchive_writer(logger& lgr, os_access const& os,
                             std::shared_ptr<file_access const> const& fa)
      : LOG_PROXY_INIT(lgr)
      , os_{os}
      , fa_{fa} {}

  ~libarchive_writer() override {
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
                    [[maybe_unused]]);

  void open_stream(std::ostream& os [[maybe_unused]],
                   filesystem_extractor_archive_format const& format
                   [[maybe_unused]]);

  void open_disk(std::filesystem::path const& output, size_t num_data_writers);

  void close() override;

  filesystem_writer_capabilities
  begin(file_data_source& source, filesystem_extractor_options const& opts,
        progress_callback progress) override;

  void submit(filesystem_entry entry) override;

  void finish_directories() override {
    workers_->wait();
    check_worker_error();
  }

  bool finish() override;

  void abort() noexcept override {
    hard_error_ = true;
    reset_session();
  }

 private:
  using entry_ptr =
      std::unique_ptr<::archive_entry, decltype(&::archive_entry_free)>;

  file_data_mode data_mode() const {
    return active_sparse_mode_ == sparse_file_mode::sparse_disk
               ? file_data_mode::data_extents_only
               : file_data_mode::logical_contents;
  }

  void reset_session() noexcept {
    workers_.reset();
    resolver_.reset();
    source_ = nullptr;
    progress_ = {};
  }

  void check_worker_error() const {
    if (hard_error_) {
      DWARFS_THROW(runtime_error, "extraction aborted");
    }
  }

  void enqueue_resolved(entry_ptr ae) {
    if (ae) {
      auto const inode = ::archive_entry_ino(ae.get());
      enqueue(std::move(ae), inode);
    }
  }

  void enqueue(entry_ptr ae, file_stat::ino_type inode);

  void
  write_entry(::archive_entry* ae, prepared_file_data& data, la_int64_t size);

  static la_ssize_t on_stream_write(struct archive* /*a*/, void* client_data,
                                    void const* buffer, size_t length) {
    auto self = static_cast<libarchive_writer*>(client_data);
    auto& os = self->out_->os();
    os.write(static_cast<char const*>(buffer), length);
    return os.good() ? static_cast<la_ssize_t>(length) : -1;
  }

  static int on_stream_close(struct archive* /*a*/, void* client_data) {
    auto self = static_cast<libarchive_writer*>(client_data);
    self->out_->close();
    return ARCHIVE_OK;
  }

  static int on_stream_free(struct archive* /*a*/, void* client_data) {
    auto self = static_cast<libarchive_writer*>(client_data);
    self->out_.reset();
    return ARCHIVE_OK;
  }

  void configure_format(filesystem_extractor_archive_format const& format
                        [[maybe_unused]],
                        std::filesystem::path const* output = nullptr);

  void closefd(int& fd) {
    if (fd >= 0) {
      if (::close(fd) != 0) {
        DWARFS_THROW(system_error, "close()");
      }
      fd = -1;
    }
  }

  void pump(std::ostream& os, int fd);

  void check_result(struct archive* a, la_ssize_t res,
                    std::optional<std::string_view> operation = std::nullopt,
                    ::archive_entry* entry = nullptr);

  void check_result(archive_ptr const& a, la_ssize_t res,
                    std::optional<std::string_view> operation = std::nullopt,
                    ::archive_entry* entry = nullptr) {
    check_result(a.get(), res, operation, entry);
  }

  LOG_PROXY_DECL(debug_logger_policy);
  os_access const& os_;
  std::shared_ptr<file_access const> fa_;
  archive_ptr a_{nullptr, ::archive_write_free};
  std::unique_ptr<output_stream> out_;
  std::array<int, 2> pipefd_{-1, -1};
  std::unique_ptr<std::thread> iot_;
  bool fatal_archive_{false};
  sparse_file_mode sparse_mode_{sparse_file_mode::auto_detect};
  sparse_file_mode active_sparse_mode_{sparse_file_mode::no_sparse};
  std::optional<std::filesystem::path> saved_cwd_;
  file_data_source* source_{nullptr};
  progress_callback progress_;
  bool continue_on_error_{false};
  std::atomic<bool> hard_error_{false};
  size_t soft_error_{0};
  std::unique_ptr<::archive_entry_linkresolver,
                  decltype(&::archive_entry_linkresolver_free)>
      resolver_{nullptr, ::archive_entry_linkresolver_free};
  std::unique_ptr<basic_worker_group<>> workers_;
};

void libarchive_writer::open_archive(
    std::filesystem::path const& output [[maybe_unused]],
    filesystem_extractor_archive_format const& format [[maybe_unused]]) {
#ifdef DWARFS_FILESYSTEM_EXTRACTOR_NO_OPEN_FORMAT
  DWARFS_THROW(runtime_error, "open_archive() not supported in this build");
#else
  LOG_DEBUG << "opening archive file in " << format.description();

  a_.reset(::archive_write_new());

  if (!a_) {
    DWARFS_THROW(runtime_error, "cannot allocate archive writer");
  }

  configure_format(format, &output);

  if (output.empty()) {
    check_result(a_, ::archive_write_open_filename(a_.get(), nullptr));
  } else {
    if (!fa_) {
      DWARFS_THROW(runtime_error, "archive file output requires file_access");
    }
    out_ = fa_->open_output_binary(output);
    check_result(a_,
                 ::archive_write_open2(a_.get(), this, nullptr, on_stream_write,
                                       on_stream_close, on_stream_free));
  }
#endif
}

void libarchive_writer::open_stream(
    std::ostream& os [[maybe_unused]],
    filesystem_extractor_archive_format const& format [[maybe_unused]]) {
#ifdef DWARFS_FILESYSTEM_EXTRACTOR_NO_OPEN_FORMAT
  DWARFS_THROW(runtime_error, "open_stream() not supported in this build");
#else
#ifdef _WIN32
  if (::_pipe(pipefd_.data(), 8192, _O_BINARY) != 0) {
    DWARFS_THROW(system_error, "_pipe()");
  }
#else
  if (::pipe(pipefd_.data()) != 0) {
    DWARFS_THROW(system_error, "pipe()");
  }
#endif

  iot_ = std::make_unique<std::thread>(
      [this, &os, fd = pipefd_[0]] { pump(os, fd); });

  LOG_DEBUG << "opening archive stream in " << format.description();

  a_.reset(::archive_write_new());

  if (!a_) {
    DWARFS_THROW(runtime_error, "cannot allocate archive writer");
  }

  configure_format(format);

  check_result(a_, ::archive_write_open_fd(a_.get(), pipefd_[1]));
#endif
}

void libarchive_writer::open_disk(std::filesystem::path const& output,
                                  size_t num_data_writers) {
  if (!output.empty()) {
    auto cwd = std::filesystem::current_path();
    std::filesystem::current_path(output);
    saved_cwd_.emplace(std::move(cwd));
  }

  a_.reset(::archive_write_disk_new());

  if (!a_) {
    DWARFS_THROW(runtime_error, "cannot allocate disk writer");
  }

  check_result(a_,
               ::archive_write_disk_set_options(
                   a_.get(), ARCHIVE_EXTRACT_NO_AUTODIR |
                                 ARCHIVE_EXTRACT_OWNER | ARCHIVE_EXTRACT_PERM |
                                 ARCHIVE_EXTRACT_TIME | ARCHIVE_EXTRACT_UNLINK |
                                 ARCHIVE_EXTRACT_SECURE_SYMLINKS));

  if (num_data_writers > 0) {
    LOG_WARN << "parallel disk writing is temporarily disabled";
  }

  sparse_mode_ = sparse_file_mode::sparse_disk;
}

void libarchive_writer::close() {
  abort();

  // Defer errors until all resources have been released.
  std::exception_ptr first_error;

  auto save_error = [&] {
    if (!first_error) {
      first_error = std::current_exception();
    }
  };

  auto close_archive = [&](archive_ptr& ar) {
    if (!ar) {
      return;
    }

    auto* a = ar.get();
    bool const fatal = fatal_archive_;

    if (fatal) {
      // Since libarchive 3.8.10, archive_write_close() rejects archives
      // in ARCHIVE_STATE_FATAL.
      LOG_DEBUG << "skipping close of failed libarchive writer";
    } else {
      try {
        check_result(ar, ::archive_write_close(a), "archive_write_close");
      } catch (...) {
        save_error();
      }

      // check_result() may have recorded a new ARCHIVE_FATAL above.
      fatal_archive_ = false;
    }

    ar.reset();
    fatal_archive_ = false;
  };

  if (a_) {
    LOG_DEBUG << "closing archive";
    close_archive(a_);
  }

  auto close_pipe = [&](int& fd) {
    try {
      closefd(fd);
    } catch (...) {
      save_error();
    }
  };

  // The pipe's write end must be closed to let pump() observe EOF.
  LOG_TRACE << "closing pipe[1]";
  close_pipe(pipefd_[1]);

  if (iot_) {
    LOG_TRACE << "joining I/O thread";
    iot_->join();
    iot_.reset();
  }

  LOG_TRACE << "closing pipe[0]";
  close_pipe(pipefd_[0]);

  if (saved_cwd_) {
    try {
      std::filesystem::current_path(*saved_cwd_);
      saved_cwd_.reset();
    } catch (...) {
      save_error();
    }
  }

  if (first_error) {
    std::rethrow_exception(first_error);
  }
}

filesystem_writer_capabilities
libarchive_writer::begin(file_data_source& source,
                         filesystem_extractor_options const& opts,
                         progress_callback progress) {
  if (!a_ || fatal_archive_) {
    DWARFS_THROW(runtime_error, "archive writer not available");
  }

  DWARFS_CHECK(!workers_, "extraction already active");

  source_ = &source;
  progress_ = std::move(progress);
  continue_on_error_ = opts.continue_on_error;
  hard_error_ = false;
  soft_error_ = 0;

  auto const format = ::archive_format(a_.get());
  bool const hardlinks =
      !opts.disable_hardlinks && (!format || format_supports_hardlinks(format));

  active_sparse_mode_ = sparse_mode_;

  if (active_sparse_mode_ == sparse_file_mode::auto_detect) {
    active_sparse_mode_ = get_sparse_file_mode_for_format(format);
  }

  if (hardlinks) {
    resolver_.reset(::archive_entry_linkresolver_new());

    if (!resolver_) {
      DWARFS_THROW(runtime_error, "cannot allocate hardlink resolver");
    }

    if (format) {
      ::archive_entry_linkresolver_set_strategy(resolver_.get(), format);
    }
  }

  workers_ = std::make_unique<basic_worker_group<>>(
      LOG_GET_LOGGER, os_, "archiver",
      worker_group_options{.max_queue_len = 1024});

  return {.supports_hardlinks = hardlinks,
#ifdef _WIN32
          .needs_symlink_target_type =
              active_sparse_mode_ == sparse_file_mode::sparse_disk,
#endif
          .data_mode = data_mode()};
}

void libarchive_writer::submit(filesystem_entry entry) {
  check_worker_error();

  auto ae = entry_ptr(::archive_entry_new(), ::archive_entry_free);

  if (!ae) {
    DWARFS_THROW(runtime_error, "cannot allocate archive entry");
  }

  auto const& stat = entry.stat;
  stat.ensure_valid(file_stat::all_valid);

  // libarchive expects portable archive pathnames
#ifdef _WIN32
  ::archive_entry_copy_pathname_w(ae.get(),
                                  string_to_sys_string(entry.path).c_str());
#else
  ::archive_entry_copy_pathname(ae.get(), entry.path.c_str());
#endif
  ::archive_entry_set_atime(ae.get(), stat.atime_unchecked(),
                            stat.atime_nsec_unchecked());
  ::archive_entry_set_ctime(ae.get(), stat.ctime_unchecked(),
                            stat.ctime_nsec_unchecked());
  ::archive_entry_set_mtime(ae.get(), stat.mtime_unchecked(),
                            stat.mtime_nsec_unchecked());
  ::archive_entry_unset_birthtime(ae.get());
  ::archive_entry_set_dev(ae.get(), stat.dev_unchecked());
  ::archive_entry_set_gid(ae.get(), stat.gid_unchecked());
  ::archive_entry_set_uid(ae.get(), stat.uid_unchecked());

  if (resolver_) {
    ::archive_entry_set_ino(ae.get(), stat.ino_unchecked());
    ::archive_entry_set_nlink(ae.get(), stat.nlink_unchecked());
  }

  auto const rdev = stat.rdev_device_unchecked();
  ::archive_entry_set_rdevmajor(ae.get(), rdev.major_id());
  ::archive_entry_set_rdevminor(ae.get(), rdev.minor_id());
  ::archive_entry_set_size(ae.get(), stat.size_unchecked());
  ::archive_entry_set_mode(ae.get(), stat.mode_unchecked());

  if (entry.symlink_target) {
#ifdef _WIN32
    if (active_sparse_mode_ == sparse_file_mode::sparse_disk) {
      int type = AE_SYMLINK_TYPE_UNDEFINED;
      switch (entry.symlink_type) {
      case symlink_target_type::directory:
        type = AE_SYMLINK_TYPE_DIRECTORY;
        break;
      case symlink_target_type::file:
        type = AE_SYMLINK_TYPE_FILE;
        break;
      case symlink_target_type::unknown:
        break;
      }
      ::archive_entry_set_symlink_type(ae.get(), type);
    }

    ::archive_entry_copy_symlink_w(
        ae.get(), string_to_sys_string(*entry.symlink_target).c_str());
#else
    ::archive_entry_copy_symlink(ae.get(), entry.symlink_target->c_str());
#endif
  }

  if (!resolver_) {
    enqueue(std::move(ae), stat.ino_unchecked());
    return;
  }

  auto* raw = ae.release();
  ::archive_entry* spare = nullptr;

  ::archive_entry_linkify(resolver_.get(), &raw, &spare);

  ae.reset(raw);

  entry_ptr extra(spare, ::archive_entry_free);

  enqueue_resolved(std::move(ae));
  enqueue_resolved(std::move(extra));
}

bool libarchive_writer::finish() {
  workers_->wait();
  check_worker_error();

  if (resolver_) {
    for (;;) {
      ::archive_entry* raw = nullptr;
      ::archive_entry* spare = nullptr;
      ::archive_entry_linkify(resolver_.get(), &raw, &spare);
      entry_ptr ae(raw, ::archive_entry_free);
      entry_ptr extra(spare, ::archive_entry_free);
      if (!ae && !extra) {
        break;
      }
      enqueue_resolved(std::move(ae));
      enqueue_resolved(std::move(extra));
    }
  }

  workers_->wait();
  check_worker_error();

  auto const success = soft_error_ == 0;

  if (!success) {
    LOG_ERROR << "extraction finished with " << soft_error_ << " error(s)";
  }

  reset_session();

  return success;
}

void libarchive_writer::enqueue(entry_ptr ae, file_stat::ino_type inode) {
  check_worker_error();
  auto const size = ::archive_entry_size(ae.get());
  bool const has_data =
      ::archive_entry_filetype(ae.get()) == AE_IFREG && size > 0;
  prepared_file_data data;

  if (has_data) {
    data = source_->prepare_file(inode, data_mode());
  }

  auto const accepted =
      workers_->add_job([this, ae = std::move(ae), data = std::move(data),
                         has_data, size]() mutable {
        if (hard_error_) {
          return;
        }

        try {
          write_entry(ae.get(), data, size);
        } catch (archive_error const& e) {
          LOG_ERROR << exception_str(e);
          hard_error_ = true;
        } catch (...) {
          if (has_data && continue_on_error_) {
            LOG_WARN << exception_str(std::current_exception());
            ++soft_error_;
          } else {
            LOG_ERROR << exception_str(std::current_exception());
            hard_error_ = true;
          }
        }
      });

  if (!accepted) {
    DWARFS_THROW(runtime_error, "archive writer queue stopped");
  }
}

void libarchive_writer::write_entry(::archive_entry* ae,
                                    prepared_file_data& data, la_int64_t size) {
  auto* a = a_.get();

  LOG_DEBUG << "extracting " << ::archive_entry_pathname(ae) << " (" << size
            << " bytes)";

  if (active_sparse_mode_ != sparse_file_mode::no_sparse &&
      !data.extents.empty()) {
    bool const hole_only = data.extents.size() == 1 &&
                           data.extents.front().kind == extent_kind::hole;
    if (hole_only) {
      ::archive_entry_sparse_add_entry(ae, size, 0);
    } else if (data.extents.size() > 1) {
      for (auto const& e : data.extents) {
        if (e.kind == extent_kind::data) {
          ::archive_entry_sparse_add_entry(ae, e.range.offset(),
                                           e.range.size());
        }
      }
    }
  }

  auto const symlink_size = ::archive_entry_filetype(ae) == AE_IFLNK && size > 0
                                ? static_cast<uint64_t>(size)
                                : 0;

  check_result(a, ::archive_write_header(a, ae), "archive_write_header", ae);

  if (data.contents) {
    while (auto block = data.contents->next()) {
      LOG_TRACE << "writing " << block->bytes.size() << " bytes at offset "
                << block->offset;
      auto const rv =
          write_range_data(active_sparse_mode_, a, block->bytes.data(),
                           block->bytes.size(), block->offset);

      check_result(a, rv, "archive_write_data", ae);

      if (std::cmp_not_equal(rv, block->bytes.size())) {
        throw archive_error(
            fmt::format("short write: {} != {}", rv, block->bytes.size()));
      }

      if (progress_) {
        progress_(block->bytes.size());
      }
    }
  }

  check_result(a, ::archive_write_finish_entry(a), "archive_write_finish_entry",
               ae);

  if (progress_ && symlink_size) {
    progress_(symlink_size);
  }
}

void libarchive_writer::configure_format(
    filesystem_extractor_archive_format const& format [[maybe_unused]],
    std::filesystem::path const* output [[maybe_unused]]) {
#ifndef DWARFS_FILESYSTEM_EXTRACTOR_NO_OPEN_FORMAT
  if (format.name == "auto") {
    if (!output || output->empty()) {
      DWARFS_THROW(runtime_error, "auto format requires output path");
    }

    if (!format.filters.empty()) {
      DWARFS_THROW(runtime_error, "auto format does not support filters");
    }

    auto fn = output->filename().string();

    LOG_DEBUG << "setting archive format by extension for " << fn;
    check_result(
        a_, ::archive_write_set_format_filter_by_ext(a_.get(), fn.c_str()));
  } else {
    check_result(
        a_, ::archive_write_set_format_by_name(a_.get(), format.name.c_str()));

    for (auto const& filter : format.filters) {
      check_result(
          a_, ::archive_write_add_filter_by_name(a_.get(), filter.c_str()));
    }
  }

  check_result(a_,
               ::archive_write_set_options(a_.get(), format.options.c_str()));
  check_result(a_, ::archive_write_set_bytes_in_last_block(a_.get(), 1));
#endif
}

void libarchive_writer::pump(std::ostream& os, int fd) {
  set_thread_name("pump");

  std::array<char, 1024> buf;

  for (;;) {
    // This is fine, we're simply reusing the buffer.
    // Flawfinder: ignore
    auto rv = ::read(fd, buf.data(), buf.size());

    LOG_TRACE << "read() returned " << rv;

    if (rv <= 0) {
      if (rv < 0) {
        LOG_ERROR << "read(): " << ::strerror(errno);
      }

      break;
    }

    os.write(buf.data(), rv);
  }
}

void libarchive_writer::check_result(struct archive* a, la_ssize_t res,
                                     std::optional<std::string_view> operation,
                                     ::archive_entry* entry) {
  if (res == ARCHIVE_OK || res == ARCHIVE_EOF) {
    return;
  }

  auto const* error = ::archive_error_string(a);
  auto const* message = error ? error : "unknown libarchive error";

  switch (res) {
  case ARCHIVE_OK:
  case ARCHIVE_EOF:
  default:
    break;

  case ARCHIVE_WARN:
    LOG_WARN << message;
    break;

  case ARCHIVE_FATAL:
    // Remember which writers must not be closed. Also, explicitly call
    // archive_write_fail() to ensure that the archive is marked as failed.
    ::archive_write_fail(a);
    fatal_archive_ = true;
    [[fallthrough]];

  case ARCHIVE_RETRY:
  case ARCHIVE_FAILED:
    if (operation.has_value()) {
      auto const* format = ::archive_format_name(a);
      auto const* entry_path =
          entry ? ::archive_entry_pathname(entry) : nullptr;
      LOG_ERROR << fmt::format(
          "libarchive {}{} returned {} (format {}, errno {}): {}",
          operation.value(), entry_path ? fmt::format(" [{}]", entry_path) : "",
          res, format ? format : "unknown", ::archive_errno(a), message);
    }

    throw archive_error(message);
  }
}

} // namespace

std::unique_ptr<filesystem_writer> make_libarchive_archive_writer(
    logger& lgr, os_access const& os,
    std::shared_ptr<file_access const> const& fa,
    std::filesystem::path const& output,
    filesystem_extractor_archive_format const& format) {
  auto writer = std::make_unique<libarchive_writer>(lgr, os, fa);
  writer->open_archive(output, format);
  return writer;
}

std::unique_ptr<filesystem_writer> make_libarchive_stream_writer(
    logger& lgr, os_access const& os, std::ostream& output,
    filesystem_extractor_archive_format const& format) {
  auto writer = std::make_unique<libarchive_writer>(lgr, os, nullptr);
  writer->open_stream(output, format);
  return writer;
}

std::unique_ptr<filesystem_writer>
make_libarchive_disk_writer(logger& lgr, os_access const& os,
                            std::filesystem::path const& output,
                            size_t num_data_writers) {
  auto writer = std::make_unique<libarchive_writer>(lgr, os, nullptr);
  writer->open_disk(output, num_data_writers);
  return writer;
}

void add_libarchive_dependencies(library_dependencies& deps) {
  deps.add_library(::archive_version_string());
}

bool libarchive_supports_format(
    filesystem_extractor_archive_format const& format [[maybe_unused]]) {
#ifdef DWARFS_FILESYSTEM_EXTRACTOR_NO_OPEN_FORMAT
  return false;
#else
  std::unique_ptr<struct ::archive, decltype(&::archive_write_free)> ap(
      ::archive_write_new(), ::archive_write_free);

  auto supported = [&](auto fn, std::string const& name,
                       bool accept_warn = false) {
    auto const res = fn(ap.get(), name.c_str());
    return res == ARCHIVE_OK || (accept_warn && res == ARCHIVE_WARN);
  };

  return supported(&::archive_write_set_format_by_name, format.name) &&
         std::ranges::all_of(format.filters,
                             [&](auto const& filter) {
                               return supported(
                                   &::archive_write_add_filter_by_name, filter,
                                   true);
                             }) &&
         supported(&::archive_write_set_options, format.options);
#endif
}

} // namespace dwarfs::utility::internal
