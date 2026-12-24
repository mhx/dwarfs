/* SPDX-License-Identifier: GPL-3.0-or-later */

// Image detection after CHDStudio (RawCdImageDetector, DiscImageSignature).

#include "disc_sniffer.h"

#include <algorithm>
#include <array>
#include <span>
#include <string_view>

namespace dwarfs::writer::cdimage {

namespace {

constexpr uint64_t kRawSectorSize{2352};
constexpr uint64_t kCookedSectorSize{2048};
constexpr size_t kModeOffset{15}; // 12 sync bytes and 3 address bytes
constexpr size_t kHeaderSizeBytes{kModeOffset + 1};
constexpr uint64_t kFirstVolumeDescriptorSector{16};
constexpr uint64_t kLastVolumeDescriptorSector{18};
constexpr size_t kDescriptorSizeBytes{8};
constexpr uint8_t kMode1{1};
constexpr uint8_t kMode2{2};
constexpr uint8_t kVolumeDescriptorPrimary{1};
constexpr uint8_t kVolumeDescriptorSupplementary{2};
constexpr uint8_t kVolumeDescriptorVersion{1};
constexpr std::string_view kIsoId{"CD001"};

// more runs than this are most likely not tracks, but damaged sectors
constexpr size_t kMaxRunCount{256};

constexpr std::array<std::byte, 12> kSyncMark{
    std::byte{0x00}, std::byte{0xFF}, std::byte{0xFF}, std::byte{0xFF},
    std::byte{0xFF}, std::byte{0xFF}, std::byte{0xFF}, std::byte{0xFF},
    std::byte{0xFF}, std::byte{0xFF}, std::byte{0xFF}, std::byte{0x00}};

bool has_sync_mark(std::span<std::byte const> bytes) {
  return bytes.size() >= kSyncMark.size() &&
         std::equal(kSyncMark.begin(), kSyncMark.end(), bytes.begin());
}

// a raw CD sector is 2352 bytes with a mode byte of 1 (Mode 1) or 2 (Mode 2)
template <typename ReadFunction>
bool is_raw_bin(uint64_t size_bytes, ReadFunction const& read) {
  if (size_bytes == 0 || size_bytes % kRawSectorSize != 0) {
    return false;
  }

  auto const header = read(0, kHeaderSizeBytes);

  if (!has_sync_mark(header)) {
    return false;
  }

  auto const mode = std::to_integer<uint8_t>(header[kModeOffset]);
  return mode == kMode1 || mode == kMode2;
}

bool is_volume_descriptor(std::span<std::byte const> d) {
  return d.size() >= kDescriptorSizeBytes &&
         (d[0] == std::byte{kVolumeDescriptorPrimary} ||
          d[0] == std::byte{kVolumeDescriptorSupplementary}) &&
         std::ranges::equal(d.subspan(1, kIsoId.size()),
                            std::as_bytes(std::span{kIsoId})) &&
         d[6] == std::byte{kVolumeDescriptorVersion} && d[7] == std::byte{0};
}

template <typename ReadFunction>
bool is_cooked_iso(uint64_t size_bytes, ReadFunction const& read) {
  for (auto sector = kFirstVolumeDescriptorSector;
       sector <= kLastVolumeDescriptorSector; ++sector) {
    auto const offset_bytes = sector * kCookedSectorSize;

    if (size_bytes < offset_bytes + kDescriptorSizeBytes) {
      return false;
    }

    if (is_volume_descriptor(read(offset_bytes, kDescriptorSizeBytes))) {
      return true;
    }
  }

  return false;
}

// runs of sectors with a sync pattern (data) and without one (audio)
template <typename ReadFunction>
std::vector<region>
split_raw_image(uint64_t size_bytes, ReadFunction const& read) {
  std::vector<region> regions;

  using enum region_kind;

  for (uint64_t offset_bytes = 0; offset_bytes < size_bytes;
       offset_bytes += kRawSectorSize) {
    auto const kind =
        has_sync_mark(read(offset_bytes, kSyncMark.size())) ? sectors : audio;

    if (!regions.empty() && regions.back().kind == kind) {
      regions.back().size_bytes += kRawSectorSize;
    } else {
      regions.push_back({kind, kRawSectorSize});

      if (regions.size() > kMaxRunCount) {
        // too fragmented to be a disc layout: treat the whole file as data
        regions = {region{sectors, size_bytes}};
        break;
      }
    }
  }

  return regions;
}

} // namespace

image_kind detect_image_kind(uint64_t size_bytes, read_function const& read) {

  using enum image_kind;

  if (is_raw_bin(size_bytes, read)) {
    return raw_bin;
  }

  if (is_cooked_iso(size_bytes, read)) {
    return iso;
  }

  return unknown;
}

std::vector<region>
sniff_regions(uint64_t size_bytes, read_function const& read) {

  using enum image_kind;

  switch (detect_image_kind(size_bytes, read)) {
  case raw_bin:
    return split_raw_image(size_bytes, read);
  case iso:
    return {{region_kind::other, size_bytes}};
  case unknown:
    break;
  }

  return {};
}

} // namespace dwarfs::writer::cdimage
