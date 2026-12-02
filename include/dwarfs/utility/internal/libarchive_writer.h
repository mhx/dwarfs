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

#include <filesystem>
#include <iosfwd>
#include <memory>

namespace dwarfs {

class file_access;
class library_dependencies;
class logger;
class os_access;

namespace utility {

struct filesystem_extractor_archive_format;

namespace detail {

class filesystem_writer;

} // namespace detail

namespace internal {

std::unique_ptr<detail::filesystem_writer> make_libarchive_archive_writer(
    logger& lgr, os_access const& os,
    std::shared_ptr<file_access const> const& fa,
    std::filesystem::path const& output,
    filesystem_extractor_archive_format const& format);
std::unique_ptr<detail::filesystem_writer> make_libarchive_stream_writer(
    logger& lgr, os_access const& os, std::ostream& output,
    filesystem_extractor_archive_format const& format);
std::unique_ptr<detail::filesystem_writer>
make_libarchive_disk_writer(logger& lgr, os_access const& os,
                            std::filesystem::path const& output,
                            size_t num_data_writers);

void add_libarchive_dependencies(library_dependencies& deps);
bool libarchive_supports_format(
    filesystem_extractor_archive_format const& format);

} // namespace internal
} // namespace utility
} // namespace dwarfs
