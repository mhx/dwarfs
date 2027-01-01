/* vim:set ts=2 sw=2 sts=2 et: */
/**
 * \author     Marcus Holland-Moritz (github@mhxnet.de)
 * \copyright  Copyright (c) Marcus Holland-Moritz
 *
 * This file is part of dwarfs.
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the “Software”), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED “AS IS”, WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 * SOFTWARE.
 *
 * SPDX-License-Identifier: MIT
 */

#include <atomic>
#include <cstddef>
#include <utility>

#include <fmt/format.h>

#include <dwarfs/checksum.h>
#include <dwarfs/error_fmt.h>
#include <dwarfs/scope_exit.h>
#include <dwarfs/util.h>

#include <dwarfs/internal/fs_section.h>
#include <dwarfs/internal/fs_section_checker.h>

namespace dwarfs::internal {

namespace {

#ifdef DWARFS_WITH_FUZZ
bool checksums_disabled_for_fuzzing() {
  static bool const disabled =
      getenv_is_enabled("DWARFS_DISABLE_CHECKSUMS_FOR_FUZZING");
  return disabled;
}
#endif

template <typename T>
void read_section_header_common(T& header, file_off_t& start,
                                file_view const& mm, file_off_t offset,
                                file_off_t const image_end) {
  DWARFS_CHECKF(image_end <= mm.size(), "invalid image end: {} > {}", image_end,
                mm.size());

  if (std::cmp_less(image_end, sizeof(T))) {
    DWARFS_THROWF(runtime_error, "invalid image end: {} < {} [mm.size() = {}]",
                  image_end, sizeof(T), mm.size());
  }

  if (offset < 0 || std::cmp_greater(offset, image_end - sizeof(T))) {
    DWARFS_THROWF(runtime_error,
                  "truncated section header: {} > {} - {} [mm.size() = {}]",
                  offset, image_end, sizeof(T), mm.size());
  }

  mm.copy_to(header, offset);

  offset += sizeof(T);

  if (std::cmp_greater(header.length.load(), image_end - offset)) {
    DWARFS_THROWF(runtime_error,
                  "truncated section data: {} + {} > {} [mm.size() = {}]",
                  offset, header.length.load(), image_end, mm.size());
  }

  start = offset;
}

template <typename T>
void check_section(T const& sec) {
  if (!is_known_section_type(sec.type())) {
    DWARFS_THROWF(runtime_error, "unknown section type ({0})",
                  static_cast<int>(sec.type()));
  }

  if (!is_known_compression_type(sec.compression())) {
    DWARFS_THROWF(runtime_error, "unknown compression type ({0})",
                  static_cast<int>(sec.compression()));
  }
}

} // namespace

class fs_section_v1 final : public fs_section::impl {
 public:
  fs_section_v1(file_view const& mm, file_off_t offset, file_off_t image_end);

  file_off_t start() const override { return start_; }
  size_t length() const override { return hdr_.length; }

  bool is_known_compression() const override {
    return is_known_compression_type(this->compression());
  }

  bool is_known_type() const override {
    return is_known_section_type(this->type());
  }

  compression_type compression() const override {
    return static_cast<compression_type>(hdr_.compression);
  }
  section_type type() const override {
    return static_cast<section_type>(hdr_.type);
  }

  std::string name() const override { return get_section_name(type()); }
  std::string description() const override {
    return fmt::format("{}, offset={}", hdr_.to_string(), start());
  }

  std::optional<uint8_t> minor_version() const override { return std::nullopt; }

  bool check_fast_mm(file_view const&) const override { return true; }
  bool check_fast(file_segment const&) const override { return true; }

  file_segment segment(file_view const& mm) const override {
    return mm.segment_at(start_ - sizeof(section_header),
                         hdr_.length + sizeof(section_header));
  }

  std::span<uint8_t const> data(file_segment const& seg) const override {
    return seg.span<uint8_t>(sizeof(section_header));
  }

  std::optional<std::span<uint8_t const>>
  checksum_span(file_segment const&) const override {
    return std::nullopt;
  }

  std::optional<std::span<uint8_t const>>
  integrity_span(file_segment const&) const override {
    return std::nullopt;
  }

  std::span<uint8_t const> raw_bytes(file_view const& mm) const override {
    return mm.raw_bytes<uint8_t>(start_, hdr_.length);
  }

  std::optional<uint32_t> section_number() const override {
    return std::nullopt;
  }

  std::optional<uint64_t> xxh3_64_value() const override {
    return std::nullopt;
  }

  std::optional<std::span<uint8_t const>> sha2_512_256_value() const override {
    return std::nullopt;
  }

 private:
  file_off_t start_;
  section_header hdr_;
};

class fs_section_v2 final : public fs_section::impl {
 public:
  fs_section_v2(file_view const& mm, file_off_t offset, file_off_t image_end);

  file_off_t start() const override { return start_; }
  size_t length() const override { return hdr_.length; }

  bool is_known_compression() const override {
    return is_known_compression_type(this->compression());
  }

  bool is_known_type() const override {
    return is_known_section_type(this->type());
  }

  compression_type compression() const override {
    return static_cast<compression_type>(hdr_.compression);
  }

  section_type type() const override {
    return static_cast<section_type>(hdr_.type);
  }

  std::string name() const override {
    return get_section_name(static_cast<section_type>(hdr_.type));
  }

  std::string description() const override {
    std::string_view checksum_status;
    switch (check_state_.load()) {
    case check_state::passed:
      checksum_status = "OK";
      break;
    case check_state::failed:
      checksum_status = "CHECKSUM ERROR";
      break;
    default:
      checksum_status = "unknown";
      break;
    }
    return fmt::format("{} [{}], offset={}", hdr_.to_string(), checksum_status,
                       start());
  }

  std::optional<uint8_t> minor_version() const override { return hdr_.minor; }

  bool check_fast_mm(file_view const& mm) const override {
    if (auto state = check_state_.load(); state != check_state::unknown) {
      return state == check_state::passed;
    }

    auto seg = this->segment(mm);

    return this->check_fast(seg);
  }

  bool check_fast(file_segment const& seg) const override {
    if (auto state = check_state_.load(); state != check_state::unknown) {
      return state == check_state::passed;
    }

    auto ok = fs_section_checker(seg).check(*this);

#ifdef DWARFS_WITH_FUZZ
    if (checksums_disabled_for_fuzzing()) {
      ok = true;
    }
#endif

    if (auto state = check_state_.load(); state == check_state::failed) {
      ok = false;
    } else {
      auto desired = ok ? check_state::passed : check_state::failed;
      check_state_.compare_exchange_strong(state, desired);
    }

    return ok;
  }

  file_segment segment(file_view const& mm) const override {
    return mm.segment_at(start_ - sizeof(section_header_v2),
                         hdr_.length + sizeof(section_header_v2));
  }

  std::span<uint8_t const> data(file_segment const& seg) const override {
    return seg.span<uint8_t>(sizeof(section_header_v2));
  }

  std::optional<std::span<uint8_t const>>
  checksum_span(file_segment const& seg) const override {
    return seg.span<uint8_t>(offsetof(section_header_v2, number));
  }

  std::optional<std::span<uint8_t const>>
  integrity_span(file_segment const& seg) const override {
    return seg.span<uint8_t>(offsetof(section_header_v2, xxh3_64));
  }

  std::span<uint8_t const> raw_bytes(file_view const& mm) const override {
    return mm.raw_bytes<uint8_t>(start_, hdr_.length);
  }

  std::optional<uint32_t> section_number() const override {
    return hdr_.number;
  }

  std::optional<uint64_t> xxh3_64_value() const override {
    return hdr_.xxh3_64;
  }

  std::optional<std::span<uint8_t const>> sha2_512_256_value() const override {
    return std::span{hdr_.sha2_512_256.data(), hdr_.sha2_512_256.size()};
  }

 private:
  enum class check_state { unknown, passed, failed };

  file_off_t start_;
  section_header_v2 hdr_;
  std::atomic<check_state> mutable check_state_{check_state::unknown};
};

class fs_section_v2_lazy final : public fs_section::impl {
 public:
  fs_section_v2_lazy(file_view const& mm, section_type type, file_off_t offset,
                     size_t size, file_off_t image_end);

  file_off_t start() const override {
    return offset_ + sizeof(section_header_v2);
  }
  size_t length() const override { return size_ - sizeof(section_header_v2); }

  bool is_known_compression() const override {
    return is_known_compression_type(this->compression());
  }

  bool is_known_type() const override {
    return is_known_section_type(this->type());
  }

  compression_type compression() const override {
    return section().compression();
  }

  section_type type() const override { return type_; }

  std::string name() const override { return get_section_name(type_); }

  std::string description() const override { return section().description(); }

  std::optional<uint8_t> minor_version() const override {
    return section().minor_version();
  }

  bool check_fast_mm(file_view const& mm) const override {
    return section().check_fast_mm(mm);
  }

  bool check_fast(file_segment const& seg) const override {
    return section().check_fast(seg);
  }

  file_segment segment(file_view const& mm) const override {
    return section().segment(mm);
  }

  std::span<uint8_t const> data(file_segment const& seg) const override {
    return section().data(seg);
  }

  std::optional<std::span<uint8_t const>>
  checksum_span(file_segment const& seg) const override {
    return section().checksum_span(seg);
  }

  std::optional<std::span<uint8_t const>>
  integrity_span(file_segment const& seg) const override {
    return section().integrity_span(seg);
  }

  std::span<uint8_t const> raw_bytes(file_view const& mm) const override {
    return section().raw_bytes(mm);
  }

  std::optional<uint32_t> section_number() const override {
    return section().section_number();
  }

  std::optional<uint64_t> xxh3_64_value() const override {
    return section().xxh3_64_value();
  }

  std::optional<std::span<uint8_t const>> sha2_512_256_value() const override {
    return section().sha2_512_256_value();
  }

 private:
  fs_section::impl const& section() const;

  enum class init_state { empty, loading, ready };
  std::atomic<init_state> mutable state_{init_state::empty};
  std::unique_ptr<fs_section::impl const> mutable sec_;
  std::optional<file_view> mutable mm_;
  section_type const type_;
  file_off_t const offset_;
  size_t const size_;
  file_off_t const image_end_;
};

fs_section::fs_section(file_view const& mm, file_off_t const offset,
                       file_off_t const image_end, int const version) {
  switch (version) {
  case 1:
    impl_ = std::make_shared<fs_section_v1>(mm, offset, image_end);
    break;

  case 2:
    impl_ = std::make_shared<fs_section_v2>(mm, offset, image_end);
    break;

  default:
    DWARFS_THROWF(runtime_error, "unsupported section version {}", version);
    break;
  }
}

fs_section::fs_section(file_view const& mm, section_type const type,
                       file_off_t const offset, size_t const size,
                       file_off_t const image_end, int const version) {
  switch (version) {
  case 2:
    impl_ =
        std::make_shared<fs_section_v2_lazy>(mm, type, offset, size, image_end);
    break;

  default:
    DWARFS_THROWF(runtime_error, "unsupported section version {} [lazy]",
                  version);
    break;
  }
}

fs_section_v1::fs_section_v1(file_view const& mm, file_off_t const offset,
                             file_off_t const image_end) {
  read_section_header_common(hdr_, start_, mm, offset, image_end);
  check_section(*this);
}

fs_section_v2::fs_section_v2(file_view const& mm, file_off_t const offset,
                             file_off_t const image_end) {
  read_section_header_common(hdr_, start_, mm, offset, image_end);
  // TODO: Don't enforce these checks as we might want to add section types
  //       and compression types in the future without necessarily incrementing
  //       the file system version.
  //       Only enforce them for v1 above, which doesn't have checksums and
  //       where we know the exact set of section and compression types.
  // check_section(*this);
}

fs_section_v2_lazy::fs_section_v2_lazy(file_view const& mm,
                                       section_type const type,
                                       file_off_t const offset,
                                       size_t const size,
                                       file_off_t const image_end)
    : mm_{mm}
    , type_{type}
    , offset_{offset}
    , size_{size}
    , image_end_{image_end} {
  DWARFS_CHECKF(size_ >= sizeof(section_header_v2),
                "lazy section too small for header: {} < {}", size_,
                sizeof(section_header_v2));
}

fs_section::impl const& fs_section_v2_lazy::section() const {
  // Reading or validating the header can throw. With some pthread_once
  // implementations (e.g. glibc BZ #18435), throwing out of std::call_once
  // leaves all subsequent readers waiting forever.
  for (;;) {
    auto state = state_.load();
    if (state == init_state::ready) {
      return *sec_;
    }
    if (state == init_state::loading) {
      state_.wait(state);
    } else if (state_.compare_exchange_strong(state, init_state::loading)) {
      break;
    }
  }

  scope_exit publish{[this] {
    state_.store(sec_ ? init_state::ready : init_state::empty);
    state_.notify_all();
  }};

  auto sec = std::make_unique<fs_section_v2>(*mm_, offset_, image_end_);
  if (sec->type() != type_) [[unlikely]] {
    DWARFS_THROWF(runtime_error,
                  "section type mismatch: expected {} from index, got {}",
                  get_section_name(type_), get_section_name(sec->type()));
  }
  if (sec->length() != this->length()) [[unlikely]] {
    DWARFS_THROWF(runtime_error,
                  "section length mismatch: expected {} from index, got {}",
                  this->length(), sec->length());
  }
  sec_ = std::move(sec);
  mm_.reset();

  return *sec_;
}

} // namespace dwarfs::internal
