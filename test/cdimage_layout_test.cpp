/* SPDX-License-Identifier: GPL-3.0-or-later */

#include <limits>

#include <gtest/gtest.h>

#include "../src/writer/categorizer/cdimage/track_layout.h"

using namespace dwarfs::writer::cdimage;

namespace {

constexpr uint64_t kRaw{2352};

std::vector<region> layout(std::string_view cue, uint64_t size) {
  return layout_regions(parse_cue_sheet(cue).at(0), size);
}

constexpr std::string_view kMixed{"FILE \"a b.bin\" BINARY\r\n"
                                  "  TRACK 01 MODE1/2352\r\n"
                                  "    INDEX 01 00:00:00\r\n"
                                  "  TRACK 02 AUDIO\r\n"
                                  "    INDEX 00 00:00:10\r\n"
                                  "    INDEX 01 00:02:10\r\n"};

} // namespace

TEST(cdimage_cue, parses_quoted_name_and_first_index) {
  auto const files = parse_cue_sheet(kMixed);
  ASSERT_EQ(1, files.size());
  EXPECT_EQ("a b.bin", files[0].name);
  EXPECT_EQ(10, files[0].tracks.at(1).first_index_frames);
}

TEST(cdimage_cue, parses_multiple_files) {
  auto const files =
      parse_cue_sheet("FILE a.bin BINARY\nTRACK 01 AUDIO\nINDEX 01 00:00:00\n"
                      "FILE b.bin BINARY\nTRACK 02 AUDIO\nINDEX 01 00:00:00\n");
  EXPECT_EQ(2, files.size());
}

TEST(cdimage_cue, rejects_malformed_input) {
  EXPECT_THROW(parse_cue_sheet(""), cue_error);
  EXPECT_THROW(parse_cue_sheet("TRACK 01 AUDIO\n"), cue_error);
  EXPECT_THROW(parse_cue_sheet("FILE a BINARY\nTRACK 01 AUDIO\n"), cue_error);
  EXPECT_THROW(
      parse_cue_sheet("FILE a BINARY\nTRACK 01 AUDIO\nINDEX 01 00:00:75\n"),
      cue_error);
}

TEST(cdimage_cue, rejects_times_beyond_the_frame_range) {
  auto parse_time = [](std::string const& time) {
    auto const cue = "FILE a BINARY\nTRACK 01 AUDIO\nINDEX 01 " + time;
    return parse_cue_sheet(cue).at(0).tracks.at(0).first_index_frames;
  };

  EXPECT_EQ(std::numeric_limits<uint64_t>::max(),
            parse_time("4099276460824344:48:15"));
  EXPECT_THROW(parse_time("4099276460824344:48:16"), cue_error);
  EXPECT_THROW(parse_time("4099276460824345:00:00"), cue_error);
  EXPECT_THROW(parse_time("18446744073709551615:00:00"), cue_error);
}

TEST(cdimage_layout, preserves_leading_sectors_and_validates_first_index) {
  std::string const start = "FILE a BINARY\nTRACK 01 MODE1/2352\nINDEX 01 ";
  std::string const next = "\nTRACK 02 AUDIO\nINDEX 01 00:00:05\n";
  std::vector<region> const expected{{region_kind::sectors, 5 * kRaw},
                                     {region_kind::audio, kRaw}};

  EXPECT_EQ(expected, layout(start + "00:00:04" + next, 6 * kRaw));
  EXPECT_THROW(layout(start + "00:00:05" + next, 6 * kRaw), cue_error);
  EXPECT_THROW(layout(start + "00:00:06" + next, 6 * kRaw), cue_error);
  auto const single = layout(start + "00:00:05", 6 * kRaw);
  ASSERT_EQ(1, single.size());
  EXPECT_EQ(6 * kRaw, single.front().size_bytes);
  EXPECT_THROW(layout(start + "00:00:06", 6 * kRaw), cue_error);
}

TEST(cdimage_layout, splits_data_and_audio) {
  std::vector<region> const expected{{region_kind::sectors, 10 * kRaw},
                                     {region_kind::audio, 5 * kRaw}};
  EXPECT_EQ(expected, layout(kMixed, 15 * kRaw));
}

TEST(cdimage_layout, allows_short_track_with_smaller_sectors) {
  auto const regions =
      layout("FILE a BINARY\nTRACK 01 AUDIO\nINDEX 01 00:00:00\n"
             "TRACK 02 MODE1/2048\nINDEX 01 00:00:01\n",
             kRaw + 2048);
  EXPECT_EQ(2, regions.size());
}

TEST(cdimage_layout, rejects_inconsistent_sizes) {
  EXPECT_THROW(layout(kMixed, 0), cue_error);
  EXPECT_THROW(layout(kMixed, 10 * kRaw), cue_error);
  EXPECT_THROW(layout(kMixed, 15 * kRaw + 1), cue_error);
}

TEST(cdimage_layout, rejects_non_binary) {
  EXPECT_THROW(layout("FILE a WAVE\nTRACK 01 AUDIO\nINDEX 01 00:00:00\n", kRaw),
               cue_error);
}
