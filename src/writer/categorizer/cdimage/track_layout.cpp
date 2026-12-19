/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "track_layout.h"

#include <array>
#include <string_view>
#include <utility>

namespace dwarfs::writer::cdimage {

namespace {

constexpr std::array<std::pair<std::string_view, uint64_t>, 8> kSectorSizes{{
    {"AUDIO", 2352},
    {"CDG", 2448},
    {"MODE1/2048", 2048},
    {"MODE1/2352", 2352},
    {"MODE2/2336", 2336},
    {"MODE2/2352", 2352},
    {"CDI/2336", 2336},
    {"CDI/2352", 2352},
}};

uint64_t sector_size(std::string_view mode) {
  for (auto const& [name, size] : kSectorSizes) {
    if (name == mode) {
      return size;
    }
  }
  throw cue_error("unsupported track mode: " + std::string{mode});
}

region_kind kind_of(std::string_view mode) {

  using enum region_kind;

  if (mode == "AUDIO") {
    return audio;
  }
  return mode.ends_with("/2352") ? sectors : other;
}

} // namespace

std::vector<region> layout_regions(cue_file const& file, uint64_t file_size) {
  if (file.type != "BINARY") {
    throw cue_error("unsupported file type: " + file.type);
  }
  if (file.tracks.empty()) {
    throw cue_error("file has no tracks");
  }

  std::vector<region> regions;
  uint64_t offset{0};

  for (size_t i = 0; i < file.tracks.size(); ++i) {
    auto const& track = file.tracks[i];
    auto const size = sector_size(track.mode);
    // sectors before the first INDEX belong to the first track
    auto const start = i == 0 ? 0 : track.first_frame;
    auto const remaining = file_size - offset;
    uint64_t length{remaining};

    if (i + 1 < file.tracks.size()) {
      auto const next = file.tracks[i + 1].first_frame;
      if (next <= start || remaining == 0 ||
          next - start > (remaining - 1) / size) {
        throw cue_error("track offsets are inconsistent with file size");
      }
      length = (next - start) * size;
    } else if (length == 0 || length % size != 0) {
      throw cue_error("file size is not a whole number of sectors");
    }

    if (i == 0 && track.first_frame >= length / size) {
      throw cue_error("first track index is outside its track");
    }

    if (auto const kind = kind_of(track.mode);
        !regions.empty() && regions.back().kind == kind) {
      regions.back().size += length;
    } else {
      regions.push_back({kind, length});
    }

    offset += length;
  }

  return regions;
}

} // namespace dwarfs::writer::cdimage
