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

// True if the sector's sync, mode, EDC and ECC can all be regenerated exactly.
bool can_strip_sector(std::span<std::byte const> sector);

// One flag byte per whole sector, then each sector (only address and payload
// if it can be regenerated; no address if it follows the previous one), then
// any trailing partial sector.
std::vector<std::byte> strip_sectors(std::span<std::byte const> raw);

// Throws std::invalid_argument unless `stripped` matches `raw.size()`.
void restore_sectors(std::span<std::byte const> stripped,
                     std::span<std::byte> raw);

} // namespace dwarfs::cd_ecc_coder
