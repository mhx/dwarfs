/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once

#include <cstdint>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace dwarfs::writer::cdimage {

class cue_error : public std::runtime_error {
 public:
  using std::runtime_error::runtime_error;
};

struct cue_track {
  std::string mode;
  uint64_t
      first_index_frames; // lowest INDEX, relative to the start of its file

  cue_track(std::string mode, uint64_t first_index_frames)
      : mode{std::move(mode)}
      , first_index_frames{first_index_frames} {}
};

struct cue_file {
  std::string name;
  std::string type;
  std::vector<cue_track> tracks;
};

std::vector<cue_file> parse_cue_sheet(std::string_view text);

} // namespace dwarfs::writer::cdimage
