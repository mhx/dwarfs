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
  auto const s = valid_sector(std::byte{1});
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
    bad.back() ^= std::byte{1};
    raw.insert(raw.end(), bad.begin(), bad.end());
    raw.insert(raw.end(), {std::byte{1}, std::byte{2}, std::byte{3}});

    auto const stripped = strip_sectors(raw);

    EXPECT_EQ(raw.size() + 1 - 12 - kEccSize, stripped.size());
    EXPECT_EQ(raw, restored(stripped, raw.size()));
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

constexpr size_t kStrippedSize{kSectorSize - 12 - kEccSize};

// bitmap byte + sector body
bool was_stripped(std::vector<std::byte> const& sector) {
  auto const out = strip_sectors(sector);
  EXPECT_EQ(sector, restored(out, sector.size()));
  return out.size() == 1 + kStrippedSize;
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

TEST(cd_ecc_coder, keeps_sector_without_ecc_such_as_mode2_form2) {
  auto s = valid_sector(std::byte{2});
  for (size_t i = kEccOffset; i < kSectorSize; ++i) {
    s[i] = static_cast<std::byte>(i * 31 + 5);
  }
  EXPECT_FALSE(was_stripped(s));
}

TEST(cd_ecc_coder, strips_mode2_form1_and_unusual_mode_bytes) {
  for (uint8_t const mode : {0, 1, 2, 3}) {
    EXPECT_TRUE(was_stripped(valid_sector(std::byte{mode}))) << int{mode};
  }
}

TEST(cd_ecc_coder, mostly_strippable_follows_the_majority) {
  auto const good = valid_sector(std::byte{1});
  auto bad = good;
  bad.back() ^= std::byte{1};

  auto join = [](auto const&... sectors) {
    std::vector<std::byte> out;
    (out.insert(out.end(), sectors.begin(), sectors.end()), ...);
    return out;
  };

  EXPECT_FALSE(mostly_strippable({}));
  EXPECT_FALSE(mostly_strippable(std::vector<std::byte>(100)));
  EXPECT_TRUE(mostly_strippable(good));
  EXPECT_FALSE(mostly_strippable(bad));
  EXPECT_TRUE(mostly_strippable(join(good, bad)));
  EXPECT_FALSE(mostly_strippable(join(bad, bad, good)));
  EXPECT_TRUE(mostly_strippable(join(bad, good, good)));
}
