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
#include <string>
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

#if defined(DWARFS_HAVE_OPENAT2) ||                                            \
    (defined(__APPLE__) && defined(O_NOFOLLOW_ANY))
#define DWARFS_HAVE_OPEN_BENEATH
#endif
#endif

#include <dwarfs/logger.h>
#include <dwarfs/util.h>
#include <dwarfs/utility/detail/filesystem_writer.h>
#include <dwarfs/utility/filesystem_extractor.h>

#ifdef _WIN32
#include <dwarfs/internal/lru_cache.h>
#include <dwarfs/internal/synchronized.h>
#include <dwarfs/utility/internal/windows_file_ops.h>
#endif
#include <dwarfs/internal/file_handle.h>
#include <dwarfs/internal/worker_group.h>
#include <dwarfs/utility/internal/native_disk_writer.h>

namespace dwarfs::utility::internal {

namespace {

namespace fs = std::filesystem;
using namespace dwarfs::utility::detail;
using dwarfs::internal::basic_worker_group;
using dwarfs::internal::worker_group_options;

using disk_entry = basic_filesystem_entry<fs::path>;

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

// Translate POSIX components before constructing a Windows path. In particular,
// a backslash in an image name must never become a separator.
void sanitize_windows_path(std::string& path) {
  size_t start = 0;

  for (;;) {
    auto end = path.find('/', start);
    if (end == std::string::npos) {
      end = path.size();
    }

    auto component = std::string_view(path).substr(start, end - start);

    if (!component.empty() && component != "." && component != "..") {
      for (size_t i = start; i < end; ++i) {
        auto& c = path[i];
        if (std::string_view(R"(\<>:"|?*)").contains(c) ||
            static_cast<unsigned char>(c) < 32) {
          c = '_';
        }
      }

      for (auto i = end;
           i > start && (path[i - 1] == '.' || path[i - 1] == ' '); --i) {
        path[i - 1] = '_';
      }

      if (is_reserved_windows_name(component)) {
        path.insert(start, 1, '_');
        ++end;
      }
    }

    if (end == path.size()) {
      break;
    }

    start = end + 1;
  }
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

using native_handle = dwarfs::internal::file_descriptor;

void close_file(native_handle& file, fs::path const& path) {
  if (!file.close()) {
    fail("close", path);
  }
}

// Own a nested directory descriptor, or borrow the extraction root.
class parent_handle {
 public:
  explicit parent_handle(int fd)
      : fd_{fd} {}

  explicit parent_handle(native_handle dir)
      : dir_{std::move(dir)}
      , fd_{dir_.get()} {}

  int get() const { return fd_; }

 private:
  native_handle dir_;
  int fd_;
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
    supports_path_handles_ = probe_path_handles();
#endif
  }

  void set_metadata_options(bool same_owner, bool same_permissions) {
    same_owner_ = same_owner;
    // Snapshot the umask once, before starting the writer threads.
    permission_mask_ = 07777;
    if (!same_permissions) {
      permission_mask_ = 0777 & ~static_cast<mode_t>(get_current_umask());
    }
  }

  void clear_directory_cache() noexcept {}

  void create_directory(fs::path const& path) {
    auto parent = open_parent(path);
    auto const parent_fd = parent.get();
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
    bool collision = false;
    native_handle file;

#ifdef DWARFS_HAVE_OPEN_BENEATH
    if (can_open_beneath() && path.has_parent_path()) {
      auto const fd = open_beneath(path, flags, 0600);

      if (fd >= 0) {
        file.reset(fd);
        return file;
      }

      auto const err = errno;
      collision = err == EEXIST;

      // On collision, resolve the parent securely before replacing the leaf.
      // O_NOFOLLOW_ANY may reject a leaf symlink with ELOOP, so let the
      // parent-relative path distinguish it from a symlink in a parent.
      auto fallback = can_fallback_from_open_beneath(err);

#if defined(__APPLE__) && defined(O_NOFOLLOW_ANY)
      fallback = fallback || err == ELOOP;
#endif

      if (!collision && !fallback) {
        fail("open file", path, err);
      }
    }
#endif

    auto parent = open_parent(path);
    auto const parent_fd = parent.get();
    auto const name = path.filename();

    auto create = [&] {
      return ::openat(parent_fd, name.c_str(), flags, 0600);
    };

    auto const fd = try_create_entry(parent_fd, path, create, collision);
    if (fd < 0) {
      fail("openat", path);
    }

    file.reset(fd);
#if defined(__linux__) && defined(DWARFS_LEGACY_LINUX_KERNEL)
    ensure_cloexec(file, path);
#endif
    return file;
  }

  void resize_file(native_handle const& file, fs::path const& path,
                   file_stat::off_type size) {
    if (::ftruncate(file.get(), static_cast<off_t>(size)) != 0) {
      fail("ftruncate", path);
    }
  }

  void write_at(native_handle const& file, fs::path const& path,
                file_data_block block) {
    while (!block.bytes.empty()) {
      auto const count =
          std::min(block.bytes.size(),
                   static_cast<size_t>(std::numeric_limits<ssize_t>::max()));
      auto const written = ::pwrite(file.get(), block.bytes.data(), count,
                                    static_cast<off_t>(block.offset));

      if (written < 0) {
        if (errno == EINTR) {
          continue;
        }
        fail("pwrite", path);
      }

      if (written == 0) {
        fail("short write", path, EIO);
      }

      block.offset += written;
      block.bytes = block.bytes.subspan(written);
    }
  }

  std::error_code
  create_hardlink(fs::path const& path, disk_entry const& target,
                  native_handle const& file) {
    auto parent = open_parent(path);
    auto target_parent = open_parent(target.path);
    auto const name = path.filename();
    auto const target_name = target.path.filename();

    struct ::stat primary{};
    if (file.valid() && ::fstat(file.get(), &primary) != 0) {
      fail("fstat", target.path);
    }

    auto const matches_primary =
        [&](int fd, fs::path const& leaf) -> std::optional<bool> {
      struct ::stat st;
      if (::fstatat(fd, leaf.c_str(), &st, AT_SYMLINK_NOFOLLOW) != 0) {
        if (errno == ENOENT) {
          return std::nullopt;
        }
        fail("fstatat", leaf);
      }
      return st.st_dev == primary.st_dev && st.st_ino == primary.st_ino;
    };

    auto const rv = try_create_entry(parent.get(), path, [&] {
      // A concurrent extraction may have replaced the primary name.
      if (file.valid() &&
          !matches_primary(target_parent.get(), target_name).value_or(false)) {
        errno = ESTALE;
        return -1;
      }

      auto const result = ::linkat(target_parent.get(), target_name.c_str(),
                                   parent.get(), name.c_str(), 0);

      // On a case-insensitive filesystem the alias may already name the
      // primary inode. Do not unlink it to retry the operation.
      if (result < 0 && errno == EEXIST) {
        // For non-regular entries, resolve the source inode only on collision.
        if (!file.valid() && ::fstatat(target_parent.get(), target_name.c_str(),
                                       &primary, AT_SYMLINK_NOFOLLOW) != 0) {
          fail("fstatat", target.path);
        }

        if (matches_primary(parent.get(), name).value_or(false)) {
          return 0;
        }
        errno = EEXIST;
      }

      return result;
    });

    if (rv < 0) {
      auto const err = errno;
      if (err == EMLINK || err == EXDEV || err == ESTALE ||
          (file.valid() && err == ENOENT)) {
        return {err, std::generic_category()};
      }
      return entry_creation_error("linkat", path, err);
    }

    // linkat() still resolves the source by name. Detect replacement between
    // the identity check and the link operation rather than silently linking
    // to the wrong file.
    if (file.valid()) {
      auto const matches = matches_primary(parent.get(), name);
      if (!matches.value_or(false)) {
        // If the alias is already gone, do not attempt to remove it again.
        if (matches && ::unlinkat(parent.get(), name.c_str(), 0) != 0 &&
            errno != ENOENT) {
          fail("unlink incorrect hardlink", path);
        }
        return {ESTALE, std::generic_category()};
      }
    }

    return {};
  }

  std::error_code create_symlink(disk_entry const& entry) {
    auto parent = open_parent(entry.path);
    auto const name = entry.path.filename();
    auto const& target = entry.symlink_target.value();

    if (target.contains('\0')) {
      fail("invalid symlink target", entry.path, EINVAL);
    }

    auto const rv = try_create_entry(parent.get(), entry.path, [&] {
      return ::symlinkat(target.c_str(), parent.get(), name.c_str());
    });

    if (rv < 0) {
      return entry_creation_error("symlinkat", entry.path, errno);
    }

    set_path_metadata(parent.get(), entry);
    return {};
  }

  std::error_code create_special(disk_entry const& entry) {
    auto parent = open_parent(entry.path);
    auto const name = entry.path.filename();
    auto const type = entry.stat.type();
    auto const mode = entry.stat.mode() & 0777;
    dev_t device{0};

    if (entry.stat.is_device()) {
      std::error_code ec;
      auto const native = entry.stat.rdev_device().native(ec);

      if (ec) {
        throw fs::filesystem_error("invalid device number", entry.path, ec);
      }

      device = static_cast<dev_t>(native);
    }

    auto const rv = try_create_entry(parent.get(), entry.path, [&] {
#ifdef __APPLE__
      // The *at variants were only introduced in macOS 13.
      // That's fine, we never supported anything older anyway.
      if (__builtin_available(macOS 13.0, *)) {
#endif
        if (type == posix_file_type::fifo) {
          return ::mkfifoat(parent.get(), name.c_str(), mode);
        }

        return ::mknodat(parent.get(), name.c_str(), type | mode, device);
#ifdef __APPLE__
      } else {
        errno = ENOTSUP;
        return -1;
      }
#endif
    });

    if (rv < 0) {
      return entry_creation_error("create special file", entry.path, errno);
    }

    set_path_metadata(parent.get(), entry);
    return {};
  }

  void set_file_metadata(native_handle const& file, disk_entry const& entry) {
    auto const& stat = entry.stat;
    auto mode = stat.mode() & permission_mask_;

    if (same_owner_ && ::fchown(file.get(), stat.uid(), stat.gid()) != 0) {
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
      auto const err = errno;
#if defined(__linux__) && defined(DWARFS_LEGACY_LINUX_KERNEL)
      // Old kernels reject the null pathname used by musl's futimesat fallback.
      // Retry using the open descriptor.
      if (err == EFAULT || err == ENOSYS) {
        auto const path = "/proc/self/fd/" + std::to_string(file.get());
        if (::utimensat(AT_FDCWD, path.c_str(), times->data(), 0) != 0) {
          warn_metadata("utimensat", entry.path, errno);
        }
        return;
      }
#endif
      warn_metadata("futimens", entry.path, err);
    }
  }

  void finish_directory(disk_entry const& entry) {
#ifdef DWARFS_HAVE_OPEN_BENEATH
    if (can_open_beneath() && entry.path.has_parent_path()) {
      auto const fd = open_beneath(entry.path, O_RDONLY | O_DIRECTORY |
                                                   O_NOFOLLOW | O_CLOEXEC);

      if (fd >= 0) {
        set_file_metadata(native_handle(fd), entry);
        return;
      }

      if (!can_fallback_from_open_beneath(errno)) {
        fail("open directory", entry.path);
      }
    }
#endif

    auto parent = open_parent(entry.path);
    auto dir = open_directory(parent.get(), entry.path.filename());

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

  bool probe_path_handles() const {
#ifdef O_PATH
    // O_PATH was introduced in Linux 2.6.39. Test the returned descriptor,
    // since older kernels can silently ignore the flag.
    auto const fd =
        ::openat(root_.get(), ".", O_PATH | O_DIRECTORY | O_CLOEXEC);

    if (fd >= 0) {
      native_handle handle(fd);
      ensure_cloexec(handle, ".");
      auto const flags = ::fcntl(fd, F_GETFL);
      return flags >= 0 && (flags & O_PATH) != 0;
    }
#endif
    return false;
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
    if (!supports_path_handles_) {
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

#ifdef DWARFS_HAVE_OPEN_BENEATH
  bool can_open_beneath() const {
#ifdef DWARFS_HAVE_OPENAT2
    return use_openat2_;
#else
    // Older Darwin kernels may ignore an unknown flag.
    if (__builtin_available(macOS 11.0, *)) {
      return true;
    }
    return false;
#endif
  }

  int open_beneath(fs::path const& path, int flags, mode_t mode = 0) {
#ifdef DWARFS_HAVE_OPENAT2
    if (!use_openat2_) {
      errno = ENOSYS;
      return -1;
    }

    if (flags & O_CREAT) {
      flags |= O_LARGEFILE;
    }

    struct ::open_how const how{.flags = static_cast<uint64_t>(flags),
                                .mode = mode,
                                .resolve =
                                    RESOLVE_BENEATH | RESOLVE_NO_SYMLINKS};
    // NOLINTBEGIN(cppcoreguidelines-pro-type-vararg)
    auto const fd =
        ::syscall(SYS_openat2, root_.get(), path.c_str(), &how, sizeof(how));
    // NOLINTEND(cppcoreguidelines-pro-type-vararg)

    if (fd < 0 && (errno == ENOSYS || errno == EPERM)) {
      use_openat2_ = false;
    }

    return static_cast<int>(fd);
#else
    // Darwin rejects O_NOFOLLOW and O_NOFOLLOW_ANY used together.
    return ::openat(root_.get(), path.c_str(),
                    (flags & ~O_NOFOLLOW) | O_NOFOLLOW_ANY, mode);
#endif
  }

  static bool can_fallback_from_open_beneath(int err) {
    // Older kernels, emulators and syscall filters may not support openat2.
    // A component-wise walk also supports paths longer than PATH_MAX.
    return err == ENOSYS || err == EPERM || err == ENAMETOOLONG;
  }
#endif

  parent_handle open_parent(fs::path const& path) {
    auto const parent = path.parent_path();

    if (parent.empty()) {
      return parent_handle(root_.get());
    }

#ifdef DWARFS_HAVE_OPEN_BENEATH
    // Resolve nested parents in a single syscall without following symlinks.
    if (can_open_beneath() && std::next(parent.begin()) != parent.end()) {
      auto const fd =
          open_beneath(parent, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);

      if (fd >= 0) {
        return parent_handle(native_handle(fd));
      }

      if (!can_fallback_from_open_beneath(errno)) {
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

    return parent_handle(std::move(dir));
  }

  template <typename Create>
  static int try_create_entry(int parent, fs::path const& path,
                              Create const& create, bool collision = false) {
    // Avoid an unnecessary unlink when extracting into a new directory.
    // Exclusive creation never truncates an existing file or follows a link.
    auto rv = collision ? -1 : create();

    if (collision || (rv < 0 && errno == EEXIST)) {
      remove_entry(parent, path);
      rv = create();
    }

    return rv;
  }

  // Only creation failures for links or special files are recoverable.
  // Parent resolution and removal of conflicting entries still throw.
  static std::error_code
  entry_creation_error(char const* operation, fs::path const& path, int err) {
    switch (err) {
    case EPERM:
    case ENOTSUP:
#if EOPNOTSUPP != ENOTSUP
    case EOPNOTSUPP:
#endif
    case ENOSYS:
    case ENAMETOOLONG:
      return {err, std::generic_category()};
    default:
      fail(operation, path, err);
    }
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

  void restore_special_mode(int parent, fs::path const& name,
                            fs::path const& path, mode_t mode) {
    // The creation mode may have been filtered by umask or a default ACL.
    // Check after restoring ownership, which can also change mode bits.
    struct ::stat st;
    if (::fstatat(parent, name.c_str(), &st, AT_SYMLINK_NOFOLLOW) == 0 &&
        (st.st_mode & 07777) == mode) {
      return;
    }

#if defined(__linux__) && defined(DWARFS_LEGACY_LINUX_KERNEL)
    if (!supports_path_handles_) {
      if (!warned_special_mode_.exchange(true, std::memory_order_relaxed)) {
        LOG_WARN << "cannot safely restore special file modes without O_PATH";
      }
      return;
    }
#endif

    if (::fchmodat(parent, name.c_str(), mode, AT_SYMLINK_NOFOLLOW) != 0) {
      auto const err = errno;

      if (err == ENOTSUP || err == ENOSYS) {
        if (!warned_special_mode_.exchange(true, std::memory_order_relaxed)) {
          warn_metadata("fchmodat", path, err);
        }
      } else {
        warn_metadata("fchmodat", path, err);
      }
    }
  }

  void set_path_metadata(int parent, disk_entry const& entry) {
    auto const name = entry.path.filename();
    auto const& stat = entry.stat;
    auto mode = stat.mode() & permission_mask_;

    if (same_owner_ && ::fchownat(parent, name.c_str(), stat.uid(), stat.gid(),
                                  AT_SYMLINK_NOFOLLOW) != 0) {
      warn_owner(entry.path, errno);
      mode &= ~(S_ISUID | S_ISGID);
    }

    if (!stat.is_symlink()) {
      restore_special_mode(parent, name, entry.path, mode);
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
  bool supports_path_handles_{false};
  std::atomic<bool> use_path_timestamps_{true};
#endif
  bool same_owner_{true};
  mode_t permission_mask_{07777};
  std::atomic<bool> warned_special_mode_{false};
};

#else

[[noreturn]] void fail(char const* operation, fs::path const& path,
                       DWORD err = ::GetLastError()) {
  throw fs::filesystem_error(operation, path,
                             std::error_code(err, std::system_category()));
}

using native_handle = dwarfs::internal::file_handle;

void close_file(native_handle& file, fs::path const& path) {
  if (!file.close()) {
    fail("CloseHandle", path);
  }
}

class disk_write_ops {
 public:
  disk_write_ops(logger& lgr, fs::path const& output)
      : LOG_PROXY_INIT(lgr) {
    root_ = open_root(output);
  }

  void clear_directory_cache() noexcept {
    directory_cache_.with_lock([](auto& cache) {
      if (cache) {
        cache->clear();
      }
    });
  }

  void create_directory(fs::path const& path) {
    auto const parent_dir = open_parent(path);
    auto const parent = parent_handle(parent_dir);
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

    auto const parent_dir = open_parent(path);
    auto const parent = parent_handle(parent_dir);
    HANDLE handle{INVALID_HANDLE_VALUE};

    auto const err = try_create_entry(parent, path, [&] {
      return windows_file_ops::try_open_relative(
          parent, path, GENERIC_WRITE | FILE_READ_ATTRIBUTES, FILE_SHARE_READ,
          windows_file_ops::open_mode::create_file, handle);
    });

    if (err != ERROR_SUCCESS) {
      fail("NtCreateFile", path, err);
    }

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

  void resize_file(native_handle const& file, fs::path const& path,
                   file_stat::off_type size) {
    FILE_END_OF_FILE_INFO eof{};
    eof.EndOfFile.QuadPart = size;

    if (!::SetFileInformationByHandle(file.get(), FileEndOfFileInfo, &eof,
                                      sizeof(eof))) {
      fail("SetFileInformationByHandle(FileEndOfFileInfo)", path);
    }
  }

  void write_at(native_handle const& file, fs::path const& path,
                file_data_block block) {
    while (!block.bytes.empty()) {
      auto const count = static_cast<DWORD>(
          std::min(block.bytes.size(),
                   static_cast<size_t>(std::numeric_limits<DWORD>::max())));
      DWORD written{0};
      OVERLAPPED overlapped{};
      auto const offset = static_cast<uint64_t>(block.offset);
      overlapped.Offset = static_cast<DWORD>(offset);
      overlapped.OffsetHigh = static_cast<DWORD>(offset >> 32);

      // The handle is synchronous; OVERLAPPED only specifies the offset.
      if (!::WriteFile(file.get(), block.bytes.data(), count, &written,
                       &overlapped)) {
        fail("WriteFile", path);
      }

      if (written == 0) {
        fail("short write", path, ERROR_WRITE_FAULT);
      }

      block.offset += written;
      block.bytes = block.bytes.subspan(written);
    }
  }

  std::error_code
  create_hardlink(fs::path const& path, disk_entry const& target,
                  native_handle const& file) {
    // Windows cannot hardlink a directory, even when it is a symlink.
    if (target.stat.is_symlink() &&
        target.symlink_type == symlink_target_type::directory) {
      return {ERROR_NOT_SUPPORTED, std::system_category()};
    }

    auto const parent_dir = open_parent(path);
    auto const parent = parent_handle(parent_dir);

    // For regular files, link directly from the still-open write handle.
    // Only non-regular entries need a pathname-based source open.
    native_handle opened;

    if (!file.valid()) {
      auto const target_dir = open_parent(target.path);
      opened = open_existing(parent_handle(target_dir), target.path,
                             FILE_READ_ATTRIBUTES,
                             FILE_SHARE_READ | FILE_SHARE_WRITE);
    }

    auto const source = file.valid() ? file.get() : opened.get();

    auto const err = try_create_entry(parent, path, [&] {
      auto const result =
          windows_file_ops::try_create_hardlink(source, parent, path);
      if ((result == ERROR_FILE_EXISTS || result == ERROR_ALREADY_EXISTS ||
           result == ERROR_SHARING_VIOLATION ||
           result == ERROR_ACCESS_DENIED) &&
          same_file(source, parent, path)) {
        return DWORD{ERROR_SUCCESS};
      }

      return result;
    });

    if (err == ERROR_SUCCESS) {
      return {};
    }

    if (is_unsupported(err) || err == ERROR_TOO_MANY_LINKS ||
        err == ERROR_NOT_SAME_DEVICE) {
      return {static_cast<int>(err), std::system_category()};
    }

    fail("NtSetInformationFile(FileLinkInformation)", path, err);
  }

  std::error_code create_symlink(disk_entry const& entry) {
    auto target = entry.symlink_target.value();

    if (target.contains('\0')) {
      fail("invalid symlink target", entry.path, ERROR_INVALID_PARAMETER);
    }

    if (entry.symlink_target_style == reader::path_style::posix) {
      if (target.starts_with("//")) {
        // A POSIX double-slash target would be interpreted as a UNC path.
        return {ERROR_BAD_PATHNAME, std::system_category()};
      }

      sanitize_windows_path(target);

      if (target != *entry.symlink_target) {
        LOG_WARN << "translated symlink target of "
                 << path_to_utf8_string_sanitized(entry.path) << " to "
                 << target;
      }
    }

    auto linkpath = fs::path(string_to_u8string(target));

    if (!is_well_formed_utf16_path(linkpath)) {
      fail("invalid symlink target", entry.path, ERROR_INVALID_PARAMETER);
    }

    linkpath.make_preferred();

    auto const parent_dir = open_parent(entry.path);
    auto const parent = parent_handle(parent_dir);
    auto const mode = entry.symlink_type == symlink_target_type::directory
                          ? windows_file_ops::open_mode::create_directory
                          : windows_file_ops::open_mode::create_file;
    HANDLE handle{INVALID_HANDLE_VALUE};

    windows_file_ops::scoped_symlink_privilege privilege;

    auto const create_err = try_create_entry(parent, entry.path, [&] {
      return windows_file_ops::try_open_relative(
          parent, entry.path, FILE_WRITE_ATTRIBUTES | DELETE, 0, mode, handle);
    });

    if (create_err != ERROR_SUCCESS) {
      if (is_unsupported(create_err) ||
          create_err == ERROR_FILENAME_EXCED_RANGE) {
        return {static_cast<int>(create_err), std::system_category()};
      }
      fail("NtCreateFile(symlink)", entry.path, create_err);
    }

    native_handle file(handle);

    auto discard_placeholder = [&] {
      // Remove only the placeholder we opened exclusively, never another
      // entry that happens to have the same name.
      FILE_DISPOSITION_INFO disposition{};
      disposition.DeleteFile = TRUE;
      if (!::SetFileInformationByHandle(file.get(), FileDispositionInfo,
                                        &disposition, sizeof(disposition))) {
        LOG_WARN << "cannot remove failed symlink placeholder: "
                 << path_to_utf8_string_sanitized(entry.path);
      }
    };

    DWORD err;
    try {
      err = windows_file_ops::try_set_symlink(file.get(), linkpath);
    } catch (...) {
      discard_placeholder();
      throw;
    }

    if (err != ERROR_SUCCESS) {
      discard_placeholder();

      if (is_unsupported(err) || err == ERROR_PRIVILEGE_NOT_HELD ||
          err == ERROR_FILENAME_EXCED_RANGE) {
        return {static_cast<int>(err), std::system_category()};
      }

      fail("FSCTL_SET_REPARSE_POINT", entry.path, err);
    }

    set_file_metadata(file, entry);
    return {};
  }

  std::error_code create_special(disk_entry const&) {
    return {ERROR_NOT_SUPPORTED, std::system_category()};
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
    auto const parent_dir = open_parent(entry.path);
    auto dir = open_directory(parent_handle(parent_dir), entry.path,
                              FILE_WRITE_ATTRIBUTES);

    set_file_metadata(dir, entry);
  }

  void remove_file(fs::path const& path) {
    auto const parent_dir = open_parent(path);
    remove_entry(parent_handle(parent_dir), path);
  }

 private:
  native_handle open_root(fs::path const& output) {
    auto const path = output.empty() ? fs::path{"."} : output;
    HANDLE handle{INVALID_HANDLE_VALUE};
    bool pinned{false};

    // The user chose the extraction root. Follow its path normally, but
    // keep the resulting directory open and resolve image paths relative to it.
    if (auto const err = windows_file_ops::try_open_root(path, handle, pinned);
        err != ERROR_SUCCESS) {
      fail("open extraction root", path, err);
    }

    native_handle root(handle);
    if (pinned) {
      directory_cache_.lock()->emplace(kMaxCachedPaths);
    } else {
      LOG_DEBUG << "directory cache disabled: cannot pin "
                << path_to_utf8_string_sanitized(path);
    }
    return root;
  }

  static DWORD try_open_existing(HANDLE parent, fs::path const& path,
                                 DWORD access, DWORD share, HANDLE& handle) {
    return windows_file_ops::try_open_relative(
        parent, path, access, share, windows_file_ops::open_mode::existing,
        handle);
  }

  static native_handle open_existing(HANDLE parent, fs::path const& path,
                                     DWORD access, DWORD share) {
    HANDLE handle{INVALID_HANDLE_VALUE};

    if (auto const err = try_open_existing(parent, path, access, share, handle);
        err != ERROR_SUCCESS) {
      fail("NtCreateFile", path, err);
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

  using directory_ptr = std::shared_ptr<native_handle const>;

  HANDLE parent_handle(directory_ptr const& parent) const {
    return parent ? parent->get() : root_.get();
  }

  directory_ptr open_parent_uncached(fs::path const& parent_path) const {
    auto parents = std::make_shared<std::vector<native_handle>>();
    fs::path dir;

    for (auto const& component : parent_path) {
      dir /= component;
      auto const parent =
          parents->empty() ? root_.get() : parents->back().get();
      parents->push_back(open_directory(parent, dir));
    }

    return directory_ptr(parents, &parents->back());
  }

  static constexpr size_t kMaxCachedPaths{1024};

  directory_ptr open_parent(fs::path const& path) {
    auto const parent_path = path.parent_path();
    if (parent_path.empty()) {
      return {};
    }

    std::vector<fs::path> missing;
    directory_ptr cached;
    auto dir = parent_path;

    auto const cache_enabled = directory_cache_.with_lock([&](auto& cache) {
      if (!cache) {
        return false;
      }

      for (; !dir.empty(); dir = dir.parent_path()) {
        auto const it = cache->find(dir.native());

        if (it != cache->end()) {
          cached = it->second;
          break;
        }

        missing.push_back(dir);
      }

      return true;
    });

    if (!cache_enabled) {
      return open_parent_uncached(parent_path);
    }

    if (cached) {
      validate_directory(*cached, dir);
    }

    if (missing.empty()) {
      return cached;
    }

    // A pinned directory denies delete sharing, and Windows refuses to
    // rename a directory containing open descendants. Keep the current
    // handle until its child is pinned. Open the missing suffix without
    // holding the cache lock.
    std::optional<native_handle> opened;

    for (auto const& component : std::views::reverse(missing)) {
      auto const parent = opened ? opened->get() : parent_handle(cached);
      auto handle = try_pin_directory(parent, component);

      if (!handle) {
        LOG_DEBUG << "directory cache disabled: cannot pin "
                  << path_to_utf8_string_sanitized(component);
        directory_cache_.lock()->reset();
        return open_parent_uncached(parent_path);
      }

      opened.emplace(std::move(*handle));
    }

    auto result = std::make_shared<native_handle const>(std::move(*opened));
    directory_cache_.with_lock([&](auto& cache) {
      // Another worker may have populated the cache while we were opening
      // directories. Keep its entry and let the LRU enforce the handle limit.
      if (cache && cache->find(parent_path.native()) == cache->end()) {
        cache->set(parent_path.native(), result);
      }
    });
    return result;
  }

  static bool same_file(HANDLE source, HANDLE parent, fs::path const& path) {
    HANDLE handle{INVALID_HANDLE_VALUE};

    if (try_open_existing(parent, path, FILE_READ_ATTRIBUTES,
                          FILE_SHARE_READ | FILE_SHARE_WRITE |
                              FILE_SHARE_DELETE,
                          handle) != ERROR_SUCCESS) {
      return false;
    }

    native_handle entry(handle);
    BY_HANDLE_FILE_INFORMATION a{}, b{};

    return ::GetFileInformationByHandle(source, &a) &&
           ::GetFileInformationByHandle(entry.get(), &b) &&
           (a.nFileIndexHigh || a.nFileIndexLow) &&
           a.dwVolumeSerialNumber == b.dwVolumeSerialNumber &&
           a.nFileIndexHigh == b.nFileIndexHigh &&
           a.nFileIndexLow == b.nFileIndexLow;
  }

  static DWORD try_entry_attributes(HANDLE parent, fs::path const& path) {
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

  static bool is_unsupported(DWORD err) {
    return err == ERROR_NOT_SUPPORTED || err == ERROR_INVALID_FUNCTION ||
           err == ERROR_CALL_NOT_IMPLEMENTED;
  }

  template <typename Create>
  DWORD
  try_create_entry(HANDLE parent, fs::path const& path, Create const& create) {
    auto err = create();

    // Retry transient sharing or access errors before inspecting the leaf.
    if (err == ERROR_SHARING_VIOLATION || err == ERROR_ACCESS_DENIED) {
      err = create();
    }

    // Avoid an unnecessary removal attempt in a new directory.
    if (is_name_collision(parent, path, err)) {
      remove_entry(parent, path);
      err = create();
    }

    return err;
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

      if (err == ERROR_SHARING_VIOLATION) {
        fail("cannot replace conflicting entry (sharing violation)", path, err);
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
      close_file(file, path);
      return;
    }

    // Some Windows versions/filesystems support the extended disposition
    // without POSIX semantics. Keep the existing read-only handling.
    extended.Flags = FILE_DISPOSITION_FLAG_DELETE |
                     FILE_DISPOSITION_FLAG_IGNORE_READONLY_ATTRIBUTE;
    if (::SetFileInformationByHandle(file.get(), kFileDispositionInfoEx,
                                     &extended, sizeof(extended))) {
      close_file(file, path);
      return;
    }
#endif

    FILE_DISPOSITION_INFO disposition{};
    disposition.DeleteFile = TRUE;

    if (!::SetFileInformationByHandle(file.get(), FileDispositionInfo,
                                      &disposition, sizeof(disposition))) {
      fail("remove entry", path);
    }

    close_file(file, path);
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
  native_handle root_;
  std::atomic<bool> warned_sparse_unsupported_{false};
  // A disengaged cache stays disabled for the lifetime of the writer.
  dwarfs::internal::synchronized<std::optional<
      dwarfs::internal::lru_cache<fs::path::string_type, directory_ptr>>>
      directory_cache_;
};

#endif

class native_disk_writer final : public filesystem_writer {
 public:
  native_disk_writer(logger& lgr, os_access const& os, fs::path const& output,
                     size_t num_writers)
      : LOG_PROXY_INIT(lgr)
      , os_{os}
      , ops_{std::in_place, lgr, output}
      , num_workers_{std::max(num_writers, size_t{1})} {
    if (num_writers == 0) {
      LOG_WARN << "disk writer count of 0 is deprecated; using 1 instead";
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

#ifndef _WIN32
    ops_->set_metadata_options(opts.same_owner, opts.same_permissions);
#endif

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
      native_handle file;
      bool success;

      if (entry.stat.is_regular_file()) {
        file = write_file(entry, data);
        success = file.valid();
      } else {
        success = write_nonregular_entry(entry);
      }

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
            // Windows name translation can map two names of the same inode
            // to the same path. Don't remove the primary when linking it.
            if (alias == entry.path) {
              continue;
            }

            LOG_DEBUG << "extracting hardlink "
                      << path_to_utf8_string_sanitized(alias);
            write_hardlink(alias, entry, file);
          } else {
            LOG_WARN << "skipping hardlink to failed entry: "
                     << path_to_utf8_string_sanitized(alias);
            ++soft_error_;
          }
        }
      }

      if (file.valid()) {
        close_file(file, entry.path);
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
        } catch (...) { // NOLINT(bugprone-empty-catch)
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
  fs::path make_disk_path(std::string const& input,
                          [[maybe_unused]] bool report_rename = true) {
    validate_path(input);

#ifdef _WIN32
    auto sanitized = input;
    sanitize_windows_path(sanitized);
    fs::path path(string_to_u8string(sanitized));

    if (!is_well_formed_utf16_path(path)) {
      invalid_path(input);
    }

    if (report_rename && sanitized != input) {
      LOG_WARN << "translated extraction path " << input << " to " << sanitized;
    }

    path.make_preferred();

    return path;
#else
    return {string_to_u8string(input)};
#endif
  }

  disk_entry
  make_disk_entry(filesystem_entry input, bool report_rename = true) {
    return {.path = make_disk_path(input.path, report_rename),
            .stat = std::move(input.stat),
            .symlink_target = std::move(input.symlink_target),
            .symlink_target_style = input.symlink_target_style,
            .symlink_type = input.symlink_type};
  }

  void finish_next_directory() {
    // Decrement before doing any work, including materializing the entry,
    // so abort() can continue with the remaining directories on failure.
    if (auto input = directory_source_(--directories_written_)) {
      ops_->finish_directory(make_disk_entry(std::move(*input), false));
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

  bool check_entry_result(std::error_code ec, fs::path const& path,
                          std::string_view type) {
    if (ec) {
      LOG_WARN << "cannot create " << type << " "
               << path_to_utf8_string_sanitized(path) << ": " << ec.message();
      ++soft_error_;
      return false;
    }
    return true;
  }

  void write_hardlink(fs::path const& path, disk_entry const& entry,
                      native_handle const& file) {
    auto const ec = ops_->create_hardlink(path, entry, file);
    if (!ec) {
      return;
    }

    if (entry.stat.is_symlink()) {
      LOG_WARN << "cannot create hardlink "
               << path_to_utf8_string_sanitized(path)
               << "; creating a separate symlink: " << ec.message();
      auto alias = entry;
      alias.path = path;
      check_entry_result(ops_->create_symlink(alias), path, "symlink");
    } else {
      check_entry_result(ec, path, "hardlink (try --no-hardlinks)");
    }
  }

  bool write_nonregular_entry(disk_entry const& entry) {
    switch (entry.stat.type()) {
    case posix_file_type::symlink:
      if (!check_entry_result(ops_->create_symlink(entry), entry.path,
                              "symlink")) {
        return false;
      }

      if (progress_) {
        progress_(entry.stat.size());
      }

      break;

    case posix_file_type::block:
    case posix_file_type::character:
    case posix_file_type::fifo:
    case posix_file_type::socket:
      return check_entry_result(ops_->create_special(entry), entry.path,
                                "special file");

    default:
      DWARFS_THROW(runtime_error, "unsupported entry type");
    }

    return true;
  }

  native_handle write_file(disk_entry const& entry, prepared_file_data& data) {
    auto const size = entry.stat.size();

    bool const sparse = std::ranges::any_of(data.extents, [](auto const& ext) {
      return ext.kind == extent_kind::hole;
    });
    auto file = ops_->create_file(entry.path, sparse, size);
    file_off_t written_size{0};

    if (data.contents) {
      for (;;) {
        if (hard_error_.load(std::memory_order_relaxed)) {
          // Cancel this file.
          close_file(file, entry.path);
          ops_->remove_file(entry.path);
          return file;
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
          close_file(file, entry.path);
          ops_->remove_file(entry.path);
          return file;
        }

        if (!block) {
          break;
        }

        if (block->offset < 0 || block->offset > size ||
            std::cmp_greater(block->bytes.size(), size - block->offset)) {
          DWARFS_THROW(runtime_error, "invalid file data range");
        }

        ops_->write_at(file, entry.path, *block);

        if (!block->bytes.empty()) {
          written_size = std::max(
              written_size,
              block->offset + static_cast<file_off_t>(block->bytes.size()));
        }

        if (progress_) {
          progress_(block->bytes.size());
        }
      }
    }

    // Writes establish the file size unless there is a trailing hole.
    if (written_size < size) {
      ops_->resize_file(file, entry.path, size);
    }
    ops_->set_file_metadata(file, entry);
    return file;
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
                        fs::path const& output, size_t num_writers) {
  return std::make_unique<native_disk_writer>(lgr, os, output, num_writers);
}

} // namespace dwarfs::utility::internal
