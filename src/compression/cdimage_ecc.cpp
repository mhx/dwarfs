/* SPDX-License-Identifier: MIT */

// Compression of raw (2352-byte) CD data sectors: the sync pattern and ECC of
// every sector that can be regenerated exactly are dropped before zstd.

#include <algorithm>
#include <array>
#include <cstdint>
#include <span>
#include <stdexcept>

#include <fmt/format.h>
#include <nlohmann/json.hpp>
#include <zstd.h>

#include <dwarfs/compressor_factory.h>
#include <dwarfs/decompressor_factory.h>
#include <dwarfs/error.h>
#include <dwarfs/malloc_byte_buffer.h>
#include <dwarfs/option_map.h>
#include <dwarfs/varint.h>

#include "base.h"
#include "zstd_workspace.h"
#include <dwarfs/internal/cdimage_ecc.h>

namespace dwarfs {

namespace cd_ecc_coder {

namespace {

constexpr std::array<std::byte, kSyncSize> kSync{
    std::byte{0x00}, std::byte{0xff}, std::byte{0xff}, std::byte{0xff},
    std::byte{0xff}, std::byte{0xff}, std::byte{0xff}, std::byte{0xff},
    std::byte{0xff}, std::byte{0xff}, std::byte{0xff}, std::byte{0x00}};
constexpr size_t kHeaderOffset{12};
constexpr size_t kHeaderSize{4};
constexpr size_t kModeOffset{15};
constexpr size_t kPayloadSize{kEccOffset - kSync.size()};
constexpr size_t kPCount{86};
constexpr size_t kPLength{24};
constexpr size_t kQCount{52};
constexpr size_t kQLength{43};
constexpr size_t kQSpan{kPCount * (kPLength + 2)}; // data plus P parity
constexpr size_t kQOffset{kEccOffset + 2 * kPCount};

struct gf_tables {
  std::array<uint8_t, 256> times2{};
  std::array<uint8_t, 256> div3{};
};

constexpr gf_tables make_tables() {
  gf_tables t;
  for (unsigned i = 0; i < 256; ++i) {
    auto const x = static_cast<uint8_t>((i << 1) ^ (i & 0x80 ? 0x11d : 0));
    t.times2[i] = x;
    t.div3[i ^ x] = static_cast<uint8_t>(i);
  }
  return t;
}

constexpr gf_tables kGf{make_tables()};

template <typename OffsetFn>
void parity(std::span<std::byte, kSectorSize> sector, size_t length,
            OffsetFn offset, std::byte& out1, std::byte& out2) {
  // mode 2 computes parity as if the header were zero
  bool const skip_header = sector[kModeOffset] == std::byte{2};
  std::byte a{0};
  std::byte b{0};

  for (size_t i = 0; i < length; ++i) {
    auto const pos = offset(i);
    auto const v = skip_header && pos < kHeaderSize
                       ? std::byte{0}
                       : sector[kHeaderOffset + pos];

    a = std::byte{kGf.times2[std::to_integer<uint8_t>(a ^ v)]};
    b ^= v;
  }

  out1 = std::byte{kGf.div3[std::to_integer<uint8_t>(
      std::byte{kGf.times2[std::to_integer<uint8_t>(a)]} ^ b)]};

  out2 = out1 ^ b;
}

bool can_strip(std::span<std::byte const, kSectorSize> sector) {
  if (!std::ranges::equal(sector.first<kSync.size()>(), kSync)) {
    return false;
  }
  std::array<std::byte, kSectorSize> copy;
  std::ranges::copy(sector, copy.begin());
  generate_ecc(copy);
  return std::ranges::equal(sector, copy);
}

size_t bitmap_size(size_t raw_size) { return (raw_size / kSectorSize + 7) / 8; }

size_t max_stripped_size(size_t raw_size) {
  return bitmap_size(raw_size) + raw_size;
}

} // namespace

void generate_ecc(std::span<std::byte, kSectorSize> sector) {
  for (size_t n = 0; n < kPCount; ++n) {
    parity(
        sector, kPLength, [n](size_t i) { return n + kPCount * i; },
        sector[kEccOffset + n], sector[kEccOffset + kPCount + n]);
  }
  // Q covers P, so it must be computed second
  for (size_t n = 0; n < kQCount; ++n) {
    parity(
        sector, kQLength,
        [n](size_t i) {
          return (kPCount * (n / 2) + (kPCount + 2) * i) % kQSpan + n % 2;
        },
        sector[kQOffset + n], sector[kQOffset + kQCount + n]);
  }
}

bool can_strip_sector(std::span<std::byte const> sector) {
  return can_strip(sector.first<kSectorSize>());
}

bool mostly_strippable(std::span<std::byte const> raw) {
  auto const total = raw.size() / kSectorSize;
  size_t strippable{0};
  size_t other{0};

  for (size_t i = 0; i < total; ++i) {
    if (can_strip(raw.subspan(i * kSectorSize).first<kSectorSize>())) {
      ++strippable;
    } else {
      ++other;
    }
    // the outcome cannot change once either side has half of the sectors
    if (2 * strippable >= total) {
      return true;
    }
    if (2 * other > total) {
      return false;
    }
  }

  return false;
}

std::vector<std::byte> strip_sectors(std::span<std::byte const> raw) {
  std::vector<std::byte> out(bitmap_size(raw.size()));
  out.reserve(max_stripped_size(raw.size()));

  for (size_t i = 0; i < raw.size() / kSectorSize; ++i) {
    auto const sector = raw.subspan(i * kSectorSize).first<kSectorSize>();
    std::span<std::byte const> keep{sector};

    if (can_strip(sector)) {
      out[i / 8] |= std::byte{1} << (i % 8);
      keep = keep.subspan(kSync.size(), kPayloadSize);
    }

    out.insert(out.end(), keep.begin(), keep.end());
  }

  auto const tail = raw.last(raw.size() % kSectorSize);
  out.insert(out.end(), tail.begin(), tail.end());

  return out;
}

void restore_sectors(std::span<std::byte const> stripped,
                     std::span<std::byte> raw) {
  auto take = [&stripped](size_t n) {
    if (n > stripped.size()) {
      throw std::invalid_argument("truncated sector data");
    }
    auto const head = stripped.first(n);
    stripped = stripped.subspan(n);
    return head;
  };

  auto const flags = take(bitmap_size(raw.size()));

  for (size_t i = 0; i < raw.size() / kSectorSize; ++i) {
    auto const sector = raw.subspan(i * kSectorSize).first<kSectorSize>();
    if ((flags[i / 8] & (std::byte{1} << (i % 8))) != std::byte{0}) {
      std::ranges::copy(kSync, sector.begin());
      std::ranges::copy(take(kPayloadSize), sector.begin() + kSync.size());
      generate_ecc(sector);
    } else {
      std::ranges::copy(take(kSectorSize), sector.begin());
    }
  }

  auto const tail = raw.last(raw.size() % kSectorSize);
  std::ranges::copy(take(tail.size()), tail.begin());

  if (!stripped.empty()) {
    throw std::invalid_argument("excess sector data");
  }
}

} // namespace cd_ecc_coder

namespace {

using cd_ecc_coder::kSectorSize;

constexpr int kDefaultLevel{19};

class cd_ecc_coder_block_compressor final : public block_compressor::impl {
 public:
  explicit cd_ecc_coder_block_compressor(option_map& om)
      : level_{om.get<int>("level", kDefaultLevel)} {
    if (level_ < 1 || level_ > ZSTD_maxCLevel()) {
      DWARFS_THROW(runtime_error,
                   fmt::format("[CD-ECC-CODER] invalid level: {}", level_));
    }
  }

  std::unique_ptr<block_compressor::impl> clone() const override {
    return std::make_unique<cd_ecc_coder_block_compressor>(*this);
  }

  shared_byte_buffer compress(shared_byte_buffer const& data,
                              std::string const* /*metadata*/) const override {
    auto const stripped =
        cd_ecc_coder::strip_sectors(std::as_bytes(data.span()));

    auto out = malloc_byte_buffer::create();
    out.resize(varint::max_size + ZSTD_compressBound(stripped.size()));
    auto const header = varint::encode(data.size(), out.data());

    auto const size = ZSTD_compress(out.data() + header, out.size() - header,
                                    stripped.data(), stripped.size(), level_);

    if (ZSTD_isError(size)) {
      DWARFS_THROW(runtime_error, fmt::format("[CD-ECC-CODER] zstd error: {}",
                                              ZSTD_getErrorName(size)));
    }
    if (header + size >= data.size()) {
      throw bad_compression_ratio_error();
    }

    out.resize(header + size);
    out.shrink_to_fit();
    return out.share();
  }

  compression_type type() const override {
    return compression_type::CD_ECC_CODER;
  }

  std::string describe() const override {
    return fmt::format("cd-ecc-coder [level={}]", level_);
  }

  std::string metadata_requirements() const override {
    return nlohmann::json{{"sector_size", {"set", {kSectorSize}}}}.dump();
  }

  compression_constraints
  get_compression_constraints(std::string const&) const override {
    compression_constraints cc;
    cc.granularity = kSectorSize;
    return cc;
  }

  size_t estimate_memory_usage(size_t data_size) const override {
    auto const stripped_size = cd_ecc_coder::max_stripped_size(data_size);
    return estimate_zstd_workspace(level_, stripped_size) + stripped_size +
           ZSTD_compressBound(stripped_size) + varint::max_size;
  }

  static std::string options() {
    return fmt::format("level=[1..{}]", ZSTD_maxCLevel());
  }

 private:
  int const level_;
};

class cd_ecc_coder_block_decompressor final : public block_decompressor_base {
 public:
  explicit cd_ecc_coder_block_decompressor(std::span<uint8_t const> data)
      : uncompressed_size_{varint::decode(data)}
      , data_{std::as_bytes(data)} {}

  compression_type type() const override {
    return compression_type::CD_ECC_CODER;
  }

  std::optional<std::string> metadata() const override {
    return nlohmann::json{{"sector_size", kSectorSize}}.dump();
  }

  bool decompress_frame(size_t) override {
    DWARFS_CHECK(decompressed_, "decompression not started");

    // the stripped form is never larger than the flag bits plus the raw data
    auto const max_size = uncompressed_size_ + uncompressed_size_ / 8 + 1;
    auto const stripped_size =
        ZSTD_getFrameContentSize(data_.data(), data_.size());

    // also rejects the ZSTD_CONTENTSIZE_* error values
    if (stripped_size > max_size) {
      DWARFS_THROW(runtime_error, "[CD-ECC-CODER] invalid content size");
    }

    std::vector<std::byte> stripped(stripped_size);

    if (auto const rv = ZSTD_decompress(stripped.data(), stripped.size(),
                                        data_.data(), data_.size());
        ZSTD_isError(rv) || rv != stripped.size()) {
      DWARFS_THROW(runtime_error, "[CD-ECC-CODER] corrupt zstd frame");
    }

    decompressed_.resize(uncompressed_size_);
    cd_ecc_coder::restore_sectors(stripped,
                                  std::as_writable_bytes(decompressed_.span()));
    return true;
  }

  size_t uncompressed_size() const override { return uncompressed_size_; }

 private:
  uint64_t const uncompressed_size_;
  std::span<std::byte const> data_;
};

template <typename Base>
class cd_ecc_coder_info : public Base {
 public:
  static constexpr compression_type type{compression_type::CD_ECC_CODER};

  std::string_view name() const override { return "cd-ecc-coder"; }

  std::string_view description() const override {
    static std::string const s_desc{
        fmt::format("CD sector ECC removal and ZSTD compression (libzstd {})",
                    ::ZSTD_versionString())};
    return s_desc;
  }

  std::set<std::string> library_dependencies() const override {
    return {fmt::format("libzstd-{}", ::ZSTD_versionString())};
  }
};

class cd_ecc_coder_compressor_factory final
    : public cd_ecc_coder_info<compressor_factory> {
 public:
  std::span<std::string const> options() const override { return options_; }

  bool is_experimental() const override { return false; }

  std::unique_ptr<block_compressor::impl>
  create(option_map& om) const override {
    return std::make_unique<cd_ecc_coder_block_compressor>(om);
  }

 private:
  std::vector<std::string> const options_{
      cd_ecc_coder_block_compressor::options()};
};

class cd_ecc_coder_decompressor_factory final
    : public cd_ecc_coder_info<decompressor_factory> {
 public:
  std::unique_ptr<block_decompressor::impl>
  create(std::span<uint8_t const> data) const override {
    return std::make_unique<cd_ecc_coder_block_decompressor>(data);
  }
};

} // namespace

REGISTER_COMPRESSOR_FACTORY(cd_ecc_coder_compressor_factory)
REGISTER_DECOMPRESSOR_FACTORY(cd_ecc_coder_decompressor_factory)

} // namespace dwarfs
