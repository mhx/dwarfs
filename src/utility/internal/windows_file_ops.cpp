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
#include <winternl.h>

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <limits>
#include <vector>

#include <dwarfs/utility/internal/windows_file_ops.h>

// The user-mode SDK does not expose all of the native file information APIs.
extern "C" NTSYSAPI NTSTATUS NTAPI NtSetInformationFile(
    HANDLE FileHandle, PIO_STATUS_BLOCK IoStatusBlock, PVOID FileInformation,
    ULONG Length, FILE_INFORMATION_CLASS FileInformationClass);

namespace dwarfs::utility::internal::windows_file_ops {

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

} // namespace dwarfs::utility::internal::windows_file_ops
