/* SPDX-License-Identifier: GPL-3.0-or-later */

// Category metadata, metadata requirements, robustness and logging.

#include <fstream>
#include <iterator>

#include <nlohmann/json.hpp>

#include <dwarfs/block_compressor.h>

#include "cdimage_categorizer_fixture.h"

using namespace cdimage_test;
using testing::ElementsAre;
using testing::IsEmpty;
using testing::Pair;

// --- using the algorithm for a category
// -------------------------------------------

TEST_F(cdimage_categorizer, only_the_data_category_accepts_the_algorithm) {
  block_compressor const bc{"cd-ecc-coder"};
  auto const requirements = bc.metadata_requirements();

  EXPECT_NO_THROW(catmgr->set_metadata_requirements(
      catmgr->category_value("cdimage/data").value(), requirements));
  EXPECT_ANY_THROW(catmgr->set_metadata_requirements(
      catmgr->category_value("cdimage/raw").value(), requirements));
  EXPECT_ANY_THROW(catmgr->set_metadata_requirements(
      catmgr->category_value("cdimage/redbook").value(), requirements));
}

TEST_F(cdimage_categorizer, flac_is_rejected_for_the_data_category) {
  EXPECT_ANY_THROW(catmgr->set_metadata_requirements(
      catmgr->category_value("cdimage/data").value(),
      block_compressor{"flac:level=5"}.metadata_requirements()));
}

// --- metadata and requirements, as the other categorizers have them -------

namespace {

nlohmann::json
metadata_of(std::shared_ptr<writer::categorizer_manager> const& mgr,
            std::string_view name) {
  return nlohmann::json::parse(mgr->category_metadata(
      writer::fragment_category{mgr->category_value(name).value()}));
}

} // namespace

TEST_F(cdimage_categorizer, audio_metadata_describes_the_pcm_format) {
  nlohmann::json const expected{
      {"endianness", "little"}, {"signedness", "signed"},
      {"padding", "lsb"},       {"bytes_per_sample", 2},
      {"bits_per_sample", 16},  {"number_of_channels", 2}};
  EXPECT_EQ(expected, metadata_of(catmgr, "cdimage/redbook"));
}

TEST_F(cdimage_categorizer, data_metadata_states_the_sector_size) {
  nlohmann::json const expected{{"sector_size", kSector}};
  EXPECT_EQ(expected, metadata_of(catmgr, "cdimage/data"));
}

// Raw and copied reads must categorize every sample the same way.
TEST_F(cdimage_categorizer, raw_and_copied_views_categorize_identically) {
  size_t checked{0};

  for (auto const& entry :
       std::filesystem::recursive_directory_iterator(cdimage_dir)) {
    if (!entry.is_regular_file() || entry.path().extension() != ".bin") {
      continue;
    }

    std::ifstream in{entry.path(), std::ios::binary};
    std::string const data{std::istreambuf_iterator<char>{in}, {}};

    auto const raw = categorize_view(entry.path(), data, true);
    auto const copied = categorize_view(entry.path(), data, false);

    EXPECT_EQ(raw, copied) << entry.path();
    ++checked;
  }

  EXPECT_GT(checked, 0);
}

TEST_F(cdimage_categorizer, raw_category_has_no_metadata) {
  EXPECT_EQ("", catmgr->category_metadata(writer::fragment_category{
                    catmgr->category_value("cdimage/raw").value()}));
}

TEST_F(cdimage_categorizer, metadata_requirements_must_match_the_format) {
  auto const redbook = catmgr->category_value("cdimage/redbook").value();
  auto const data = catmgr->category_value("cdimage/data").value();

  EXPECT_NO_THROW(catmgr->set_metadata_requirements(redbook, ""));
  EXPECT_NO_THROW(catmgr->set_metadata_requirements(
      redbook, R"({"bits_per_sample":["set",[16]]})"));
  EXPECT_ANY_THROW(catmgr->set_metadata_requirements(
      redbook, R"({"bits_per_sample":["set",[24]]})"));

  EXPECT_NO_THROW(catmgr->set_metadata_requirements(
      data, R"({"sector_size":["set",[2352]]})"));
  EXPECT_ANY_THROW(catmgr->set_metadata_requirements(
      data, R"({"sector_size":["set",[2048]]})"));
}

TEST_F(cdimage_categorizer, unknown_metadata_requirements_are_rejected) {
  for (auto const* name : {"cdimage/redbook", "cdimage/data", "cdimage/raw"}) {
    auto const cat = catmgr->category_value(name).value();
    EXPECT_ANY_THROW(
        catmgr->set_metadata_requirements(cat, R"({"foo":["set",["bar"]]})"))
        << name;
  }
}

// --- inputs that are not disc images at all ---------------------------------

TEST_F(cdimage_categorizer, empty_input_has_no_fragments) {
  auto job = catmgr->job("empty");
  auto mm = test::make_mock_file_view(std::string{});
  job.set_total_size(mm.size());
  job.categorize_random_access(mm);
  EXPECT_EQ(0, job.result().size());
}

TEST_F(cdimage_categorizer, zero_filled_input_is_not_a_disc_image) {
  std::string const zeros(kData * kSector, '\0');
  auto job = catmgr->job("zeros");
  auto mm = test::make_mock_file_view(zeros);
  job.set_total_size(mm.size());
  job.categorize_random_access(mm);
  EXPECT_EQ(0, job.result().size());
}

// --- behaviour that must not depend on call order ---------------------------

TEST_F(cdimage_categorizer, categorizing_twice_gives_the_same_regions) {
  auto const first = categorize("mixed_single_bin", "game.bin");
  auto const second = categorize("mixed_single_bin", "game.bin");
  EXPECT_EQ(first, second);
}

// a broken cue sheet is reported, and the file falls back to its content
TEST_F(cdimage_categorizer, broken_cue_is_reported_in_the_log) {
  categorize("cue_missing_index", "game.bin");
  EXPECT_THAT(lgr.as_string(), testing::HasSubstr("[cdimage]"));
}

// 224 sectors cross several 64-sector batches; both read paths must agree
TEST_F(cdimage_categorizer,
       sector_runs_longer_than_a_batch_are_classified_once) {
  std::ifstream in{cdimage_dir / "mode1_good" / "game.bin", std::ios::binary};
  std::string const sample{std::istreambuf_iterator<char>{in}, {}};

  std::string data;
  for (int i = 0; i < 7; ++i) {
    data += sample;
  }

  auto const path = std::filesystem::path{"repeated.bin"};
  auto const raw = categorize_view(path, data, true);
  auto const copied = categorize_view(path, data, false);

  EXPECT_EQ(raw, copied);
  EXPECT_THAT(raw, ElementsAre(Pair("cdimage/data", 7 * kData * kSector)));
}
