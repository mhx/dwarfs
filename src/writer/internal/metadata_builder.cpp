/* vim:set ts=2 sw=2 sts=2 et: */
/**
 * \author     Marcus Holland-Moritz (github@mhxnet.de)
 * \copyright  Copyright (c) Marcus Holland-Moritz
 *
 * This file is part of dwarfs.
 *
 * dwarfs is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * dwarfs is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with dwarfs.  If not, see <https://www.gnu.org/licenses/>.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <algorithm>
#include <bit>
#include <cassert>
#include <climits>
#include <cstdint>
#include <ctime>
#include <filesystem>
#include <optional>
#include <ranges>
#include <string>
#include <string_view>
#include <utility>

#include <parallel_hashmap/phmap.h>

#include <dwarfs/container/packed_int_vector.h>
#include <dwarfs/device_number.h>
#include <dwarfs/file_stat.h>
#include <dwarfs/fs_source_os.h>
#include <dwarfs/fstypes.h>
#include <dwarfs/history.h>
#include <dwarfs/logger.h>
#include <dwarfs/semver.h>
#include <dwarfs/thrift_lite/enum_utils.h>
#include <dwarfs/util.h>
#include <dwarfs/version.h>
#include <dwarfs/writer/metadata_options.h>

#include <dwarfs/internal/features.h>
#include <dwarfs/internal/metadata_utils.h>
#include <dwarfs/internal/sparse_chunk_codec.h>
#include <dwarfs/internal/string_table.h>
#include <dwarfs/writer/internal/block_manager.h>
#include <dwarfs/writer/internal/chmod_transformer.h>
#include <dwarfs/writer/internal/entry_storage.h>
#include <dwarfs/writer/internal/global_entry_data.h>
#include <dwarfs/writer/internal/inode_hole_mapper.h>
#include <dwarfs/writer/internal/inode_manager.h>
#include <dwarfs/writer/internal/metadata_builder.h>
#include <dwarfs/writer/internal/time_resolution_converter.h>

#include <dwarfs/gen-cpp-lite/history_types.h>
#include <thrift/lib/thrift/gen-cpp-lite/frozen_types.h>

namespace dwarfs::writer::internal {

namespace {

using namespace dwarfs::internal;

constexpr std::string_view kLibdwarfsPrefix = "libdwarfs ";
constexpr std::string_view kLibdwarfsPrefixV = "libdwarfs v";
constexpr semver kMinRebuildVersion{0, 13, 0};

std::string current_dwarfs_version() {
  return std::string(kLibdwarfsPrefix) + DWARFS_GIT_ID;
}

thrift::metadata::system_identification current_source_system() {
  using thrift::metadata::source_os;

  constexpr auto os =
#if defined(_WIN32)
      source_os::windows
#elif defined(__linux__)
      source_os::linux
#elif defined(__APPLE__)
      source_os::macos
#elif defined(__FreeBSD__)
      source_os::freebsd
#elif defined(__OpenBSD__)
      source_os::openbsd
#elif defined(__NetBSD__)
      source_os::netbsd
#elif defined(__DragonFly__)
      source_os::dragonflybsd
#else
      source_os::unknown
#endif
      ;

  constexpr auto ptr_width = sizeof(void*) * CHAR_BIT;

  thrift::metadata::system_identification system;
  using ptr_width_t = std::decay_t<decltype(system.pointer_width().value())>;

  static_assert(std::endian::native == std::endian::big ||
                std::endian::native == std::endian::little);
  static_assert(std::in_range<ptr_width_t>(ptr_width));

  system.os() = std::string(thrift_lite::enum_to_string(os).value());
  system.posix() = os != source_os::windows;
  system.big_endian() = std::endian::native == std::endian::big;
  system.pointer_width() = static_cast<ptr_width_t>(ptr_width);

  return system;
}

std::optional<std::string_view>
try_get_initial_dwarfs_version(thrift::metadata::metadata const& md,
                               bool release_only) {
  if (auto const version = md.initial_dwarfs_version()) {
    return std::string_view(*version);
  }

  auto const is_pre_rebuild_version = [release_only](std::string_view str) {
    // Development builds may already support metadata rebuilds, so don't
    // make assumptions about them.
    if (release_only && str.find_first_of("-+") != std::string_view::npos) {
      return false;
    }

    auto const ver = semver::parse(str, kLibdwarfsPrefixV);

    return ver && *ver < kMinRebuildVersion;
  };

  if (auto const version = md.dwarfs_version();
      version && is_pre_rebuild_version(*version)) {
    return std::string_view(*version);
  }

  if (auto const mvh = md.metadata_version_history(); mvh && !mvh->empty()) {
    if (auto const version = mvh->front().dwarfs_version();
        version && is_pre_rebuild_version(*version)) {
      return std::string_view(*version);
    }
  }

  return std::nullopt;
}

time_conversion_factors
get_conversion_factors(thrift::metadata::fs_options const* fs_options) {
  time_conversion_factors rv;

  if (fs_options) {
    if (auto const sec = fs_options->time_resolution_sec()) {
      rv.sec = *sec;
    }
    if (auto const nsec = fs_options->subsecond_resolution_nsec_multiplier()) {
      rv.nsec = *nsec;
    }
  }

  return rv;
}

large_hole_size_view
get_large_hole_sizes(thrift::metadata::metadata const& md) {
  if (md.large_hole_size()) {
    return large_hole_size_view::by_ref(md.large_hole_size().value());
  }
  return {};
}

std::optional<fs_source_os>
try_detect_source_os(logger& lgr, thrift::metadata::metadata const& md,
                     history const& hist, metadata_options const& opts) {
  LOG_PROXY(debug_logger_policy, lgr);

  // Explicit provenance takes precedence over history, heuristics and hints

  if (auto const system = md.source_system()) {
    return parse_fs_source_os(*system->os());
  }

  // If we have a filesystem history, try to go back to the first entry

  auto const& hent = hist.raw().entries().value();

  if (!hent.empty()) {
    auto const& first = hent.front();
    auto const& fv = first.version().value();
    semver const first_ver(*fv.major(), *fv.minor(), *fv.patch());
    bool first_is_initial = false;

    if (first_ver < kMinRebuildVersion) {
      // Versions before 0.13.0 could not rebuild metadata
      first_is_initial = true;
    } else if (first.arguments().has_value() && !first.arguments()->empty()) {
      // If this is *not* a metadata rebuild
      first_is_initial =
          std::ranges::none_of(*first.arguments(), [](auto const& arg) {
            return arg == "--rebuild-metadata" || arg == "--change-block-size";
          });
    }

    if (first_is_initial) {
      auto const& system_id = *first.system_id();

      if (system_id.starts_with("Windows")) {
        return fs_source_os::os_windows;
      }

      if (system_id.starts_with("Linux")) {
        return fs_source_os::os_linux;
      }

      if (system_id.starts_with("Darwin")) {
        return fs_source_os::os_macos;
      }

      if (system_id.starts_with("FreeBSD")) {
        return fs_source_os::os_freebsd;
      }

      LOG_WARN << "could not determine source OS from system_id: " << system_id;
    }
  }

  // The version is unconditionally written since v0.5.0.
  // If neither version is available, the filesystem was written on Linux.

  if (!md.dwarfs_version().has_value() &&
      !md.initial_dwarfs_version().has_value()) {
    return fs_source_os::os_linux;
  }

  // Windows support: v0.7.0
  // macOS support: v0.9.0
  // FreeBSD support: v0.13.0

  std::optional<semver> current_version;

  if (auto const& ver = md.dwarfs_version()) {
    current_version = semver::parse(*ver, kLibdwarfsPrefixV);
  }

  bool const was_never_rebuilt =
      current_version && *current_version < kMinRebuildVersion;

  // Keep the existing heuristic for legacy images, but prefer the
  // explicit initial version when available.
  auto const initial_version_str =
      try_get_initial_dwarfs_version(md, /*release_only=*/false);
  auto const initial_version =
      initial_version_str
          ? semver::parse(*initial_version_str, kLibdwarfsPrefixV)
          : std::nullopt;

  if (initial_version.has_value()) {
    if (*initial_version < semver{0, 7, 0}) {
      return fs_source_os::os_linux;
    }

    if (was_never_rebuilt && md.preferred_path_separator().has_value()) {
      switch (*md.preferred_path_separator()) {
      case '/':
        // After v0.9.0, this could also be macOS or FreeBSD
        if (*initial_version < semver{0, 9, 0}) {
          return fs_source_os::os_linux;
        }
        break;

      case '\\':
        return fs_source_os::os_windows;

      default:
        LOG_WARN << "unexpected preferred path separator: "
                 << *md.preferred_path_separator();
        break;
      }
    }
  }

  if (opts.source_os_hint) {
    LOG_INFO << "using source OS hint: " << *opts.source_os_hint;
    return opts.source_os_hint;
  }

  return std::nullopt;
}

class inode_size_provider {
 public:
  struct inode_size_info {
    size_t num_chunks;
    uint64_t size;
    uint64_t allocated_size;
  };

  inode_size_provider(thrift::metadata::metadata const& md,
                      feature_set const& features)
      : chunk_table_{md.chunk_table().value()}
      , chunks_{md.chunks().value()}
      , codec_{md.block_size().value(),
               md.hole_block_index().has_value()
                   ? std::optional<uint32_t>{md.hole_block_index().value()}
                   : std::nullopt,
               features, get_large_hole_sizes(md)} {}

  inode_size_info get(size_t index) const {
    assert(index + 1 < chunk_table_.size());

    auto const begin = chunk_table_[index];
    auto const end = chunk_table_[index + 1];
    auto const num_chunks = end - begin;
    sparse_chunk_size_accumulator sizes;

    for (uint32_t ix = begin; ix < end; ++ix) {
      sizes.add(codec_.decode(chunks_[ix]));
    }

    return inode_size_info{num_chunks, sizes.size(), sizes.allocated_size()};
  }

 private:
  using chunks_t =
      decltype(std::declval<thrift::metadata::metadata>().chunks())::value_type;
  using chunk_table_t = decltype(std::declval<thrift::metadata::metadata>()
                                     .chunk_table())::value_type;
  chunk_table_t const& chunk_table_;
  chunks_t const& chunks_;
  sparse_chunk_codec codec_;
};

template <typename LoggerPolicy>
class metadata_builder_ final : public metadata_builder::impl {
 public:
  using uid_type = file_stat::uid_type;
  using gid_type = file_stat::gid_type;

  metadata_builder_(logger& lgr, metadata_options const& options, bool hollow)
      : LOG_PROXY_INIT(lgr)
      , options_{options}
      , timeres_{options.time_resolution} {
    DWARFS_CHECK(!options.source_os_hint.has_value(),
                 "source OS hint is only allowed when rebuilding metadata");
    md_.initial_dwarfs_version() = current_dwarfs_version();
    md_.source_system() = current_source_system();
    md_.hollow() = hollow;
  }

  template <typename T>
    requires(std::same_as<std::decay_t<T>, thrift::metadata::metadata>)
  metadata_builder_(logger& lgr, T&& md,
                    thrift::metadata::fs_options const* orig_fs_options,
                    filesystem_version const& orig_fs_version,
                    history const& hist, metadata_options const& options)
      : LOG_PROXY_INIT(lgr)
      , md_{std::forward<T>(md)}
      , options_{options}
      , history_{&hist}
      , old_block_size_{md_.block_size().value()}
      , timeres_{options.time_resolution,
                 get_conversion_factors(orig_fs_options),
                 options.timestamp.has_value()}
      , detected_source_os_{try_detect_source_os(lgr, md_, hist, options)} {
    if (auto const feat = md_.features()) {
      features_.set(*feat);
      bool const non_sparse_image = !features_.has(feature::sparsefiles);
      DWARFS_CHECK(
          non_sparse_image || options_.enable_sparse_files,
          "image uses sparse files but sparse files support is disabled");

      if (features_.has(feature::sparsefiles) &&
          md_.large_hole_size().has_value() &&
          !features_.has(feature::sparsefiles_new_lhm)) {
        holes_need_remapping_ = true;
      }
    }

    upgrade_metadata(orig_fs_options, orig_fs_version);
    update_inodes();
  }

  void set_devices(std::vector<device_number> devices) override {
    if (devices.empty()) {
      md_.devices().reset();
      return;
    }

    std::vector<thrift::metadata::device_id> tmp;
    tmp.reserve(devices.size());

    for (auto const& id : devices) {
      auto& dev = tmp.emplace_back();
      dev.major_id() = id.major_id();
      dev.minor_id() = id.minor_id();
    }

    md_.devices() = std::move(tmp);
  }

  void set_symlink_table_size(size_t size) override {
    md_.symlink_table()->resize(size);
  }

  void set_block_size(uint32_t block_size) override {
    md_.block_size() = block_size;
  }

  void set_shared_files_table(
      dwarfs::thrift::metadata::metadata::shared_files_table_member_type
          shared_files) override {
    md_.shared_files_table() = std::move(shared_files);
  }

  void set_category_names(std::vector<std::string> category_names) override {
    md_.category_names() = std::move(category_names);
  }

  void set_block_categories(std::vector<uint32_t> block_categories) override {
    md_.block_categories() = std::move(block_categories);
  }

  void
  set_category_metadata_json(std::vector<std::string> metadata_json) override {
    md_.category_metadata_json() = std::move(metadata_json);
  }

  void set_block_category_metadata(
      std::map<uint32_t, uint32_t> block_metadata) override {
    md_.block_category_metadata() = std::move(block_metadata);
  }

  void add_symlink_table_entry(size_t index, uint32_t entry) override {
    DWARFS_NOTHROW(md_.symlink_table()->at(index)) = entry;
  }

  void gather_chunks(inode_manager const& im, block_manager const& bm,
                     size_t chunk_count) override;

  void gather_entries(entry_storage& storage,
                      metadata_builder::dir_id_vector const& dirs,
                      global_entry_data const& ge_data,
                      uint32_t num_inodes) override;

  void gather_global_entry_data(entry_storage& storage,
                                global_entry_data const& ge_data) override;
  void remap_blocks(std::span<block_mapping const> mapping,
                    size_t new_block_count) override;

  thrift::metadata::metadata build() override;

 private:
  using chunks_t =
      decltype(std::declval<thrift::metadata::metadata>().chunks())::value_type;
  using chunk_table_t = decltype(std::declval<thrift::metadata::metadata>()
                                     .chunk_table())::value_type;
  using categories_t = decltype(std::declval<thrift::metadata::metadata>()
                                    .block_categories())::value_type;
  using category_metadata_t =
      decltype(std::declval<thrift::metadata::metadata>()
                   .block_category_metadata())::value_type;

  static constexpr auto kTmpHoleIx =
      std::numeric_limits<decltype(std::declval<thrift::metadata::metadata>()
                                       .chunks()[0]
                                       .block())::value_type>::max();

  void remap_holes(chunks_t& new_chunks, size_t new_hole_index,
                   size_t max_data_chunk_size, size_t old_hole_index);
  void upgrade_metadata(thrift::metadata::fs_options const* orig_fs_options,
                        filesystem_version const& orig_fs_version);
  void try_repair_metadata();
  void try_repair_path_separator();
  void upgrade_from_pre_v2_2();
  void upgrade_devices();

  bool is_rebuild() const { return history_ != nullptr; }

  void set_timestamp_base(encoded_timestamp timestamp);
  void update_inodes();
  void update_nlink();
  void update_totals_and_size_cache();
  void apply_chmod();

  LOG_PROXY_DECL(LoggerPolicy);
  thrift::metadata::metadata md_;
  feature_set features_;
  metadata_options const& options_;
  history const* history_{nullptr};
  std::optional<size_t> old_block_size_;
  time_resolution_converter timeres_;
  std::optional<dwarfs::internal::fsst_encoder::bulk_compression_result>
      compressed_names_;
  bool holes_need_remapping_{false};
  std::optional<fs_source_os> const detected_source_os_;
};

template <typename LoggerPolicy>
void metadata_builder_<LoggerPolicy>::gather_chunks(inode_manager const& im,
                                                    block_manager const& bm,
                                                    size_t chunk_count) {
  md_.chunk_table()->resize(im.count() + 1);
  md_.chunks().value().reserve(chunk_count);

  std::optional<inode_hole_mapper> hole_mapper;

  if (options_.enable_sparse_files) {
    auto const block_size = md_.block_size().value();
    assert(block_size > 0);
    hole_mapper.emplace(bm.num_blocks(), block_size,
                        im.get_max_data_chunk_size());
  }

  std::size_t inode_num = 0;
  im.for_each_inode_in_order([&](const_inode_handle ino) {
    assert(ino.num() == inode_num);
    auto const total_chunks = md_.chunks()->size();
    DWARFS_NOTHROW(md_.chunk_table()->at(inode_num++)) = total_chunks;
    if (!ino.append_chunks_to(md_.chunks().value(), hole_mapper)) {
      std::ostringstream oss;
      bool all_files_are_invalid{true};
      for (auto fp : ino.all()) {
        auto const is_invalid = fp.is_invalid();
        oss << "\n  " << fp.path_as_string() << " ("
            << (is_invalid ? "invalid" : "valid") << ")";
        if (!is_invalid) {
          all_files_are_invalid = false;
        }
      }
      if (all_files_are_invalid) {
        // we've logged an error already, so keep this at debug level
        LOG_DEBUG << "inconsistent fragments in inode " << ino.num()
                  << ", the following files will be empty:" << oss.str();
      } else {
        LOG_ERROR << "inconsistent fragments in inode " << ino.num()
                  << ", the following files will be empty:" << oss.str();
      }
    }
  });

  bm.map_logical_blocks(md_.chunks().value(), hole_mapper);

  // insert sentinel inode to help determine number of chunks per inode
  assert(inode_num == im.count());
  DWARFS_NOTHROW(md_.chunk_table()->at(inode_num)) = md_.chunks()->size();

  if (hole_mapper && hole_mapper->has_holes()) {
    md_.hole_block_index() = hole_mapper->hole_block_index();
    md_.large_hole_size() = hole_mapper->large_hole_sizes();
    features_.add(feature::sparsefiles);
  }

  LOG_DEBUG << "total number of unique files: " << im.count();
  LOG_DEBUG << "total number of chunks: " << md_.chunks()->size();
}

template <typename LoggerPolicy>
void metadata_builder_<LoggerPolicy>::gather_entries(
    entry_storage& storage, metadata_builder::dir_id_vector const& dirs,
    global_entry_data const& ge_data, uint32_t num_inodes) {
  md_.dir_entries().ensure();
  md_.inodes()->resize(num_inodes);
  md_.directories()->reserve(dirs.size() + 1);

  for (auto id : dirs) {
    auto p = storage.handle(id);

    if (!p.has_parent()) {
      p.set_entry_index(md_.dir_entries()->size());
      p.pack_entry(md_, ge_data, timeres_);
    }

    p.pack(md_, ge_data, timeres_);
  }

  thrift::metadata::directory sentinel;
  sentinel.parent_entry() = 0;
  sentinel.first_entry() = md_.dir_entries()->size();
  sentinel.self_entry() = 0;
  md_.directories()->push_back(sentinel);
}

template <typename LoggerPolicy>
void metadata_builder_<LoggerPolicy>::gather_global_entry_data(
    entry_storage& storage, global_entry_data const& ge_data) {
  if (!options_.plain_names_table && options_.pack_names &&
      storage.has_bulk_compressed_path_components()) {
    compressed_names_ = storage.steal_bulk_compressed_path_components();
  } else {
    md_.names() = storage.get_sorted_path_components();
  }

  md_.symlinks() = ge_data.get_symlinks();

  md_.uids() = options_.uid ? std::vector<file_stat::uid_type>{*options_.uid}
                            : ge_data.get_uids();

  md_.gids() = options_.gid ? std::vector<file_stat::gid_type>{*options_.gid}
                            : ge_data.get_gids();

  md_.modes() = ge_data.get_modes();

  set_timestamp_base(ge_data.get_timestamp_base(timeres_));
}

template <typename LoggerPolicy>
void metadata_builder_<LoggerPolicy>::remap_holes(chunks_t& new_chunks,
                                                  size_t new_hole_index,
                                                  size_t max_data_chunk_size,
                                                  size_t old_hole_index) {
  LOG_DEBUG << "remapping holes (hole index: " << md_.hole_block_index().value()
            << " -> " << new_hole_index << ")";

  auto const old_block_size = old_block_size_.value();
  auto const new_block_size = md_.block_size().value();

  inode_hole_mapper hole_mapper(new_hole_index, new_block_size,
                                max_data_chunk_size);

  {
    // Keep this in a scope since old_codec borrows md_.large_hole_sizes(),
    // which we re-assign below.
    sparse_chunk_codec const old_codec{static_cast<uint32_t>(old_block_size),
                                       static_cast<uint32_t>(old_hole_index),
                                       features_, get_large_hole_sizes(md_)};

    for (auto&& c : new_chunks) {
      if (c.block().value() == old_hole_index) {
        auto const chunk = old_codec.classify(c);
        DWARFS_CHECK(chunk.has_value(), "failed to classify chunk");
        DWARFS_CHECK(chunk->is_hole(), "expected hole chunk");
        hole_mapper.map_hole(c, chunk->size());
      }
    }
  }

  md_.hole_block_index() = hole_mapper.hole_block_index();
  md_.large_hole_size() = hole_mapper.large_hole_sizes();

  holes_need_remapping_ = false;
}

template <typename LoggerPolicy>
void metadata_builder_<LoggerPolicy>::remap_blocks(
    std::span<block_mapping const> mapping, size_t new_block_count) {
  auto tv = LOG_TIMED_VERBOSE;

  auto& old_chunks = md_.chunks().value();
  auto& old_chunk_table = md_.chunk_table().value();

  DWARFS_CHECK(!old_chunk_table.empty(), "chunk table must not be empty");

  auto const old_hole_ix = md_.hole_block_index();

  DWARFS_CHECK(old_hole_ix.has_value() == features_.has(feature::sparsefiles),
               "inconsistent sparse files feature flag");

  chunks_t new_chunks;
  chunk_table_t new_chunk_table;
  size_t max_data_chunk_size{0};

  new_chunk_table.push_back(0);

  // TODO: std::views::adjacent<2> once we drop gcc-12
  for (size_t i = 0; i < old_chunk_table.size() - 1; ++i) {
    auto chunks = old_chunks | std::views::drop(old_chunk_table[i]) |
                  std::views::take(old_chunk_table[i + 1] - old_chunk_table[i]);

    std::vector<block_chunk> mapped_chunks;

    for (auto const& chunk : chunks) {
      if (old_hole_ix && chunk.block().value() == *old_hole_ix) {
        LOG_TRACE << "mapping hole chunk: offset=" << chunk.offset().value()
                  << ", size=" << chunk.size().value();

        mapped_chunks.push_back(
            {kTmpHoleIx, chunk.offset().value(), chunk.size().value()});
      } else {
        LOG_TRACE << "mapping data chunk: block=" << chunk.block().value()
                  << ", offset=" << chunk.offset().value()
                  << ", size=" << chunk.size().value();

        DWARFS_CHECK(chunk.block().value() < mapping.size(),
                     "chunk block out of range");

        auto mapped = mapping[chunk.block().value()].map_chunk(
            chunk.offset().value(), chunk.size().value());

        DWARFS_CHECK(!mapped.empty(), "mapped chunk list is empty");
        LOG_TRACE << "  mapped to " << mapped.size() << " chunks";

        for (auto const& mc : mapped) {
          LOG_TRACE << "    block=" << mc.block << ", offset=" << mc.offset
                    << ", size=" << mc.size;
        }

        auto first = mapped.begin();

        if (!mapped_chunks.empty() &&
            mapped_chunks.back().block != kTmpHoleIx &&
            mapped_chunks.back().block == mapped.front().block &&
            mapped_chunks.back().offset + mapped_chunks.back().size ==
                mapped.front().offset) {
          LOG_TRACE << "  merging with previous chunk";
          mapped_chunks.back().size += mapped.front().size;
          ++first;
        }

        mapped_chunks.insert(mapped_chunks.end(), first, mapped.end());
      }
    }

    for (auto const& chunk : mapped_chunks) {
      auto&& nc = new_chunks.emplace_back();
      nc.block() = chunk.block;
      nc.offset() = chunk.offset;
      nc.size() = chunk.size;

      if (chunk.block != kTmpHoleIx) {
        max_data_chunk_size = std::max(max_data_chunk_size, chunk.size);
      }
    }

    new_chunk_table.push_back(new_chunks.size());
  }

  if (old_hole_ix) {
    remap_holes(new_chunks, new_block_count, max_data_chunk_size, kTmpHoleIx);
  }

  auto const& old_categories = md_.block_categories();
  auto const& old_category_metadata = md_.block_category_metadata();

  if (old_categories.has_value() || old_category_metadata.has_value()) {
    std::unordered_map<uint32_t, uint32_t> block_map;
    for (auto const& m : mapping) {
      for (auto const& c : m.chunks) {
        block_map[c.block] = m.old_block;
      }
    }

    if (old_categories.has_value()) {
      categories_t new_categories;
      new_categories.resize(block_map.size());
      for (auto const& [new_block, old_block] : block_map) {
        new_categories[new_block] = old_categories.value().at(old_block);
      }
      md_.block_categories() = std::move(new_categories);
    }

    if (old_category_metadata.has_value()) {
      category_metadata_t new_category_metadata;
      for (auto const& [new_block, old_block] : block_map) {
        auto it = old_category_metadata.value().find(old_block);
        if (it != old_category_metadata.value().end()) {
          new_category_metadata[new_block] = it->second;
        }
      }
      md_.block_category_metadata() = std::move(new_category_metadata);
    }
  }

  md_.chunks() = std::move(new_chunks);
  md_.chunk_table() = std::move(new_chunk_table);

  tv << "remapping blocks...";
}

template <typename LoggerPolicy>
void metadata_builder_<LoggerPolicy>::set_timestamp_base(
    encoded_timestamp timestamp) {
  md_.timestamp_base() = timestamp.seconds;
  if (timestamp.subsecond != 0) {
    md_.timestamp_base_subsec() = timestamp.subsecond;
  } else {
    md_.timestamp_base_subsec().reset();
  }
}

template <typename LoggerPolicy>
void metadata_builder_<LoggerPolicy>::update_inodes() {
  bool const update_uid{options_.uid.has_value()};
  bool const update_gid{options_.gid.has_value()};
  bool const set_timestamp{options_.timestamp.has_value()};
  bool const remove_atime_ctime{
      !options_.keep_all_times &&
      !(md_.options().has_value() && md_.options()->mtime_only().value())};
  bool const update_resolution{timeres_.requires_conversion()};

  if (!update_uid && !update_gid && !set_timestamp && !remove_atime_ctime &&
      !update_resolution && options_.chmod_specifiers.empty()) {
    // nothing to do
    return;
  }

  auto const timestamp = options_.timestamp
                             ? timeres_.encode_timestamp(*options_.timestamp)
                             : encoded_timestamp{};
  auto const tb_adjust =
      update_resolution && !set_timestamp
          ? timeres_.offset_conversion_remainder(md_.timestamp_base().value())
          : 0;

  for (auto&& inode : md_.inodes().value()) {
    if (update_uid) {
      inode.owner_index() = 0;
    }

    if (update_gid) {
      inode.group_index() = 0;
    }

    if (set_timestamp) {
      inode.mtime_offset() = 0;
      inode.mtime_subsec() = 0;
    } else if (update_resolution) {
      inode.mtime_offset() =
          timeres_.convert_offset(inode.mtime_offset().value() + tb_adjust);
      inode.mtime_subsec() =
          timeres_.convert_subsec(inode.mtime_subsec().value());
    }

    if (set_timestamp || remove_atime_ctime) {
      inode.atime_offset() = 0;
      inode.ctime_offset() = 0;
      inode.atime_subsec() = 0;
      inode.ctime_subsec() = 0;
    } else if (update_resolution) {
      inode.atime_offset() =
          timeres_.convert_offset(inode.atime_offset().value() + tb_adjust);
      inode.atime_subsec() =
          timeres_.convert_subsec(inode.atime_subsec().value());
      inode.ctime_offset() =
          timeres_.convert_offset(inode.ctime_offset().value() + tb_adjust);
      inode.ctime_subsec() =
          timeres_.convert_subsec(inode.ctime_subsec().value());
    }
  }

  apply_chmod();

  if (update_uid) {
    md_.uids() = std::vector<uid_type>{*options_.uid};
  }

  if (update_gid) {
    md_.gids() = std::vector<gid_type>{*options_.gid};
  }

  if (set_timestamp) {
    set_timestamp_base(timestamp);
  } else if (update_resolution) {
    set_timestamp_base(
        {timeres_.convert_offset(md_.timestamp_base().value()),
         timeres_.convert_subsec(md_.timestamp_base_subsec().value_or(0))});
  }
}

template <typename LoggerPolicy>
void metadata_builder_<LoggerPolicy>::apply_chmod() {
  if (options_.chmod_specifiers.empty()) {
    return;
  }

  std::vector<uint32_t> new_modes;
  std::unordered_map<uint32_t, uint32_t> new_mode_index_map;
  auto xfm =
      chmod_transformer::build_chain(options_.chmod_specifiers, options_.umask);

  for (auto&& inode : md_.inodes().value()) {
    static constexpr uint32_t kPermissionsMask = 07777;
    auto const mode_index = inode.mode_index().value();
    auto const mode = md_.modes()->at(mode_index);
    auto permissions = mode & kPermissionsMask;
    auto const file_type = posix_file_type::from_mode(mode);

    for (auto& c : xfm) {
      if (auto new_perm = c.transform(
              permissions, file_type == posix_file_type::directory)) {
        permissions = *new_perm;
      }
    }

    auto const new_mode = (mode & ~kPermissionsMask) | permissions;
    auto [it, inserted] =
        new_mode_index_map.emplace(new_mode, new_modes.size());
    if (inserted) {
      new_modes.push_back(new_mode);
    }
    inode.mode_index() = it->second;
  }

  md_.modes() = std::move(new_modes);
}

template <typename LoggerPolicy>
void metadata_builder_<LoggerPolicy>::update_totals_and_size_cache() {
  auto tv = LOG_TIMED_VERBOSE;

  uint64_t total_fs_size{0};
  uint64_t total_allocated_fs_size{0};
  uint64_t total_hardlink_size{0};
  uint64_t total_allocated_hardlink_size{0};

  auto const lnk_offset = find_inode_rank_offset(md_, inode_rank::INO_LNK);
  auto const reg_offset = find_inode_rank_offset(md_, inode_rank::INO_REG);
  auto const dev_offset = find_inode_rank_offset(md_, inode_rank::INO_DEV);

  dwarfs::container::auto_packed_int_vector<std::size_t> nlink_table;

  if (options_.no_hardlink_table && lnk_offset < dev_offset) {
    nlink_table.resize(dev_offset - lnk_offset);

    for (auto const& de : md_.dir_entries().value()) {
      auto const inode_num = de.inode_num().value();
      assert(inode_num < md_.inodes()->size());

      if (lnk_offset <= inode_num && inode_num < dev_offset) {
        ++nlink_table[inode_num - lnk_offset];
      }
    }
  }

  auto const add_size = [&](auto inode_num, uint64_t size,
                            uint64_t allocated_size) {
    auto const nlink =
        options_.no_hardlink_table
            ? nlink_table[inode_num - lnk_offset]
            : md_.inodes()->at(inode_num).nlink_minus_one().value() + 1;

    total_fs_size += size;
    total_allocated_fs_size += allocated_size;
    total_hardlink_size += size * (nlink - 1);
    total_allocated_hardlink_size += allocated_size * (nlink - 1);
  };

  auto const& symlink_table = md_.symlink_table().value();
  assert(symlink_table.size() == reg_offset - lnk_offset);

  if (!symlink_table.empty()) {
    // The metadata builder *always* works on thawed metadata, so we don't
    // need to consider packed symlinks here.
    auto const& symlinks = md_.symlinks().value();

    for (auto ino = lnk_offset; ino < reg_offset; ++ino) {
      auto const ix = symlink_table[ino - lnk_offset];
      assert(ix < symlinks.size());
      auto const size = symlinks[ix].size();
      add_size(ino, size, size);
    }
  }

  if (reg_offset < dev_offset) {
    md_.reg_file_size_cache().ensure();
    auto& cache = md_.reg_file_size_cache().value();
    cache.min_chunk_count() = options_.inode_size_cache_min_chunk_count;

    auto const& shared = md_.shared_files_table();
    auto const num_unique_files = (dev_offset - reg_offset) - shared->size();

    DWARFS_CHECK(!holes_need_remapping_,
                 "inode_size_provider requires remapped holes");

    inode_size_provider isp(md_, features_);

    for (auto inode_num = reg_offset; inode_num < dev_offset;) {
      auto const reg_inode_num = inode_num - reg_offset;
      std::optional<uint32_t> const shared_index =
          reg_inode_num >= num_unique_files
              ? std::optional<uint32_t>{shared->at(reg_inode_num -
                                                   num_unique_files)}
              : std::nullopt;
      auto const chunk_table_index = shared_index.has_value()
                                         ? num_unique_files + *shared_index
                                         : reg_inode_num;
      auto const info = isp.get(chunk_table_index);

      if (info.num_chunks >= options_.inode_size_cache_min_chunk_count) {
        LOG_DEBUG << "caching size " << info.size << " for chunk table index "
                  << chunk_table_index << " with " << info.num_chunks
                  << " chunks";

        cache.size_lookup()->emplace(chunk_table_index, info.size);

        if (info.allocated_size != info.size) {
          LOG_DEBUG << "caching allocated size " << info.allocated_size
                    << " for chunk table index " << chunk_table_index
                    << " with " << info.num_chunks << " chunks";

          cache.allocated_size_lookup()->emplace(chunk_table_index,
                                                 info.allocated_size);
        }
      } else if (auto const it = cache.size_lookup()->find(chunk_table_index);
                 it != cache.size_lookup()->end()) {
        LOG_DEBUG << "removing cached size for chunk table index "
                  << chunk_table_index;
        cache.size_lookup()->erase(it);

        if (auto const ait =
                cache.allocated_size_lookup()->find(chunk_table_index);
            ait != cache.allocated_size_lookup()->end()) {
          LOG_DEBUG << "removing cached allocated size for chunk table index "
                    << chunk_table_index;
          cache.allocated_size_lookup()->erase(ait);
        }
      }

      uint32_t shared_count = 1;

      if (shared_index.has_value()) {
        for (auto i = reg_inode_num - num_unique_files + 1;
             i < shared->size() && shared->at(i) == *shared_index; ++i) {
          ++shared_count;
        }
      }

      for (uint32_t i = 0; i < shared_count; ++i) {
        add_size(inode_num, info.size, info.allocated_size);

        ++inode_num;
      }
    }
  }

  if (auto const orig = md_.total_fs_size().value();
      orig > 0 && orig != total_fs_size) {
    LOG_WARN << "correcting total file system size: was " << orig << ", now "
             << total_fs_size;
  }

  md_.total_fs_size() = total_fs_size;

  if (options_.enable_sparse_files) {
    if (md_.total_allocated_fs_size().has_value() &&
        md_.total_allocated_fs_size().value() != total_allocated_fs_size) {
      if (total_allocated_fs_size == total_fs_size) {
        LOG_WARN
            << "clearing total allocated file system size for non-sparse image";
        md_.total_allocated_fs_size().reset();
      } else {
        LOG_WARN << "correcting total allocated file system size: was "
                 << md_.total_allocated_fs_size().value() << ", now "
                 << total_allocated_fs_size;
        md_.total_allocated_fs_size() = total_allocated_fs_size;
      }
    } else if (total_allocated_fs_size != total_fs_size) {
      LOG_DEBUG << "setting total allocated file system size to "
                << total_allocated_fs_size;
      md_.total_allocated_fs_size() = total_allocated_fs_size;
    }
  } else {
    assert(!md_.total_allocated_fs_size().has_value());
    if (total_allocated_fs_size != total_fs_size) {
      LOG_WARN << "non-sparse image has allocated size different from total "
                  "size: allocated="
               << total_allocated_fs_size << ", total=" << total_fs_size;
    }
  }

  if (md_.total_hardlink_size().has_value() &&
      md_.total_hardlink_size().value() != total_hardlink_size) {
    if (total_hardlink_size == 0) {
      LOG_WARN << "clearing total hardlink size";
      md_.total_hardlink_size().reset();
    } else {
      LOG_WARN << "correcting total hardlink size: was "
               << md_.total_hardlink_size().value() << ", now "
               << total_hardlink_size;
      md_.total_hardlink_size() = total_hardlink_size;
    }
  } else if (total_hardlink_size != 0) {
    LOG_DEBUG << "setting total hardlink size to " << total_hardlink_size;
    md_.total_hardlink_size() = total_hardlink_size;
  }

  if (md_.total_allocated_hardlink_size().has_value() &&
      md_.total_allocated_hardlink_size().value() !=
          total_allocated_hardlink_size) {
    if (total_hardlink_size == 0) {
      LOG_WARN << "clearing total allocated hardlink size";
      md_.total_allocated_hardlink_size().reset();
    } else {
      LOG_WARN << "correcting total allocated hardlink size: was "
               << md_.total_allocated_hardlink_size().value() << ", now "
               << total_allocated_hardlink_size;
      md_.total_allocated_hardlink_size() = total_allocated_hardlink_size;
    }
  } else if (total_hardlink_size != 0) {
    LOG_DEBUG << "setting total allocated hardlink size to "
              << total_allocated_hardlink_size;
    md_.total_allocated_hardlink_size() = total_allocated_hardlink_size;
  }

  tv << "updating total sizes and inode size cache...";
}

template <typename LoggerPolicy>
void metadata_builder_<LoggerPolicy>::update_nlink() {
  if (md_.options().has_value() &&
      md_.options().value().inodes_have_nlink().value() !=
          options_.no_hardlink_table) {
    LOG_DEBUG << "keeping existing nlink fields";
    return;
  }

  if (md_.inodes().value().empty()) {
    LOG_DEBUG << "no inodes, skipping nlink update";
    return;
  }

  auto const reg_offset = find_inode_rank_offset(md_, inode_rank::INO_REG);
  auto const dev_offset = find_inode_rank_offset(md_, inode_rank::INO_DEV);
  bool has_non_regular_file_hardlinks = false;

  auto td = LOG_TIMED_DEBUG;

  if (options_.no_hardlink_table) {
    LOG_DEBUG << "hardlink table disabled, clearing nlink fields";

    if (is_rebuild()) {
      // simply set nlink_minus_one to 0 for all inodes
      for (auto&& inode : md_.inodes().value()) {
        inode.nlink_minus_one() = 0;
      }
    } else {
      auto const end_offset = md_.inodes()->size();
      auto const num_reg = dev_offset - reg_offset;

      dwarfs::container::auto_packed_int_vector<std::size_t> nlinks(
          1, end_offset - num_reg);

      for (auto const& de : md_.dir_entries().value()) {
        auto const inode_num = de.inode_num().value();
        assert(inode_num < md_.inodes()->size());

        if (reg_offset <= inode_num && inode_num < dev_offset) {
          continue; // skip regular files
        }

        auto const index =
            inode_num >= dev_offset ? inode_num - num_reg : inode_num;

        if (++nlinks[index] > 1) {
          has_non_regular_file_hardlinks = true;
          break;
        }
      }
    }
  } else {
    assert(std::ranges::all_of(md_.inodes().value(), [](auto const& inode) {
      return inode.nlink_minus_one().value() == 0;
    }));

    for (auto&& de : md_.dir_entries().value()) {
      auto const inode_num = de.inode_num().value();
      assert(inode_num < md_.inodes()->size());
      auto&& inode = md_.inodes()->at(inode_num);
      ++inode.nlink_minus_one();

      if (!has_non_regular_file_hardlinks &&
          (inode_num < reg_offset || inode_num >= dev_offset) &&
          inode.nlink_minus_one().value() > 1) {
        has_non_regular_file_hardlinks = true;
      }
    }

    for (auto&& inode : md_.inodes().value()) {
      assert(inode.nlink_minus_one().value() >= 1);
      --inode.nlink_minus_one();
    }
  }

  td << "updating inode nlink fields...";

  if (!is_rebuild() && has_non_regular_file_hardlinks) {
    LOG_VERBOSE << "file system has non-regular file hardlinks";
    features_.add(feature::non_regfile_hardlinks);
  }
}

template <typename LoggerPolicy>
thrift::metadata::metadata metadata_builder_<LoggerPolicy>::build() {
  LOG_VERBOSE << "building metadata";

  thrift::metadata::fs_options fsopts;
  fsopts.mtime_only() = !options_.keep_all_times;

  {
    auto const new_conv = timeres_.new_conversion_factors();

    if (auto const sec = new_conv.sec) {
      fsopts.time_resolution_sec() = *sec;
    }

    if (auto const nsec = new_conv.nsec) {
      fsopts.subsecond_resolution_nsec_multiplier() = *nsec;
    }
  }

  fsopts.packed_chunk_table() = options_.pack_chunk_table;
  fsopts.packed_directories() = options_.pack_directories;
  fsopts.packed_shared_files_table() = options_.pack_shared_files_table;
  fsopts.inodes_have_nlink() = !options_.no_hardlink_table;

  if (holes_need_remapping_) {
    auto& chunks = md_.chunks().value();
    auto const hole_block_ix = md_.hole_block_index();
    size_t max_data_chunk_size{0};

    assert(hole_block_ix.has_value());

    // We could optimize this by looking up the number of bits used to store
    // the chunk size, but this is hardly ever going to be used...
    for (auto const& chunk : chunks) {
      max_data_chunk_size =
          std::max<size_t>(max_data_chunk_size, chunk.size().value());
    }

    remap_holes(chunks, *hole_block_ix, max_data_chunk_size, *hole_block_ix);
  }

  if (md_.large_hole_size()) {
    if (md_.large_hole_size()->empty()) {
      md_.large_hole_size().reset();
    } else {
      features_.add(feature::sparsefiles_new_lhm);
    }
  }

  if (md_.devices()) {
    features_.add(feature::device_major_minor);
  }

  update_nlink();
  update_totals_and_size_cache();

  if (options_.pack_directories) {
    // pack directories
    uint32_t last_first_entry = 0;

    for (auto&& d : md_.directories().value()) {
      d.parent_entry() = 0; // this will be recovered
      d.self_entry() = 0;   // this will be recovered
      auto delta = d.first_entry().value() - last_first_entry;
      last_first_entry = d.first_entry().value();
      d.first_entry() = delta;
    }
  } else {
    // Check sentinel directory and fix if necessary.
    //
    // For the sentinel, only the `first_entry` field is relevant, but due to
    // an off-by-one bug in `unpack_directories()`, the `self_entry` field
    // could get populated with a non-zero value. We simply clear it here.

    auto&& sentinel = md_.directories()->back();

    if (sentinel.self_entry().value() != 0) {
      LOG_INFO << "fixing inconsistent sentinel directory";
      sentinel.self_entry() = 0;
    }
  }

  if (options_.pack_chunk_table) {
    // delta-compress chunk table
    std::adjacent_difference(md_.chunk_table()->begin(),
                             md_.chunk_table()->end(),
                             md_.chunk_table()->begin());
  }

  if (options_.pack_shared_files_table) {
    if (!md_.shared_files_table()->empty()) {
      auto&& sf = md_.shared_files_table().value();
      DWARFS_CHECK(std::ranges::is_sorted(sf),
                   "shared files vector not sorted");
      dwarfs::thrift::metadata::metadata::shared_files_table_member_type
          compressed;
      compressed.reserve(sf.back() + 1);

      uint32_t count = 0;
      uint32_t index = 0;
      for (auto i : sf) {
        if (i == index) {
          ++count;
        } else {
          ++index;
          DWARFS_CHECK(i == index, "inconsistent shared files vector");
          DWARFS_CHECK(count >= 2, "unique file in shared files vector");
          compressed.push_back(count - 2);
          count = 1;
        }
      }

      compressed.push_back(count - 2);

      DWARFS_CHECK(compressed.size() == sf.back() + 1,
                   "unexpected compressed vector size");

      sf.swap(compressed);
    }
  }

  if (!options_.plain_names_table) {
    auto ti = LOG_TIMED_INFO;
    auto const options = string_table::pack_options(
        options_.pack_names, options_.pack_names_index,
        options_.force_pack_string_tables);

    if (compressed_names_) {
      md_.compact_names() =
          string_table::pack(std::move(*compressed_names_), options);
      compressed_names_.reset();
    } else {
      md_.compact_names() = string_table::pack(md_.names().value(), options);
      thrift::metadata::metadata tmp;
      md_.names().copy_from(tmp.names());
    }
    ti << "saving names table...";
  }

  if (!options_.plain_symlinks_table) {
    auto ti = LOG_TIMED_INFO;
    md_.compact_symlinks() = string_table::pack(
        md_.symlinks().value(),
        string_table::pack_options(options_.pack_symlinks,
                                   options_.pack_symlinks_index,
                                   options_.force_pack_string_tables));
    thrift::metadata::metadata tmp;
    md_.symlinks().copy_from(tmp.symlinks());
    ti << "saving symlinks table...";
  }

  if (options_.no_category_names) {
    md_.category_names().reset();
    md_.block_categories().reset();
  }

  if (options_.no_category_names || options_.no_category_metadata) {
    md_.category_metadata_json().reset();
    md_.block_category_metadata().reset();
  }

  md_.options() = fsopts;
  md_.features() = features_.get();

  md_.dwarfs_version() = current_dwarfs_version();
  if (options_.no_create_timestamp) {
    md_.create_timestamp().reset();
  } else {
    md_.create_timestamp() =
        options_.create_timestamp.value_or(std::time(nullptr));
  }

  if (!md_.preferred_path_separator().has_value()) {
    md_.preferred_path_separator() =
        static_cast<uint32_t>(std::filesystem::path::preferred_separator);
  }

  return std::move(md_);
}

template <typename LoggerPolicy>
void metadata_builder_<LoggerPolicy>::upgrade_from_pre_v2_2() {
  // === v2.2 metadata ===
  //
  // - `directories` is indexed by directory inode number; this is exactly
  //   the same as today.
  // - `entry_table_v2_2` is indexed by "inode number" and returns an index
  //   into `inodes`.
  // - `inodes` sort of combine the inode data with data from the new
  //   `dir_entries` array. Inodes are ordered by directory entry index
  //   (i.e. `first_entry`, `parent_entry` can be used to directly index
  //   into `inodes`).
  // - The format cannot properly represent hardlinks. Rather, it represents
  //   all shared files as hardlinks, which is not correct.
  //
  // In order to upgrade to the new format, we need to:
  //
  // - Keep the `directories` array as is.
  // - Rebuild the `inodes` array to be indexed by inode number; the new
  //   format potentially has *much* more inode numbers than the old format
  //   because shared files don't share inode numbers anymore, only hardlinks
  //   do. The order of the new `inodes` array is exactly the same as the
  //   old `entry_table_v2_2` array, *except* for regular files, where order
  //   needs to take shared files into account. This means regular file
  //   inode numbers will change and this needs to be tracked. This also
  //   means that both the `chunk_table` and `chunks` arrays need to be
  //   rebuilt.
  // - Build the `shared_files_table` array. If multiple entries in `inodes`
  //   share the same `inode_v2_2`, they are considered shared files.
  // - Don't try to perform any hardlink detection, as the old format doesn't
  //   properly represent hardlinks.
  // - Build the `dir_entries` array.
  //
  // Here's a rough outline of the upgrade process:
  //
  // - Determine the number of entries that reference the same `inode_v2_2`.
  //   This will allow us to distinguish between unique and shared files.

  LOG_DEBUG << "upgrading entry_table_v2_2 to dir_entries";

  auto const lnk_offset = find_inode_rank_offset(md_, inode_rank::INO_LNK);
  auto const reg_offset = find_inode_rank_offset(md_, inode_rank::INO_REG);
  auto const dev_offset = find_inode_rank_offset(md_, inode_rank::INO_DEV);

  LOG_TRACE << "lnk_offset: " << lnk_offset;
  LOG_TRACE << "reg_offset: " << reg_offset;
  LOG_TRACE << "dev_offset: " << dev_offset;

  dwarfs::container::auto_packed_int_vector<std::size_t> reg_inode_refs(
      0, md_.chunk_table()->size() - 1);

  for (auto const& inode : md_.inodes().value()) {
    auto const inode_v2_2 = inode.inode_v2_2().value();
    if (reg_offset <= inode_v2_2 && inode_v2_2 < dev_offset) {
      auto const index = inode_v2_2 - reg_offset;
      if (index < reg_inode_refs.size()) {
        ++reg_inode_refs[index];
      }
    }
  }

  auto const unique_files =
      std::count_if(reg_inode_refs.begin(), reg_inode_refs.end(),
                    [](auto ref) { return ref == 1; });

  auto const num_reg_files =
      std::accumulate(reg_inode_refs.begin(), reg_inode_refs.end(), 0,
                      [](auto sum, auto ref) { return sum + ref; });

  LOG_TRACE << "unique_files: " << unique_files;
  LOG_TRACE << "num_reg_files: " << num_reg_files;

  auto const& entry_table = md_.entry_table_v2_2().value();

  thrift::metadata::metadata newmd;
  auto& dir_entries = newmd.dir_entries().emplace();
  dir_entries.reserve(md_.inodes()->size());
  auto& shared_files = newmd.shared_files_table().emplace();
  shared_files.reserve(num_reg_files - unique_files);
  auto& chunks = newmd.chunks().ensure();
  chunks.reserve(md_.chunks()->size());
  auto& chunk_table = newmd.chunk_table().ensure();
  chunk_table.reserve(md_.chunk_table()->size());
  chunk_table.push_back(0);
  auto& inodes = newmd.inodes().ensure();
  inodes.resize(md_.inodes()->size());

  newmd.directories().copy_from(md_.directories());
  for (auto&& d : newmd.directories().value()) {
    d.parent_entry() = entry_table[d.parent_entry().value()];
  }
  auto& dirs = newmd.directories().value();

  uint32_t const shared_offset = reg_offset + unique_files;
  uint32_t unique_inode = reg_offset;
  uint32_t shared_inode = shared_offset;
  uint32_t shared_chunk_index = 0;
  phmap::flat_hash_map<uint32_t, uint32_t> shared_inode_map;
  thrift::metadata::metadata::chunks_member_type shared_chunks;
  dwarfs::container::auto_packed_int_vector<std::size_t> shared_chunk_table;
  shared_chunk_table.push_back(0);

  for (auto const& inode : md_.inodes().value()) {
    auto const self_index = dir_entries.size();
    auto&& de = dir_entries.emplace_back();
    de.name_index() = inode.name_index_v2_2().value();
    auto inode_v2_2 = inode.inode_v2_2().value();

    if (inode_v2_2 < reg_offset) {
      de.inode_num() = inode_v2_2;

      // must reconstruct self_entry for directories
      if (inode_v2_2 < lnk_offset) {
        dirs.at(inode_v2_2).self_entry() = self_index;
      }
    } else if (inode_v2_2 < dev_offset) {
      auto const index = inode_v2_2 - reg_offset;
      auto const refs = reg_inode_refs[index];
      auto const chunk_begin = md_.chunk_table()->at(index);
      auto const chunk_end = md_.chunk_table()->at(index + 1);

      if (refs == 1) {
        chunk_table.push_back(chunk_table.back() + chunk_end - chunk_begin);
        for (uint32_t i = chunk_begin; i < chunk_end; ++i) {
          chunks.push_back(md_.chunks()->at(i));
        }
        de.inode_num() = unique_inode++;
      } else {
        auto [it, inserted] =
            shared_inode_map.emplace(inode_v2_2, shared_inode);
        if (inserted) {
          for (uint32_t i = 0; i < refs; ++i) {
            shared_files.push_back(shared_chunk_index);
          }
          ++shared_chunk_index;
          shared_inode += refs;
          shared_chunk_table.push_back(shared_chunk_table.back() + chunk_end -
                                       chunk_begin);
          for (uint32_t i = chunk_begin; i < chunk_end; ++i) {
            shared_chunks.push_back(md_.chunks()->at(i));
          }
        }
        de.inode_num() = it->second++;
      }
    } else {
      de.inode_num() = (inode_v2_2 - dev_offset) + reg_offset + num_reg_files;
      LOG_TRACE << "dev/oth inode: " << inode_v2_2 << " -> "
                << de.inode_num().value();
    }

    auto&& ni = inodes.at(de.inode_num().value());
    ni.mode_index() = inode.mode_index().value();
    ni.owner_index() = inode.owner_index().value();
    ni.group_index() = inode.group_index().value();
    ni.atime_offset() = inode.atime_offset().value();
    ni.mtime_offset() = inode.mtime_offset().value();
    ni.ctime_offset() = inode.ctime_offset().value();
  }

  std::ranges::transform(shared_chunk_table, shared_chunk_table.begin(),
                         [&](auto i) { return i + chunks.size(); });

  DWARFS_CHECK(chunk_table.back() == shared_chunk_table.front(),
               "inconsistent chunk tables");

  chunks.insert(chunks.end(), shared_chunks.begin(), shared_chunks.end());
  chunk_table.insert(chunk_table.end(), shared_chunk_table.begin() + 1,
                     shared_chunk_table.end());

  newmd.symlink_table().copy_from(md_.symlink_table());
  newmd.uids().copy_from(md_.uids());
  newmd.gids().copy_from(md_.gids());
  newmd.modes().copy_from(md_.modes());
  newmd.names().copy_from(md_.names());
  newmd.symlinks().copy_from(md_.symlinks());
  newmd.timestamp_base().copy_from(md_.timestamp_base());
  newmd.timestamp_base_subsec().copy_from(md_.timestamp_base_subsec());
  newmd.initial_dwarfs_version().copy_from(md_.initial_dwarfs_version());
  newmd.source_system().copy_from(md_.source_system());
  newmd.hollow().copy_from(md_.hollow());
  newmd.block_size().copy_from(md_.block_size());
  newmd.total_fs_size().copy_from(md_.total_fs_size());
  newmd.devices_v1().copy_from(md_.devices_v1());
  newmd.devices().copy_from(md_.devices());
  newmd.options().copy_from(md_.options());

  md_ = std::move(newmd);
}

template <typename LoggerPolicy>
void metadata_builder_<LoggerPolicy>::upgrade_devices() {
  device_number_layout layout = device_number_layout::unknown;

  switch (detected_source_os_.value()) {
  case fs_source_os::os_linux:
    layout = device_number_layout::linux_dev_t;
    break;
  case fs_source_os::os_macos:
    layout = device_number_layout::macos_dev_t;
    break;
  case fs_source_os::os_freebsd:
    layout = device_number_layout::freebsd_dev_t;
    break;
  default:
    LOG_WARN << "unsupported source OS for device number upgrade ("
             << std::to_underlying(detected_source_os_.value()) << ")";
    return;
  }

  std::vector<thrift::metadata::device_id> tmp;
  tmp.reserve(md_.devices_v1()->size());

  for (auto const& old : md_.devices_v1().value()) {
    std::error_code ec;
    device_number id(layout, old, ec);

    if (ec) {
      LOG_ERROR << "failed to convert device number " << old << ": "
                << ec.message() << " (layout: " << std::to_underlying(layout)
                << ")";
      return;
    }

    LOG_DEBUG << "upgrading device number " << old << " -> " << id.major_id()
              << ":" << id.minor_id()
              << " (layout: " << std::to_underlying(layout) << ")";

    auto& dev = tmp.emplace_back();
    dev.major_id() = id.major_id();
    dev.minor_id() = id.minor_id();
  }

  md_.devices() = std::move(tmp);
  md_.devices_v1().reset();
}

template <typename LoggerPolicy>
void metadata_builder_<LoggerPolicy>::upgrade_metadata(
    thrift::metadata::fs_options const* orig_fs_options,
    filesystem_version const& orig_fs_version) {
  auto tv = LOG_TIMED_VERBOSE;

  // std::cout << apache::thrift::debugString(md_);

  // Recover provenance before upgrading legacy metadata or dropping the
  // version history. Only persist versions that can be established reliably.
  if (!md_.initial_dwarfs_version()) {
    if (auto const version =
            try_get_initial_dwarfs_version(md_, /*release_only=*/true)) {
      md_.initial_dwarfs_version() = std::string(*version);
    }
  }

  thrift::metadata::history_entry histent;
  histent.major() = orig_fs_version.major;
  histent.minor() = orig_fs_version.minor;
  histent.dwarfs_version().copy_from(md_.dwarfs_version());
  histent.block_size() = md_.block_size().value();
  if (orig_fs_options) {
    histent.options().ensure();
    histent.options() = *orig_fs_options;
  }

  if (!md_.dir_entries()) {
    upgrade_from_pre_v2_2();
  }

  if (md_.devices_v1()) {
    if (md_.devices_v1()->empty()) {
      md_.devices_v1().reset();
    } else if (!md_.devices()) {
      if (detected_source_os_) {
        upgrade_devices();
      } else {
        LOG_WARN << "detected source OS is unknown, cannot upgrade devices";
      }
    }
  }

  tv << "upgrading metadata...";

  // Do this *before* potentially erasing the version history,
  // but *after* upgrading from pre-v2.2 metadata.
  try_repair_metadata();

  if (options_.no_metadata_version_history) {
    md_.metadata_version_history().reset();
  } else {
    md_.metadata_version_history().ensure();
    md_.metadata_version_history()->push_back(std::move(histent));
  }
}

template <typename LoggerPolicy>
void metadata_builder_<LoggerPolicy>::try_repair_metadata() {
  try_repair_path_separator();
}

template <typename LoggerPolicy>
void metadata_builder_<LoggerPolicy>::try_repair_path_separator() {
  // Images with explicit source system information were created after the
  // preferred path separator bug was fixed.
  if (md_.source_system()) {
    return;
  }

  // Check if the preferred path separator has been altered during
  // a previous metadata rebuild.

  if (!md_.preferred_path_separator().has_value()) {
    // This is an old image that *must* originate from Linux.
    LOG_INFO << "setting preferred path separator to '/' for legacy image";
    md_.preferred_path_separator() = static_cast<uint32_t>('/');
    return;
  }

  auto const ver =
      semver::parse(md_.dwarfs_version().value(), kLibdwarfsPrefixV);

  if (ver && *ver >= semver{0, 16, 0}) {
    // This was written by a version that already repairs the preferred path
    // separator if possible.
    return;
  }

  if (md_.symlink_table().value().empty()) {
    // There are no symlinks, so the preferred path separator is irrelevant.
    return;
  }

  std::optional<uint32_t> determined_sep;

  if (detected_source_os_) {
    determined_sep = static_cast<uint32_t>(
        *detected_source_os_ == fs_source_os::os_windows ? '\\' : '/');
  } else {
    std::size_t num_posix_sep{0};
    std::size_t num_win_sep{0};

    // The metadata builder *always* works on thawed metadata, so we don't
    // need to consider packed symlinks here.
    for (auto const& path : md_.symlinks().value()) {
      for (auto const c : path) {
        if (c == '/') {
          ++num_posix_sep;
        } else if (c == '\\') {
          ++num_win_sep;
        }
      }
    }

    LOG_DEBUG << "found " << num_posix_sep << " POSIX separators and "
              << num_win_sep << " Windows separators in symlinks";

    if ((num_posix_sep == 0) != (num_win_sep == 0)) {
      determined_sep = num_win_sep > 0 ? '\\' : '/';
    }
  }

  if (!determined_sep.has_value()) {
    LOG_WARN << "unable to determine preferred path separator, keeping "
                "existing value";
    return;
  }

  if (md_.preferred_path_separator().value() != *determined_sep) {
    LOG_WARN << "preferred path separator is inconsistent with symlink table, "
             << "changing from '"
             << static_cast<char>(md_.preferred_path_separator().value())
             << "' to '" << static_cast<char>(*determined_sep) << "'";
    md_.preferred_path_separator() = *determined_sep;
  }
}

} // namespace

std::vector<block_chunk>
block_mapping::map_chunk(size_t offset, size_t size) const {
  std::vector<block_chunk> mapped;

  size_t pos{0};

  for (auto const& chunk : chunks) {
    if (pos + chunk.size > offset) {
      auto mapped_offset = offset - pos;
      auto mapped_size = std::min(size, chunk.size - mapped_offset);
      mapped.push_back(
          {chunk.block, chunk.offset + mapped_offset, mapped_size});
      size -= mapped_size;
      if (size == 0) {
        break;
      }
      offset += mapped_size;
    }

    pos += chunk.size;
  }

  DWARFS_CHECK(size == 0, "failed to map chunk, size mismatch");

  return mapped;
}

metadata_builder::metadata_builder(logger& lgr, metadata_options const& options,
                                   bool hollow)
    : impl_{make_unique_logging_object<impl, metadata_builder_,
                                       default_logger_policy>(lgr, options,
                                                              hollow)} {}

metadata_builder::metadata_builder(
    logger& lgr, thrift::metadata::metadata const& md,
    thrift::metadata::fs_options const* orig_fs_options,
    filesystem_version const& orig_fs_version, history const& hist,
    metadata_options const& options)
    : impl_{make_unique_logging_object<impl, metadata_builder_,
                                       default_logger_policy>(
          lgr, md, orig_fs_options, orig_fs_version, hist, options)} {}

metadata_builder::metadata_builder(
    logger& lgr, thrift::metadata::metadata&& md,
    thrift::metadata::fs_options const* orig_fs_options,
    filesystem_version const& orig_fs_version, history const& hist,
    metadata_options const& options)
    : impl_{make_unique_logging_object<impl, metadata_builder_,
                                       default_logger_policy>(
          lgr, std::move(md), orig_fs_options, orig_fs_version, hist,
          options)} {}

metadata_builder::~metadata_builder() = default;

} // namespace dwarfs::writer::internal
