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

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <exception>
#include <iterator>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <ranges>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <dwarfs/portability/windows.h>

#ifdef _WIN32
#include <winioctl.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#if defined(__linux__) && __has_include(<linux/openat2.h>)
#include <linux/openat2.h>
#include <sys/syscall.h>

#ifdef SYS_openat2
#define DWARFS_HAVE_OPENAT2
#endif
#endif
#endif

#include <dwarfs/logger.h>
#include <dwarfs/util.h>
#include <dwarfs/utility/detail/filesystem_writer.h>
#include <dwarfs/utility/filesystem_extractor.h>

#ifdef _WIN32
#include <dwarfs/internal/lru_cache.h>
#include <dwarfs/utility/internal/windows_file_ops.h>
#endif
#include <dwarfs/internal/worker_group.h>
#include <dwarfs/utility/internal/native_disk_writer.h>

namespace dwarfs::utility::internal {

namespace {

namespace fs = std::filesystem;
using namespace dwarfs::utility::detail;
using dwarfs::internal::basic_worker_group;
using dwarfs::internal::worker_group_options;

struct disk_entry {
  fs::path path;
  file_stat stat;
  std::optional<std::string> symlink_target;
  reader::path_style symlink_target_style;
  symlink_target_type symlink_type;
};

[[noreturn]] void invalid_path(std::string const& path) {
  throw fs::filesystem_error("invalid extraction path: " + path,
                             std::make_error_code(std::errc::invalid_argument));
}

#ifdef _WIN32
bool is_reserved_windows_name(std::string_view name) {
  auto stem = name.substr(0, name.find('.'));
  while (stem.ends_with(' ')) {
    stem.remove_suffix(1);
  }

  auto const equal = [](std::string_view a, std::string_view b) {
    return std::ranges::equal(a, b, [](char lhs, char rhs) {
      return (lhs >= 'a' && lhs <= 'z' ? lhs - 'a' + 'A' : lhs) == rhs;
    });
  };

  if (equal(stem, "CON") || equal(stem, "PRN") || equal(stem, "AUX") ||
      equal(stem, "NUL") || equal(stem, "CONIN$") || equal(stem, "CONOUT$")) {
    return true;
  }

  if (stem.size() > 3 &&
      (equal(stem.substr(0, 3), "COM") || equal(stem.substr(0, 3), "LPT"))) {
    auto const suffix = stem.substr(3);
    // Windows also treats COM¹, LPT², etc. as reserved names...
    return (suffix.size() == 1 && suffix[0] >= '1' && suffix[0] <= '9') ||
           suffix == "\xc2\xb9" || suffix == "\xc2\xb2" || suffix == "\xc2\xb3";
  }

  return false;
}

bool is_valid_windows_component(std::string_view name) {
  return name.find_first_of("\\<>:\"|?*") == std::string_view::npos &&
         name.back() != '.' && name.back() != ' ' &&
         std::ranges::none_of(name, [](unsigned char c) { return c < 32; }) &&
         !is_reserved_windows_name(name);
}

// Check if a POSIX path has the same meaning on Windows.
bool is_valid_posix_target_on_windows(std::string_view target) {
  if (target.starts_with("//")) {
    return false; // would become a UNC path
  }

  while (!target.empty()) {
    auto const sep = target.find('/');
    auto const name = target.substr(0, sep);

    if (!(name.empty() || name == "." || name == ".." ||
          is_valid_windows_component(name))) {
      return false;
    }

    if (sep == std::string_view::npos) {
      break;
    }

    target.remove_prefix(sep + 1);
  }

  return true;
}
#endif

// Entry paths are always UTF-8 with '/' separators.
void validate_path(std::string const& path) {
  if (path.contains('\0')) {
    invalid_path(path);
  }

  std::string_view remaining(path);

  for (;;) {
    auto const sep = remaining.find('/');
    auto const name = remaining.substr(0, sep);

    if (name.empty() || name == "." || name == "..") {
      invalid_path(path);
    }

#ifdef _WIN32
    if (!is_valid_windows_component(name)) {
      invalid_path(path);
    }
#endif

    if (sep == std::string_view::npos) {
      break;
    }

    remaining.remove_prefix(sep + 1);
  }
}

#ifndef _WIN32

[[noreturn]] void
fail(char const* operation, fs::path const& path, int err = errno) {
  throw fs::filesystem_error(operation, path,
                             std::error_code(err, std::generic_category()));
}

class native_handle {
 public:
  native_handle() = default;

  explicit native_handle(int fd)
      : fd_{fd} {}

  native_handle(native_handle&& other) noexcept
      : fd_{std::exchange(other.fd_, -1)} {}

  native_handle& operator=(native_handle&& other) noexcept {
    if (this != &other) {
      reset();
      fd_ = std::exchange(other.fd_, -1);
    }
    return *this;
  }

  ~native_handle() { reset(); }

  int get() const { return fd_; }

  void close(fs::path const& path) {
    auto const fd = std::exchange(fd_, -1);

    if (fd >= 0 && ::close(fd) != 0) {
      fail("close", path);
    }
  }

 private:
  void reset() noexcept {
    if (fd_ >= 0) {
      ::close(fd_);
    }
  }

  int fd_{-1};
};

// All image paths are resolved relative to an open directory.
class disk_write_ops {
 public:
  disk_write_ops(logger& lgr, fs::path const& output)
      : LOG_PROXY_INIT(lgr) {
    auto const path = output.empty() ? fs::path{"."} : output;
    auto const fd =
        ::openat(AT_FDCWD, path.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);

    if (fd < 0) {
      fail("open extraction root", path);
    }

    root_ = native_handle(fd);

#if defined(__linux__) && defined(DWARFS_LEGACY_LINUX_KERNEL)
    // Linux before 2.6.23 silently ignores O_CLOEXEC.
    auto const flags = ::fcntl(fd, F_GETFD);

    if (flags < 0) {
      fail("fcntl F_GETFD", path);
    }

    needs_cloexec_ = (flags & FD_CLOEXEC) == 0;
    ensure_cloexec(root_, path);
#endif
  }

  void clear_directory_cache() noexcept {}

  void create_directory(fs::path const& path) {
    auto const has_parent = path.has_parent_path();
    auto parent = has_parent ? open_parent(path) : native_handle{};
    auto const parent_fd = has_parent ? parent.get() : root_.get();
    auto const name = path.filename();
    struct ::stat st;

    auto stat_directory = [&] {
      if (::fstatat(parent_fd, name.c_str(), &st, AT_SYMLINK_NOFOLLOW) != 0) {
        fail("fstatat", path);
      }
    };

    if (::mkdirat(parent_fd, name.c_str(), 0700) == 0) {
      stat_directory();
    } else {
      if (errno != EEXIST) {
        fail("mkdirat", path);
      }

      stat_directory();

      // Replace any conflicting leaf entries, except for directories.
      if (!S_ISDIR(st.st_mode)) {
        remove_entry(parent_fd, path);

        if (::mkdirat(parent_fd, name.c_str(), 0700) != 0) {
          fail("mkdirat", path);
        }

        stat_directory();
      }
    }

    if (!S_ISDIR(st.st_mode)) {
      fail("unsafe extraction directory", path, ENOTDIR);
    }

    // Keep directories accessible until their children have been created.
    if ((st.st_mode & 0700) != 0700) {
      auto const mode = (st.st_mode & 07777) | 0700;
      make_directory_accessible(parent_fd, name, path, mode);
    }
  }

  native_handle
  create_file(fs::path const& path, bool /*sparse*/, file_stat::off_type size) {
    if (!std::in_range<off_t>(size) || size < 0) {
      fail("invalid file size", path, EOVERFLOW);
    }

    constexpr int flags = O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC;
    auto const has_parent = path.has_parent_path();

#ifdef DWARFS_HAVE_OPENAT2
    if (use_openat2_ && has_parent) {
      auto const fd = open_beneath(path, flags | O_LARGEFILE, 0600);

      if (fd >= 0) {
        return native_handle(fd);
      }

      // On collision, resolve the parent securely before replacing the leaf.
      if (errno != EEXIST && !can_fallback_from_openat2(errno)) {
        fail("openat2", path);
      }
    }
#endif

    auto parent = has_parent ? open_parent(path) : native_handle{};
    auto const parent_fd = has_parent ? parent.get() : root_.get();
    auto const name = path.filename();

    auto file = native_handle(create_entry(parent_fd, path, "openat", [&] {
      return ::openat(parent_fd, name.c_str(), flags, 0600);
    }));
#if defined(__linux__) && defined(DWARFS_LEGACY_LINUX_KERNEL)
    ensure_cloexec(file, path);
#endif
    return file;
  }

  void finish_file_size(native_handle const& file, fs::path const& path,
                        file_stat::off_type size, file_off_t written_size) {
    // Writes establish the file size unless there is a trailing hole.
    if (written_size < size &&
        ::ftruncate(file.get(), static_cast<off_t>(size)) != 0) {
      fail("ftruncate", path);
    }
  }

  void write_at(native_handle const& file, fs::path const& path,
                file_data_block block, file_off_t current_offset) {
    if (block.bytes.empty()) {
      return;
    }

    // Each file has an exclusive descriptor. Sequential writes avoid the
    // additional syscalls used by some libc implementations of pwrite().
    if (block.offset != current_offset) {
      if (!std::in_range<off_t>(block.offset)) {
        fail("invalid file offset", path, EOVERFLOW);
      }

      if (::lseek(file.get(), static_cast<off_t>(block.offset), SEEK_SET) < 0) {
        fail("lseek", path);
      }
    }

    while (!block.bytes.empty()) {
      auto const count =
          std::min(block.bytes.size(),
                   static_cast<size_t>(std::numeric_limits<ssize_t>::max()));
      auto const written = ::write(file.get(), block.bytes.data(), count);

      if (written < 0) {
        if (errno == EINTR) {
          continue;
        }
        fail("write", path);
      }

      if (written == 0) {
        fail("short write", path, EIO);
      }

      block.bytes = block.bytes.subspan(written);
    }
  }

  void create_hardlink(fs::path const& path, fs::path const& target) {
    auto parent = open_parent(path);
    auto target_parent = open_parent(target);
    auto const name = path.filename();
    auto const target_name = target.filename();

    create_entry(parent.get(), path, "linkat", [&] {
      return ::linkat(target_parent.get(), target_name.c_str(), parent.get(),
                      name.c_str(), 0);
    });
  }

  void create_symlink(disk_entry const& entry) {
    auto parent = open_parent(entry.path);
    auto const name = entry.path.filename();
    auto const& target = entry.symlink_target.value();

    if (target.contains('\0')) {
      fail("invalid symlink target", entry.path, EINVAL);
    }

    create_entry(parent.get(), entry.path, "symlinkat", [&] {
      return ::symlinkat(target.c_str(), parent.get(), name.c_str());
    });

    set_path_metadata(parent.get(), entry);
  }

  void create_special(disk_entry const& entry) {
    auto parent = open_parent(entry.path);
    auto const name = entry.path.filename();
    auto const type = entry.stat.type();
    dev_t device{0};

    if (entry.stat.is_device()) {
      std::error_code ec;
      auto const native = entry.stat.rdev_device().native(ec);

      if (ec) {
        throw fs::filesystem_error("invalid device number", entry.path, ec);
      }

      device = static_cast<dev_t>(native);
    }

    create_entry(parent.get(), entry.path, "create special file", [&] {
#ifdef __APPLE__
      // The *at variants were only introduced in macOS 13.
      // That's fine, we never supported anything older anyway.
      if (__builtin_available(macOS 13.0, *)) {
#endif
        if (type == posix_file_type::fifo) {
          return ::mkfifoat(parent.get(), name.c_str(), 0600);
        }

        return ::mknodat(parent.get(), name.c_str(), type | 0600, device);
#ifdef __APPLE__
      } else {
        fail("special file extraction requires macOS 13", entry.path, ENOTSUP);
      }
#endif
    });

    set_path_metadata(parent.get(), entry);
  }

  void set_file_metadata(native_handle const& file, disk_entry const& entry) {
    auto const& stat = entry.stat;
    auto mode = stat.mode() & 07777;

    if (::fchown(file.get(), stat.uid(), stat.gid()) != 0) {
      warn_owner(entry.path, errno);
      mode &= ~(S_ISUID | S_ISGID);
    }

    if (::fchmod(file.get(), mode) != 0) {
      warn_metadata("fchmod", entry.path, errno);
    }

    auto const times = get_times(stat);

    if (!times) {
      warn_metadata("timestamp out of range", entry.path, EINVAL);
    } else if (::futimens(file.get(), times->data()) != 0) {
      warn_metadata("futimens", entry.path, errno);
    }
  }

  void finish_directory(disk_entry const& entry) {
#ifdef DWARFS_HAVE_OPENAT2
    if (use_openat2_ && entry.path.has_parent_path()) {
      auto const fd = open_beneath(entry.path, O_RDONLY | O_DIRECTORY |
                                                   O_NOFOLLOW | O_CLOEXEC);

      if (fd >= 0) {
        set_file_metadata(native_handle(fd), entry);
        return;
      }

      if (!can_fallback_from_openat2(errno)) {
        fail("open directory", entry.path);
      }
    }
#endif

    auto const has_parent = entry.path.has_parent_path();
    auto parent = has_parent ? open_parent(entry.path) : native_handle{};
    auto dir = open_directory(has_parent ? parent.get() : root_.get(),
                              entry.path.filename());

    set_file_metadata(dir, entry);
  }

  void remove_file(fs::path const& path) {
    auto parent = open_parent(path);
    remove_entry(parent.get(), path);
  }

 private:
#if defined(__linux__) && defined(DWARFS_LEGACY_LINUX_KERNEL)
  void ensure_cloexec(native_handle const& handle, fs::path const& path) const {
    if (needs_cloexec_ && ::fcntl(handle.get(), F_SETFD, FD_CLOEXEC) != 0) {
      fail("fcntl F_SETFD", path);
    }
  }

  bool supports_path_handles() {
    std::lock_guard lock(path_handles_mx_);

    if (!supports_path_handles_) {
#ifdef O_PATH
      // O_PATH was introduced in Linux 2.6.39. Test the returned descriptor,
      // since older kernels can silently ignore the flag.
      auto const fd =
          ::openat(root_.get(), ".", O_PATH | O_DIRECTORY | O_CLOEXEC);

      if (fd >= 0) {
        native_handle handle(fd);
        ensure_cloexec(handle, ".");
        auto const flags = ::fcntl(fd, F_GETFL);
        supports_path_handles_ = flags >= 0 && (flags & O_PATH) != 0;
      } else {
        supports_path_handles_ = false;
      }
#else
      supports_path_handles_ = false;
#endif
    }

    return *supports_path_handles_;
  }
#endif

  void make_directory_accessible(int parent, fs::path const& name,
                                 fs::path const& path, mode_t mode) {
    // Use a directory descriptor where possible. Older libc versions and
    // systems without procfs may not support fchmodat with no-follow flags.
    auto const fd = ::openat(parent, name.c_str(),
                             O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);

    if (fd >= 0) {
      native_handle dir(fd);
#if defined(__linux__) && defined(DWARFS_LEGACY_LINUX_KERNEL)
      ensure_cloexec(dir, path);
#endif
      if (::fchmod(dir.get(), mode) != 0) {
        fail("fchmod directory", path);
      }
      return;
    }

    auto const err = errno;

    // A mode-0000 or search-only directory may not be openable for reading.
    // Do not let libc's O_PATH emulation open a substituted special file
    // on a kernel that silently ignores O_PATH.
#if defined(__linux__) && defined(DWARFS_LEGACY_LINUX_KERNEL)
    if (!supports_path_handles()) {
      fail("open directory", path, err);
    }
#endif
    if (err != EACCES && err != EPERM) {
      fail("open directory", path, err);
    }

    if (::fchmodat(parent, name.c_str(), mode, AT_SYMLINK_NOFOLLOW) != 0) {
      fail("fchmodat directory", path);
    }
  }

  native_handle open_directory(int parent, fs::path const& name) const {
    auto const fd = ::openat(parent, name.c_str(),
                             O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);

    if (fd < 0) {
      fail("open directory", name);
    }

    native_handle dir(fd);
#if defined(__linux__) && defined(DWARFS_LEGACY_LINUX_KERNEL)
    ensure_cloexec(dir, name);
#endif
    return dir;
  }

#ifdef DWARFS_HAVE_OPENAT2
  int open_beneath(fs::path const& path, uint64_t flags, uint64_t mode = 0) {
    if (!use_openat2_) {
      errno = ENOSYS;
      return -1;
    }

    struct ::open_how const how{.flags = flags,
                                .mode = mode,
                                .resolve =
                                    RESOLVE_BENEATH | RESOLVE_NO_SYMLINKS};
    auto const fd =
        ::syscall(SYS_openat2, root_.get(), path.c_str(), &how, sizeof(how));

    if (fd < 0 && (errno == ENOSYS || errno == EPERM)) {
      use_openat2_ = false;
    }

    return static_cast<int>(fd);
  }

  static bool can_fallback_from_openat2(int err) {
    // Older kernels, emulators and syscall filters may not support openat2.
    // A component-wise walk also supports paths longer than PATH_MAX.
    return err == ENOSYS || err == EPERM || err == ENAMETOOLONG;
  }
#endif

  native_handle open_parent(fs::path const& path) {
    auto const parent = path.parent_path();

    if (parent.empty()) {
      return open_directory(root_.get(), ".");
    }

#ifdef DWARFS_HAVE_OPENAT2
    // Resolve nested parents in a single syscall without following symlinks.
    if (use_openat2_ && std::next(parent.begin()) != parent.end()) {
      auto const fd =
          open_beneath(parent, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);

      if (fd >= 0) {
        return native_handle(fd);
      }

      if (!can_fallback_from_openat2(errno)) {
        fail("open directory", parent);
      }
    }
#endif

    native_handle dir;
    auto fd = root_.get();

    for (auto const& component : parent) {
      dir = open_directory(fd, component);
      fd = dir.get();
    }

    return dir;
  }

  template <typename Create>
  static int create_entry(int parent, fs::path const& path,
                          char const* operation, Create&& create) {
    auto rv = create();

    // Avoid an unnecessary unlink when extracting into a new directory.
    // Exclusive creation never truncates an existing file or follows a link.
    if (rv < 0 && errno == EEXIST) {
      remove_entry(parent, path);
      rv = create();
    }

    if (rv < 0) {
      fail(operation, path);
    }

    return rv;
  }

  static void remove_entry(int parent, fs::path const& path) {
    auto const name = path.filename();

    if (::unlinkat(parent, name.c_str(), 0) == 0 || errno == ENOENT) {
      return;
    }

    auto const err = errno;

    if (err == EISDIR || err == EPERM) {
      if (::unlinkat(parent, name.c_str(), AT_REMOVEDIR) == 0) {
        return;
      }
    }

    fail("unlinkat", path, err);
  }

  static std::optional<std::array<struct timespec, 2>>
  get_times(file_stat const& stat) {
    auto const atime = stat.atimespec();
    auto const mtime = stat.mtimespec();
    auto valid = [](file_stat::timespec_type ts) {
      return std::in_range<time_t>(ts.sec) && ts.nsec < 1000000000;
    };

    // Don't rely on the kernel to reject malformed timestamps.
    if (!valid(atime) || !valid(mtime)) {
      return std::nullopt;
    }

    auto convert = [](file_stat::timespec_type ts) {
      return ::timespec{static_cast<time_t>(ts.sec),
                        static_cast<long>(ts.nsec)};
    };

    return std::array{convert(atime), convert(mtime)};
  }

  void warn_metadata(char const* operation, fs::path const& path, int err) {
    LOG_WARN << "cannot restore metadata (" << operation << ") of "
             << path_to_utf8_string_sanitized(path) << ": "
             << std::error_code(err, std::generic_category()).message();
  }

  void warn_owner(fs::path const& path, int err) {
    LOG_WARN << "cannot restore ownership of "
             << path_to_utf8_string_sanitized(path) << ": "
             << std::error_code(err, std::generic_category()).message();
  }

  void set_path_metadata(int parent, disk_entry const& entry) {
    auto const name = entry.path.filename();
    auto const& stat = entry.stat;
    auto mode = stat.mode() & 07777;

    if (::fchownat(parent, name.c_str(), stat.uid(), stat.gid(),
                   AT_SYMLINK_NOFOLLOW) != 0) {
      warn_owner(entry.path, errno);
      mode &= ~(S_ISUID | S_ISGID);
    }

    if (!stat.is_symlink()) {
#if defined(__linux__) && defined(DWARFS_LEGACY_LINUX_KERNEL)
      if (!supports_path_handles()) {
        if (!warned_special_mode_.exchange(true)) {
          LOG_WARN << "cannot safely restore special file modes without O_PATH";
        }
      } else
#endif
          if (::fchmodat(parent, name.c_str(), mode, AT_SYMLINK_NOFOLLOW) !=
              0) {
        auto const err = errno;

        if (err == ENOTSUP || err == ENOSYS) {
          if (!warned_special_mode_.exchange(true)) {
            warn_metadata("fchmodat", entry.path, err);
          }
        } else {
          warn_metadata("fchmodat", entry.path, err);
        }
      }
    }

    auto const times = get_times(stat);

#if defined(__linux__) && defined(DWARFS_LEGACY_LINUX_KERNEL)
    if (!use_path_timestamps_) {
      return;
    }
#endif

    if (!times) {
      warn_metadata("timestamp out of range", entry.path, EINVAL);
      return;
    }

    if (::utimensat(parent, name.c_str(), times->data(), AT_SYMLINK_NOFOLLOW) !=
        0) {
#if defined(__linux__) && defined(DWARFS_LEGACY_LINUX_KERNEL)
      // Linux before 2.6.22 cannot set symlink timestamps. futimesat would
      // follow the leaf symlink, so it is not a safe fallback here.
      if (errno == ENOSYS) {
        if (use_path_timestamps_.exchange(false)) {
          LOG_WARN
              << "cannot safely restore symlink and special file timestamps "
                 "without utimensat";
        }
        return;
      }
#endif
      warn_metadata("utimensat", entry.path, errno);
    }
  }

  LOG_PROXY_DECL(debug_logger_policy);
  native_handle root_;
#ifdef DWARFS_HAVE_OPENAT2
  std::atomic<bool> use_openat2_{true};
#endif
#if defined(__linux__) && defined(DWARFS_LEGACY_LINUX_KERNEL)
  bool needs_cloexec_{false};
  std::mutex path_handles_mx_;
  std::optional<bool> supports_path_handles_;
  std::atomic<bool> use_path_timestamps_{true};
#endif
  std::atomic<bool> warned_special_mode_{false};
};

#else

[[noreturn]] void fail(char const* operation, fs::path const& path,
                       DWORD err = ::GetLastError()) {
  throw fs::filesystem_error(operation, path,
                             std::error_code(err, std::system_category()));
}

class native_handle {
 public:
  explicit native_handle(HANDLE handle)
      : handle_{handle} {}

  native_handle(native_handle&& other) noexcept
      : handle_{std::exchange(other.handle_, INVALID_HANDLE_VALUE)} {}

  ~native_handle() {
    if (handle_ != INVALID_HANDLE_VALUE) {
      ::CloseHandle(handle_);
    }
  }

  HANDLE get() const { return handle_; }

  void close(fs::path const& path) {
    auto const handle = std::exchange(handle_, INVALID_HANDLE_VALUE);

    if (handle != INVALID_HANDLE_VALUE && !::CloseHandle(handle)) {
      fail("CloseHandle", path);
    }
  }

 private:
  HANDLE handle_{INVALID_HANDLE_VALUE};
};

std::wstring extended_path(fs::path const& path) {
  auto name = path.native();
  std::ranges::replace(name, L'/', L'\\');

  if (name.starts_with(L"\\\\?\\")) {
    return name;
  }

  if (name.starts_with(L"\\\\")) {
    return L"\\\\?\\UNC\\" + name.substr(2);
  }

  return L"\\\\?\\" + name;
}

fs::path canonical_root(fs::path const& output) {
  auto name = fs::canonical(output.empty() ? fs::path{"."} : output).native();
  std::ranges::replace(name, L'/', L'\\');

  // Use ordinary UNC syntax for std::filesystem path decomposition.
  if (name.starts_with(L"\\\\?\\UNC\\")) {
    name = L"\\\\" + name.substr(8);
  } else if (name.starts_with(L"\\\\?\\")) {
    name.erase(0, 4);
  }

  fs::path path(std::move(name));

  if (!path.is_absolute()) {
    fail("unsupported extraction root", output, ERROR_INVALID_NAME);
  }

  return path;
}

class disk_write_ops {
 public:
  disk_write_ops(logger& lgr, fs::path const& output)
      : LOG_PROXY_INIT(lgr)
      , root_{canonical_root(output)} {
    std::vector<fs::path> ancestors;
    auto anchor = root_.root_path();

    if (root_.root_name().native().starts_with(L"\\\\")) {
      auto const relative = root_.relative_path();

      if (relative.empty()) {
        fail("invalid UNC extraction root", root_, ERROR_INVALID_NAME);
      }

      anchor /= *relative.begin();
    }

    for (auto path = root_;; path = path.parent_path()) {
      ancestors.push_back(path);

      if (path == anchor || path == path.parent_path()) {
        break;
      }
    }

    for (auto const& path : std::views::reverse(ancestors)) {
      if (cache_enabled_) {
        if (auto dir = try_pin_directory(nullptr, path)) {
          root_handles_.push_back(std::move(*dir));
          continue;
        }

        LOG_DEBUG << "directory cache disabled: cannot pin "
                  << path_to_utf8_string_sanitized(path);

        cache_enabled_ = false;
      }

      root_handles_.push_back(open_directory(nullptr, path));
    }
  }

  void clear_directory_cache() noexcept {
    std::lock_guard lock(directory_cache_mx_);
    clear_directory_cache_locked();
  }

  void create_directory(fs::path const& path) {
    auto const parents = open_parents(path);
    auto const parent = parent_handle(parents);
    HANDLE handle{INVALID_HANDLE_VALUE};

    auto const create = [&] {
      return windows_file_ops::try_open_relative(
          parent, path, FILE_READ_ATTRIBUTES,
          FILE_SHARE_READ | FILE_SHARE_WRITE,
          windows_file_ops::open_mode::create_directory, handle);
    };

    if (auto const err = create(); err != ERROR_SUCCESS) {
      if (err != ERROR_FILE_EXISTS && err != ERROR_ALREADY_EXISTS &&
          err != ERROR_DIRECTORY && err != ERROR_ACCESS_DENIED) {
        fail("NtCreateFile(directory)", path, err);
      }

      // Keep existing directories, but replace conflicting leaf entries.
      // Release the inspection handle before attempting removal.
      {
        auto existing = open_existing(parent, path, FILE_READ_ATTRIBUTES,
                                      FILE_SHARE_READ | FILE_SHARE_WRITE);
        auto const info = entry_attribute_info(existing, path);
        if (is_safe_directory(info)) {
          return;
        }
        if (err == ERROR_ACCESS_DENIED &&
            !(info.FileAttributes &
              (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_READONLY))) {
          fail("NtCreateFile(directory)", path, err);
        }
      }

      remove_entry(parent, path);

      if (auto const retry = create(); retry != ERROR_SUCCESS) {
        fail("NtCreateFile(directory)", path, retry);
      }
    }

    native_handle dir(handle);
    validate_directory(dir, path);
  }

  native_handle
  create_file(fs::path const& path, bool sparse, file_stat::off_type size) {
    if (size < 0) {
      fail("invalid file size", path, ERROR_INVALID_PARAMETER);
    }

    auto const parents = open_parents(path);
    auto const parent = parent_handle(parents);
    HANDLE handle{INVALID_HANDLE_VALUE};

    create_entry(parent, path, "NtCreateFile", [&] {
      return windows_file_ops::try_open_relative(
          parent, path, GENERIC_WRITE, FILE_SHARE_READ,
          windows_file_ops::open_mode::create_file, handle);
    });

    native_handle file(handle);

    if (sparse) {
      DWORD bytes_returned{0};

      if (!::DeviceIoControl(file.get(), FSCTL_SET_SPARSE, nullptr, 0, nullptr,
                             0, &bytes_returned, nullptr)) {
        auto const err = ::GetLastError();

        if (err != ERROR_INVALID_FUNCTION && err != ERROR_NOT_SUPPORTED) {
          fail("FSCTL_SET_SPARSE", path, err);
        }

        if (!warned_sparse_unsupported_.exchange(true,
                                                 std::memory_order_relaxed)) {
          LOG_WARN << "destination filesystem does not support sparse files: "
                   << path_to_utf8_string_sanitized(path);
        }
      }
    }

    return file;
  }

  void finish_file_size(native_handle const& file, fs::path const& path,
                        file_stat::off_type size, file_off_t written_size) {
    // Writes establish the file size unless there is a trailing hole.
    if (written_size < size) {
      seek(file, path, size);

      if (!::SetEndOfFile(file.get())) {
        fail("SetEndOfFile", path);
      }
    }
  }

  void write_at(native_handle const& file, fs::path const& path,
                file_data_block block, file_off_t current_offset) {
    if (block.bytes.empty()) {
      return;
    }

    if (block.offset != current_offset) {
      seek(file, path, block.offset);
    }

    while (!block.bytes.empty()) {
      auto const count = static_cast<DWORD>(
          std::min(block.bytes.size(),
                   static_cast<size_t>(std::numeric_limits<DWORD>::max())));
      DWORD written{0};

      if (!::WriteFile(file.get(), block.bytes.data(), count, &written,
                       nullptr)) {
        fail("WriteFile", path);
      }

      if (written == 0) {
        fail("short write", path, ERROR_WRITE_FAULT);
      }

      block.bytes = block.bytes.subspan(written);
    }
  }

  void create_hardlink(fs::path const& path, fs::path const& target) {
    auto const parents = open_parents(path);
    auto const target_parents = open_parents(target);
    auto const parent = parent_handle(parents);
    auto const target_parent = parent_handle(target_parents);

    create_entry(
        parent, path, "NtSetInformationFile(FileLinkInformation)", [&] {
          // Release the source handle before removing a conflicting alias,
          // which might refer to the same file. The source handle denies
          // delete sharing.
          auto source =
              open_existing(target_parent, target, FILE_READ_ATTRIBUTES,
                            FILE_SHARE_READ | FILE_SHARE_WRITE);

          return windows_file_ops::try_create_hardlink(source.get(), parent,
                                                       path);
        });
  }

  void create_symlink(disk_entry const& entry) {
    auto const& target = entry.symlink_target.value();

    if (target.contains('\0') ||
        (entry.symlink_target_style == reader::path_style::posix &&
         !is_valid_posix_target_on_windows(target))) {
      fail("invalid symlink target", entry.path, ERROR_INVALID_PARAMETER);
    }

    auto linkpath = fs::path(string_to_u8string(target));

    if (!is_well_formed_utf16_path(linkpath)) {
      fail("invalid symlink target", entry.path, ERROR_INVALID_PARAMETER);
    }

    linkpath.make_preferred();

    auto const parents = open_parents(entry.path);
    auto const parent = parent_handle(parents);
    auto const mode = entry.symlink_type == symlink_target_type::directory
                          ? windows_file_ops::open_mode::create_directory
                          : windows_file_ops::open_mode::create_file;
    HANDLE handle{INVALID_HANDLE_VALUE};

    windows_file_ops::scoped_symlink_privilege privilege;

    create_entry(parent, entry.path, "NtCreateFile(symlink)", [&] {
      return windows_file_ops::try_open_relative(
          parent, entry.path, FILE_WRITE_ATTRIBUTES | DELETE, 0, mode, handle);
    });

    native_handle file(handle);

    try {
      if (auto const err =
              windows_file_ops::try_set_symlink(file.get(), linkpath);
          err != ERROR_SUCCESS) {
        fail("FSCTL_SET_REPARSE_POINT", entry.path, err);
      }
    } catch (...) {
      // Remove only the placeholder we opened exclusively, never another
      // entry that happens to have the same name. Preserve the original error.
      FILE_DISPOSITION_INFO disposition{};
      disposition.DeleteFile = TRUE;
      if (!::SetFileInformationByHandle(file.get(), FileDispositionInfo,
                                        &disposition, sizeof(disposition))) {
        LOG_WARN << "cannot remove failed symlink placeholder: "
                 << path_to_utf8_string_sanitized(entry.path);
      }
      throw;
    }

    set_file_metadata(file, entry);
  }

  void create_special(disk_entry const& entry) {
    fail("special files are not supported on this platform", entry.path,
         ERROR_NOT_SUPPORTED);
  }

  void set_file_metadata(native_handle const& file, disk_entry const& entry) {
    auto const& stat = entry.stat;
    auto const atime = file_time(stat.atimespec());
    auto const mtime = file_time(stat.mtimespec());

    if (!atime || !mtime) {
      warn_metadata("timestamp out of range", entry.path,
                    ERROR_INVALID_PARAMETER);
    } else if (!::SetFileTime(file.get(), nullptr, &*atime, &*mtime)) {
      // Some Windows filesystems do not support setting symlink timestamps.
      warn_metadata("SetFileTime", entry.path, ::GetLastError());
    }

    // Windows has no POSIX ownership/mode, so just preserve read-only status.
    if (stat.is_regular_file() && !(stat.mode() & 0200)) {
      FILE_BASIC_INFO basic{};
      basic.FileAttributes = FILE_ATTRIBUTE_READONLY;

      if (!::SetFileInformationByHandle(file.get(), FileBasicInfo, &basic,
                                        sizeof(basic))) {
        warn_metadata("SetFileInformationByHandle(FileBasicInfo)", entry.path,
                      ::GetLastError());
      }
    }
  }

  void finish_directory(disk_entry const& entry) {
    auto const parents = open_parents(entry.path);
    auto dir = open_directory(parent_handle(parents), entry.path,
                              FILE_WRITE_ATTRIBUTES);

    set_file_metadata(dir, entry);
  }

  void remove_file(fs::path const& path) {
    auto const parents = open_parents(path);
    remove_entry(parent_handle(parents), path);
  }

 private:
  static DWORD try_open_existing(HANDLE parent, fs::path const& path,
                                 DWORD access, DWORD share, HANDLE& handle) {
    if (parent) {
      return windows_file_ops::try_open_relative(
          parent, path, access, share, windows_file_ops::open_mode::existing,
          handle);
    }

    handle = ::CreateFileW(
        extended_path(path).c_str(), access, share, nullptr, OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);

    return handle != INVALID_HANDLE_VALUE ? DWORD{ERROR_SUCCESS}
                                          : ::GetLastError();
  }

  static native_handle open_existing(HANDLE parent, fs::path const& path,
                                     DWORD access, DWORD share) {
    HANDLE handle{INVALID_HANDLE_VALUE};

    if (auto const err = try_open_existing(parent, path, access, share, handle);
        err != ERROR_SUCCESS) {
      fail(parent ? "NtCreateFile" : "CreateFileW", path, err);
    }

    return native_handle(handle);
  }

  static native_handle
  open_directory(HANDLE parent, fs::path const& path, DWORD access = 0) {
    auto dir = open_existing(parent, path, access | FILE_READ_ATTRIBUTES,
                             FILE_SHARE_READ | FILE_SHARE_WRITE);
    validate_directory(dir, path);
    return dir;
  }

  static FILE_ATTRIBUTE_TAG_INFO
  entry_attribute_info(native_handle const& entry, fs::path const& path) {
    FILE_ATTRIBUTE_TAG_INFO info{};

    if (!::GetFileInformationByHandleEx(entry.get(), FileAttributeTagInfo,
                                        &info, sizeof(info))) {
      fail("GetFileInformationByHandleEx", path);
    }
    return info;
  }

  static bool is_safe_directory(FILE_ATTRIBUTE_TAG_INFO const& info) {
    return (info.FileAttributes & FILE_ATTRIBUTE_DIRECTORY) &&
           (!(info.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) ||
            !IsReparseTagNameSurrogate(info.ReparseTag));
  }

  static void
  validate_directory(native_handle const& dir, fs::path const& path) {
    if (!is_safe_directory(entry_attribute_info(dir, path))) {
      fail("unsafe extraction directory", path, ERROR_DIRECTORY);
    }
  }

  static std::optional<native_handle>
  try_pin_directory(HANDLE parent, fs::path const& path) {
    // Request traversal access, so an open handle without delete sharing
    // pins the directory for as long as a cached path refers to it.
    HANDLE handle{INVALID_HANDLE_VALUE};

    if (try_open_existing(parent, path, FILE_READ_ATTRIBUTES | FILE_TRAVERSE,
                          FILE_SHARE_READ | FILE_SHARE_WRITE,
                          handle) != ERROR_SUCCESS) {
      return std::nullopt;
    }

    native_handle dir(handle);
    validate_directory(dir, path);
    return dir;
  }

  std::vector<native_handle> open_parents_uncached(fs::path const& path) const {
    std::vector<native_handle> parents;
    auto dir = root_;

    for (auto const& component : path.parent_path()) {
      dir /= component;
      auto const parent =
          parents.empty() ? root_handles_.back().get() : parents.back().get();
      parents.push_back(open_directory(parent, dir));
    }

    return parents;
  }

  struct pinned_directory {
    fs::path path;
    native_handle handle;
  };

  using directory_chain = std::vector<std::shared_ptr<pinned_directory const>>;
  using directory_chain_ptr = std::shared_ptr<directory_chain const>;

  struct parent_handles {
    directory_chain_ptr cached;
    std::vector<native_handle> uncached;
  };

  HANDLE parent_handle(parent_handles const& parents) const {
    if (parents.cached && !parents.cached->empty()) {
      return parents.cached->back()->handle.get();
    }

    if (!parents.uncached.empty()) {
      return parents.uncached.back().get();
    }

    return root_handles_.back().get();
  }

  static constexpr size_t kMaxCachedPaths{1024};
  static constexpr size_t kMaxCachedDirectoryRefs{8192};

  void cache_directory_chain(fs::path const& path,
                             directory_chain_ptr const& chain) {
    std::lock_guard lock(directory_cache_mx_);

    // Another worker may have populated the cache while we were opening
    // directories. Do not replace its chain or count its references twice.
    if (!cache_enabled_ || chain->size() > kMaxCachedDirectoryRefs ||
        directory_cache_.find(path.native()) != directory_cache_.end()) {
      return;
    }

    while (!directory_cache_.empty() &&
           (directory_cache_.size() >= kMaxCachedPaths ||
            cached_directory_refs_ > kMaxCachedDirectoryRefs - chain->size())) {
      auto it = std::prev(directory_cache_.end());
      cached_directory_refs_ -= it->second->size();
      directory_cache_.erase(it);
    }

    directory_cache_.set(path.native(), chain);
    cached_directory_refs_ += chain->size();
  }

  void clear_directory_cache_locked() noexcept {
    directory_cache_.clear();
    cached_directory_refs_ = 0;
  }

  parent_handles
  open_parents(fs::path const& path, bool validate_ancestors = false) {
    auto const parent_path = path.parent_path();
    if (parent_path.empty()) {
      return {};
    }

    std::vector<fs::path> missing;
    directory_chain_ptr chain;

    {
      std::unique_lock lock(directory_cache_mx_);

      if (!cache_enabled_) {
        lock.unlock();
        return {{}, open_parents_uncached(path)};
      }

      for (auto dir = parent_path; !dir.empty(); dir = dir.parent_path()) {
        auto const it = directory_cache_.find(dir.native());

        if (it != directory_cache_.end()) {
          chain = it->second;
          break;
        }

        missing.push_back(dir);
      }
    }

    if (chain) {
      if (validate_ancestors) {
        for (auto const& dir : *chain) {
          validate_directory(dir->handle, dir->path);
        }
      } else {
        auto const& dir = chain->back();
        validate_directory(dir->handle, dir->path);
      }
    }

    if (missing.empty()) {
      return {std::move(chain), {}};
    }

    // Build the missing suffix without holding the cache lock.
    directory_chain dirs;
    dirs.reserve((chain ? chain->size() : 0) + missing.size());
    if (chain) {
      dirs.insert(dirs.end(), chain->begin(), chain->end());
    }

    for (auto const& dir : std::views::reverse(missing)) {
      auto full = root_ / dir;
      auto const parent =
          dirs.empty() ? root_handles_.back().get() : dirs.back()->handle.get();
      auto handle = try_pin_directory(parent, full);

      if (!handle) {
        // Preserve the existing access requirements on directories which
        // cannot be pinned.
        LOG_DEBUG << "directory cache disabled: cannot pin "
                  << path_to_utf8_string_sanitized(full);
        {
          std::lock_guard lock(directory_cache_mx_);
          cache_enabled_ = false;
          clear_directory_cache_locked();
        }
        return {{}, open_parents_uncached(path)};
      }

      dirs.push_back(std::make_shared<pinned_directory const>(
          pinned_directory{std::move(full), std::move(*handle)}));
    }

    chain = std::make_shared<directory_chain const>(std::move(dirs));
    cache_directory_chain(parent_path, chain);
    return {std::move(chain), {}};
  }

  static DWORD try_entry_attributes(HANDLE parent, fs::path const& path) {
    if (!parent) {
      return ::GetFileAttributesW(extended_path(path).c_str());
    }

    HANDLE handle{INVALID_HANDLE_VALUE};

    if (try_open_existing(parent, path, FILE_READ_ATTRIBUTES,
                          FILE_SHARE_READ | FILE_SHARE_WRITE |
                              FILE_SHARE_DELETE,
                          handle) == ERROR_SUCCESS) {
      native_handle entry(handle);
      return entry_attribute_info(entry, path).FileAttributes;
    }

    return INVALID_FILE_ATTRIBUTES;
  }

  static bool
  is_name_collision(HANDLE parent, fs::path const& path, DWORD err) {
    if (err == ERROR_FILE_EXISTS || err == ERROR_ALREADY_EXISTS) {
      return true;
    }

    // A conflicting directory, reparse point or read-only file can report
    // access denied rather than an explicit name collision. Check the leaf
    // attributes before attempting removal.
    if (err == ERROR_ACCESS_DENIED || err == ERROR_DIRECTORY) {
      auto const attrs = try_entry_attributes(parent, path);

      return attrs != INVALID_FILE_ATTRIBUTES &&
             (attrs & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT |
                       FILE_ATTRIBUTE_READONLY)) != 0;
    }

    return false;
  }

  template <typename Create>
  void create_entry(HANDLE parent, fs::path const& path, char const* operation,
                    Create&& create) {
    auto err = create();

    // Avoid an unnecessary removal attempt in a new directory.
    if (err != ERROR_SUCCESS) {
      // Retry transient sharing or access errors before inspecting the leaf.
      if (err == ERROR_SHARING_VIOLATION || err == ERROR_ACCESS_DENIED) {
        err = create();

        if (err == ERROR_SUCCESS) {
          return;
        }
      }

      if (!is_name_collision(parent, path, err)) {
        fail(operation, path, err);
      }

      remove_entry(parent, path);
      err = create();

      if (err != ERROR_SUCCESS) {
        fail(operation, path, err);
      }
    }
  }

  void remove_entry(HANDLE parent, fs::path const& path) {
    HANDLE handle{INVALID_HANDLE_VALUE};
    constexpr DWORD kShare =
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
    auto const open = [&] {
      return try_open_existing(parent, path, DELETE | FILE_READ_ATTRIBUTES,
                               kShare, handle);
    };

    auto err = open();

    if (err == ERROR_SHARING_VIOLATION) {
      // A cached directory handle can deny delete sharing. Only invalidate
      // the cache for a directory conflict, not for ordinary file removal.
      auto const attrs = try_entry_attributes(parent, path);
      if (attrs != INVALID_FILE_ATTRIBUTES &&
          (attrs & FILE_ATTRIBUTE_DIRECTORY)) {
        clear_directory_cache();
        err = open();
      }
    }

    if (err != ERROR_SUCCESS) {
      if (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND) {
        return;
      }

      fail("open entry for removal", path, err);
    }

    native_handle file(handle);

#ifdef FILE_DISPOSITION_FLAG_IGNORE_READONLY_ATTRIBUTE
    // Do not clear the read-only attribute of an existing inode: it may
    // have other hardlinks outside the extraction root.
    FILE_DISPOSITION_INFO_EX extended{};
    extended.Flags = FILE_DISPOSITION_FLAG_DELETE |
                     FILE_DISPOSITION_FLAG_IGNORE_READONLY_ATTRIBUTE |
                     FILE_DISPOSITION_FLAG_POSIX_SEMANTICS;

    // The SDK hides FileDispositionInfoEx when targeting older versions of
    // Windows.
    constexpr auto kFileDispositionInfoEx =
        static_cast<FILE_INFO_BY_HANDLE_CLASS>(21);

    if (::SetFileInformationByHandle(file.get(), kFileDispositionInfoEx,
                                     &extended, sizeof(extended))) {
      file.close(path);
      return;
    }

    // Some Windows versions/filesystems support the extended disposition
    // without POSIX semantics. Keep the existing read-only handling.
    extended.Flags = FILE_DISPOSITION_FLAG_DELETE |
                     FILE_DISPOSITION_FLAG_IGNORE_READONLY_ATTRIBUTE;
    if (::SetFileInformationByHandle(file.get(), kFileDispositionInfoEx,
                                     &extended, sizeof(extended))) {
      file.close(path);
      return;
    }
#endif

    FILE_DISPOSITION_INFO disposition{};
    disposition.DeleteFile = TRUE;

    if (!::SetFileInformationByHandle(file.get(), FileDispositionInfo,
                                      &disposition, sizeof(disposition))) {
      fail("remove entry", path);
    }

    file.close(path);
  }

  static void
  seek(native_handle const& file, fs::path const& path, file_off_t offset) {
    LARGE_INTEGER position{};
    position.QuadPart = offset;

    if (!::SetFilePointerEx(file.get(), position, nullptr, FILE_BEGIN)) {
      fail("SetFilePointerEx", path);
    }
  }

  void warn_metadata(char const* operation, fs::path const& path, DWORD err) {
    LOG_WARN << "cannot restore metadata (" << operation << ") of "
             << path_to_utf8_string_sanitized(path) << ": "
             << std::error_code(err, std::system_category()).message();
  }

  static std::optional<FILETIME> file_time(file_stat::timespec_type ts) {
    constexpr int64_t kEpochOffset = 11644473600;
    constexpr int64_t kTicksPerSec = 10000000;
    auto const fraction = ts.nsec / 100;

    if (ts.nsec >= 1000000000 || ts.sec < -kEpochOffset ||
        ts.sec >
            (std::numeric_limits<int64_t>::max() - fraction) / kTicksPerSec -
                kEpochOffset) {
      return std::nullopt;
    }

    auto const ticks = static_cast<uint64_t>(
        (ts.sec + kEpochOffset) * kTicksPerSec + fraction);

    return FILETIME{static_cast<DWORD>(ticks), static_cast<DWORD>(ticks >> 32)};
  }

  LOG_PROXY_DECL(debug_logger_policy);
  fs::path root_;
  std::vector<native_handle> root_handles_;
  std::mutex directory_cache_mx_;
  bool cache_enabled_{true};
  std::atomic<bool> warned_sparse_unsupported_{false};
  size_t cached_directory_refs_{0};
  dwarfs::internal::lru_cache<fs::path::string_type, directory_chain_ptr>
      directory_cache_{kMaxCachedPaths};
};

#endif

class native_disk_writer final : public filesystem_writer {
 public:
  native_disk_writer(logger& lgr, os_access const& os, fs::path const& output,
                     size_t num_data_writers)
      : LOG_PROXY_INIT(lgr)
      , os_{os}
      , ops_{std::in_place, lgr, output}
      , num_workers_{num_data_writers + 1} {
    if (num_workers_ == 0) {
      DWARFS_THROW(runtime_error, "invalid number of disk writers");
    }
  }

  ~native_disk_writer() override { abort(); }

  filesystem_writer_capabilities
  begin(file_data_source& source, filesystem_extractor_options const& opts,
        progress_callback progress) override {
    DWARFS_CHECK(ops_, "disk writer not available");
    DWARFS_CHECK(!source_, "extraction already active");

    source_ = &source;
    progress_ = std::move(progress);
    hardlinks_ = !opts.disable_hardlinks;
    continue_on_error_ = opts.continue_on_error;
    soft_error_ = 0;
    hard_error_ = false;

    start_workers(1);

    return {.supports_hardlinks = hardlinks_,
#ifdef _WIN32
            .needs_symlink_target_type = true,
#endif
            .data_mode = file_data_mode::data_extents_only};
  }

  void submit(filesystem_entry input, hardlink_source aliases) override {
    DWARFS_CHECK(source_ && workers_, "no extraction active");
    check_worker_error();

    auto entry = make_disk_entry(std::move(input));
    DWARFS_CHECK(!entry.stat.is_directory(), "unexpected directory entry");
    DWARFS_CHECK(!aliases || hardlinks_, "unexpected hardlink aliases");

    // Initiate reads on the submitting thread, in source data order.
    prepared_file_data data;

    if (entry.stat.is_regular_file()) {
      auto const size = entry.stat.size();

      if (size < 0) {
        DWARFS_THROW(runtime_error, "invalid file size");
      }

      if (size > 0) {
        data = source_->prepare_file(entry.stat.ino(),
                                     file_data_mode::data_extents_only);
      }
    }

    check_worker_error();

    enqueue([this, entry = std::move(entry), data = std::move(data),
             aliases = std::move(aliases)]() mutable {
      log_entry(entry);
      bool const success = write_entry(entry, data);

      if (aliases) {
        // Release read leases before doing potentially many metadata-only
        // operations. No alias ever needs to wait for another worker.
        data = {};

        while (!hard_error_.load(std::memory_order_relaxed)) {
          auto path = aliases();

          if (!path) {
            break;
          }

          auto alias = make_disk_path(*path);

          if (success) {
            LOG_DEBUG << "extracting hardlink "
                      << path_to_utf8_string_sanitized(alias);
            ops_->create_hardlink(alias, entry.path);
          } else {
            LOG_WARN << "skipping hardlink to failed entry: "
                     << path_to_utf8_string_sanitized(alias);
            ++soft_error_;
          }
        }
      }
    });
  }

  void submit_directories(size_t count, directory_source source) override {
    DWARFS_CHECK(source_ && workers_, "no extraction active");
    DWARFS_CHECK(workers_->size() == 1 && !directory_source_,
                 "directory phase already submitted");

    directory_source_ = std::move(source);

    for (size_t i = 0; i < count; ++i) {
      check_worker_error();

      if (auto input = directory_source_(i)) {
        auto entry = make_disk_entry(std::move(*input));

        if (!entry.stat.is_directory()) {
          DWARFS_THROW(runtime_error, "expected directory entry");
        }

        enqueue([this, entry = std::move(entry), i] {
          log_entry(entry);
          ops_->create_directory(entry.path);
          // Only the single directory worker updates this watermark. Skipped
          // indices can be replayed as well, since selection is repeatable.
          directories_written_ = i + 1;
        });
      }
    }

    // Directory creation must remain in parent-before-child order. Only
    // start the full pool once the directory phase has completed.
    if (workers_->size() != num_workers_) {
      workers_->wait();
      check_worker_error();
      workers_.reset();
      start_workers(num_workers_);
    } else {
      check_worker_error();
    }
  }

  bool finish() override {
    DWARFS_CHECK(source_ && workers_, "no extraction active");

    workers_->wait();
    check_worker_error();
    workers_.reset();

    // Restore directory metadata in reverse creation order.
    while (directories_written_ > 0) {
      finish_next_directory();
    }

    auto const errors = soft_error_.load();
    auto const success = errors == 0;

    if (!success) {
      LOG_ERROR << "extraction finished with " << errors << " error(s)";
    }

    abort();

    return success;
  }

  void abort() noexcept override {
    // Stop processing new jobs and join the workers before releasing source
    // references or restoring directory metadata. Discarded jobs release
    // their read leases when the worker group drains the queue.
    hard_error_ = true;
    workers_.reset();

    if (ops_) {
      ops_->clear_directory_cache();
    }

    // Restore directory metadata on a best-effort basis.
    while (directories_written_ > 0) {
      try {
        finish_next_directory();
      } catch (...) {
        try {
          LOG_WARN << exception_str(std::current_exception());
        } catch (...) {
          // abort() must not throw
        }
      }
    }

    // Directory replay may have populated the cache again.
    if (ops_) {
      ops_->clear_directory_cache();
    }

    directory_source_ = {};
    worker_error_ = {};
    source_ = nullptr;
    progress_ = {};
  }

  void close() override {
    abort();
    ops_.reset();
  }

 private:
  static fs::path make_disk_path(std::string const& input) {
    validate_path(input);
    fs::path path(string_to_u8string(input));
#ifdef _WIN32
    if (!is_well_formed_utf16_path(path)) {
      invalid_path(input);
    }
    path.make_preferred();
#endif
    return path;
  }

  static disk_entry make_disk_entry(filesystem_entry input) {
    return {.path = make_disk_path(input.path),
            .stat = std::move(input.stat),
            .symlink_target = std::move(input.symlink_target),
            .symlink_target_style = input.symlink_target_style,
            .symlink_type = input.symlink_type};
  }

  void finish_next_directory() {
    // Decrement before doing any work, including materializing the entry,
    // so abort() can continue with the remaining directories on failure.
    if (auto input = directory_source_(--directories_written_)) {
      ops_->finish_directory(make_disk_entry(std::move(*input)));
    }
  }

  template <typename Job>
  void enqueue(Job job) {
    auto const accepted =
        workers_->add_job([this, job = std::move(job)]() mutable {
          if (hard_error_) {
            return;
          }

          try {
            job();
          } catch (...) {
            // Publish only the first fatal error, before setting the flag.
            std::lock_guard lock(worker_error_mx_);

            if (!hard_error_) {
              worker_error_ = std::current_exception();
              hard_error_ = true;
            }
          }
        });

    if (!accepted) {
      DWARFS_THROW(runtime_error, "disk writer queue stopped");
    }
  }

  void start_workers(size_t count) {
    workers_ = std::make_unique<basic_worker_group<>>(
        LOG_GET_LOGGER, os_, "diskwriter",
        worker_group_options{.num_workers = count, .max_queue_len = 1024});
  }

  void check_worker_error() const {
    if (hard_error_) {
      // The first failing worker publishes the exception before setting
      // hard_error_. Only the submitting thread checks it, and abort() joins
      // before clearing it.
      if (worker_error_) {
        std::rethrow_exception(worker_error_);
      }
      DWARFS_THROW(runtime_error, "extraction aborted");
    }
  }

  void log_entry(disk_entry const& entry) const {
    LOG_DEBUG << "extracting " << path_to_utf8_string_sanitized(entry.path)
              << " (" << entry.stat.size() << " bytes)";
  }

  bool write_entry(disk_entry const& entry, prepared_file_data& data) {
    switch (entry.stat.type()) {
    case posix_file_type::regular:
      return write_file(entry, data);

    case posix_file_type::symlink:
      ops_->create_symlink(entry);

      if (progress_) {
        progress_(entry.stat.size());
      }

      break;

    case posix_file_type::block:
    case posix_file_type::character:
    case posix_file_type::fifo:
    case posix_file_type::socket:
      ops_->create_special(entry);
      break;

    default:
      DWARFS_THROW(runtime_error, "unsupported entry type");
    }

    return true;
  }

  bool write_file(disk_entry const& entry, prepared_file_data& data) {
    auto const size = entry.stat.size();

    bool const sparse = std::ranges::any_of(data.extents, [](auto const& ext) {
      return ext.kind == extent_kind::hole;
    });
    auto file = ops_->create_file(entry.path, sparse, size);
    file_off_t current_offset{0};
    file_off_t written_size{0};

    if (data.contents) {
      for (;;) {
        if (hard_error_.load(std::memory_order_relaxed)) {
          // Cancel this file.
          file.close(entry.path);
          ops_->remove_file(entry.path);
          return false;
        }

        std::optional<file_data_block> block;

        try {
          block = data.contents->next();
        } catch (...) {
          if (!continue_on_error_) {
            throw;
          }

          LOG_WARN << exception_str(std::current_exception());
          ++soft_error_;
          file.close(entry.path);
          ops_->remove_file(entry.path);
          return false;
        }

        if (!block) {
          break;
        }

        if (block->offset < 0 || block->offset > size ||
            std::cmp_greater(block->bytes.size(), size - block->offset)) {
          DWARFS_THROW(runtime_error, "invalid file data range");
        }

        ops_->write_at(file, entry.path, *block, current_offset);

        if (!block->bytes.empty()) {
          current_offset =
              block->offset + static_cast<file_off_t>(block->bytes.size());
          written_size = std::max(written_size, current_offset);
        }

        if (progress_) {
          progress_(block->bytes.size());
        }
      }
    }

    ops_->finish_file_size(file, entry.path, size, written_size);
    ops_->set_file_metadata(file, entry);
    file.close(entry.path);

    return true;
  }

  LOG_PROXY_DECL(debug_logger_policy);
  os_access const& os_;
  std::optional<disk_write_ops> ops_;
  size_t const num_workers_;
  file_data_source* source_{nullptr};
  progress_callback progress_;
  bool hardlinks_{false};
  bool continue_on_error_{false};
  std::atomic<bool> hard_error_{false};
  std::mutex worker_error_mx_;
  std::exception_ptr worker_error_;
  std::atomic<size_t> soft_error_{0};
  directory_source directory_source_;
  size_t directories_written_{0};
  std::unique_ptr<basic_worker_group<>> workers_;
};

} // namespace

std::unique_ptr<detail::filesystem_writer>
make_native_disk_writer(logger& lgr, os_access const& os,
                        fs::path const& output, size_t num_data_writers) {
  return std::make_unique<native_disk_writer>(lgr, os, output,
                                              num_data_writers);
}

} // namespace dwarfs::utility::internal
