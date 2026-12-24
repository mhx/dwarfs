/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once

#include <cstdint>
#include <vector>

#include "cue_sheet.h"

namespace dwarfs::writer::cdimage {

// sectors: 2352-byte data sectors that may carry sync and ECC
enum class region_kind { audio, sectors, other };

struct region {
  region_kind kind;
  uint64_t size_bytes;

  bool operator==(region const&) const = default;
};

// Contiguous regions covering the whole file; adjacent equal kinds are merged.
std::vector<region>
layout_regions(cue_file const& file, uint64_t file_size_bytes);

} // namespace dwarfs::writer::cdimage
