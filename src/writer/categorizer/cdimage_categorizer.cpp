/* SPDX-License-Identifier: GPL-3.0-or-later */

#include <array>
#include <cstddef>
#include <optional>
#include <span>
#include <string_view>

#include <nlohmann/json.hpp>

#include <dwarfs/file_access.h>
#include <dwarfs/logger.h>
#include <dwarfs/writer/categorizer.h>
#include <dwarfs/writer/compression_metadata_requirements.h>

#include "cdimage/cue_index.h"
#include "cdimage/cue_sheet.h"
#include "cdimage/disc_sniffer.h"
#include "cdimage/track_layout.h"
#include <dwarfs/internal/cdimage_ecc.h>

namespace dwarfs::writer {
namespace {

constexpr std::string_view const REDBOOK_CATEGORY{"cdimage/redbook"};
constexpr std::string_view const DATA_CATEGORY{"cdimage/data"};
constexpr std::string_view const RAW_CATEGORY{"cdimage/raw"};

constexpr char const* CDIMAGE_LOG_TAG{"[cdimage] "};

// Red Book audio as stored in a BINARY cue file
nlohmann::json audio_format() {
  return {{"endianness", "little"}, {"signedness", "signed"},
          {"padding", "lsb"},       {"bytes_per_sample", 2},
          {"bits_per_sample", 16},  {"number_of_channels", 2}};
}

nlohmann::json sector_format() {
  return {{"sector_size", cd_ecc_coder::kSectorSize}};
}

constexpr uint64_t kSectorBatch{64};

// Same majority rule as cd_ecc_coder::mostly_strippable, but sectors are
// read in bounded batches so a region is never held whole.
template <typename Read>
bool mostly_strippable_in(uint64_t offset, uint64_t size, Read const& read) {
  uint64_t const total = size / cd_ecc_coder::kSectorSize;
  if (total == 0) {
    return false;
  }

  uint64_t strippable{0};
  for (uint64_t done = 0; done < total;) {
    uint64_t const count = std::min(kSectorBatch, total - done);
    auto const bytes = read(offset + done * cd_ecc_coder::kSectorSize,
                            count * cd_ecc_coder::kSectorSize);
    for (uint64_t i = 0; i < count; ++i) {
      if (cd_ecc_coder::can_strip_sector(bytes.subspan(
              i * cd_ecc_coder::kSectorSize, cd_ecc_coder::kSectorSize))) {
        ++strippable;
      }
    }
    done += count;
  }

  return 2 * strippable >= total;
}

// audio and other regions are classified from their kind alone: their payload
// is never read
template <typename Read>
std::string_view category_of(cdimage::region_kind kind, uint64_t offset,
                             uint64_t size, Read const& read) {
  using enum cdimage::region_kind;

  switch (kind) {
  case audio:
    return REDBOOK_CATEGORY;
  case sectors:
    return mostly_strippable_in(offset, size, read) ? DATA_CATEGORY
                                                    : RAW_CATEGORY;
  case other:
    break;
  }
  return RAW_CATEGORY;
}

// The format a category's compressor is checked against. Not every category
// stores it (see category_metadata).
std::optional<nlohmann::json> format_of(std::string_view category_name) {
  if (category_name == REDBOOK_CATEGORY) {
    return audio_format();
  }
  if (category_name == DATA_CATEGORY) {
    return sector_format();
  }
  return std::nullopt;
}

class cdimage_categorizer_base : public random_access_categorizer {
 public:
  std::span<std::string_view const> categories() const override {
    static constexpr std::array categories{REDBOOK_CATEGORY, DATA_CATEGORY,
                                           RAW_CATEGORY};
    return categories;
  }
};

template <typename LoggerPolicy>
class cdimage_categorizer_ final : public cdimage_categorizer_base {
 private:
  std::vector<cdimage::region>
  regions_for(file_path_info const& path, file_view const& mm,
              cdimage::cue_file const& entry, auto const& read) const {
    try {
      return cdimage::layout_regions(entry, mm.size());
    } catch (cdimage::cue_error const& e) {
      LOG_WARN << CDIMAGE_LOG_TAG << path.full_path().string() << ": "
               << e.what() << "; using the content of the file instead";
      return cdimage::sniff_regions(mm.size(), read);
    }
  }

 public:
  explicit cdimage_categorizer_(logger& lgr,
                                std::shared_ptr<file_access const> fa)
      : LOG_PROXY_INIT(lgr)
      , index_{[this](std::string const& msg) {
                 LOG_WARN << CDIMAGE_LOG_TAG << msg;
               },
               fa} {}

  inode_fragments categorize(file_path_info const& path, file_view const& mm,
                             category_mapper const& mapper) const override {
    inode_fragments fragments;

    try {
      // Holds the most recent read. The sniffer and the region loop use each
      // span before the next read, so one buffer is enough.
      std::vector<std::byte> buffer;
      auto const read = [&mm,
                         &buffer](uint64_t offset,
                                  size_t length) -> std::span<std::byte const> {
        if (mm.supports_raw_bytes()) {
          return mm.raw_bytes().subspan(offset, length);
        }
        auto const str = mm.read_string(offset, length);
        auto const bytes = std::as_bytes(std::span{str});
        buffer.assign(bytes.begin(), bytes.end());
        return std::span<std::byte const>{buffer};
      };

      // the cue sheet that names a file decides, whatever the file is called
      auto const entry = index_.find(path.full_path(), path.root_path());

      std::vector<cdimage::region> regions;

      if (entry && entry->type == "BINARY") {
        regions = regions_for(path, mm, *entry, read);
      } else if (!entry) {
        regions = cdimage::sniff_regions(mm.size(), read);
      }

      uint64_t offset{0};

      for (auto const& r : regions) {
        if (r.size > mm.size() - offset) {
          LOG_WARN << CDIMAGE_LOG_TAG << path.full_path().string()
                   << ": regions exceed the file size";
          fragments.clear();
          return fragments;
        }
        auto const name = category_of(r.kind, offset, r.size, read);

        fragments.emplace_back(fragment_category(mapper(name)), r.size);
        offset += r.size;
      }
    } catch (cdimage::cue_error const& e) {
      LOG_WARN << CDIMAGE_LOG_TAG
               << " CUE-handling error:" << path.full_path().string() << ": "
               << e.what();
      fragments.clear();
    } catch (std::system_error const& e) {
      LOG_WARN << CDIMAGE_LOG_TAG << path.full_path().string() << ": "
               << e.what();
      fragments.clear();
    }

    return fragments;
  }

  std::string category_metadata(std::string_view category_name,
                                fragment_category) const override {
    // Only audio needs its format stored: FLAC cannot compress without it.
    // cd-ecc-coder blocks report their own sector size, which the reader and
    // the writer already use when no category metadata is stored.
    if (auto const format = format_of(category_name)) {
      return format->dump();
    }
    return {};
  }

  void set_metadata_requirements(std::string_view category_name,
                                 std::string_view requirements) override {
    if (requirements.empty()) {
      return;
    }
    auto req = nlohmann::json::parse(requirements);
    if (auto const format = format_of(category_name)) {
      compression_metadata_requirements<nlohmann::json>(req).check(*format);
    } else {
      compression_metadata_requirements().parse(req);
    }
  }

  bool subcategory_less(fragment_category, fragment_category) const override {
    return false;
  }

 private:
  LOG_PROXY_DECL(LoggerPolicy);
  cdimage::cue_index index_;
};

class cdimage_categorizer_factory : public categorizer_factory {
 public:
  std::string_view name() const override { return "cdimage"; }

  std::unique_ptr<categorizer>
  create(logger& lgr,
         std::shared_ptr<file_access const> const& fa) const override {
    return make_unique_logging_object<categorizer, cdimage_categorizer_,
                                      default_logger_policy>(lgr, fa);
  }
};

} // namespace

REGISTER_CATEGORIZER_FACTORY(cdimage_categorizer_factory)

} // namespace dwarfs::writer
