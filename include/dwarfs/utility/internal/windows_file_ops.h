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

#ifdef _WIN32

#include <filesystem>

#include <dwarfs/portability/windows.h>

namespace dwarfs::utility::internal::windows_file_ops {

enum class open_mode { existing, create_file, create_directory };

// Open the user-selected extraction root, following reparse points normally.
// Unlike image entry paths, this may be an absolute or relative DOS path.
// Try to pin it with traversal access, falling back to attribute access.
DWORD try_open_root(std::filesystem::path const& path, HANDLE& handle,
                    bool& pinned);

// Open only the final path component relative to a validated parent handle,
// without following a leaf reparse point. The caller keeps the parent handle
// alive. Returns a Win32 error code.
DWORD try_open_relative(HANDLE parent, std::filesystem::path const& path,
                        DWORD access, DWORD share, open_mode mode,
                        HANDLE& handle);

// Create a new hardlink to the opened source without replacing an existing
// name. Both handles must remain valid for the duration of the call.
DWORD try_create_hardlink(HANDLE source, HANDLE parent,
                          std::filesystem::path const& path);

// Attempt to enable the symlink privilege on the calling thread, without
// changing the process token. Creation must still be attempted if the
// privilege is unavailable (e.g. Developer Mode).
class scoped_symlink_privilege {
 public:
  scoped_symlink_privilege();
  ~scoped_symlink_privilege();

  scoped_symlink_privilege(scoped_symlink_privilege const&) = delete;
  scoped_symlink_privilege& operator=(scoped_symlink_privilege const&) = delete;

 private:
  HANDLE original_{nullptr};
  bool active_{false};
};

// Install a symlink reparse point on a newly created file or directory.
// The target uses native Windows separators. The caller owns the handle and
// must remove the placeholder on failure.
DWORD try_set_symlink(HANDLE handle, std::filesystem::path const& target);

} // namespace dwarfs::utility::internal::windows_file_ops

#endif
