/* SPDX-License-Identifier: MIT */

#include <algorithm>
#include <array>
#include <cstddef>
#include <stdexcept>

#include <gtest/gtest.h>

#include <dwarfs/internal/cdimage_ecc.h>

using namespace dwarfs::cd_ecc_coder;

namespace {

std::vector<std::byte> valid_sector(std::byte mode) {
  std::array<std::byte, kSectorSize> s{};
  for (size_t i = 0; i < s.size(); ++i) {
    s[i] = static_cast<std::byte>(i * 7);
  }
  std::fill(s.begin() + 1, s.begin() + 11, std::byte{0xff});
  s[0] = s[11] = std::byte{0};
  s[15] = mode;

  // mode 1 and mode 2 form 1: EDC, then ECC
  bool const is_mode1 = mode == std::byte{1};
  size_t const edc_begin = is_mode1 ? 0 : 16;
  size_t const edc_end = is_mode1 ? 2064 : 2072;
  uint32_t edc{0};
  for (size_t i = edc_begin; i < edc_end; ++i) {
    edc ^= std::to_integer<uint8_t>(s[i]);
    for (int bit = 0; bit < 8; ++bit) {
      edc = (edc >> 1) ^ (edc & 1 ? 0xd8018001 : 0);
    }
  }
  for (size_t i = 0; i < 4; ++i) {
    s[edc_end + i] = static_cast<std::byte>(edc >> (8 * i));
  }
  if (is_mode1) {
    std::fill(s.begin() + 2068, s.begin() + kEccOffset, std::byte{0});
  }

  generate_ecc(s);
  return {s.begin(), s.end()};
}

std::vector<std::byte> restored(std::span<std::byte const> in, size_t size) {
  std::vector<std::byte> out(size);
  restore_sectors(in, out);
  return out;
}

} // namespace

// expected value produced by MAME's ecc_generate()
TEST(cd_ecc_coder, ecc_matches_mame) {
  uint32_t hash{2166136261u};
  std::array<std::byte, kSectorSize> s{};
  for (size_t i = 0; i < s.size(); ++i) {
    s[i] = static_cast<std::byte>(i * 7);
  }
  s[15] = std::byte{1};
  generate_ecc(s);
  // MAME input had no sync pattern; parity does not cover it
  for (size_t i = kEccOffset; i < kSectorSize; ++i) {
    hash = (hash ^ std::to_integer<uint8_t>(s[i])) * 16777619u;
  }
  EXPECT_EQ(0xe9628d4d, hash);
}

TEST(cd_ecc_coder, strips_valid_and_keeps_invalid_sectors) {
  for (uint8_t const mode : {1, 2}) {
    auto raw = valid_sector(std::byte{mode});
    auto bad = raw;
    bad[100] ^= std::byte{1};
    bad.back() ^= std::byte{1};
    raw.insert(raw.end(), bad.begin(), bad.end());
    raw.insert(raw.end(), {std::byte{1}, std::byte{2}, std::byte{3}});

    EXPECT_EQ(raw, restored(strip_sectors(raw), raw.size()));
  }
}

TEST(cd_ecc_coder, handles_empty_input) {
  EXPECT_TRUE(strip_sectors({}).empty());
  EXPECT_TRUE(restored({}, 0).empty());
}

TEST(cd_ecc_coder, rejects_wrong_length) {
  auto const raw = valid_sector(std::byte{1});
  auto stripped = strip_sectors(raw);
  stripped.push_back(std::byte{0});
  EXPECT_THROW(restored(stripped, raw.size()), std::invalid_argument);
  stripped.resize(stripped.size() - 2);
  EXPECT_THROW(restored(stripped, raw.size()), std::invalid_argument);
}

namespace {

// flag byte + address + mode 1 payload, or mode 2 form 1 payload
bool was_stripped(std::vector<std::byte> const& sector) {
  auto const out = strip_sectors(sector);
  EXPECT_EQ(sector, restored(out, sector.size()));
  return out.size() < sector.size();
}

} // namespace

TEST(cd_ecc_coder, keeps_sector_with_damaged_ecc) {
  for (size_t pos : {kEccOffset, kEccOffset + 100, kSectorSize - 1}) {
    auto s = valid_sector(std::byte{1});
    s[pos] ^= std::byte{0x10};
    EXPECT_FALSE(was_stripped(s)) << pos;
  }
}

TEST(cd_ecc_coder, keeps_sector_with_damaged_data_or_sync) {
  for (size_t pos :
       {size_t{0}, size_t{5}, size_t{12}, size_t{16}, size_t{2000}}) {
    auto s = valid_sector(std::byte{1});
    s[pos] ^= std::byte{1};
    EXPECT_FALSE(was_stripped(s)) << pos;
  }
}

// mode 2 parity ignores the header, so a changed header is still consistent
// (MAME's ecc_verify agrees); the header is kept and restored exactly
TEST(cd_ecc_coder, mode2_header_is_not_covered_by_ecc) {
  auto s = valid_sector(std::byte{2});
  s[13] ^= std::byte{1};
  EXPECT_TRUE(was_stripped(s));
}

TEST(cd_ecc_coder, keeps_unknown_mode_bytes) {
  for (uint8_t const mode : {0, 3}) {
    auto s = valid_sector(std::byte{2});
    s[15] = std::byte{mode};
    EXPECT_FALSE(was_stripped(s)) << int{mode};
  }
}

TEST(cd_ecc_coder, predicts_consecutive_addresses) {
  auto first = valid_sector(std::byte{2});
  auto second = first;
  // the mode 2 parity and EDC do not cover the address
  std::ranges::copy(std::array{std::byte{0x00}, std::byte{0x59},
                               std::byte{0x74}},
                    first.begin() + 12);
  std::ranges::copy(std::array{std::byte{0x01}, std::byte{0x00},
                               std::byte{0x00}},
                    second.begin() + 12);
  auto raw = first;
  raw.insert(raw.end(), second.begin(), second.end());

  auto const stripped = strip_sectors(raw);

  // two flag bytes, one address, two form 1 payloads
  EXPECT_EQ(2 + 3 + 2 * 2056, stripped.size());
  EXPECT_EQ(raw, restored(stripped, raw.size()));
}
