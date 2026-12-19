// SPDX-License-Identifier: MIT
// ECC generation is based on MAME src/lib/util/cdrom.cpp, copyright Aaron Giles
#pragma once

#include <cstddef>
#include <span>
#include <vector>

namespace dwarfs::cd_ecc_coder {

constexpr inline size_t kSectorSize{2352};
constexpr inline size_t kSyncSize{12};
constexpr inline size_t kEccOffset{2076};
constexpr inline size_t kEccSize{kSectorSize - kEccOffset};

// Computes the P and Q parity into the last kEccSize bytes of `sector`.
void generate_ecc(std::span<std::byte, kSectorSize> sector);

// True if one sector can lose its sync and ECC bytes.
bool can_strip_sector(std::span<std::byte const> sector);

// True if at least half of the whole sectors can be stripped; false for
// input without a whole sector.
bool mostly_strippable(std::span<std::byte const> raw);

// One flag bit per whole sector, then each sector (without sync and ECC if its
// flag is set), then any trailing partial sector.
std::vector<std::byte> strip_sectors(std::span<std::byte const> raw);

// Throws std::invalid_argument unless `stripped` matches `raw.size()`.
void restore_sectors(std::span<std::byte const> stripped,
                     std::span<std::byte> raw);

} // namespace dwarfs::cd_ecc_coder
