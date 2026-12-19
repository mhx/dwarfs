/* SPDX-License-Identifier: GPL-3.0-or-later */

// Disc images recognized by their content, and inputs that must be left alone.

#include "cdimage_categorizer_fixture.h"

using namespace cdimage_test;
using testing::ElementsAre;
using testing::IsEmpty;
using testing::Pair;

// --- inputs that must be left alone -----------------------------------------

// no cue sheet, or one that does not fit the file: the content decides
TEST_F(cdimage_categorizer, without_a_usable_cue_the_content_decides) {
  for (auto const* dir :
       {"no_cue", "cue_other_file", "cue_garbage", "cue_missing_index",
        "cue_unknown_mode", "track_beyond_file"}) {
    EXPECT_THAT(categorize(dir, "game.bin"),
                ElementsAre(Pair("cdimage/data", kData * kSector),
                            Pair("cdimage/redbook", kAudio * kSector)))
        << dir;
  }
}

TEST_F(cdimage_categorizer, neither_cue_nor_content_make_it_a_disc_image) {
  // the size is not a whole number of sectors
  EXPECT_THAT(categorize("size_mismatch", "game.bin"), IsEmpty());
  // the cue sheet says that this is not for us (big endian audio)
  EXPECT_THAT(categorize("cue_motorola", "game.bin"), IsEmpty());
}

TEST_F(cdimage_categorizer, ignores_files_no_cue_names) {
  EXPECT_THAT(categorize("mode1_good", "game.cue"), IsEmpty());
  EXPECT_THAT(categorize("unreferenced", "game.cue"), IsEmpty());
  EXPECT_THAT(categorize("unreferenced", "readme.txt"), IsEmpty());
}

// a disc image that no cue sheet names is recognized by its content
TEST_F(cdimage_categorizer, disc_images_no_cue_names_are_found_by_content) {
  auto const mixed = ElementsAre(Pair("cdimage/data", kData * kSector),
                                 Pair("cdimage/redbook", kAudio * kSector));

  EXPECT_THAT(categorize("unreferenced", "game.img"), mixed);
  EXPECT_THAT(categorize("unreferenced", "other.bin"), mixed);
  // the bytes are those of a disc image in reverse: nothing to recognize
  EXPECT_THAT(categorize("unreferenced", "notes.dat"), IsEmpty());
}

TEST_F(cdimage_categorizer, the_name_of_the_file_does_not_matter) {
  auto const mixed = ElementsAre(Pair("cdimage/data", kData * kSector),
                                 Pair("cdimage/redbook", kAudio * kSector));

  EXPECT_THAT(categorize("ext_img", "game.img"), mixed);
  EXPECT_THAT(categorize("ext_none", "game"), mixed);
  EXPECT_THAT(categorize("ext_upper_iso", "DISC.ISO"), mixed);
}

TEST_F(cdimage_categorizer, the_cue_may_be_anywhere_in_the_archive) {
  auto const mixed = ElementsAre(Pair("cdimage/data", kData * kSector),
                                 Pair("cdimage/redbook", kAudio * kSector));

  EXPECT_THAT(categorize("cue_in_subdir", "game.bin"), mixed);
  EXPECT_THAT(categorize("sibling_dirs", "bins/game.img"), mixed);
}

// --- no cue sheet at all: the content decides ------------------------------

TEST_F(cdimage_categorizer,
       raw_images_are_recognized_whatever_they_are_called) {
  auto const mixed = ElementsAre(Pair("cdimage/data", kData * kSector),
                                 Pair("cdimage/redbook", kAudio * kSector));

  EXPECT_THAT(categorize("content_raw_wrong_extension", "disc.iso"), mixed);
  EXPECT_THAT(categorize("content_raw_no_extension", "disc"), mixed);
}

TEST_F(cdimage_categorizer, content_mode2_form1_is_data) {
  EXPECT_THAT(categorize("content_mode2_form1", "disc.img"),
              ElementsAre(Pair("cdimage/data", kData * kSector)));
}

TEST_F(cdimage_categorizer, content_with_bad_ecc_is_raw_next_to_audio) {
  EXPECT_THAT(categorize("content_bad_ecc", "disc.bin"),
              ElementsAre(Pair("cdimage/raw", kData * kSector),
                          Pair("cdimage/redbook", kAudio * kSector)));
}

TEST_F(cdimage_categorizer, content_with_several_data_and_audio_runs) {
  EXPECT_THAT(categorize("content_interleaved", "disc.bin"),
              ElementsAre(Pair("cdimage/data", 8 * kSector),
                          Pair("cdimage/redbook", 4 * kSector),
                          Pair("cdimage/data", 8 * kSector),
                          Pair("cdimage/redbook", 4 * kSector)));
}

TEST_F(cdimage_categorizer, cooked_images_are_raw_whatever_they_are_called) {
  EXPECT_THAT(categorize("content_iso", "disc.bin"),
              ElementsAre(Pair("cdimage/raw", 24 * 2048)));
  EXPECT_THAT(categorize("content_iso", "other.img"),
              ElementsAre(Pair("cdimage/raw", 30 * 2048)));
  EXPECT_THAT(categorize("content_iso_boot_record", "disc.dat"),
              ElementsAre(Pair("cdimage/raw", 24 * 2048)));
}

TEST_F(cdimage_categorizer, other_files_are_not_taken_for_disc_images) {
  for (auto const* file :
       {"random.bin", "audio.bin", "short.iso", "text.txt"}) {
    EXPECT_THAT(categorize("content_not_a_disc", file), IsEmpty()) << file;
  }
}

TEST_F(cdimage_categorizer, files_of_other_kinds_are_left_alone) {
  EXPECT_THAT(categorize("not_binary", "game.img"), IsEmpty());
}

