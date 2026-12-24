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
#include <array>
#include <bit>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <iostream>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

#ifdef _WIN32
#include <io.h>
#endif

#include <fmt/format.h>
#include <fmt/ostream.h>
#if FMT_VERSION >= 110000
#include <fmt/ranges.h>
#endif

#include <range/v3/view/enumerate.hpp>
#include <range/v3/view/map.hpp>

#include <dwarfs/portability/jthread.h>

#include <dwarfs/binary_literals.h>
#include <dwarfs/block_compressor.h>
#include <dwarfs/block_compressor_parser.h>
#include <dwarfs/checksum.h>
#include <dwarfs/command_line.h>
#include <dwarfs/compiler.h>
#include <dwarfs/compressor_factory.h>
#include <dwarfs/config.h>
#include <dwarfs/container/sorted_array_map.h>
#include <dwarfs/conv.h>
#include <dwarfs/decompressor_factory.h>
#include <dwarfs/error.h>
#include <dwarfs/file_access.h>
#include <dwarfs/integral_value_parser.h>
#include <dwarfs/logger.h>
#include <dwarfs/match.h>
#include <dwarfs/os_access.h>
#include <dwarfs/reader/compute_fs_digests.h>
#include <dwarfs/reader/filesystem_options.h>
#include <dwarfs/reader/filesystem_v2.h>
#include <dwarfs/string.h>
#include <dwarfs/superblock_editor.h>
#include <dwarfs/terminal.h>
#include <dwarfs/thread_pool.h>
#include <dwarfs/tool/iolayer.h>
#include <dwarfs/tool/sysinfo.h>
#include <dwarfs/tool/tool.h>
#include <dwarfs/util.h>
#include <dwarfs/utility/rewrite_filesystem.h>
#include <dwarfs/utility/rewrite_options.h>
#include <dwarfs/writer/categorizer.h>
#include <dwarfs/writer/category_parser.h>
#include <dwarfs/writer/console_writer.h>
#include <dwarfs/writer/entry_interface.h>
#include <dwarfs/writer/filesystem_block_category_resolver.h>
#include <dwarfs/writer/filesystem_writer.h>
#include <dwarfs/writer/filesystem_writer_options.h>
#include <dwarfs/writer/filter_debug.h>
#include <dwarfs/writer/fragment_order_parser.h>
#include <dwarfs/writer/input_entry_reader.h>
#include <dwarfs/writer/rule_based_entry_filter.h>
#include <dwarfs/writer/scanner.h>
#include <dwarfs/writer/scanner_options.h>
#include <dwarfs/writer/segmenter_factory.h>
#include <dwarfs/writer/writer_progress.h>
#include <dwarfs_tool_main.h>
#include <dwarfs_tool_manpage.h>

namespace dwarfs::tool {

namespace {

using namespace std::string_view_literals;
using namespace dwarfs::binary_literals;

constexpr auto kProgressModeNone = "none"sv;
constexpr auto kProgressModeSimple = "simple"sv;
constexpr auto kProgressModeAscii = "ascii"sv;
constexpr auto kProgressModeUnicode = "unicode"sv;

constexpr container::sorted_array_map progress_modes{
    std::pair{kProgressModeNone, writer::console_writer::NONE},
    std::pair{kProgressModeSimple, writer::console_writer::SIMPLE},
    std::pair{kProgressModeAscii, writer::console_writer::ASCII},
    std::pair{kProgressModeUnicode, writer::console_writer::UNICODE},
};

constexpr container::sorted_array_map debug_filter_modes{
    std::pair{"included"sv, writer::debug_filter_mode::INCLUDED},
    std::pair{"included-files"sv, writer::debug_filter_mode::INCLUDED_FILES},
    std::pair{"excluded"sv, writer::debug_filter_mode::EXCLUDED},
    std::pair{"excluded-files"sv, writer::debug_filter_mode::EXCLUDED_FILES},
    std::pair{"files"sv, writer::debug_filter_mode::FILES},
    std::pair{"all"sv, writer::debug_filter_mode::ALL},
};

constexpr size_t min_block_size_bits{10};
constexpr size_t max_block_size_bits{30};

struct level_defaults {
  unsigned block_size_bits;
  std::string_view data_compression;
  std::string_view schema_history_compression;
  std::string_view metadata_compression;
  unsigned window_size;
  unsigned window_step;
  std::string_view order;
};

#if defined(DWARFS_HAVE_LIBLZ4)
#define ALG_DATA_1 "lz4"
#define ALG_DATA_2 "lz4hc:level=9"
#define ALG_DATA_3 "lz4hc:level=9"
#elif defined(DWARFS_HAVE_LIBZSTD)
#define ALG_DATA_1 "zstd:level=1"
#define ALG_DATA_2 "zstd:level=4"
#define ALG_DATA_3 "zstd:level=7"
#elif defined(DWARFS_HAVE_LIBLZMA)
#define ALG_DATA_1 "lzma:level=1"
#define ALG_DATA_2 "lzma:level=2"
#define ALG_DATA_3 "lzma:level=3"
#else
#define ALG_DATA_1 "null"
#define ALG_DATA_2 "null"
#define ALG_DATA_3 "null"
#endif

#if defined(DWARFS_HAVE_LIBZSTD)
#define ALG_DATA_4 "zstd:level=11"
#define ALG_DATA_5 "zstd:level=19"
#define ALG_DATA_6 "zstd:level=22"
#define ALG_DATA_7 "zstd:level=22"
#elif defined(DWARFS_HAVE_LIBLZMA)
#define ALG_DATA_4 "lzma:level=3"
#define ALG_DATA_5 "lzma:level=4"
#define ALG_DATA_6 "lzma:level=5"
#define ALG_DATA_7 "lzma:level=8"
#elif defined(DWARFS_HAVE_LIBLZ4)
#define ALG_DATA_4 "lz4hc:level=9"
#define ALG_DATA_5 "lz4hc:level=9"
#define ALG_DATA_6 "lz4hc:level=9"
#define ALG_DATA_7 "lz4hc:level=9"
#else
#define ALG_DATA_4 "null"
#define ALG_DATA_5 "null"
#define ALG_DATA_6 "null"
#define ALG_DATA_7 "null"
#endif

#if defined(DWARFS_HAVE_LIBLZMA)
#define ALG_DATA_8 "lzma:level=9"
#define ALG_DATA_9 "lzma:level=9"
#elif defined(DWARFS_HAVE_LIBZSTD)
#define ALG_DATA_8 "zstd:level=22"
#define ALG_DATA_9 "zstd:level=22"
#elif defined(DWARFS_HAVE_LIBLZ4)
#define ALG_DATA_8 "lz4hc:level=9"
#define ALG_DATA_9 "lz4hc:level=9"
#else
#define ALG_DATA_8 "null"
#define ALG_DATA_9 "null"
#endif

#if defined(DWARFS_HAVE_LIBZSTD)
#define ALG_SCHEMA "zstd:level=16"
#elif defined(DWARFS_HAVE_LIBLZMA)
#define ALG_SCHEMA "lzma:level=4"
#elif defined(DWARFS_HAVE_LIBLZ4)
#define ALG_SCHEMA "lz4hc:level=9"
#else
#define ALG_SCHEMA "null"
#endif

#if defined(DWARFS_HAVE_LIBZSTD)
#define ALG_METADATA_7 "zstd:level=22"
#elif defined(DWARFS_HAVE_LIBLZMA)
#define ALG_METADATA_7 "lzma:level=9"
#elif defined(DWARFS_HAVE_LIBLZ4)
#define ALG_METADATA_7 "lz4hc:level=9"
#else
#define ALG_METADATA_7 "null"
#endif

#if defined(DWARFS_HAVE_LIBLZMA)
#define ALG_METADATA_9 "lzma:level=9"
#elif defined(DWARFS_HAVE_LIBZSTD)
#define ALG_METADATA_9 "zstd:level=22"
#elif defined(DWARFS_HAVE_LIBLZ4)
#define ALG_METADATA_9 "lz4hc:level=9"
#else
#define ALG_METADATA_9 "null"
#endif

constexpr std::array<level_defaults, 10> levels{{
    // clang-format off
    /* 0 */ {20, "null",     "null"    , "null",          0, 0, "none"},
    /* 1 */ {20, ALG_DATA_1, ALG_SCHEMA, "null",          0, 0, "path"},
    /* 2 */ {20, ALG_DATA_2, ALG_SCHEMA, "null",          0, 0, "path"},
    /* 3 */ {21, ALG_DATA_3, ALG_SCHEMA, "null",         12, 1, "similarity"},
    /* 4 */ {22, ALG_DATA_4, ALG_SCHEMA, "null",         12, 2, "similarity"},
    /* 5 */ {23, ALG_DATA_5, ALG_SCHEMA, "null",         12, 2, "similarity"},
    /* 6 */ {24, ALG_DATA_6, ALG_SCHEMA, "null",         12, 3, "nilsimsa"},
    /* 7 */ {24, ALG_DATA_7, ALG_SCHEMA, ALG_METADATA_7, 12, 3, "nilsimsa"},
    /* 8 */ {24, ALG_DATA_8, ALG_SCHEMA, ALG_METADATA_9, 12, 4, "nilsimsa:level=2"},
    /* 9 */ {26, ALG_DATA_9, ALG_SCHEMA, ALG_METADATA_9, 12, 4, "nilsimsa:level=3"},
    // clang-format on
}};

using categorize_defaults_type =
    std::unordered_map<std::string, std::vector<std::string>>;

categorize_defaults_type const& categorize_defaults_common() {
  static categorize_defaults_type const defaults{
      // clang-format off
      {"--compression", {"incompressible::null"}},
      // clang-format on
  };

  return defaults;
}

categorize_defaults_type const& categorize_defaults_level(unsigned level) {
  static categorize_defaults_type const defaults_off;

  static categorize_defaults_type const defaults_fast{
      // clang-format off
      {"--order",       {"pcmaudio/waveform::revpath", "cdimage/redbook::revpath", "fits/image::revpath"}},
      {"--window-size", {"pcmaudio/waveform::0", "fits/image::0", "cdimage/redbook::9", "cdimage/data::8"}},
      {"--max-lookback-blocks", {"cdimage/redbook::18", "cdimage/data::4"}},
      {"--compression", {
#ifdef DWARFS_HAVE_FLAC
                         "pcmaudio/waveform::flac:level=3",
                         "cdimage/redbook::flac:level=5",
#else
                         "pcmaudio/waveform::zstd:level=3",
                         "cdimage/redbook::zstd:level=5",
#endif
#ifdef DWARFS_HAVE_RICEPP
                         "fits/image::ricepp",
#else
                         "fits/image::zstd:level=3",
#endif
                         "cdimage/data::cd-ecc-coder:level=16",
                        }},
      // clang-format on
  };

  static categorize_defaults_type const defaults_medium{
      // clang-format off
      {"--order",       {"pcmaudio/waveform::revpath", "cdimage/redbook::revpath", "fits/image::revpath"}},
      {"--window-size", {"pcmaudio/waveform::20", "fits/image::0", "cdimage/redbook::9", "cdimage/data::8"}},
      {"--max-lookback-blocks", {"cdimage/redbook::9", "cdimage/data::2"}},
      {"--compression", {
#ifdef DWARFS_HAVE_FLAC
                         "pcmaudio/waveform::flac:level=5",
                         "cdimage/redbook::flac:level=8",
#else
                         "pcmaudio/waveform::zstd:level=5",
                         "cdimage/redbook::zstd:level=8",
#endif
#ifdef DWARFS_HAVE_RICEPP
                         "fits/image::ricepp",
#else
                         "fits/image::zstd:level=5",
#endif
                         "cdimage/data::cd-ecc-coder:level=22",
                        }},
      // clang-format on
  };

  static categorize_defaults_type const defaults_slow{
      // clang-format off
      {"--order",       {"fits/image::revpath"}},
      {"--window-size", {"pcmaudio/waveform::16", "fits/image::0", "cdimage/redbook::9", "cdimage/data::8"}},
      {"--max-lookback-blocks", {"cdimage/redbook::3", "cdimage/data::1"}},
      {"--compression", {
#ifdef DWARFS_HAVE_FLAC
                         "pcmaudio/waveform::flac:level=8",
                         "cdimage/redbook::flac:level=8",
#else
                         "pcmaudio/waveform::zstd:level=8",
                         "cdimage/redbook::zstd:level=8",
#endif
#ifdef DWARFS_HAVE_RICEPP
                         "fits/image::ricepp",
#else
                         "fits/image::zstd:level=8",
#endif
                         "cdimage/data::cd-ecc-coder:level=22",
                        }},
      // clang-format on
  };

  static constexpr std::array<categorize_defaults_type const*, 10>
      defaults_level{{
          // clang-format off
          /* 0 */ &defaults_off,
          /* 1 */ &defaults_fast,
          /* 2 */ &defaults_fast,
          /* 3 */ &defaults_fast,
          /* 4 */ &defaults_fast,
          /* 5 */ &defaults_medium,
          /* 6 */ &defaults_medium,
          /* 7 */ &defaults_medium,
          /* 8 */ &defaults_slow,
          /* 9 */ &defaults_slow,
          // clang-format on
      }};

  return *defaults_level.at(level);
}

constexpr unsigned default_level = 7;

class categorizer_defaults {
 public:
  template <typename T>
  void add_implicit_defaults(T& cop) const {
    if (cop.has_category_resolver()) {
      if (auto it = defaults_.find(cop.name()); it != defaults_.end()) {
        for (auto const& v : it->second) {
          cop.parse_fallback(v);
        }
      }
    }
  }

  void add_defaults(categorize_defaults_type const& defaults) {
    for (auto const& [key, values] : defaults) {
      auto& vs = defaults_[key];
      vs.insert(vs.end(), values.begin(), values.end());
    }
  }

 private:
  categorize_defaults_type defaults_;
};

uint64_t
compute_memory_limit(uint64_t const block_size, uint64_t const num_cpu) {
  auto const sys_mem = std::max(tool::sysinfo::get_total_memory(), 256_MiB);
  auto wanted_mem = num_cpu * block_size;
  if (wanted_mem < sys_mem / 64) {
    wanted_mem = sys_mem / 64;
  } else {
    wanted_mem += std::min(num_cpu, UINT64_C(8)) * block_size;
  }
  return std::min(wanted_mem, sys_mem / 8);
}

class time_value_tsv_logger {
 public:
  time_value_tsv_logger(std::unique_ptr<output_stream> output,
                        std::span<std::string_view const> header)
      : output_{std::move(output)}
      , start_time_{std::chrono::steady_clock::now()} {
    fmt::print(output_->os(), "{}\t{}\n", "time", fmt::join(header, "\t"));
  }

  ~time_value_tsv_logger() {
    std::error_code ec;
    output_->close(ec);
    assert(!ec);
  }

  template <typename... Args>
  void log(Args&&... args) const {
    auto const now = std::chrono::steady_clock::now();
    auto const elapsed =
        std::chrono::duration_cast<std::chrono::duration<double>>(now -
                                                                  start_time_)
            .count();
    auto& os = output_->os();
    fmt::print(os, "{}", elapsed);
    (fmt::print(os, "\t{}", std::forward<Args>(args)), ...);
    fmt::print(os, "\n");
    os.flush();
  }

 private:
  std::unique_ptr<output_stream> output_;
  std::chrono::steady_clock::time_point start_time_;
};

void log_mem_usage(time_value_tsv_logger const& lgr, memory_usage const& mem) {
  lgr.log(mem.total.value_or(0), mem.anon.value_or(0), mem.file.value_or(0),
          mem.swap.value_or(0), get_allocated_memory().value_or(0));
};

parsed_timestamp current_timestamp() {
  using namespace std::chrono;
  auto const now = system_clock::now().time_since_epoch();
  auto const whole = floor<seconds>(now);
  return {whole, duration_cast<nanoseconds>(now - whole)};
}

parsed_timestamp parse_timestamp(std::string const& value) {
  auto const ts =
      value == "now" ? current_timestamp() : parse_time_point(value);
  if (ts.seconds.count() < 0) {
    throw std::invalid_argument("pre-epoch timestamps are not supported");
  }
  return ts;
}

} // namespace

int mkdwarfs_main(int argc, sys_char** argv, iolayer const& iol) {
  using namespace std::chrono_literals;

  size_t const num_cpu = std::max(hardware_concurrency(), 1U);
  static constexpr size_t const kDefaultMaxActiveBlocks{1};
  static constexpr size_t const kDefaultBloomFilterSize{4};

  std::string const default_progress_mode{[&iol] {
    if (!iol.term->is_tty(iol.err)) {
      return kProgressModeNone;
    }
    if (iol.is_utf8_locale) {
      return kProgressModeUnicode;
    }
    return kProgressModeAscii;
  }()};

  writer::segmenter_factory::config sf_config;
  sys_string path_str, input_list_str, output_str, header_str, fs_label,
      root_like_str;
  std::vector<sys_string> source_path_strs;
  std::string memory_limit, schema_compression, metadata_compression, timestamp,
      time_resolution, progress_mode, recompress_opts, pack_metadata,
      file_hash_algo, debug_filter, max_similarity_size, chmod_str,
      history_compression, recompress_categories, image_size_alignment_str,
      rebuild_metadata_source_os_hint, uuid_str, superblock_digests_str,
      root_mode_str, root_time_str, synthetic_time_str, dereference_str,
      input_list_format_str;
  std::vector<sys_string> filter;
  std::vector<std::string> order, max_lookback_blocks, window_size, window_step,
      bloom_filter_size, compression;
  size_t num_workers, num_scanner_workers, num_walk_workers,
      num_segmenter_workers;
  bool no_progress = false, remove_header = false, no_section_index = false,
       force_overwrite = false, no_history = false, no_sparse_files = false,
       no_history_timestamps = false, no_history_command_line = false,
       rebuild_metadata = false, change_block_size = false, no_check = false,
       estimate_compression_memory = false, no_dedupe = false,
       no_superblock = false, no_superblock_init = false,
       no_backwards_compat = false, reproducible = false;
  unsigned level;
  int compress_niceness;
  uint16_t uid, gid;
  file_stat::uid_type root_uid;
  file_stat::gid_type root_gid;
  std::string categorizer_list;
  categorizer_defaults cat_defaults;

  integral_value_parser<size_t> max_lookback_parser;
  integral_value_parser<unsigned> window_size_parser(0, 24);
  integral_value_parser<unsigned> window_step_parser(0, 8);
  integral_value_parser<unsigned> bloom_filter_size_parser(0, 10);
  block_compressor_parser compressor_parser;

  writer::scanner_options options;
  logger_options logopts;

  writer::categorizer_registry catreg;

  auto lvl_def_val = [](auto opt) {
    return fmt::format("arg (={})", levels[default_level].*opt);
  };

  auto dep_def_val = [](auto dep) { return fmt::format("arg (={})", dep); };

  auto cat_def_val = [](auto def) {
    return fmt::format("[cat::]arg (={})", def);
  };

  auto lvl_cat_def_val = [](auto opt) {
    return fmt::format("[cat::]arg (={})", levels[default_level].*opt);
  };

  cli::options opts("Options");
  common_cli_options common;
  bool long_help{false};

  auto const input_list_formats = writer::input_entry_reader_factory::names();

  opts.add("input,i", path_str, "path to root directory or source filesystem");
  opts.add("input-list", input_list_str, "input list file or - for stdin");
  opts.add("input-list-format", input_list_format_str,
           fmt::format("input list format ({})",
                       fmt::join(input_list_formats, ", ")),
           "plain");
  opts.add("output,o", output_str, "filesystem output name or - for stdout");
  opts.flag("force,f", force_overwrite,
            "force overwrite of existing output image");
  opts.add("compress-level,l", level,
           "compression level (0=fast, 9=best, see -H and man page for "
           "details)",
           default_level);
  tool::add_common_options(opts, logopts, common);
  opts.flag("long-help,H", long_help, "output full help message and exit");

  opts.group("Advanced options");
  opts.add("block-size-bits,S", sf_config.block_size_bits,
           "block size bits (size = 2^arg bits)")
      .value_name(lvl_def_val(&level_defaults::block_size_bits));
  opts.add("num-workers,N", num_workers,
           "number of writer (compression) worker threads", num_cpu);
  opts.add("compress-niceness", compress_niceness,
           "compression worker threads niceness", 5);
  opts.add("num-walk-workers", num_walk_workers,
           "number of directory walking worker threads", 4);
  opts.add("num-scanner-workers", num_scanner_workers,
           "number of scanner (hasher/categorizer) worker threads")
      .value_name(dep_def_val("num-workers"));
  opts.add("num-segmenter-workers", num_segmenter_workers,
           "number of segmenter worker threads")
      .value_name(dep_def_val("num-workers"));
  opts.add("num-file-prep-workers", options.num_file_prep_workers,
           "file preparation workers (0: synchronous preparation)", 2);
  opts.add("file-prep-queue-size", options.file_prep_queue_size,
           "maximum outstanding file preparations per category", 64);
  opts.add("memory-limit,L", memory_limit, "block manager memory limit",
           "auto");
  opts.add("recompress", recompress_opts,
           "recompress an existing filesystem (none, block, metadata, all)")
      .implicit_value("all");
  opts.flag("rebuild-metadata", rebuild_metadata, "fully rebuild metadata");
  opts.add("rebuild-metadata-source-os-hint", rebuild_metadata_source_os_hint,
           fmt::format("hint for source OS when rebuilding metadata ({})",
                       fmt::join(get_fs_source_os_names(), ", ")));
  opts.flag("change-block-size", change_block_size,
            "change block size when recompressing");
  opts.flag("no-metadata-version-history",
            options.metadata.no_metadata_version_history,
            "remove metadata version history");
  opts.add("recompress-categories", recompress_categories,
           "only recompress blocks of these categories");
  opts.add("categorize", categorizer_list,
           fmt::format("enable categorizers in the given order ({})",
                       fmt::join(catreg.categorizer_names(), ", ")))
      .implicit_value("fits,pcmaudio,binary,cdimage,incompressible");
  opts.add_multi("order", order,
                 "inode fragments order (" +
                     dwarfs::writer::fragment_order_parser::choices() + ")")
      .value_name(lvl_cat_def_val(&level_defaults::order));
  opts.add("max-similarity-size", max_similarity_size,
           "maximum file size to compute similarity");
  opts.flag("no-dedupe", no_dedupe, "turn off file-level deduplication");
  opts.add("file-hash", file_hash_algo,
           "deprecated; passing 'none' is equivalent to --no-dedupe");
  opts.add("progress", progress_mode,
           fmt::format("progress mode ({})",
                       fmt::join(ranges::views::keys(progress_modes), ", ")),
           default_progress_mode);
  opts.flag("no-progress", no_progress, "don't show progress");
  opts.flag("no-check", no_check,
            "don't check input filesystem when recompressing");

  opts.group("Filter options");
  opts.add_multi("filter,F", filter, "add filter rule");
  opts.add("debug-filter", debug_filter,
           fmt::format(
               "show effect of filter rules without producing an image ({})",
               fmt::join(ranges::views::keys(debug_filter_modes), ", ")))
      .implicit_value("all");
  opts.add("dereference", dereference_str,
           "follow symlinks (symlinks or external-symlinks)")
      .implicit_value("symlinks");
  opts.flag("remove-empty-dirs", options.remove_empty_dirs,
            "remove empty directories in file system");

  opts.group("Segmenter options");
  opts.add_multi("max-lookback-blocks,B", max_lookback_blocks,
                 "how many blocks to scan for segments")
      .value_name(cat_def_val(kDefaultMaxActiveBlocks));
  opts.add_multi("window-size,W", window_size, "window sizes for block hashing")
      .value_name(lvl_cat_def_val(&level_defaults::window_size));
  opts.add_multi("window-step,w", window_step,
                 "window step (as right shift of size)")
      .value_name(lvl_cat_def_val(&level_defaults::window_step));
  opts.add_multi("bloom-filter-size", bloom_filter_size,
                 "bloom filter size (2^N*values bits)")
      .value_name(cat_def_val(kDefaultBloomFilterSize));

  opts.group("Compressor options");
  opts.add_multi("compression,C", compression, "block compression algorithm")
      .value_name(lvl_cat_def_val(&level_defaults::data_compression));
  opts.add("schema-compression", schema_compression,
           "metadata schema compression algorithm")
      .value_name(lvl_def_val(&level_defaults::schema_history_compression));
  opts.add("metadata-compression", metadata_compression,
           "metadata compression algorithm")
      .value_name(lvl_def_val(&level_defaults::metadata_compression));
  opts.add("history-compression", history_compression,
           "history compression algorithm")
      .value_name(lvl_def_val(&level_defaults::schema_history_compression));
  opts.flag("estimate-compression-memory", estimate_compression_memory,
            "estimate compression algorithm per-thread memory usage");

  opts.group("File system options");
  opts.flag("with-devices", options.with_devices,
            "include block and character devices");
  opts.flag("with-specials", options.with_specials,
            "include named fifo and sockets");
  opts.flag("no-sparse-files", no_sparse_files,
            "don't store sparse files as sparse");
  opts.add("header", header_str,
           "prepend output filesystem with contents of this file");
  opts.flag("remove-header", remove_header,
            "remove any header present before filesystem data (use with "
            "--recompress)");
  opts.flag("no-superblock", no_superblock,
            "don't add superblock to filesystem");
  opts.flag("no-superblock-init", no_superblock_init,
            "don't initialize superblock fields after writing filesystem");
  opts.add("superblock-digests", superblock_digests_str,
           "digests to store in superblock (auto, none, attr, tree, both)",
           "auto");
  opts.add("label", fs_label,
           "set filesystem label (empty value clears inherited label)");
  opts.add(
      "uuid", uuid_str,
      fmt::format("set UUID in superblock ({}, {}, keep, or RFC 9562 string)",
                  superblock_editor::kUuidRandom, superblock_editor::kUuidNil));
  opts.add("image-size-alignment", image_size_alignment_str,
           "make output image size a multiple of this value (must be a power "
           "of 2)");
  opts.flag("no-section-index", no_section_index,
            "don't add section index to file system");
  opts.flag("no-history", no_history, "don't add history to file system");
  opts.flag("reproducible", reproducible,
            "omit non-deterministic timestamps and use a nil superblock UUID");
  opts.flag("no-history-timestamps", no_history_timestamps,
            "don't add timestamps to file system history");
  opts.flag("no-history-command-line", no_history_command_line,
            "don't add command line to file system history");
  opts.flag("hollow", options.hollow_filesystem,
            "create hollow filesystem (only zero-filled files)");
  opts.flag("no-backwards-compat", no_backwards_compat,
            "don't try to produce a backwards compatible filesystem");

  opts.group("Metadata options");
  opts.add("set-owner", uid, "set owner (uid) for whole file system");
  opts.add("set-group", gid, "set group (gid) for whole file system");
  opts.add("chmod", chmod_str, "recursively apply permission changes");
  opts.flag("no-create-timestamp", options.metadata.no_create_timestamp,
            "don't add create timestamp to file system");
  opts.add("set-time", timestamp,
           "set timestamp for whole file system (Unix seconds, ISO 8601 or "
           "'now')");
  opts.flag("keep-all-times", options.metadata.keep_all_times,
            "save atime and ctime in addition to mtime");
  opts.add("time-resolution", time_resolution,
           "resolution of inode timestamps (default: 1s)");
  opts.add("synthetic-time", synthetic_time_str,
           "default timestamp for synthetic input-list entries (Unix seconds, "
           "ISO 8601 or 'now')");
  opts.add("root-mode", root_mode_str,
           "set root directory permissions (octal)");
  opts.add("root-owner", root_uid, "set root directory owner (uid)");
  opts.add("root-group", root_gid, "set root directory group (gid)");
  opts.add("root-time", root_time_str,
           "set root directory timestamps (Unix seconds, ISO 8601 or 'now')");
  opts.add("root-like", root_like_str,
           "take root directory metadata from an existing directory");
  opts.flag("no-category-names", options.metadata.no_category_names,
            "don't add category names to file system");
  opts.flag("no-category-metadata", options.metadata.no_category_metadata,
            "don't add category metadata to file system");
  opts.flag("no-hardlink-table", options.metadata.no_hardlink_table,
            "don't add hardlink count table to file system");
  opts.add("pack-metadata,P", pack_metadata,
           "pack certain metadata elements (auto, all, none, chunk_table, "
           "directories, shared_files, names, names_index, symlinks, "
           "symlinks_index, force, plain)",
           "auto");

  catreg.add_options(opts);
  opts.add_repeated("source-path", source_path_strs, "positional source paths")
      .hidden();
  opts.positional("source-path");

  std::vector<std::string> command_line;
  command_line.reserve(argc);

  for (int i = 0; i < argc; ++i) {
    command_line.emplace_back(sys_string_to_string(argv[i]));
  }

  try {
    opts.parse(argc, argv);
  } catch (cli::error const& e) {
    iol.err << "error: " << e.what() << "\n";
    return 1;
  }

#ifdef DWARFS_BUILTIN_MANPAGE
  if (common.man) {
    tool::show_manpage(tool::manpage::get_mkdwarfs_manpage(), iol);
    return 0;
  }
#endif

  constexpr auto usage = "Usage: mkdwarfs [OPTIONS...] [SOURCE...]\n";
  auto extra_deps = [&catreg](library_dependencies& deps) {
    add_compressor_library_dependencies(deps);
    add_decompressor_library_dependencies(deps);
    catreg.add_library_dependencies(deps);
  };

  if (long_help) {
    constexpr std::string_view block_data_hdr{"Block Data"};
    constexpr std::string_view schema_history_hdr{"Schema/History"};
    constexpr std::string_view metadata_hdr{"Metadata"};
    size_t l_dc{block_data_hdr.size()}, l_sc{schema_history_hdr.size()},
        l_mc{metadata_hdr.size()}, l_or{0};
    for (auto const& l : levels) {
      l_dc = std::max(l_dc, l.data_compression.size());
      l_sc = std::max(l_sc, l.schema_history_compression.size());
      l_mc = std::max(l_mc, l.metadata_compression.size());
      l_or = std::max(l_or, l.order.size());
    }

    std::string sep(30 + l_dc + l_sc + l_mc + l_or, '-');

    iol.out << tool::tool_header("mkdwarfs", extra_deps) << usage;
    opts.help(iol.out);
    iol.out << "\n"
            << "Compression level defaults:\n"
            << "  " << sep << "\n"
            << fmt::format("  Level  Block  {:{}s} {:s}     Inode\n",
                           "Compression Algorithm", 4 + l_dc + l_sc + l_mc,
                           "Window")
            << fmt::format("         Size   {:{}s}  {:{}s}  {:{}s} {:6s}\n",
                           block_data_hdr, l_dc, schema_history_hdr, l_sc,
                           metadata_hdr, l_mc, "Size/Step  Order")
            << "  " << sep << "\n";

    for (auto const& [i, l] : ranges::views::enumerate(levels)) {
      iol.out << fmt::format("  {:1d}      {:2d}     {:{}s}  {:{}s}  {:{}s}"
                             "  {:2d} / {:1d}    {:{}s}",
                             i, l.block_size_bits, l.data_compression, l_dc,
                             l.schema_history_compression, l_sc,
                             l.metadata_compression, l_mc, l.window_size,
                             l.window_step, l.order, l_or)
              << "\n";
    }

    iol.out << "  " << sep << "\n";

    iol.out << "\nCompression algorithms:\n";

    for_each_compressor([&iol](compression_type, compressor_info const& info) {
      iol.out << fmt::format("  {:9}{}{}\n", info.name(), info.description(),
                             info.is_experimental() ? " [experimental]" : "");
      for (auto const& opt : info.options()) {
        iol.out << fmt::format("               {}\n", opt);
      }
    });

    iol.out << "\nCategories:\n";

    for (auto const& name : catreg.categorizer_names()) {
      stream_logger lgr(iol.term, iol.err, *iol.os);
      auto categorizer = catreg.create(lgr, name, iol.file);
      iol.out << "  [" << name << "]\n";
      for (auto cat : categorizer->categories()) {
        iol.out << "    " << cat << "\n";
      }
    }

    iol.out << "\n";

    return 0;
  }

  if (!estimate_compression_memory and (common.help or argc == 1)) {
    iol.out << tool::tool_header("mkdwarfs", extra_deps) << usage << "\n";
    opts.help(iol.out, "Options");
    iol.out << "\n";
    return 0;
  }

  if (!estimate_compression_memory and !opts.contains("input") and
      !opts.contains("input-list") and source_path_strs.empty()) {
    iol.err << "error: no input specified\n";
    return 1;
  }

  if (!estimate_compression_memory and !opts.contains("output") and
      !opts.contains("debug-filter")) {
    iol.err << "error: no output specified\n";
    return 1;
  }

  if (level >= levels.size()) {
    iol.err << "error: invalid compression level\n";
    return 1;
  }

  auto const& defaults = levels[level];

  cat_defaults.add_defaults(categorize_defaults_common());
  cat_defaults.add_defaults(categorize_defaults_level(level));

  if (!opts.contains("block-size-bits")) {
    sf_config.block_size_bits = defaults.block_size_bits;
  }

  if (!opts.contains("schema-compression")) {
    schema_compression = defaults.schema_history_compression;
  }

  if (!opts.contains("history-compression")) {
    history_compression = defaults.schema_history_compression;
  }

  if (!opts.contains("metadata-compression")) {
    metadata_compression = defaults.metadata_compression;
  }

  if (sf_config.block_size_bits < min_block_size_bits ||
      sf_config.block_size_bits > max_block_size_bits) {
    iol.err << "error: block size must be between " << min_block_size_bits
            << " and " << max_block_size_bits << "\n";
    return 1;
  }

  if (reproducible) {
    if (opts.contains("uuid") && uuid_str != superblock_editor::kUuidNil) {
      iol.err << "error: --reproducible cannot be combined with --uuid="
              << uuid_str << "; only --uuid=nil is allowed\n";
      return 1;
    }
    options.metadata.no_create_timestamp = true;
    no_history_timestamps = true;
  }

  if (options.hollow_filesystem && no_sparse_files) {
    iol.err << "error: cannot use --hollow with --no-sparse-files\n";
    return 1;
  }

  if (!source_path_strs.empty() &&
      (opts.contains("input") || opts.contains("input-list"))) {
    iol.err << "error: positional sources cannot be combined with "
               "--input or --input-list\n";
    return 1;
  }

  bool const recompress =
      opts.contains("recompress") || rebuild_metadata || change_block_size;

  if (recompress && options.hollow_filesystem) {
    iol.err << "error: --hollow cannot be used when recompressing\n";
    return 1;
  }

  if (recompress && !source_path_strs.empty()) {
    iol.err << "error: positional sources cannot be used when recompressing\n";
    return 1;
  }

  if (opts.contains("dereference")) {
    if (dereference_str == "symlinks") {
      options.dereference = writer::dereference_mode::symlinks;
    } else if (dereference_str == "external-symlinks") {
      options.dereference = writer::dereference_mode::external_symlinks;
    } else {
      iol.err << "error: invalid --dereference mode '" << dereference_str
              << "' (expected symlinks or external-symlinks)\n";
      return 1;
    }
  }

  if (recompress && opts.contains("dereference")) {
    iol.err << "error: --dereference cannot be used when recompressing\n";
    return 1;
  }

  writer::scan_root_attributes root_attributes;

  if (opts.contains("root-mode")) {
    std::string_view mode{root_mode_str};

    if (mode.starts_with("0o") || mode.starts_with("0O")) {
      mode.remove_prefix(2);
    }

    unsigned parsed_mode{};
    auto const [end, ec] =
        std::from_chars(mode.data(), mode.data() + mode.size(), parsed_mode, 8);

    if (mode.empty() || ec != std::errc{} || end != mode.data() + mode.size() ||
        parsed_mode > 07777) {
      iol.err << "error: invalid --root-mode '" << root_mode_str << "'\n";
      return 1;
    }

    root_attributes.mode = parsed_mode;
  }

  if (opts.contains("root-owner")) {
    root_attributes.uid = root_uid;
  }

  if (opts.contains("root-group")) {
    root_attributes.gid = root_gid;
  }

  if (opts.contains("root-time")) {
    try {
      root_attributes.time = parse_timestamp(root_time_str);
    } catch (std::exception const& e) {
      iol.err << "error: invalid --root-time: " << e.what() << "\n";
      return 1;
    }
  }

  std::optional<parsed_timestamp> explicit_synthetic_time;

  if (opts.contains("synthetic-time")) {
    if (!opts.contains("input-list")) {
      iol.err << "error: --synthetic-time requires --input-list\n";
      return 1;
    }

    try {
      explicit_synthetic_time = parse_timestamp(synthetic_time_str);
    } catch (std::exception const& e) {
      iol.err << "error: invalid --synthetic-time: " << e.what() << "\n";
      return 1;
    }
  }

  if (recompress &&
      (opts.contains("root-mode") || opts.contains("root-owner") ||
       opts.contains("root-group") || opts.contains("root-time") ||
       opts.contains("root-like"))) {
    iol.err << "error: root directory options cannot be used when "
               "recompressing\n";
    return 1;
  }

  std::optional<file_stat> root_metadata;

  if (opts.contains("root-like")) {
    auto const path = std::filesystem::path{root_like_str};

    try {
      auto const resolved = iol.os->canonical(path);
      auto st = iol.os->symlink_info(resolved);

      if (auto const ec = st.error()) {
        iol.err << "error: cannot stat --root-like directory '" << path
                << "': " << ec.message() << "\n";
        return 1;
      }

      if (!st.is_directory()) {
        iol.err << "error: --root-like path '" << path
                << "' is not a directory\n";
        return 1;
      }

      root_metadata.emplace(std::move(st));
    } catch (std::exception const& e) {
      iol.err << "error: cannot stat --root-like directory '" << path
              << "': " << e.what() << "\n";
      return 1;
    }
  }

  std::vector<writer::scan_source> sources;

  if (!source_path_strs.empty()) {
    sources.reserve(source_path_strs.size());

    for (auto const& source_str : source_path_strs) {
      if (source_str.empty()) {
        iol.err << "error: empty source path\n";
        return 1;
      }

      std::filesystem::path source_path(source_str);
      bool const contents = source_str.back() == '/' ||
#ifdef _WIN32
                            source_str.back() == '\\' ||
#endif
                            source_path.filename() == ".";

      if (source_path.is_relative()) {
        source_path = iol.os->current_path() / source_path;
      }

      if (contents) {
        source_path = iol.os->canonical(source_path);

        if (source_path.has_relative_path() && !source_path.has_filename()) {
          source_path = source_path.parent_path();
        }
      } else {
        source_path = source_path.lexically_normal();
      }

      sources.push_back({.path = std::move(source_path),
                         .mode = contents ? writer::scan_source_mode::contents
                                          : writer::scan_source_mode::entry});
    }
  }

  // Only the original --input/--input-list and rewrite modes have exactly one
  // input path. Positional sources are represented solely by the scan_source
  // list.
  std::optional<std::filesystem::path> input_path;

  if (sources.empty()) {
    input_path.emplace(path_str);
  }

  std::optional<writer::entry_reader_stream> input_entries_stream;

  if (std::ranges::find(input_list_formats, input_list_format_str) ==
      input_list_formats.end()) {
    iol.err << "error: invalid --input-list-format: " << input_list_format_str
            << "\n";
    return 1;
  }

  if (opts.contains("input-list")) {
    if (opts.contains("filter")) {
      iol.err << "error: cannot combine --input-list and --filter\n";
      return 1;
    }

    options.with_devices = true;
    options.with_specials = true;

    if (!opts.contains("input")) {
      assert(input_path.has_value());
      *input_path = iol.os->current_path();
    }

    std::filesystem::path input_list_path(input_list_str);
    std::optional<writer::entry_reader_stream> stream;

    if (input_list_path == "-") {
      stream.emplace(&iol.in);
    } else {
      std::error_code ec;
      stream.emplace(iol.file->open_input(input_list_path, ec));

      if (ec) {
        iol.err << "cannot open input list file '" << input_list_path
                << "': " << ec.message() << "\n";
        return 1;
      }
    }

    *input_path = iol.os->canonical(*input_path);

    input_entries_stream.emplace(std::move(*stream));
  }

  if (input_path) {
    sources.push_back({.path = *input_path});
  }

  std::optional<fs_source_os> source_os_hint;

  if ((rebuild_metadata || change_block_size) &&
      opts.contains("rebuild-metadata-source-os-hint")) {
    auto os = parse_fs_source_os(rebuild_metadata_source_os_hint);
    if (!os) {
      iol.err << "error: invalid source OS hint: "
              << rebuild_metadata_source_os_hint << "\n";
      return 1;
    }
    source_os_hint = os;
  }

  utility::rewrite_options rw_opts;

  if (recompress) {
    std::unordered_map<std::string, unsigned> const modes{
        {"all", 3},
        {"metadata", 2},
        {"block", 1},
        {"none", 0},
    };

    if (recompress_opts.empty()) {
      if (change_block_size) {
        recompress_opts = "all";
      } else if (rebuild_metadata) {
        recompress_opts = "metadata";
      }
    }

    if (auto it = modes.find(recompress_opts); it != modes.end()) {
      rw_opts.recompress_block = it->second & 1;
      rw_opts.recompress_metadata = it->second & 2;
    } else {
      iol.err << "invalid recompress mode: " << recompress_opts << "\n";
      return 1;
    }

    if (!recompress_categories.empty()) {
      if (change_block_size) {
        iol.err
            << "cannot use --recompress-categories with --change-block-size\n";
        return 1;
      }

      std::string_view input = recompress_categories;
      if (input.front() == '!') {
        rw_opts.recompress_categories_exclude = true;
        input.remove_prefix(1);
      }
      rw_opts.recompress_categories =
          split_to<std::unordered_set<std::string>>(input, ',');
    }

    rw_opts.no_check = no_check;
  }

  if (opts.contains("max-similarity-size")) {
    auto size = parse_size_with_unit(max_similarity_size);
    if (size > 0) {
      options.inode.max_similarity_scan_size = size;
    }
  }

  if (!opts.contains("num-scanner-workers")) {
    num_scanner_workers = num_workers;
  }

  if (!opts.contains("num-segmenter-workers")) {
    num_segmenter_workers = num_workers;
  }

  options.num_walk_workers = num_walk_workers;
  options.num_segmenter_workers = num_segmenter_workers;

  if (options.num_file_prep_workers > 0 && options.file_prep_queue_size == 0) {
    iol.err << "error: --file-prep-queue-size must be positive when "
               "file preparation is enabled\n";
    return 1;
  }

  std::vector<writer::debug_filter_entry> debug_filter_entries;

  if (opts.contains("debug-filter")) {
    if (auto it = debug_filter_modes.find(debug_filter);
        it != debug_filter_modes.end()) {
      options.debug_filter_function = [&](bool exclude,
                                          writer::entry_interface const& ei) {
        auto& ent = debug_filter_entries.emplace_back();
        ent.exclude = exclude;
        ent.is_directory = ei.is_directory();
        ent.path = ei.unix_dpath();
      };
      no_progress = true;
    } else {
      iol.err << "error: invalid filter debug mode '" << debug_filter << "'\n";
      return 1;
    }
  }

  if (!progress_modes.contains(progress_mode)) {
    iol.err << "error: invalid progress mode '" << progress_mode << "'\n";
    return 1;
  }

  if (no_progress) {
    progress_mode = kProgressModeNone;
  }

  writer::console_writer::options const cwopts{
      .progress = DWARFS_NOTHROW(progress_modes.at(progress_mode)),
      .display = recompress ? writer::console_writer::REWRITE
                            : writer::console_writer::NORMAL,
      .enable_sparse_files = !no_sparse_files,
  };

  writer::console_writer lgr(iol.term, iol.err, *iol.os, cwopts, logopts);
  if (input_entries_stream) {
    sources.back().input_entries = writer::input_entry_reader_factory::create(
        input_list_format_str, lgr, *iol.os, std::move(*input_entries_stream),
        *input_path);
  }
  std::optional<compat::jthread> mem_logger_thread;

  if (auto usage = get_self_memory_usage(); usage.total.has_value()) {
    std::shared_ptr<time_value_tsv_logger> mem_logger;

    if (auto file = iol.os->getenv("DWARFS_LOG_MEMORY_USAGE")) {
      constexpr std::array header = {
          "total"sv, "anon"sv, "file"sv, "swap"sv, "allocated"sv,
      };
      mem_logger = std::make_shared<time_value_tsv_logger>(
          iol.file->open_output(*file), header);
    }

    auto const mem_usage_mode =
        getenv_is_enabled(*iol.os, "DWARFS_ACCURATE_MEMORY_USAGE")
            ? memory_usage_mode::accurate
            : memory_usage_mode::fast;

    if (cwopts.progress == writer::console_writer::NONE ||
        cwopts.progress == writer::console_writer::SIMPLE) {
      if (mem_logger) {
        mem_logger_thread.emplace(
            [mem_logger, mem_usage_mode](compat::stop_token const& stoken) {
              while (!stoken.stop_requested()) {
                std::this_thread::sleep_for(200ms);
                auto const mem = get_self_memory_usage(mem_usage_mode);
                log_mem_usage(*mem_logger, mem);
              }
            });
      }
    } else {
      lgr.set_memory_usage_function([mem_logger, mem_usage_mode] {
        auto const mem = get_self_memory_usage(mem_usage_mode);
        if (mem_logger) {
          log_mem_usage(*mem_logger, mem);
        }
        return mem.total.value_or(0);
      });
    }
  }

  std::unique_ptr<writer::rule_based_entry_filter> rule_filter;

  if (!filter.empty()) {
    rule_filter =
        std::make_unique<writer::rule_based_entry_filter>(lgr, iol.file);

    for (auto const& rule : filter) {
      auto srule = sys_string_to_string(rule);
      try {
        rule_filter->add_rule(srule);
      } catch (std::exception const& e) {
        iol.err << "error: could not parse filter rule '" << srule
                << "': " << e.what() << "\n";
        return 1;
      }
    }
  }

  if (opts.contains("chmod")) {
    if (chmod_str == "norm") {
      chmod_str = "ug-st,=Xr";
    }

    options.metadata.chmod_specifiers = chmod_str;
    options.metadata.umask = get_current_umask();
  }

  if (opts.contains("set-owner")) {
    options.metadata.uid = uid;
  }

  if (opts.contains("set-group")) {
    options.metadata.gid = gid;
  }

  if (opts.contains("set-time")) {
    try {
      options.metadata.timestamp = parse_timestamp(timestamp);
    } catch (std::exception const& e) {
      iol.err << "error: invalid --set-time: " << e.what() << "\n";
      return 1;
    }
  }

  if (opts.contains("time-resolution")) {
    try {
      auto const res = parse_time_with_unit(time_resolution);
      if (res.count() == 0) {
        iol.err
            << "error: the argument to '--time-resolution' must be nonzero\n";
        return 1;
      }
      options.metadata.time_resolution = res;
    } catch (std::exception const& e) {
      iol.err << "error: the argument ('" << time_resolution
              << "') to '--time-resolution' is invalid (" << e.what() << ")\n";
      return 1;
    }
  }

  if (!pack_metadata.empty() and pack_metadata != "none") {
    if (pack_metadata == "auto") {
      options.metadata.force_pack_string_tables = false;
      options.metadata.pack_chunk_table = false;
      options.metadata.pack_directories = false;
      options.metadata.pack_shared_files_table = false;
      options.metadata.pack_names = true;
      options.metadata.pack_names_index = false;
      options.metadata.pack_symlinks = true;
      options.metadata.pack_symlinks_index = false;
    } else {
      auto pack_opts =
          split_to<std::vector<std::string_view>>(pack_metadata, ',');
      for (auto const& opt : pack_opts) {
        if (opt == "chunk_table") {
          options.metadata.pack_chunk_table = true;
        } else if (opt == "directories") {
          options.metadata.pack_directories = true;
        } else if (opt == "shared_files") {
          options.metadata.pack_shared_files_table = true;
        } else if (opt == "names") {
          options.metadata.pack_names = true;
        } else if (opt == "names_index") {
          options.metadata.pack_names_index = true;
        } else if (opt == "symlinks") {
          options.metadata.pack_symlinks = true;
        } else if (opt == "symlinks_index") {
          options.metadata.pack_symlinks_index = true;
        } else if (opt == "force") {
          options.metadata.force_pack_string_tables = true;
        } else if (opt == "plain") {
          options.metadata.plain_names_table = true;
          options.metadata.plain_symlinks_table = true;
        } else if (opt == "all") {
          options.metadata.pack_chunk_table = true;
          options.metadata.pack_directories = true;
          options.metadata.pack_shared_files_table = true;
          options.metadata.pack_names = true;
          options.metadata.pack_names_index = true;
          options.metadata.pack_symlinks = true;
          options.metadata.pack_symlinks_index = true;
        } else {
          iol.err << "error: the argument ('" << opt
                  << "') to '--pack-metadata' is invalid\n";
          return 1;
        }
      }
    }
  }

#if DWARFS_SANITIZE_THREAD
  static constexpr auto kProgressRefreshIntervalSimple = 1ms;
  static constexpr auto kProgressRefreshInterval = 1ms;
#else
  static constexpr auto kProgressRefreshIntervalSimple = 2000ms;
  static constexpr auto kProgressRefreshInterval = 200ms;
#endif

  auto interval = cwopts.progress == writer::console_writer::NONE ||
                          cwopts.progress == writer::console_writer::SIMPLE
                      ? kProgressRefreshIntervalSimple
                      : kProgressRefreshInterval;

  std::unique_ptr<input_stream> header_ifs;
  std::optional<file_size_t> image_offset;

  if (!header_str.empty()) {
    std::filesystem::path header(header_str);
    std::error_code ec;
    header_ifs = iol.file->open_input_binary(header, ec);
    if (ec) {
      iol.err << "error: cannot open header file '" << header
              << "': " << ec.message() << "\n";
      return 1;
    }
    auto& is = header_ifs->is();
    is.seekg(0, std::ios::end);
    image_offset = is.tellg();
    is.seekg(0, std::ios::beg);
  }

  LOG_PROXY(debug_logger_policy, lgr);

  options.hash_files = !no_dedupe;

  if (opts.contains("file-hash")) {
    LOG_WARN << "the '--file-hash' option is deprecated and will be removed in "
                "a future version";
    if (file_hash_algo == "none") {
      LOG_WARN << "use '--no-dedupe' instead of '--file-hash=none'";
      options.hash_files = false;
    }
  }

  if (options.hollow_filesystem) {
    LOG_WARN
        << "creating hollow filesystem, no actual file data will be stored";
  }

  std::optional<std::uint64_t> source_date_epoch;

  if (auto const value = iol.os->getenv("SOURCE_DATE_EPOCH")) {
    if (recompress) {
      LOG_WARN << "SOURCE_DATE_EPOCH is ignored when rewriting a filesystem";
    } else {
      std::uint64_t epoch;
      auto const [end, ec] =
          std::from_chars(value->data(), value->data() + value->size(), epoch);

      if (ec != std::errc{} || end != value->data() + value->size() ||
          !std::in_range<std::time_t>(epoch) ||
          !std::in_range<file_stat::time_type>(epoch)) {
        LOG_ERROR << "invalid SOURCE_DATE_EPOCH: expected a non-negative Unix "
                     "timestamp";
        return 1;
      }

      source_date_epoch = epoch;
      options.metadata.create_timestamp = epoch;

      if (!opts.contains("set-time")) {
        options.metadata.max_file_timestamp = parsed_timestamp{
            std::chrono::seconds{static_cast<file_stat::time_type>(epoch)}};
      }
    }
  }

  std::optional<parsed_timestamp> synthetic_time;

  if (opts.contains("input-list")) {
    if (explicit_synthetic_time) {
      synthetic_time = explicit_synthetic_time;
    } else if (source_date_epoch) {
      synthetic_time = parsed_timestamp{std::chrono::seconds{
          static_cast<file_stat::time_type>(*source_date_epoch)}};
    } else if (std::filesystem::path{input_list_str} != "-") {
      try {
        auto const list_path = iol.os->canonical(input_list_str);
        auto const st = iol.os->symlink_info(list_path);
        if (auto ec = st.error()) {
          throw std::system_error(ec, list_path.string());
        }
        auto const [sec, nsec] = st.mtimespec();
        synthetic_time = parsed_timestamp{std::chrono::seconds{sec},
                                          std::chrono::nanoseconds{nsec}};
      } catch (std::system_error const& e) {
        LOG_WARN << "cannot determine input-list file timestamp: "
                 << exception_str(e);
      }
    }

    if (!synthetic_time) {
      synthetic_time = reproducible ? parsed_timestamp{} : current_timestamp();
    }
  }

  if (synthetic_time) {
    sources.back().synthetic_time = synthetic_time;
  }

  if (auto const res = options.metadata.time_resolution) {
    if (auto const native = iol.os->native_file_time_resolution();
        *res < native) {
      LOG_WARN << "requested time resolution of " << time_with_unit(*res)
               << " is finer than the native file timestamp resolution of "
               << time_with_unit(native);
    }
  }

  try {
    writer::metadata_options::validate(options.metadata);
  } catch (std::exception const& e) {
    LOG_ERROR << "invalid metadata option: " << e.what();
    return 1;
  }

  writer::writer_progress::update_function_type updater;

  if (options.debug_filter_function || estimate_compression_memory) {
    updater = [](writer::writer_progress&, bool) {};
  } else {
    updater = [&](writer::writer_progress& p, bool last) {
      lgr.update(p, last);
    };
  }

  std::filesystem::path output(output_str);

  std::variant<std::monostate, std::unique_ptr<output_stream>,
               std::ostringstream>
      os;

  // Reject an existing output early
  if (!options.debug_filter_function && !estimate_compression_memory &&
      output != "-" && iol.file->exists(output)) {
    std::error_code ec;

    if (recompress && iol.file->equivalent(output, *input_path, ec)) {
      LOG_ERROR << "refusing to overwrite input file system";
      return 1;
    }

    if (ec) {
      LOG_DEBUG << "file equivalence check failed: " << ec.message();
    }

    if (!force_overwrite) {
      LOG_ERROR << "output file already exists, use --force to overwrite";
      return 1;
    }
  }

  if (options.debug_filter_function || estimate_compression_memory) {
    os.emplace<std::ostringstream>();
  } else if (output == "-") {
    // stdout cannot be reopened for superblock initialization
    no_superblock_init = true;
    ensure_binary_mode(iol.out);
  }

  options.enable_history = !no_history;
  rw_opts.enable_history = !no_history;

  if (options.enable_history) {
    options.history.with_timestamps = !no_history_timestamps;
    rw_opts.history.with_timestamps = !no_history_timestamps;
    options.history.timestamp = source_date_epoch;

    if (!no_history_command_line) {
      options.command_line_arguments = command_line;
      rw_opts.command_line_arguments = command_line;
    }
  }

  if (!categorizer_list.empty()) {
    auto categorizers =
        split_to<std::vector<std::string>>(categorizer_list, ',');

    options.inode.categorizer_mgr =
        std::make_shared<writer::categorizer_manager>(
            lgr, input_path.value_or(std::filesystem::path{}));

    try {
      for (auto const& name : categorizers) {
        options.inode.categorizer_mgr->add(catreg.create(lgr, name, iol.file));
      }
    } catch (std::exception const& e) {
      LOG_ERROR << "could not create categorizer: " << e.what();
      return 1;
    }
  }

  std::optional<reader::filesystem_v2> input_filesystem;
  std::shared_ptr<writer::category_resolver> cat_resolver;

  if (recompress) {
    try {
      input_filesystem.emplace(
          lgr, *iol.os, *input_path,
          reader::filesystem_options{
              .image_offset = reader::filesystem_options::IMAGE_OFFSET_AUTO});
    } catch (std::exception const& e) {
      LOG_ERROR << "could not open input filesystem: " << e.what();
      return 1;
    }

    warn_if_hollow(lgr, input_filesystem->is_hollow());

    if (!no_check) {
      LOG_INFO << "checking input filesystem...";

      {
        auto tv = LOG_TIMED_VERBOSE;

        if (auto res = input_filesystem->check(
                reader::filesystem_check_level::CHECKSUM);
            !res.passed()) {
          LOG_ERROR << "input filesystem is corrupt: detected "
                    << res.error_count << " error(s)";
          return 1;
        }

        tv << "checked input filesystem";
      }
    }

    cat_resolver = std::make_shared<writer::filesystem_block_category_resolver>(
        input_filesystem->get_all_block_categories());

    for (auto const& cat : rw_opts.recompress_categories) {
      if (!cat_resolver->category_value(cat)) {
        LOG_ERROR << "no category '" << cat << "' in input filesystem";
        return 1;
      }
    }

    if (input_filesystem->version() > FS_VERSION_CURRENT) {
      if (!no_backwards_compat) {
        LOG_WARN
            << "disabling backwards compatibility for input filesystem version "
            << input_filesystem->version();
        no_backwards_compat = true;
      }
    }

    if (!remove_header) {
      auto const offset = input_filesystem->image_offset();
      if (offset > 0) {
        image_offset = offset;
      }
    }
  } else {
    cat_resolver = options.inode.categorizer_mgr;
  }

  size_t mem_limit = 0;

  if (!estimate_compression_memory) {
    auto const output_block_size = recompress && !change_block_size
                                       ? input_filesystem->block_size()
                                       : UINT64_C(1)
                                             << sf_config.block_size_bits;

    if (memory_limit == "auto") {
      if (recompress) {
        mem_limit = tool::sysinfo::get_total_memory() / 4;
      } else {
        mem_limit = compute_memory_limit(output_block_size, num_workers);
      }
      LOG_VERBOSE << "using memory limit of " << size_with_unit(mem_limit);
    } else {
      mem_limit = parse_size_with_unit(memory_limit);
    }

    // TODO:
    if (auto const min_memory_req = num_workers * output_block_size;
        mem_limit < min_memory_req /* && compression != "null" */) {
      LOG_WARN << "low memory limit (" << size_with_unit(mem_limit)
               << "), need " << size_with_unit(min_memory_req)
               << " to efficiently compress "
               << size_with_unit(output_block_size) << " blocks with "
               << num_workers << " threads";
    }
  }

  uint64_t const image_size_alignment =
      opts.contains("image-size-alignment")
          ? parse_size_with_unit(image_size_alignment_str)
          : 1;

  if (!std::has_single_bit(image_size_alignment)) {
    LOG_ERROR
        << "the argument to '--image-size-alignment' must be a power of 2";
    return 1;
  }

  // A digest selection describes the *output*, not which computations to skip.
  bool const want_attr_digest = superblock_digests_str == "auto" ||
                                superblock_digests_str == "both" ||
                                superblock_digests_str == "attr";
  bool const hollow = recompress ? input_filesystem->is_hollow().value_or(false)
                                 : options.hollow_filesystem;
  bool const want_tree_digest = (superblock_digests_str == "auto" && !hollow) ||
                                superblock_digests_str == "both" ||
                                superblock_digests_str == "tree";
  if (superblock_digests_str != "auto" && superblock_digests_str != "both" &&
      superblock_digests_str != "none" && superblock_digests_str != "attr" &&
      superblock_digests_str != "tree") {
    LOG_ERROR << "invalid '--superblock-digests' mode: "
              << superblock_digests_str;
    return 1;
  }

  if (!no_backwards_compat) {
    if (opts.contains("label")) {
      LOG_ERROR << "the '--label' option requires '--no-backwards-compat'";
      return 1;
    }

    if (opts.contains("uuid")) {
      LOG_ERROR << "the '--uuid' option requires '--no-backwards-compat'";
      return 1;
    }

    if (superblock_digests_str != "auto" && superblock_digests_str != "none") {
      LOG_ERROR << "'--superblock-digests' requires a superblock";
      return 1;
    }

    no_superblock = true;
  }

  if (no_superblock) {
    if (superblock_digests_str != "auto" &&
        (want_attr_digest || want_tree_digest)) {
      LOG_ERROR << "cannot request digests without a superblock";
      return 1;
    }

    if (opts.contains("label")) {
      LOG_ERROR << "the '--label' option cannot be used with '--no-superblock'";
      return 1;
    }

    if (opts.contains("uuid")) {
      LOG_ERROR << "the '--uuid' option cannot be used with '--no-superblock'";
      return 1;
    }
  } else {
    try {
      if (reproducible) {
        uuid_str = superblock_editor::kUuidNil;
      } else if (!opts.contains("uuid")) {
        if (recompress && input_filesystem->has_superblock()) {
          uuid_str = "keep";
        } else {
          uuid_str = superblock_editor::kUuidRandom;
        }
      }

      if (uuid_str == "keep") {
        if (!recompress) {
          LOG_ERROR << "'--uuid=keep' can only be used when recompressing an "
                       "existing filesystem";
          return 1;
        }

        if (!input_filesystem->has_superblock()) {
          LOG_ERROR << "'--uuid=keep' requires a source superblock";
          return 1;
        }

        if (auto existing_uuid = input_filesystem->filesystem_uuid()) {
          uuid_str = *existing_uuid;
        } else {
          uuid_str = superblock_editor::kUuidNil;
        }
      }
    } catch (std::exception const& e) {
      LOG_ERROR << "invalid UUID: " << e.what();
      return 1;
    }
  }

  std::unordered_set<std::string_view> accepted_categories;

  for (auto const& name : catreg.categorizer_names()) {
    stream_logger lgr(iol.term, iol.err, *iol.os);
    auto categorizer = catreg.create(lgr, name, iol.file);
    for (auto cat : categorizer->categories()) {
      accepted_categories.insert(cat);
    }
  }

  writer::category_parser cp(cat_resolver, accepted_categories);

  try {
    {
      writer::fragment_order_parser order_parser(lgr, iol.file);
      writer::contextual_option_parser cop(
          "--order", options.inode.fragment_order, cp, order_parser);
      cop.parse(defaults.order);
      cop.parse(order);
      cat_defaults.add_implicit_defaults(cop);
      LOG_VERBOSE << cop.as_string();
    }

    {
      writer::contextual_option_parser cop("--max-lookback-blocks",
                                           sf_config.max_active_blocks, cp,
                                           max_lookback_parser);
      sf_config.max_active_blocks.set_default(kDefaultMaxActiveBlocks);
      cop.parse(max_lookback_blocks);
      cat_defaults.add_implicit_defaults(cop);
      LOG_VERBOSE << cop.as_string();
    }

    {
      writer::contextual_option_parser cop("--window-size",
                                           sf_config.blockhash_window_size, cp,
                                           window_size_parser);
      sf_config.blockhash_window_size.set_default(defaults.window_size);
      cop.parse(window_size);
      cat_defaults.add_implicit_defaults(cop);
      LOG_VERBOSE << cop.as_string();
    }

    {
      writer::contextual_option_parser cop("--window-step",
                                           sf_config.window_increment_shift, cp,
                                           window_step_parser);
      sf_config.window_increment_shift.set_default(defaults.window_step);
      cop.parse(window_step);
      cat_defaults.add_implicit_defaults(cop);
      LOG_VERBOSE << cop.as_string();
    }

    {
      writer::contextual_option_parser cop("--bloom-filter-size",
                                           sf_config.bloom_filter_size, cp,
                                           bloom_filter_size_parser);
      sf_config.bloom_filter_size.set_default(kDefaultBloomFilterSize);
      cop.parse(bloom_filter_size);
      cat_defaults.add_implicit_defaults(cop);
      LOG_VERBOSE << cop.as_string();
    }
  } catch (std::exception const& e) {
    LOG_ERROR << e.what();
    return 1;
  }

  sf_config.enable_sparse_files = !no_sparse_files;
  options.metadata.enable_sparse_files = !no_sparse_files;

  block_compressor schema_bc(schema_compression);
  block_compressor metadata_bc(metadata_compression);
  block_compressor history_bc(history_compression);

  writer::filesystem_writer_options fswopts;
  fswopts.max_queue_size = mem_limit;
  fswopts.worst_case_block_size = UINT64_C(1) << sf_config.block_size_bits;
  fswopts.remove_header = remove_header;
  fswopts.no_section_index = no_section_index;
  fswopts.no_superblock = no_superblock;
  fswopts.no_backwards_compat = no_backwards_compat;

  if (opts.contains("image-size-alignment")) {
    fswopts.image_size_alignment = image_size_alignment;
  } else if (input_filesystem.has_value()) {
    fswopts.image_size_alignment = input_filesystem->image_size_alignment();
  }

  fswopts.uuid = uuid_str;

  if (opts.contains("label")) {
    fswopts.fs_label = sys_string_to_string(fs_label);
  } else if (input_filesystem.has_value()) {
    fswopts.fs_label = input_filesystem->filesystem_label();
  }

  if (!no_superblock) {
    // Just validate the label here, the actual work is done by the writer.
    try {
      superblock_editor::builder().set_fs_label(fswopts.fs_label);
    } catch (std::exception const& e) {
      LOG_ERROR << "invalid filesystem label: " << e.what();
      return 1;
    }
  }

  if (input_filesystem.has_value() && input_filesystem->has_superblock()) {
    auto digests = input_filesystem->digests();

    if (rebuild_metadata || change_block_size) {
      // Both paths rebuild metadata, potentially changing its attributes.
      digests.attr_digest.reset();
    }

    if (!want_attr_digest) {
      digests.attr_digest.reset();
    }

    if (!want_tree_digest) {
      digests.tree_digest.reset();
    }

    if (digests.attr_digest || digests.tree_digest) {
      assert(digests.scheme_version != 0);
      fswopts.digests = digests;
    }
  }

  // An explicit digest request must not silently produce incomplete output
  // when writing to stdout or with --no-superblock-init.
  if (!no_superblock && no_superblock_init &&
      (superblock_digests_str == "attr" || superblock_digests_str == "tree" ||
       superblock_digests_str == "both")) {
    bool const have_attr = fswopts.digests && fswopts.digests->attr_digest;
    bool const have_tree = fswopts.digests && fswopts.digests->tree_digest;

    if ((want_attr_digest && !have_attr) || (want_tree_digest && !have_tree)) {
      LOG_ERROR << "requested superblock digests cannot be produced without "
                   "post-write initialization";
      return 1;
    }
  }

  writer::categorized_option<block_compressor> compression_opt;

  // Validate compression settings before creating the output file.
  try {
    writer::contextual_option_parser cop("--compression", compression_opt, cp,
                                         compressor_parser);
    compression_opt.set_default(
        block_compressor(std::string(defaults.data_compression)));
    cop.parse(compression);
    cat_defaults.add_implicit_defaults(cop);
    LOG_VERBOSE << cop.as_string();

    auto const& bc = compression_opt.get();

    if (estimate_compression_memory) {
      auto mem_req = bc.estimate_memory_usage(fswopts.worst_case_block_size);
      iol.out << bc.describe() << " will use up to " << size_with_unit(mem_req)
              << " per worker thread to compress "
              << size_with_unit(fswopts.worst_case_block_size) << " blocks\n";
      return 0;
    }

    if (!bc.metadata_requirements().empty()) {
      throw std::runtime_error(
          fmt::format("compression '{}' cannot be used without a category: "
                      "metadata requirements not met",
                      bc.describe()));
    }

    if (!recompress) {
      compression_opt.visit_contextual([catmgr = options.inode.categorizer_mgr](
                                           auto cat,
                                           block_compressor const& bc) {
        try {
          catmgr->set_metadata_requirements(cat, bc.metadata_requirements());
        } catch (std::exception const& e) {
          throw std::runtime_error(
              fmt::format("compression '{}' cannot be used for category '{}': "
                          "metadata requirements not met ({})",
                          bc.describe(), catmgr->category_name(cat), e.what()));
        }
      });
    }
  } catch (std::exception const& e) {
    LOG_ERROR << e.what();
    return 1;
  }

  // Check if we're using any experimental compression algorithms.
  {
    std::unordered_set<compression_type> seen;

    for (auto const& bc :
         {schema_bc, metadata_bc, history_bc, compression_opt.get()}) {
      seen.insert(bc.type());
    }

    compression_opt.visit_contextual(
        [&seen](auto, block_compressor const& bc) { seen.insert(bc.type()); });

    for (auto const& type : seen) {
      auto const& factory = get_compressor_factory(type);
      if (factory.is_experimental()) {
        LOG_WARN << "compression algorithm '" << factory.name()
                 << "' is experimental, use with caution";
      }
    }
  }

  // Defer starting worker and progress threads until after option validation.
  thread_pool compress_pool(lgr, *iol.os, "compress", num_workers,
                            std::numeric_limits<size_t>::max(),
                            compress_niceness);

  bool const live_progress = cwopts.progress == writer::console_writer::ASCII ||
                             cwopts.progress == writer::console_writer::UNICODE;

  writer::writer_progress prog(
      std::move(updater), interval,
      {
          .track_current =
              live_progress && cwopts.display == writer::console_writer::NORMAL,
          .track_contexts = live_progress,
      });

  // No more streaming to iol.err after this point as this would
  // cause a race with the progress thread.

  // Pre-write configuration and input filesystem checks are complete.
  if (!options.debug_filter_function && output != "-") {
    std::error_code ec;
    auto stream = iol.file->open_output_binary(output, ec);

    if (ec) {
      LOG_ERROR << "cannot open output file '" << output
                << "': " << ec.message();
      return 1;
    }

    assert(stream);
    os.emplace<std::unique_ptr<output_stream>>(std::move(stream));
  }

  std::optional<writer::filesystem_writer> fsw;

  try {
    std::ostream& fsw_os =
        os |
        match{[&](std::monostate) -> std::ostream& { return iol.out; },
              [&](std::unique_ptr<output_stream>& os) -> std::ostream& {
                return os->os();
              },
              [&](std::ostringstream& oss) -> std::ostream& { return oss; }};

    fsw.emplace(fsw_os, lgr, compress_pool, prog, fswopts,
                header_ifs ? &header_ifs->is() : nullptr);

    fsw->add_section_compressor(section_type::METADATA_V2_SCHEMA, schema_bc);
    fsw->add_section_compressor(section_type::METADATA_V2, metadata_bc);
    fsw->add_section_compressor(section_type::HISTORY, history_bc);
    fsw->add_default_compressor(compression_opt.get());

    if (recompress) {
      compression_opt.visit_contextual(
          [&fsw](auto cat, block_compressor const& bc) {
            fsw->add_category_compressor(cat, bc);
          });
    } else {
      compression_opt.visit_contextual([catmgr = options.inode.categorizer_mgr,
                                        &fsw](auto cat,
                                              block_compressor const& bc) {
        try {
          fsw->add_category_compressor(cat, bc);
        } catch (std::exception const& e) {
          throw std::runtime_error(
              fmt::format("compression '{}' cannot be used for category '{}': "
                          "metadata requirements not met ({})",
                          bc.describe(), catmgr->category_name(cat), e.what()));
        }
      });
    }
  } catch (std::exception const& e) {
    LOG_ERROR << e.what();
    return 1;
  }

  auto ti = LOG_TIMED_INFO;

  try {
    if (recompress) {
      if (rebuild_metadata || change_block_size) {
        rw_opts.rebuild_metadata = options.metadata;
        rw_opts.rebuild_metadata->source_os_hint = source_os_hint;
      }
      if (change_block_size) {
        rw_opts.change_block_size = UINT64_C(1) << sf_config.block_size_bits;
      }
      utility::rewrite_filesystem(lgr, *input_filesystem, *fsw, *cat_resolver,
                                  rw_opts, extra_deps);
    } else {
      writer::segmenter_factory sf(lgr, prog, options.inode.categorizer_mgr,
                                   sf_config);

      thread_pool scanner_pool(lgr, *iol.os, "scanner", num_scanner_workers,
                               4096);

      writer::scanner s(lgr, scanner_pool, sf, *iol.os, options);

      if (rule_filter) {
        s.add_filter(std::move(rule_filter));
      }

      s.scan(*fsw,
             {.sources = std::move(sources),
              .fa = iol.file,
              .extra_deps = extra_deps,
              .root_metadata = std::move(root_metadata),
              .root_attributes = root_attributes},
             prog);

      options.inode.categorizer_mgr.reset();
    }
  } catch (dwarfs::error const& e) {
    LOG_ERROR << exception_str(e);
    return 1;
  } catch (std::exception const& e) {
    LOG_ERROR << exception_str(e);
    return 1;
  }

  if (!debug_filter_entries.empty()) {
    auto const mode = debug_filter_modes.at(debug_filter);
    std::ranges::sort(debug_filter_entries, std::less<>{},
                      &writer::debug_filter_entry::path);
    for (auto const& entry : debug_filter_entries) {
      debug_filter_output(iol.out, entry, mode);
    }
  }

  if (!options.debug_filter_function) {
    std::error_code ec;
    auto cpu_time = compress_pool.get_cpu_time(ec);
    if (ec) {
      LOG_WARN << "could not measure CPU time: " << ec.message();
    } else {
      LOG_INFO << "compression CPU time: " << time_with_unit(cpu_time);
    }
  }

  {
    auto ec = os | match{[](std::monostate) -> int { return 0; },
                         [&](std::unique_ptr<output_stream>& os) -> int {
                           std::error_code ec;
                           os->close(ec);
                           if (ec) {
                             LOG_ERROR << "failed to close output file '"
                                       << output << "': " << ec.message();
                             return 1;
                           }
                           os.reset();
                           return 0;
                         },
                         [](std::ostringstream& oss [[maybe_unused]]) -> int {
                           assert(oss.str().empty());
                           return 0;
                         }};

    if (ec != 0) {
      return ec;
    }
  }

  if (!no_superblock && !no_superblock_init) {
    try {
      superblock_editor ed;
      auto ios = iol.file->open(output, std::ios::in | std::ios::out |
                                            std::ios::binary);
      auto& stream = ios->ios();

      if (image_offset) {
        stream.seekg(*image_offset, std::ios::beg);
      }

      ed.read(stream);

      stream.seekg(0, std::ios::end);

      ed.init_fs_size(stream.tellg() - ed.image_offset());

      bool const need_attr = want_attr_digest && !ed.attr_digest();
      bool const need_tree = want_tree_digest && !ed.tree_digest();

      if (need_attr || need_tree) {
        reader::filesystem_v2 fs(
            lgr, *iol.os, output,
            reader::filesystem_options{
                .image_offset = reader::filesystem_options::IMAGE_OFFSET_AUTO,
                .block_cache = {
                    .block_init_mode = reader::block_cache_init_mode::WORKER,
                }});

        reader::filesystem_digests_config const cfg{
            .compute_tree_digest = need_tree,
            .num_worker_threads = num_workers,
        };

        auto const digests =
            reader::compute_filesystem_digests(lgr, *iol.os, fs, cfg);

        if (ed.digest_algo() == digest_algorithm::UNINITIALIZED) {
          ed.set_digests(digests.algorithm, digests.scheme_version,
                         need_attr ? std::optional{digests.attr_digest.span()}
                                   : std::nullopt,
                         need_tree ? std::optional{digests.tree_digest.span()}
                                   : std::nullopt);
        } else {
          DWARFS_CHECK(ed.digest_algo() == digests.algorithm &&
                           ed.digest_scheme_version() == digests.scheme_version,
                       "unsupported digest algorithm or scheme version");

          if (need_attr) {
            ed.set_attr_digest(digests.attr_digest.span());
          }

          if (need_tree) {
            ed.set_tree_digest(digests.tree_digest.span());
          }
        }
      }

      ed.update(stream);

      ios->close();
    } catch (std::exception const& e) {
      LOG_ERROR << "failed to update superblock: " << e.what();
      return 1;
    }
  }

  auto errors = prog.errors();

  if (!options.debug_filter_function) {
    std::ostringstream err;

    if (errors) {
      err << "with " << errors << " error";
      if (errors > 1) {
        err << "s";
      }
    } else {
      err << "without errors";
    }

    ti << "filesystem " << (recompress ? "rewritten " : "created ")
       << err.str();
  }

  return errors > 0 ? 2 : 0;
}

} // namespace dwarfs::tool
