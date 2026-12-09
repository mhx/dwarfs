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

#include <cassert>

#include <dwarfs/internal/sequential_scan_advisor.h>

namespace dwarfs::internal {

namespace {

constexpr file_size_t kMinScanSize{64 * 1024 * 1024};
constexpr file_size_t kReleaseBatchSize{16 * 1024 * 1024};

} // namespace

sequential_scan_advisor::sequential_scan_advisor(file_view const& fv)
    : sequential_scan_advisor(fv, fv.range()) {}

sequential_scan_advisor::sequential_scan_advisor(file_view const& fv,
                                                 file_range range)
    : released_until_{range.offset()}
#ifndef NDEBUG
    , end_{range.end()}
#endif
{
  assert(range.offset() >= 0 && range.size() >= 0 && range.end() <= fv.size());

  if (range.size() >= kMinScanSize && fv.supports_raw_bytes()) {
    fv_ = fv;
    std::error_code ec;
    fv_.advise(io_advice::sequential, range, ec);
  }
}

void sequential_scan_advisor::consumed(file_off_t offset) {
  if (!fv_) {
    return;
  }

  assert(offset >= released_until_ && offset <= end_);

  if (offset - released_until_ >= kReleaseBatchSize) {
    auto const end = offset - offset % kReleaseBatchSize;
    std::error_code ec;
    fv_.advise(io_advice::dontneed, {released_until_, end - released_until_},
               ec);
    released_until_ = end;
  }
}

void sequential_scan_advisor::consumed(file_segment const& seg) {
  if (fv_) {
    consumed(seg.range().end());
  }
}

} // namespace dwarfs::internal
