/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <span>
#include <vector>

#include "track_layout.h"

namespace dwarfs::writer::cdimage {

enum class image_kind { unknown, raw_bin, iso };

// Gives `length` bytes at `offset`; the range is always inside of the file.
// Returns a span that's is only valid until the next call.
using read_function = std::function<std::span<std::byte const>(
    uint64_t offset_bytes, size_t length)>;

// Recognizes a CD image from its content, whatever the file is called:
// - raw: whole 2352-byte sectors, the first one is a Mode 1 or Mode 2 data
//   sector (sync pattern and mode byte);
// - iso: cooked 2048-byte sectors with an ISO 9660 volume descriptor in sector
//   16 (or 17 or 18 if a boot record precedes it).
// Only a few bytes are read.
image_kind detect_image_kind(uint64_t size_bytes, read_function const& read);

// The regions of a file that is a CD image, or none if it is not one. Without
// a cue sheet the tracks are not known, but data sectors can be told from audio
// by their sync pattern: a raw image is split into runs of sectors with and
// without it. An iso is a single region.
std::vector<region>
sniff_regions(uint64_t size_bytes, read_function const& read);

} // namespace dwarfs::writer::cdimage
