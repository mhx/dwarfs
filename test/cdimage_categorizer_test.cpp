/* SPDX-License-Identifier: GPL-3.0-or-later */

// Track layouts, ECC coverage of data tracks, sector formats and cue sheets.

#include "cdimage_categorizer_fixture.h"

using namespace cdimage_test;
using testing::ElementsAre;
using testing::IsEmpty;
using testing::Pair;

TEST_F(cdimage_categorizer, categories) {
  EXPECT_TRUE(catmgr->category_value("cdimage/redbook"));
  EXPECT_TRUE(catmgr->category_value("cdimage/data"));
  EXPECT_TRUE(catmgr->category_value("cdimage/raw"));
}

// --- ECC coverage of a single data track -----------------------------------

TEST_F(cdimage_categorizer, all_ecc_good_is_data) {
  EXPECT_THAT(categorize("mode1_good", "game.bin"),
              ElementsAre(Pair("cdimage/data", kData * kSector)));
}

TEST_F(cdimage_categorizer, mostly_good_ecc_is_data) {
  EXPECT_THAT(categorize("mode1_good75", "game.bin"),
              ElementsAre(Pair("cdimage/data", kData * kSector)));
}

TEST_F(cdimage_categorizer, half_good_ecc_is_data) {
  EXPECT_THAT(categorize("mode1_good50", "game.bin"),
              ElementsAre(Pair("cdimage/data", kData * kSector)));
}

TEST_F(cdimage_categorizer, mostly_bad_ecc_is_raw) {
  EXPECT_THAT(categorize("mode1_good25", "game.bin"),
              ElementsAre(Pair("cdimage/raw", kData * kSector)));
}

TEST_F(cdimage_categorizer, all_ecc_bad_is_raw) {
  EXPECT_THAT(categorize("mode1_bad", "game.bin"),
              ElementsAre(Pair("cdimage/raw", kData * kSector)));
}

// --- sector formats ----------------------------------------------------------

TEST_F(cdimage_categorizer, mode2_form1_is_data) {
  EXPECT_THAT(categorize("mode2_form1", "game.bin"),
              ElementsAre(Pair("cdimage/data", kData * kSector)));
}

TEST_F(cdimage_categorizer, mode2_form2_has_no_ecc_and_is_raw) {
  EXPECT_THAT(categorize("mode2_form2", "game.bin"),
              ElementsAre(Pair("cdimage/raw", kData * kSector)));
}

TEST_F(cdimage_categorizer, cooked_2048_is_raw_next_to_audio) {
  EXPECT_THAT(categorize("cooked_2048", "game.bin"),
              ElementsAre(Pair("cdimage/raw", kData * 2048),
                          Pair("cdimage/redbook", kAudio * kSector)));
}

// --- track layouts -----------------------------------------------------------

TEST_F(cdimage_categorizer, audio_only) {
  EXPECT_THAT(categorize("audio_single", "game.bin"),
              ElementsAre(Pair("cdimage/redbook", kAudio * kSector)));
}

TEST_F(cdimage_categorizer, mixed_mode_splits_data_and_audio) {
  EXPECT_THAT(categorize("mixed_single_bin", "game.bin"),
              ElementsAre(Pair("cdimage/data", kData * kSector),
                          Pair("cdimage/redbook", 2 * kAudio * kSector)));
}

TEST_F(cdimage_categorizer, mixed_mode_with_bad_ecc_keeps_audio_separate) {
  EXPECT_THAT(categorize("mixed_bad_ecc", "game.bin"),
              ElementsAre(Pair("cdimage/raw", kData * kSector),
                          Pair("cdimage/redbook", kAudio * kSector)));
}

TEST_F(cdimage_categorizer, pregap_and_spaces_in_file_name) {
  EXPECT_THAT(categorize("pregap_spaces", "my game.bin"),
              ElementsAre(Pair("cdimage/data", kData * kSector),
                          Pair("cdimage/redbook", kAudio * kSector)));
}

TEST_F(cdimage_categorizer, one_file_per_track) {
  EXPECT_THAT(categorize("multi_bin", "Track 01.bin"),
              ElementsAre(Pair("cdimage/data", kData * kSector)));
  EXPECT_THAT(categorize("multi_bin", "Track 02.bin"),
              ElementsAre(Pair("cdimage/redbook", kAudio * kSector)));
  EXPECT_THAT(categorize("multi_bin", "Track 03.bin"),
              ElementsAre(Pair("cdimage/redbook", kAudio * kSector)));
}

TEST_F(cdimage_categorizer, upper_case_names) {
  EXPECT_THAT(categorize("uppercase", "GAME.BIN"),
              ElementsAre(Pair("cdimage/data", kData * kSector),
                          Pair("cdimage/redbook", kAudio * kSector)));
}

// --- how the cue sheet names its file
// -----------------------------------------

TEST_F(cdimage_categorizer, cue_names_the_file_in_many_ways) {
  auto const mixed = ElementsAre(Pair("cdimage/data", kData * kSector),
                                 Pair("cdimage/redbook", kAudio * kSector));

  EXPECT_THAT(categorize("path_subdir", "bin/game.bin"), mixed);
  EXPECT_THAT(categorize("path_backslash", "tracks/Track 01.bin"), mixed);
  EXPECT_THAT(categorize("path_dot_slash", "game.bin"), mixed);
  EXPECT_THAT(categorize("path_case_differs", "game.bin"), mixed);
  EXPECT_THAT(categorize("path_unquoted_spaces", "my game.bin"), mixed);
}

// the name is ignored, so the content of the file decides
TEST_F(cdimage_categorizer, absolute_names_in_the_cue_are_ignored) {
  for (auto const* dir :
       {"path_absolute_posix", "path_absolute_windows", "path_absolute_unc"}) {
    EXPECT_THAT(categorize(dir, "game.bin"),
                ElementsAre(Pair("cdimage/data", kData * kSector),
                            Pair("cdimage/redbook", kAudio * kSector)))
        << dir;
  }
}

