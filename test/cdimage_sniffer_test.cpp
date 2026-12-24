/* SPDX-License-Identifier: GPL-3.0-or-later */

#include <cstdint>
#include <span>
#include <vector>

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include "../src/writer/categorizer/cdimage/disc_sniffer.h"

using namespace dwarfs::writer::cdimage;
using testing::ElementsAre;
using testing::IsEmpty;

namespace {

constexpr size_t kRaw{2352};
constexpr size_t kCooked{2048};

using bytes = std::vector<std::byte>;

bytes data_sector(uint8_t mode = 1) {
  bytes s(kRaw, std::byte{0x55});
  s[0] = std::byte{0};
  for (size_t i = 1; i <= 10; ++i) {
    s[i] = std::byte{0xff};
  }
  s[11] = std::byte{0};
  s[15] = std::byte{mode};
  return s;
}

bytes audio_sector() { return bytes(kRaw, std::byte{0x11}); }

bytes sectors(bytes const& sector, size_t count) {
  bytes out;
  for (size_t i = 0; i < count; ++i) {
    out.insert(out.end(), sector.begin(), sector.end());
  }
  return out;
}

bytes cat(bytes a, bytes const& b) {
  a.insert(a.end(), b.begin(), b.end());
  return a;
}

bytes iso(size_t sector_count, size_t descriptor_sector = 16,
          uint8_t type = 1) {
  bytes b(sector_count * kCooked, std::byte{0x33});
  auto* d = b.data() + descriptor_sector * kCooked;
  d[0] = std::byte{type};
  d[1] = std::byte{'C'};
  d[2] = std::byte{'D'};
  d[3] = std::byte{'0'};
  d[4] = std::byte{'0'};
  d[5] = std::byte{'1'};
  d[6] = std::byte{1};
  d[7] = std::byte{0};
  return b;
}

// counts what is read
struct reader {
  explicit reader(bytes const& b)
      : data{b} {}

  std::span<std::byte const> operator()(uint64_t offset, size_t length) {
    EXPECT_LE(offset + length, data.size());
    ++reads;
    total += length;
    return {data.data() + offset, length};
  }

  read_function fn() {
    return [this](uint64_t o, size_t l) { return (*this)(o, l); };
  }

  bytes const& data;
  size_t reads{0};
  size_t total{0};
};

image_kind kind(bytes const& b) {
  reader r{b};
  return detect_image_kind(b.size(), r.fn());
}

std::vector<region> regions(bytes const& b) {
  reader r{b};
  return sniff_regions(b.size(), r.fn());
}

} // namespace

// --- raw images -------------------------------------------------------------

TEST(cdimage_sniffer, raw_mode1_and_mode2) {
  EXPECT_EQ(image_kind::raw_bin, kind(data_sector(1)));
  EXPECT_EQ(image_kind::raw_bin, kind(data_sector(2)));
  EXPECT_EQ(image_kind::raw_bin, kind(sectors(data_sector(1), 40)));
}

TEST(cdimage_sniffer, other_mode_bytes_are_not_raw_images) {
  for (uint8_t mode : {0, 3, 4, 0x80, 0xff}) {
    EXPECT_EQ(image_kind::unknown, kind(data_sector(mode))) << int{mode};
  }
}

TEST(cdimage_sniffer, the_size_must_be_whole_sectors) {
  auto b = sectors(data_sector(), 3);
  b.push_back(std::byte{0});
  EXPECT_EQ(image_kind::unknown, kind(b));
  b.resize(2 * kRaw - 1);
  EXPECT_EQ(image_kind::unknown, kind(b));
  EXPECT_EQ(image_kind::unknown, kind(bytes{}));
  EXPECT_EQ(image_kind::unknown, kind(bytes(15, std::byte{0})));
}

TEST(cdimage_sniffer, every_byte_of_the_sync_pattern_counts) {
  for (size_t i = 0; i < 12; ++i) {
    auto s = data_sector();
    s[i] ^= std::byte{0x01};
    EXPECT_EQ(image_kind::unknown, kind(s)) << i;
  }
}

TEST(cdimage_sniffer, audio_alone_is_not_recognized) {
  EXPECT_EQ(image_kind::unknown, kind(sectors(audio_sector(), 16)));
}

// --- cooked images ----------------------------------------------------------

TEST(cdimage_sniffer, volume_descriptor_in_sector_16_17_or_18) {
  EXPECT_EQ(image_kind::iso, kind(iso(24, 16)));
  EXPECT_EQ(image_kind::iso, kind(iso(24, 17))); // after a boot record
  EXPECT_EQ(image_kind::iso, kind(iso(24, 18)));
  EXPECT_EQ(image_kind::unknown, kind(iso(24, 19)));
  EXPECT_EQ(image_kind::unknown, kind(iso(24, 15)));
}

TEST(cdimage_sniffer, primary_and_supplementary_descriptors) {
  EXPECT_EQ(image_kind::iso, kind(iso(20, 16, 1)));
  EXPECT_EQ(image_kind::iso, kind(iso(20, 16, 2)));
  EXPECT_EQ(image_kind::unknown, kind(iso(20, 16, 0)));   // boot record only
  EXPECT_EQ(image_kind::unknown, kind(iso(20, 16, 255))); // terminator
  EXPECT_EQ(image_kind::unknown, kind(iso(20, 16, 3)));
}

TEST(cdimage_sniffer, a_damaged_descriptor_is_rejected) {
  for (size_t i = 1; i < 8; ++i) {
    auto b = iso(20);
    b[16 * kCooked + i] ^= std::byte{0x01};
    EXPECT_EQ(image_kind::unknown, kind(b)) << i;
  }
}

TEST(cdimage_sniffer, a_file_too_short_for_the_descriptor) {
  auto b = iso(20);
  b.resize(16 * kCooked + 7);
  EXPECT_EQ(image_kind::unknown, kind(b));
  b.resize(16 * kCooked + 8);
  EXPECT_EQ(image_kind::iso, kind(b)); // the descriptor itself is all it needs
}

TEST(cdimage_sniffer, a_raw_image_is_not_taken_for_an_iso) {
  EXPECT_EQ(image_kind::raw_bin, kind(sectors(data_sector(), 40)));
}

// --- cost -------------------------------------------------------------------

TEST(cdimage_sniffer, small_files_are_rejected_without_reading) {
  bytes b(30000, std::byte{0x42});
  reader r{b};
  EXPECT_EQ(image_kind::unknown, detect_image_kind(b.size(), r.fn()));
  EXPECT_EQ(0, r.reads);
}

TEST(cdimage_sniffer, large_files_are_rejected_after_a_few_bytes) {
  bytes b(20 * 1000 * 1000, std::byte{0x42});
  reader r{b};
  EXPECT_EQ(image_kind::unknown, detect_image_kind(b.size(), r.fn()));
  EXPECT_LE(r.reads, 3);
  EXPECT_LE(r.total, 32);

  bytes whole_sectors(kRaw * 100, std::byte{0x42});
  reader r2{whole_sectors};
  EXPECT_EQ(image_kind::unknown,
            detect_image_kind(whole_sectors.size(), r2.fn()));
  EXPECT_LE(r2.total, 16 + 3 * 8);
}

// --- regions ----------------------------------------------------------------

TEST(cdimage_sniffer, data_only) {
  EXPECT_THAT(regions(sectors(data_sector(), 10)),
              ElementsAre(region{region_kind::sectors, 10 * kRaw}));
}

TEST(cdimage_sniffer, data_then_audio) {
  auto const b = cat(sectors(data_sector(), 10), sectors(audio_sector(), 6));
  EXPECT_THAT(regions(b), ElementsAre(region{region_kind::sectors, 10 * kRaw},
                                      region{region_kind::audio, 6 * kRaw}));
}

TEST(cdimage_sniffer, data_audio_data_audio) {
  auto b = cat(sectors(data_sector(), 8), sectors(audio_sector(), 4));
  b = cat(b, cat(sectors(data_sector(), 8), sectors(audio_sector(), 4)));
  EXPECT_THAT(regions(b), ElementsAre(region{region_kind::sectors, 8 * kRaw},
                                      region{region_kind::audio, 4 * kRaw},
                                      region{region_kind::sectors, 8 * kRaw},
                                      region{region_kind::audio, 4 * kRaw}));
}

TEST(cdimage_sniffer, audio_before_the_data_is_not_recognized) {
  // without a cue sheet nothing tells that this is a CD image
  EXPECT_THAT(
      regions(cat(sectors(audio_sector(), 4), sectors(data_sector(), 8))),
      IsEmpty());
}

TEST(cdimage_sniffer, too_many_runs_are_one_region) {
  bytes b;
  for (int i = 0; i < 300; ++i) {
    b = cat(b, data_sector());
    b = cat(b, audio_sector());
  }
  EXPECT_THAT(regions(b), ElementsAre(region{region_kind::sectors, b.size()}));
}

TEST(cdimage_sniffer, an_iso_is_one_region) {
  auto const b = iso(24);
  EXPECT_THAT(regions(b), ElementsAre(region{region_kind::other, b.size()}));
}

TEST(cdimage_sniffer, files_that_are_not_images_have_no_regions) {
  EXPECT_THAT(regions(bytes(100000, std::byte{0x42})), IsEmpty());
  EXPECT_THAT(regions(bytes{}), IsEmpty());
  EXPECT_THAT(regions(sectors(audio_sector(), 20)), IsEmpty());
}
