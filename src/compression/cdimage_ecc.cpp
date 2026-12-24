/* SPDX-License-Identifier: MIT */

// Compression of raw (2352-byte) CD data sectors: everything that can be
// regenerated exactly (sync, mode, EDC, ECC, sequential addresses) is dropped
// before zstd.

#include <algorithm>
#include <array>
#include <cstdint>
#include <optional>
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
constexpr size_t kAddressSize{3};
constexpr size_t kModeOffset{15};
constexpr size_t kPayloadOffset{16}; // includes the mode 2 subheader
constexpr size_t kSubheaderOffset{16};
constexpr size_t kEdcSize{4};
constexpr size_t kMode1EdcOffset{2064};
constexpr size_t kForm1EdcOffset{2072};
constexpr size_t kForm2EdcOffset{2348};
constexpr uint32_t kEdcPolynomial{0xd8018001};
constexpr unsigned kFramesPerSecond{75};
constexpr unsigned kSecondsPerMinute{60};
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

constexpr std::array<uint32_t, 256> make_edc_table() {
  std::array<uint32_t, 256> table{};
  for (uint32_t i = 0; i < table.size(); ++i) {
    uint32_t edc{i};
    for (int bit = 0; bit < 8; ++bit) {
      edc = (edc >> 1) ^ (edc & 1 ? kEdcPolynomial : 0);
    }
    table[i] = edc;
  }
  return table;
}

constexpr auto kEdcTable{make_edc_table()};

// stores the little-endian EDC of [begin, end) at `end`
void write_edc(std::span<std::byte, kSectorSize> sector, size_t begin,
               size_t end) {
  uint32_t edc{0};
  for (auto const b : sector.subspan(begin, end - begin)) {
    edc = (edc >> 8) ^ kEdcTable[(edc ^ std::to_integer<uint8_t>(b)) & 0xff];
  }
  for (size_t i = 0; i < kEdcSize; ++i) {
    sector[end + i] = static_cast<std::byte>(edc >> (8 * i));
  }
}

template <typename OffsetFn>
void compute_parity(std::span<std::byte, kSectorSize> sector, size_t num_bytes,
                    OffsetFn offset, std::byte& out_p, std::byte& out_q) {
  // mode 2 computes parity as if the header were zero
  bool const skip_header = sector[kModeOffset] == std::byte{2};
  std::byte a{0};
  std::byte b{0};

  for (size_t i = 0; i < num_bytes; ++i) {
    auto const pos = offset(i);
    auto const v = skip_header && pos < kHeaderSize
                       ? std::byte{0}
                       : sector[kHeaderOffset + pos];

    a = std::byte{kGf.times2[std::to_integer<uint8_t>(a ^ v)]};
    b ^= v;
  }

  out_p = std::byte{kGf.div3[std::to_integer<uint8_t>(
      std::byte{kGf.times2[std::to_integer<uint8_t>(a)]} ^ b)]};

  out_q = out_p ^ b;
}

enum class sector_kind : uint8_t {
  raw,
  mode1,
  mode2_form1,
  mode2_form2,
  mode2_form2_no_edc,
};

constexpr uint8_t kKindMask{0x07};
constexpr uint8_t kPredictedAddress{0x08};

using address = std::array<std::byte, kAddressSize>;

size_t payload_end(sector_kind kind) {
  switch (kind) {
  case sector_kind::mode1:
    return kMode1EdcOffset;
  case sector_kind::mode2_form1:
    return kForm1EdcOffset;
  case sector_kind::mode2_form2:
  case sector_kind::mode2_form2_no_edc:
    return kForm2EdcOffset;
  case sector_kind::raw:
    break;
  }
  throw std::invalid_argument("invalid sector kind");
}

// Fills in everything but address and payload, which must already be present.
void regenerate(std::span<std::byte, kSectorSize> sector, sector_kind kind) {
  std::ranges::copy(kSync, sector.begin());
  sector[kModeOffset] =
      std::byte{kind == sector_kind::mode1 ? uint8_t{1} : uint8_t{2}};

  switch (kind) {
  case sector_kind::mode1:
    write_edc(sector, 0, kMode1EdcOffset);
    std::ranges::fill(sector.begin() + kMode1EdcOffset + kEdcSize,
                      sector.begin() + kEccOffset, std::byte{0});
    generate_ecc(sector);
    break;
  case sector_kind::mode2_form1:
    write_edc(sector, kSubheaderOffset, kForm1EdcOffset);
    generate_ecc(sector);
    break;
  case sector_kind::mode2_form2:
    write_edc(sector, kSubheaderOffset, kForm2EdcOffset);
    break;
  case sector_kind::mode2_form2_no_edc:
    std::ranges::fill(sector.subspan(kForm2EdcOffset), std::byte{0});
    break;
  case sector_kind::raw:
    break;
  }
}

bool regenerates(std::span<std::byte const, kSectorSize> sector,
                 sector_kind kind) {
  std::array<std::byte, kSectorSize> copy;
  std::ranges::copy(sector, copy.begin());
  regenerate(copy, kind);
  return std::ranges::equal(sector, copy);
}

sector_kind classify(std::span<std::byte const, kSectorSize> sector) {
  using enum sector_kind;

  if (!std::ranges::equal(sector.first<kSyncSize>(), kSync)) {
    return raw;
  }
  if (sector[kModeOffset] == std::byte{1}) {
    return regenerates(sector, mode1) ? mode1 : raw;
  }
  if (sector[kModeOffset] == std::byte{2}) {
    for (auto const kind : {mode2_form1, mode2_form2, mode2_form2_no_edc}) {
      if (regenerates(sector, kind)) {
        return kind;
      }
    }
  }
  return raw;
}

address address_of(std::span<std::byte const, kSectorSize> sector) {
  address result;
  std::ranges::copy(sector.subspan<kHeaderOffset, kAddressSize>(),
                    result.begin());
  return result;
}

// The BCD minute:second:frame that follows `previous`. Defined for any bytes,
// as the same value is computed when restoring.
address next_address(address const& previous) {
  auto const from_bcd = [](std::byte b) {
    auto const v = std::to_integer<unsigned>(b);
    return (v >> 4) * 10 + (v & 0x0f);
  };
  auto const to_bcd = [](unsigned v) {
    return static_cast<std::byte>(((v / 10) << 4) | (v % 10));
  };

  auto const total =
      (from_bcd(previous[0]) * kSecondsPerMinute + from_bcd(previous[1])) *
          kFramesPerSecond +
      from_bcd(previous[2]) + 1;
  auto const seconds = total / kFramesPerSecond;

  return {to_bcd(seconds / kSecondsPerMinute),
          to_bcd(seconds % kSecondsPerMinute),
          to_bcd(total % kFramesPerSecond)};
}

size_t compute_flags_size_bytes(size_t raw_size_bytes) {
  return raw_size_bytes / kSectorSize;
}

size_t compute_max_stripped_size_bytes(size_t raw_size_bytes) {
  return compute_flags_size_bytes(raw_size_bytes) + raw_size_bytes;
}

} // namespace

void generate_ecc(std::span<std::byte, kSectorSize> sector) {
  for (size_t n = 0; n < kPCount; ++n) {
    compute_parity(
        sector, kPLength, [n](size_t i) { return n + kPCount * i; },
        sector[kEccOffset + n], sector[kEccOffset + kPCount + n]);
  }
  // Q covers P, so it must be computed second
  for (size_t n = 0; n < kQCount; ++n) {
    compute_parity(
        sector, kQLength,
        [n](size_t i) {
          return (kPCount * (n / 2) + (kPCount + 2) * i) % kQSpan + n % 2;
        },
        sector[kQOffset + n], sector[kQOffset + kQCount + n]);
  }
}

bool can_strip_sector(std::span<std::byte const> sector) {
  return classify(sector.first<kSectorSize>()) != sector_kind::raw;
}

std::vector<std::byte> strip_sectors(std::span<std::byte const> raw) {
  std::vector<std::byte> out(compute_flags_size_bytes(raw.size()));
  out.reserve(compute_max_stripped_size_bytes(raw.size()));
  auto const append = [&out](std::span<std::byte const> bytes) {
    out.insert(out.end(), bytes.begin(), bytes.end());
  };
  std::optional<address> expected;

  for (size_t i = 0; i < raw.size() / kSectorSize; ++i) {
    auto const sector = raw.subspan(i * kSectorSize).first<kSectorSize>();
    auto const kind = classify(sector);
    auto const current = address_of(sector);
    auto flags = static_cast<uint8_t>(kind);

    if (kind == sector_kind::raw) {
      append(sector);
    } else {
      if (expected == current) {
        flags |= kPredictedAddress;
      } else {
        append(current);
      }
      append(sector.subspan(kPayloadOffset,
                            payload_end(kind) - kPayloadOffset));
    }

    out[i] = std::byte{flags};
    expected = next_address(current);
  }

  append(raw.last(raw.size() % kSectorSize));

  return out;
}

void restore_sectors(std::span<std::byte const> stripped,
                     std::span<std::byte> raw) {
  auto take_bytes = [&stripped](size_t n) {
    if (n > stripped.size()) {
      throw std::invalid_argument("truncated sector data");
    }
    auto const head = stripped.first(n);
    stripped = stripped.subspan(n);
    return head;
  };

  auto const all_flags = take_bytes(compute_flags_size_bytes(raw.size()));
  std::optional<address> expected;

  for (size_t i = 0; i < all_flags.size(); ++i) {
    auto const sector = raw.subspan(i * kSectorSize).first<kSectorSize>();
    auto const flags = std::to_integer<uint8_t>(all_flags[i]);
    auto const kind = static_cast<sector_kind>(flags & kKindMask);

    if (kind == sector_kind::raw) {
      std::ranges::copy(take_bytes(kSectorSize), sector.begin());
    } else {
      auto const end = payload_end(kind); // rejects unknown kinds

      if (flags & kPredictedAddress) {
        if (!expected) {
          throw std::invalid_argument("no address to predict from");
        }
        std::ranges::copy(*expected, sector.begin() + kHeaderOffset);
      } else {
        std::ranges::copy(take_bytes(kAddressSize),
                          sector.begin() + kHeaderOffset);
      }
      std::ranges::copy(take_bytes(end - kPayloadOffset),
                        sector.begin() + kPayloadOffset);
      regenerate(sector, kind);
    }

    expected = next_address(address_of(sector));
  }

  auto const tail = raw.last(raw.size() % kSectorSize);
  std::ranges::copy(take_bytes(tail.size()), tail.begin());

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

    auto const compressed_size_bytes =
        ZSTD_compress(out.data() + header, out.size() - header, stripped.data(),
                      stripped.size(), level_);

    if (ZSTD_isError(compressed_size_bytes)) {
      DWARFS_THROW(runtime_error,
                   fmt::format("[CD-ECC-CODER] zstd error: {}",
                               ZSTD_getErrorName(compressed_size_bytes)));
    }
    if (header + compressed_size_bytes >= data.size()) {
      throw bad_compression_ratio_error();
    }

    out.resize(header + compressed_size_bytes);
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
    auto const stripped_size_bytes = cd_ecc_coder::compute_max_stripped_size_bytes(data_size);
    return estimate_zstd_workspace(level_, stripped_size_bytes) +
           stripped_size_bytes + ZSTD_compressBound(stripped_size_bytes) +
           varint::max_size;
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

    // the stripped form is never larger than the flag bytes plus the raw data
    auto const max_size =
        cd_ecc_coder::compute_max_stripped_size_bytes(uncompressed_size_);
    auto const stripped_size_bytes =
        ZSTD_getFrameContentSize(data_.data(), data_.size());

    // also rejects the ZSTD_CONTENTSIZE_* error values
    if (stripped_size_bytes > max_size) {
      DWARFS_THROW(runtime_error, "[CD-ECC-CODER] invalid content size");
    }

    std::vector<std::byte> stripped(stripped_size_bytes);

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
        fmt::format("CD sector EDC/ECC removal and ZSTD compression (libzstd {})",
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
