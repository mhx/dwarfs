/* SPDX-License-Identifier: GPL-3.0-or-later */

#include <algorithm>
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
nlohmann::json make_audio_format() {
  return {{"endianness", "little"}, {"signedness", "signed"},
          {"padding", "lsb"},       {"bytes_per_sample", 2},
          {"bits_per_sample", 16},  {"number_of_channels", 2}};
}

nlohmann::json make_sector_format() {
  return {{"sector_size", cd_ecc_coder::kSectorSize}};
}

constexpr uint64_t kSectorBatchCount{64};

// The coder decides sector by sector, so one strippable sector is enough.
// Sectors are read in bounded batches so a region is never held whole.
template <typename Read>
bool has_strippable_sector(uint64_t offset_bytes, uint64_t size_bytes,
                           Read const& read) {
  uint64_t const total = size_bytes / cd_ecc_coder::kSectorSize;

  for (uint64_t done = 0; done < total;) {
    uint64_t const batch_sectors = std::min(kSectorBatchCount, total - done);
    auto const bytes = read(offset_bytes + done * cd_ecc_coder::kSectorSize,
                            batch_sectors * cd_ecc_coder::kSectorSize);
    for (uint64_t i = 0; i < batch_sectors; ++i) {
      if (cd_ecc_coder::can_strip_sector(bytes.subspan(
              i * cd_ecc_coder::kSectorSize, cd_ecc_coder::kSectorSize))) {
        return true;
      }
    }
    done += batch_sectors;
  }

  return false;
}

// audio and other regions are classified from their kind alone: their payload
// is never read
template <typename Read>
std::string_view
get_category_name(cdimage::region_kind kind, uint64_t offset_bytes,
                  uint64_t size_bytes, Read const& read) {
  using enum cdimage::region_kind;

  switch (kind) {
  case audio:
    return REDBOOK_CATEGORY;
  case sectors:
    return has_strippable_sector(offset_bytes, size_bytes, read)
               ? DATA_CATEGORY
               : RAW_CATEGORY;
  case other:
    break;
  }
  return RAW_CATEGORY;
}

// The format a category's compressor is checked against. Not every category
// stores it (see category_metadata).
std::optional<nlohmann::json>
get_category_format(std::string_view category_name) {
  if (category_name == REDBOOK_CATEGORY) {
    return make_audio_format();
  }
  if (category_name == DATA_CATEGORY) {
    return make_sector_format();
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
  get_regions_for(file_path_info const& path, file_view const& mm,
                  cdimage::cue_file const& cue_entry, auto const& read) const {
    try {
      return cdimage::layout_regions(cue_entry, mm.size());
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
      auto const read = [&mm, &buffer](uint64_t offset_bytes, size_t length) {
        if (mm.supports_raw_bytes()) {
          return mm.raw_bytes().subspan(offset_bytes, length);
        }
        auto const str = mm.read_string(offset_bytes, length);
        auto const bytes = std::as_bytes(std::span{str});
        buffer.assign(bytes.begin(), bytes.end());
        return std::span<std::byte const>{buffer};
      };

      // the cue sheet that names a file decides, whatever the file is called
      auto const cue_entry = index_.find(path.full_path(), path.root_path());

      std::vector<cdimage::region> regions;

      if (cue_entry && cue_entry->type == "BINARY") {
        regions = get_regions_for(path, mm, *cue_entry, read);
      } else if (!cue_entry) {
        regions = cdimage::sniff_regions(mm.size(), read);
      }

      uint64_t offset_bytes{0};

      for (auto const& r : regions) {
        if (r.size_bytes > mm.size() - offset_bytes) {
          LOG_WARN << CDIMAGE_LOG_TAG << path.full_path().string()
                   << ": regions exceed the file size";
          fragments.clear();
          return fragments;
        }
        auto const category_name =
            get_category_name(r.kind, offset_bytes, r.size_bytes, read);

        fragments.emplace_back(fragment_category(mapper(category_name)),
                               r.size_bytes);
        offset_bytes += r.size_bytes;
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
    // FLAC needs the audio format; data tracks record their sector size.
    if (auto const format = get_category_format(category_name)) {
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
    if (auto const format = get_category_format(category_name)) {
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
