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

// winternl.h needs IN and OUT which are undefined by the portability header.
// Make sure to include the SDK headers before.
#ifndef NOMINMAX
#define NOMINMAX
#endif

// Must be included before windows.h...
#include <winsock2.h>

#include <windows.h>
#include <winioctl.h>
#include <winternl.h>

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <exception>
#include <limits>
#include <string_view>
#include <vector>

#include <dwarfs/scope_exit.h>
#include <dwarfs/utility/internal/windows_file_ops.h>

// The user-mode SDK does not expose all of the native file information APIs.
extern "C" NTSYSAPI NTSTATUS NTAPI NtSetInformationFile(
    HANDLE FileHandle, PIO_STATUS_BLOCK IoStatusBlock, PVOID FileInformation,
    ULONG Length, FILE_INFORMATION_CLASS FileInformationClass);

extern "C" {
NTSYSAPI NTSTATUS NTAPI RtlDosPathNameToNtPathName_U_WithStatus(
    PCWSTR DosFileName, PUNICODE_STRING NtFileName, PWSTR* FilePart,
    PVOID RelativeName);
VOID NTAPI RtlFreeUnicodeString(PUNICODE_STRING UnicodeString);
}

namespace dwarfs::utility::internal::windows_file_ops {

scoped_symlink_privilege::scoped_symlink_privilege() {
  // Duplicate the effective token instead of modifying a token that other
  // threads may be using. Never fall back to the process identity if the
  // calling thread is impersonating.
  HANDLE original{nullptr};
  HANDLE effective{nullptr};
  auto level = SecurityImpersonation;

  if (::OpenThreadToken(::GetCurrentThread(),
                        TOKEN_DUPLICATE | TOKEN_QUERY | TOKEN_IMPERSONATE, TRUE,
                        &original)) {
    effective = original;
  } else if (::GetLastError() != ERROR_NO_TOKEN ||
             !::OpenProcessToken(::GetCurrentProcess(), TOKEN_DUPLICATE,
                                 &effective)) {
    return;
  }

  scope_exit close_effective([&] {
    if (effective) {
      ::CloseHandle(effective);
    }
  });

  if (original) {
    DWORD size{0};

    if (!::GetTokenInformation(original, TokenImpersonationLevel, &level,
                               sizeof(level), &size) ||
        level < SecurityImpersonation) {
      return;
    }
  }

  HANDLE token{nullptr};

  if (!::DuplicateTokenEx(
          effective, TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY | TOKEN_IMPERSONATE,
          nullptr, level, TokenImpersonation, &token)) {
    return;
  }

  scope_exit close_token([&] { ::CloseHandle(token); });

  TOKEN_PRIVILEGES privileges{};
  privileges.PrivilegeCount = 1;
  auto& privilege = privileges.Privileges[0];

  if (!::LookupPrivilegeValueW(nullptr, L"SeCreateSymbolicLinkPrivilege",
                               &privilege.Luid)) {
    return;
  }

  privilege.Attributes = SE_PRIVILEGE_ENABLED;

  ::SetLastError(ERROR_SUCCESS);

  if (!::AdjustTokenPrivileges(token, FALSE, &privileges, 0, nullptr,
                               nullptr) ||
      ::GetLastError() != ERROR_SUCCESS || !::SetThreadToken(nullptr, token)) {
    return;
  }

  // Keep the original impersonation token alive until we restore it. The
  // thread now holds its own reference to the duplicate token.
  original_ = original;
  active_ = true;

  if (original) {
    effective = nullptr;
  }
}

scoped_symlink_privilege::~scoped_symlink_privilege() {
  if (active_) {
    // Continuing under an unexpected security context is unsafe.
    if (!::SetThreadToken(nullptr, original_)) {
      std::terminate();
    }

    if (original_) {
      ::CloseHandle(original_);
    }
  }
}

DWORD try_open_root(std::filesystem::path const& path, HANDLE& handle,
                    bool& pinned) {
  // Convert the selected DOS path without querying the normalized names of
  // its ancestors (which may be inaccessible, e.g. on an SMB share).
  UNICODE_STRING nt_name{};
  handle = INVALID_HANDLE_VALUE;
  pinned = false;

  auto const conversion = ::RtlDosPathNameToNtPathName_U_WithStatus(
      path.c_str(), &nt_name, nullptr, nullptr);
  if (conversion < 0) {
    return ::RtlNtStatusToDosError(conversion);
  }
  scope_exit free_nt_name([&] { ::RtlFreeUnicodeString(&nt_name); });

  OBJECT_ATTRIBUTES attr;
  InitializeObjectAttributes(&attr, &nt_name, OBJ_CASE_INSENSITIVE, nullptr,
                             nullptr);
  auto const open = [&](DWORD access) {
    IO_STATUS_BLOCK iosb{};
    return ::NtCreateFile(&handle, access | SYNCHRONIZE, &attr, &iosb, nullptr,
                          FILE_ATTRIBUTE_NORMAL,
                          FILE_SHARE_READ | FILE_SHARE_WRITE, FILE_OPEN,
                          FILE_DIRECTORY_FILE | FILE_OPEN_FOR_BACKUP_INTENT |
                              FILE_SYNCHRONOUS_IO_NONALERT,
                          nullptr, 0);
  };

  if (open(FILE_READ_ATTRIBUTES | FILE_TRAVERSE) >= 0) {
    pinned = true;
    return ERROR_SUCCESS;
  }

  // Retry with attribute access using the same converted name, even if the
  // caller supplied a relative path and the current directory has changed.
  handle = INVALID_HANDLE_VALUE;
  auto const status = open(FILE_READ_ATTRIBUTES);
  return status >= 0 ? DWORD{ERROR_SUCCESS} : ::RtlNtStatusToDosError(status);
}

DWORD try_open_relative(HANDLE parent, std::filesystem::path const& path,
                        DWORD access, DWORD share, open_mode mode,
                        HANDLE& handle) {
  auto const leaf = path.filename();
  auto const& name = leaf.native();

  if (name.size() > std::numeric_limits<USHORT>::max() / sizeof(wchar_t)) {
    return ERROR_FILENAME_EXCED_RANGE;
  }

  UNICODE_STRING nt_name{};
  nt_name.Length = nt_name.MaximumLength =
      static_cast<USHORT>(name.size() * sizeof(wchar_t));
  nt_name.Buffer = const_cast<PWSTR>(name.data());

  OBJECT_ATTRIBUTES attr;
  InitializeObjectAttributes(&attr, &nt_name, OBJ_CASE_INSENSITIVE, parent,
                             nullptr);
  IO_STATUS_BLOCK iosb{};
  handle = INVALID_HANDLE_VALUE;

  ULONG disposition = FILE_OPEN;
  ULONG options = FILE_OPEN_FOR_BACKUP_INTENT;

  switch (mode) {
  case open_mode::existing:
    break;
  case open_mode::create_file:
    disposition = FILE_CREATE;
    options = FILE_NON_DIRECTORY_FILE;
    break;
  case open_mode::create_directory:
    disposition = FILE_CREATE;
    options = FILE_DIRECTORY_FILE;
    break;
  }

  auto const status = ::NtCreateFile(
      &handle, access | SYNCHRONIZE, &attr, &iosb, nullptr,
      FILE_ATTRIBUTE_NORMAL, share, disposition,
      options | FILE_OPEN_REPARSE_POINT | FILE_SYNCHRONOUS_IO_NONALERT, nullptr,
      0);

  return status >= 0 ? DWORD{ERROR_SUCCESS} : ::RtlNtStatusToDosError(status);
}

DWORD try_create_hardlink(HANDLE source, HANDLE parent,
                          std::filesystem::path const& path) {
  auto const leaf = path.filename();
  auto const& name = leaf.native();

  if (name.size() > std::numeric_limits<USHORT>::max() / sizeof(wchar_t)) {
    return ERROR_FILENAME_EXCED_RANGE;
  }

  // FILE_LINK_INFORMATION is defined in the WDK, not the user-mode SDK.
  // Use the original information class, which predates FileLinkInformationEx.
  struct file_link_information {
    BOOLEAN replace_if_exists;
    HANDLE root_directory;
    ULONG file_name_length;
    WCHAR file_name[1];
  };
  constexpr auto kFileLinkInformation = static_cast<FILE_INFORMATION_CLASS>(11);
  constexpr auto kNameOffset = offsetof(file_link_information, file_name);
  auto const name_bytes = name.size() * sizeof(wchar_t);
  file_link_information info{};
  info.root_directory = parent;
  info.file_name_length = static_cast<ULONG>(name_bytes);

  // The counted filename follows the header in the same buffer. Keep at least
  // sizeof(info) bytes even for short names, and do not write past
  // file_name[1].
  std::vector<std::byte> buffer(
      std::max(sizeof(info), kNameOffset + name_bytes));
  std::memcpy(buffer.data(), &info, kNameOffset);
  std::memcpy(buffer.data() + kNameOffset, name.data(), name_bytes);

  IO_STATUS_BLOCK iosb{};
  auto const status = ::NtSetInformationFile(source, &iosb, buffer.data(),
                                             static_cast<ULONG>(buffer.size()),
                                             kFileLinkInformation);

  return status >= 0 ? DWORD{ERROR_SUCCESS} : ::RtlNtStatusToDosError(status);
}

DWORD try_set_symlink(HANDLE handle, std::filesystem::path const& target) {
  // The SDK's user-mode headers do not expose REPARSE_DATA_BUFFER.
  struct symlink_header {
    DWORD tag;
    USHORT data_length;
    USHORT reserved;
    USHORT substitute_offset;
    USHORT substitute_length;
    USHORT print_offset;
    USHORT print_length;
    DWORD flags;
  };
  static_assert(sizeof(symlink_header) == 20);

  constexpr size_t kHeaderSize = offsetof(symlink_header, substitute_offset);
  constexpr DWORD kRelative = 1;
  constexpr size_t kMaxBufferSize = MAXIMUM_REPARSE_DATA_BUFFER_SIZE;
  constexpr size_t kMaxNameSize = kMaxBufferSize / sizeof(wchar_t);

  auto const& name = target.native();

  if (name.empty()) {
    return ERROR_INVALID_NAME;
  }

  if (name.size() > kMaxNameSize) {
    return ERROR_FILENAME_EXCED_RANGE;
  }

  // Like CreateSymbolicLinkW, keep relative and rooted (\foo) targets
  // relative. Drive-relative targets (C:foo) become absolute. The NT path
  // conversion also handles UNC and extended-length paths.
  bool const relative = !target.has_root_name();
  UNICODE_STRING nt_name{};

  scope_exit free_nt_name([&] {
    if (nt_name.Buffer) {
      ::RtlFreeUnicodeString(&nt_name);
    }
  });

  std::wstring_view substitute{name};
  std::wstring_view print{name};

  if (!relative) {
    auto const status = ::RtlDosPathNameToNtPathName_U_WithStatus(
        name.c_str(), &nt_name, nullptr, nullptr);

    if (status < 0) {
      return ::RtlNtStatusToDosError(status);
    }

    substitute = {nt_name.Buffer, nt_name.Length / sizeof(wchar_t)};

    if (!target.has_root_directory() &&
        target.root_name().native().ends_with(L':') &&
        substitute.starts_with(L"\\??\\")) {
      print = substitute.substr(4);
    }
  }

  auto const substitute_bytes = substitute.size() * sizeof(wchar_t);
  auto const print_bytes = print.size() * sizeof(wchar_t);

  // Relative names can share the same counted string. Absolute names need
  // a separate DOS print name and NT substitute name.
  auto const size =
      sizeof(symlink_header) + substitute_bytes + (relative ? 0 : print_bytes);

  if (size > kMaxBufferSize) {
    return ERROR_FILENAME_EXCED_RANGE;
  }

  symlink_header header{IO_REPARSE_TAG_SYMLINK,
                        static_cast<USHORT>(size - kHeaderSize),
                        0,
                        0,
                        static_cast<USHORT>(substitute_bytes),
                        static_cast<USHORT>(relative ? 0 : substitute_bytes),
                        static_cast<USHORT>(print_bytes),
                        relative ? kRelative : DWORD{0}};
  std::vector<std::byte> buffer(size);
  std::memcpy(buffer.data(), &header, sizeof(header));
  std::memcpy(buffer.data() + sizeof(header), substitute.data(),
              substitute_bytes);

  if (!relative) {
    std::memcpy(buffer.data() + sizeof(header) + substitute_bytes, print.data(),
                print_bytes);
  }

  DWORD ignored{0};

  return ::DeviceIoControl(handle, FSCTL_SET_REPARSE_POINT, buffer.data(),
                           static_cast<DWORD>(buffer.size()), nullptr, 0,
                           &ignored, nullptr)
             ? DWORD{ERROR_SUCCESS}
             : ::GetLastError();
}

} // namespace dwarfs::utility::internal::windows_file_ops
