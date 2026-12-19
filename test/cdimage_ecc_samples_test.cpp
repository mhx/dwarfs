/* SPDX-License-Identifier: GPL-3.0-or-later */

// ECC removal on the sample images, and the cd-ecc-coder compression algorithm.

#include <algorithm>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include <dwarfs/block_compressor.h>
#include <dwarfs/block_decompressor.h>
#include <dwarfs/error.h>
#include <dwarfs/file_util.h>
#include <dwarfs/internal/cdimage_ecc.h>
#include <dwarfs/malloc_byte_buffer.h>

#include "cdimage_categorizer_fixture.h"

using namespace cdimage_test;

namespace fs = std::filesystem;

namespace {

// sync and ECC bytes that cd_ecc_coder drops from each valid sector
constexpr size_t kRemovedPerSector{cd_ecc_coder::kSyncSize +
                                   cd_ecc_coder::kEccSize};

} // namespace

// --- ECC removal on the sample images
// -----------------------------------------

namespace {

// number of sectors whose sync and ECC are removed; also checks the restore
size_t stripped_sectors(fs::path const& bin) {
  auto const raw = read_file(bin);
  std::span<std::byte const> bytes{
      reinterpret_cast<std::byte const*>(raw.data()), raw.size()};
  auto const stripped = cd_ecc_coder::strip_sectors(bytes);

  std::vector<std::byte> restored(raw.size());
  cd_ecc_coder::restore_sectors(stripped, restored);
  EXPECT_TRUE(std::ranges::equal(restored, bytes)) << bin;

  // stripped = flag bits + raw data - removed bytes
  auto const flag_bytes = (raw.size() / kSector + 7) / 8;
  auto const removed = raw.size() + flag_bytes - stripped.size();
  EXPECT_EQ(0, removed % kRemovedPerSector) << bin;
  return removed / kRemovedPerSector;
}

} // namespace

// The expected counts come from generate.py, which has its own ECC code; MAME's
// ecc_verify() and chdman agree with them.
TEST(cdimage_ecc_samples, strips_exactly_the_valid_sectors) {
  std::vector<std::pair<std::string, size_t>> const expected{
      {"mode1_good", 32},  {"mode1_good75", 24},     {"mode1_good50", 16},
      {"mode1_good25", 8}, {"mode1_bad", 0},         {"mode2_form1", 32},
      {"mode2_form2", 0},  {"mixed_single_bin", 32}, {"mixed_bad_ecc", 0},
      {"audio_single", 0},
  };

  for (auto const& [dir, count] : expected) {
    EXPECT_EQ(count, stripped_sectors(cdimage_dir / dir / "game.bin")) << dir;
  }
}

TEST(cdimage_ecc_samples, mostly_strippable_agrees_with_the_categorizer) {
  auto mostly = [](std::string const& dir) {
    auto const raw = read_file(cdimage_dir / dir / "game.bin");
    return cd_ecc_coder::mostly_strippable(
        {reinterpret_cast<std::byte const*>(raw.data()), raw.size()});
  };

  EXPECT_TRUE(mostly("mode1_good"));
  EXPECT_TRUE(mostly("mode1_good50"));
  EXPECT_FALSE(mostly("mode1_good25"));
  EXPECT_FALSE(mostly("mode1_bad"));
  EXPECT_FALSE(mostly("mode2_form2"));
}

// --- the cd-ecc-coder compression algorithm
// -------------------------------------

TEST(cdimage_ecc_samples, memory_estimate_includes_zstd_workspace) {
  block_compressor const low{"cd-ecc-coder:level=1"};
  block_compressor const high{"cd-ecc-coder:level=22"};
  constexpr size_t kSmall{1 << 15};
  constexpr size_t kLarge{1 << 23};
  auto const small = high.estimate_memory_usage(kSmall);
  auto const large = high.estimate_memory_usage(kLarge);

  EXPECT_GT(small, 2 * kSmall);
  EXPECT_GT(large, low.estimate_memory_usage(kLarge));
  EXPECT_GT(large - 2 * kLarge, small - 2 * kSmall);
}

namespace {

shared_byte_buffer read_sample(std::string const& dir) {
  auto const raw = read_file(cdimage_dir / dir / "game.bin");
  auto buf = malloc_byte_buffer::create();
  buf.resize(raw.size());
  std::ranges::copy(raw, buf.data());
  return buf.share();
}

} // namespace

TEST(cd_ecc_coder_codec, round_trips_at_every_level_kind) {
  for (auto const* spec : {"cd-ecc-coder", "cd-ecc-coder:level=1",
                           "cd-ecc-coder:level=16", "cd-ecc-coder:level=22"}) {
    block_compressor const bc{spec};
    EXPECT_EQ(compression_type::CD_ECC_CODER, bc.type());

    for (auto const* dir :
         {"mode1_good", "mode1_good50", "mode1_bad", "mode2_form1",
          "mixed_single_bin", "audio_single"}) {
      auto const input = read_sample(dir);
      shared_byte_buffer compressed;

      try {
        compressed = bc.compress(input);
      } catch (bad_compression_ratio_error const&) {
        continue; // stored uncompressed by DwarFS; nothing to decode
      }

      auto const output =
          block_decompressor::decompress(bc.type(), compressed.span());

      ASSERT_EQ(input.size(), output.size()) << spec << " " << dir;
      EXPECT_TRUE(std::ranges::equal(input.span(), output.span()))
          << spec << " " << dir;
    }
  }
}

TEST(cd_ecc_coder_codec, saves_the_ecc_bytes_compared_to_zstd) {
  auto const input = read_sample("mode1_good");

  auto const coder = block_compressor{"cd-ecc-coder:level=5"}.compress(input);
  auto const zstd = block_compressor{"zstd:level=5"}.compress(input);

  // sync and ECC are 288 bytes in each of the 32 sectors
  EXPECT_LT(coder.size() + kData * kRemovedPerSector - 100, zstd.size());
}

TEST(cd_ecc_coder_codec, nothing_is_saved_without_valid_ecc) {
  auto const input = read_sample("mode1_bad");

  auto const coder = block_compressor{"cd-ecc-coder:level=5"}.compress(input);
  auto const zstd = block_compressor{"zstd:level=5"}.compress(input);

  EXPECT_LE(coder.size(), zstd.size() + 16);
  EXPECT_GE(coder.size() + 64, zstd.size());
}

TEST(cd_ecc_coder_codec, rejects_invalid_options) {
  EXPECT_ANY_THROW(block_compressor{"cd-ecc-coder:level=0"});
  EXPECT_ANY_THROW(block_compressor{"cd-ecc-coder:level=1000"});
  EXPECT_ANY_THROW(block_compressor{"cd-ecc-coder:bogus"});
}

TEST(cd_ecc_coder_codec, requires_sector_sized_units) {
  block_compressor const bc{"cd-ecc-coder"};

  EXPECT_EQ(kSector, bc.get_compression_constraints("").granularity);
  EXPECT_EQ(R"({"sector_size":["set",[2352]]})", bc.metadata_requirements());
}

TEST(cd_ecc_coder_codec, rejects_corrupt_input) {
  auto const input = read_sample("mode1_good");
  auto const compressed = block_compressor{"cd-ecc-coder"}.compress(input);

  std::vector<uint8_t> damaged(compressed.span().begin(),
                               compressed.span().end());
  damaged.resize(damaged.size() / 2);
  EXPECT_ANY_THROW(block_decompressor::decompress(
      compression_type::CD_ECC_CODER, std::span<uint8_t const>{damaged}));

  // a size that is far too large for the data must not be trusted
  std::vector<uint8_t> bogus{0xff, 0xff, 0xff, 0x7f, 1, 2, 3};
  EXPECT_ANY_THROW(block_decompressor::decompress(
      compression_type::CD_ECC_CODER, std::span<uint8_t const>{bogus}));
}

