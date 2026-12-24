/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "cue_sheet.h"

#include <algorithm>
#include <cctype>
#include <limits>
#include <optional>
#include <sstream>

namespace dwarfs::writer::cdimage {

namespace {

constexpr uint64_t kFramesPerSecond{75};
constexpr uint64_t kSecondsPerMinute{60};

constexpr std::string_view kUtf8Bom{"\xEF\xBB\xBF", 3};

std::string to_upper(std::string s) {
  std::ranges::transform(s, s.begin(),
                         [](unsigned char c) { return std::toupper(c); });
  return s;
}

uint64_t parse_msf_frames(std::string const& msf) {
  std::istringstream is{msf};

  uint64_t m{};
  uint64_t s{};
  uint64_t f{};

  if (char c1, c2; !(is >> m >> c1 >> s >> c2 >> f) || c1 != ':' || c2 != ':' ||
                   s >= kSecondsPerMinute || f >= kFramesPerSecond ||
                   is.peek() != EOF) {
    throw cue_error("invalid time: " + msf);
  }
  constexpr auto kFramesPerMinute = kSecondsPerMinute * kFramesPerSecond;
  constexpr auto kMaxFrames = std::numeric_limits<uint64_t>::max();
  auto const subminute_frames = s * kFramesPerSecond + f;
  if (m > (kMaxFrames - subminute_frames) / kFramesPerMinute) {
    throw cue_error("invalid time: " + msf);
  }
  return m * kFramesPerMinute + subminute_frames;
}

std::string trim(std::string_view s) {
  constexpr std::string_view kSpace{" \t\r\n"};
  auto const first = s.find_first_not_of(kSpace);
  if (first == std::string_view::npos) {
    return {};
  }
  return std::string{s.substr(first, s.find_last_not_of(kSpace) - first + 1)};
}

// FILE "name with spaces" BINARY, or FILE name with spaces BINARY
cue_file parse_file_line(std::istringstream& is) {
  std::string rest;
  std::getline(is, rest);
  rest = trim(rest);

  std::string name;
  std::string type;

  if (rest.starts_with('"')) {
    auto const end = rest.find('"', 1);
    if (end == std::string::npos) {
      throw cue_error("invalid FILE line");
    }
    name = rest.substr(1, end - 1);
    type = trim(std::string_view{rest}.substr(end + 1));
  } else {
    auto const space = rest.find_last_of(" \t");
    if (space == std::string::npos) {
      throw cue_error("invalid FILE line");
    }
    name = trim(std::string_view{rest}.substr(0, space));
    type = rest.substr(space + 1);
  }

  if (name.empty() || type.empty() ||
      type.find_first_of(" \t") != std::string::npos) {
    throw cue_error("invalid FILE line");
  }

  return {name, to_upper(type), {}};
}

} // namespace

std::vector<cue_file> parse_cue_sheet(std::string_view text) {
  if (text.starts_with(kUtf8Bom)) {
    text.remove_prefix(kUtf8Bom.size());
  }

  std::vector<cue_file> files;
  std::optional<std::string> pending_mode; // TRACK still waiting for an INDEX
  std::istringstream lines{std::string{text}};

  for (std::string line; std::getline(lines, line);) {
    std::istringstream is{line};
    std::string keyword;
    is >> keyword;
    keyword = to_upper(keyword);

    if (keyword == "FILE") {
      if (pending_mode) {
        throw cue_error("TRACK without INDEX");
      }
      files.push_back(parse_file_line(is));
    } else if (keyword == "TRACK") {
      std::string number;
      std::string mode;
      if (files.empty() || pending_mode || !(is >> number >> mode)) {
        throw cue_error("invalid TRACK line");
      }
      pending_mode = to_upper(mode);
    } else if (keyword == "INDEX" && pending_mode) {
      std::string number;
      std::string msf;
      if (!(is >> number >> msf)) {
        throw cue_error("invalid INDEX line");
      }
      files.back().tracks.emplace_back(*pending_mode, parse_msf_frames(msf));
      pending_mode.reset();
    }
  }

  if (pending_mode) {
    throw cue_error("TRACK without INDEX");
  }
  if (files.empty()) {
    throw cue_error("no FILE entries");
  }

  return files;
}

} // namespace dwarfs::writer::cdimage
