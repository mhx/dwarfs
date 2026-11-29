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

#include <algorithm>
#include <concepts>
#include <optional>
#include <ostream>
#include <string>
#include <string_view>
#include <vector>

#include <fmt/format.h>

#include <dwarfs/logger.h>
#include <dwarfs/sort.h>

#include <dwarfs/internal/string_table.h>
#include <dwarfs/reader/internal/metadata_analyzer.h>

namespace dwarfs::reader::internal {

using namespace dwarfs::internal;
using namespace ::apache::thrift;
using namespace ::apache::thrift::frozen;

#if FMT_VERSION >= 70000
#define DWARFS_FMT_L "L"
#else
#define DWARFS_FMT_L "n"
#endif

namespace {

template <typename T>
concept list_view_type = requires(T const& list) {
  { list.size() } -> std::same_as<size_t>;
  { list.itemData() } -> std::same_as<uint8_t const*>;
  { list.itemDataSize() } -> std::same_as<size_t>;
  list.itemLayout();
};

class frozen_analyzer {
 public:
  frozen_analyzer(MappedFrozen<thrift::metadata::metadata> const& meta,
                  std::span<uint8_t const> data, bool verbose)
      : meta_{meta}
      , total_size_{data.size()}
      , verbose_{verbose} {}

  void print(std::ostream& os) const;

 private:
  struct usage_info {
    usage_info(size_t off, size_t sz, std::string text)
        : offset{off}
        , size{sz}
        , line{std::move(text)} {}

    size_t offset;
    size_t size;
    std::string line;
  };

  using detail_bits_t = std::pair<std::string_view, size_t>;

  size_t get_offset(auto const* ptr) const;
  size_t get_list_offset(list_view_type auto const& v) const;

  std::string fmt_size(std::string_view name, std::optional<size_t> count_opt,
                       size_t size) const;
  std::string fmt_detail(std::string_view name, size_t count, size_t size,
                         std::optional<size_t> offset, std::string num) const;
  std::string fmt_detail_pct(std::string_view name, size_t count, size_t size,
                             std::optional<size_t> offset = std::nullopt) const;

  void add_size(std::vector<usage_info>& usage, std::string_view name,
                size_t count, size_t offset, size_t size) const;
  void add_size_unique(std::vector<usage_info>& usage, std::string_view name,
                       size_t offset, size_t size) const;
  void add_list_size(std::vector<usage_info>& usage, std::string_view name,
                     list_view_type auto const& list) const;
  template <typename T>
  void add_list_size(std::vector<usage_info>& usage, std::string_view name,
                     OptionalFieldView<T> const& list) const;
  void add_list_details(std::vector<usage_info>& usage, std::string_view name,
                        list_view_type auto const& list) const;
  void
  add_string_list_size(std::vector<usage_info>& usage, std::string_view name,
                       list_view_type auto const& list) const;
  template <typename T>
  void
  add_string_list_size(std::vector<usage_info>& usage, std::string_view name,
                       OptionalFieldView<T> const& list) const;
  void add_string_table_size(std::vector<usage_info>& usage,
                             std::string_view name, auto const& table) const;

  void summarize_details(std::vector<usage_info>& usage, std::string_view name,
                         size_t count, size_t offset, size_t size,
                         std::span<detail_bits_t> details) const;

  MappedFrozen<thrift::metadata::metadata> const& meta_;
  size_t total_size_{0};
  bool verbose_{false};
};

size_t frozen_analyzer::get_offset(auto const* ptr) const {
  return ptr ? reinterpret_cast<uintptr_t>(ptr) -
                   reinterpret_cast<uintptr_t>(meta_.getPosition().start)
             : 0;
}

size_t frozen_analyzer::get_list_offset(list_view_type auto const& v) const {
  return get_offset(v.itemData());
}

std::string
frozen_analyzer::fmt_size(std::string_view name,
                          std::optional<size_t> count_opt, size_t size) const {
  auto count = count_opt.value_or(1);
  std::string count_str;
  if (count_opt.has_value()) {
    count_str = fmt::format("{0:" DWARFS_FMT_L "}", count);
  }
  return fmt::format("{0:>14} {1:.<26}{2:.>16" DWARFS_FMT_L
                     "} bytes {3:5.1f}% {4:5.1f} bytes/item\n",
                     count_str, name, size, 100.0 * size / total_size_,
                     count > 0 ? static_cast<double>(size) / count : 0.0);
}

std::string
frozen_analyzer::fmt_detail(std::string_view name, size_t count, size_t size,
                            std::optional<size_t> offset,
                            std::string num) const {
  std::string range;
  if (verbose_) {
    if (offset) {
      range = fmt::format("  {:08x}..{:08x} ", *offset, *offset + size);
    } else {
      range.append(21, ' ');
    }
  }
  range.append(15, ' ');
  return fmt::format("{0}{1:<26}{2:>16" DWARFS_FMT_L "} bytes {3:>6} "
                     "{4:5.1f} bytes/item\n",
                     range, name, size, num,
                     count > 0 ? static_cast<double>(size) / count : 0.0);
}

std::string
frozen_analyzer::fmt_detail_pct(std::string_view name, size_t count,
                                size_t size,
                                std::optional<size_t> offset) const {
  return fmt_detail(name, count, size, offset,
                    fmt::format("{0:5.1f}%", 100.0 * size / total_size_));
};

void frozen_analyzer::add_size(std::vector<usage_info>& usage,
                               std::string_view name, size_t count,
                               size_t offset, size_t size) const {
  usage.emplace_back(offset, size, fmt_size(name, count, size));
}

void frozen_analyzer::add_size_unique(std::vector<usage_info>& usage,
                                      std::string_view name, size_t offset,
                                      size_t size) const {
  usage.emplace_back(offset, size, fmt_size(name, std::nullopt, size));
}

void frozen_analyzer::add_list_size(std::vector<usage_info>& usage,
                                    std::string_view name,
                                    list_view_type auto const& list) const {
  add_size(usage, name, list.size(), get_list_offset(list),
           list.itemDataSize());
}

template <typename T>
void frozen_analyzer::add_list_size(std::vector<usage_info>& usage,
                                    std::string_view name,
                                    OptionalFieldView<T> const& list) const {
  if (list) {
    add_list_size(usage, name, *list);
  }
}

void frozen_analyzer::add_list_details(std::vector<usage_info>& usage,
                                       std::string_view name,
                                       list_view_type auto const& list) const {
  std::vector<detail_bits_t> details;

  list.itemLayout().visitFields([&](auto const& field) {
    if (auto const bits = field.layout.bits; bits > 0) {
      details.emplace_back(field.name, bits);
    }
  });

  summarize_details(usage, name, list.size(), get_list_offset(list),
                    list.itemDataSize(), details);
}

void frozen_analyzer::add_string_list_size(
    std::vector<usage_info>& usage, std::string_view name,
    list_view_type auto const& list) const {
  if (auto const count = list.size(); count > 0) {
    auto const index_size = list.itemDataSize();
    auto const data_size = frozen_string_table_size(list, true);
    auto const size = index_size + data_size;
    // NOLINTBEGIN(bugprone-suspicious-stringview-data-usage)
    auto const fmt =
        fmt_size(name, count, size) +
        fmt_detail_pct("|- data", count, data_size,
                       get_offset(list.front().data())) +
        fmt_detail_pct("'- index", count, index_size, get_list_offset(list));
    // NOLINTEND(bugprone-suspicious-stringview-data-usage)
    usage.emplace_back(get_list_offset(list), size, fmt);
  }
}

template <typename T>
void frozen_analyzer::add_string_list_size(
    std::vector<usage_info>& usage, std::string_view name,
    OptionalFieldView<T> const& list) const {
  if (list) {
    add_string_list_size(usage, name, *list);
  }
}

void frozen_analyzer::add_string_table_size(std::vector<usage_info>& usage,
                                            std::string_view name,
                                            auto const& opt_table) const {
  if (!opt_table) {
    return;
  }

  auto const& table = *opt_table;

  if (auto data_size = table.buffer().size(); data_size > 0) {
    // NOLINTBEGIN(bugprone-suspicious-stringview-data-usage)
    auto dict_size =
        table.symtab() ? table.symtab()->size() : static_cast<size_t>(0);
    auto index_size = table.index().itemDataSize();
    auto size = index_size + data_size + dict_size;
    auto count = table.index().size() - (table.packed_index() ? 0 : 1);
    auto fmt = fmt_size(name, count, size) +
               fmt_detail_pct("|- data", count, data_size,
                              get_offset(table.buffer().data()));
    if (table.symtab()) {
      null_logger lgr;
      string_table st(lgr, "tmp", table);
      auto unpacked_size = st.unpacked_size();
      fmt += fmt_detail(
          "|- unpacked", count, unpacked_size, std::nullopt,
          fmt::format("{0:5.2f}x",
                      static_cast<double>(unpacked_size) / data_size));
      fmt += fmt_detail_pct("|- dict", count, dict_size,
                            get_offset(table.symtab()->data()));
    }
    fmt += fmt_detail_pct("'- index", count, index_size,
                          get_list_offset(table.index()));
    usage.emplace_back(get_offset(table.buffer().data()), size, fmt);
    // NOLINTEND(bugprone-suspicious-stringview-data-usage)
  }
}

void frozen_analyzer::summarize_details(
    std::vector<usage_info>& usage, std::string_view name, size_t count,
    size_t offset, size_t size, std::span<detail_bits_t> details) const {
  insert_sort(details,
              [](auto const& a, auto const& b) { return a.second > b.second; });
  auto fmt = fmt_size(name, count, size);
  for (size_t i = 0; i < details.size(); ++i) {
    auto [member, bits] = details[i];
    auto tree = i == details.size() - 1 ? "'" : "|";
    fmt += fmt_detail_pct(fmt::format("{}- {} [{}]", tree, member, bits), count,
                          (count * bits + 7) / 8);
  }
  usage.emplace_back(offset, size, fmt);
}

void frozen_analyzer::print(std::ostream& os) const {
  std::vector<usage_info> usage;

  add_list_details(usage, "chunks", meta_.chunks());
  add_list_details(usage, "directories", meta_.directories());
  add_list_details(usage, "inodes", meta_.inodes());
  if (auto list = meta_.dir_entries()) {
    add_list_details(usage, "dir_entries", *list);
  }

  add_list_size(usage, "chunk_table", meta_.chunk_table());
  if (!meta_.entry_table_v2_2().empty()) {
    // deprecated, so only list if non-empty
    add_list_size(usage, "entry_table_v2_2", meta_.entry_table_v2_2());
  }
  add_list_size(usage, "symlink_table", meta_.symlink_table());
  add_list_size(usage, "uids", meta_.uids());
  add_list_size(usage, "gids", meta_.gids());
  add_list_size(usage, "modes", meta_.modes());

  add_list_size(usage, "devices_v1", meta_.devices_v1());
  add_list_size(usage, "devices", meta_.devices());
  add_list_size(usage, "shared_files_table", meta_.shared_files_table());

  add_string_table_size(usage, "compact_names", meta_.compact_names());
  add_string_table_size(usage, "compact_symlinks", meta_.compact_symlinks());

  add_string_list_size(usage, "names", meta_.names());
  add_string_list_size(usage, "symlinks", meta_.symlinks());
  add_string_list_size(usage, "features", meta_.features());
  add_string_list_size(usage, "category_names", meta_.category_names());
  add_list_size(usage, "block_categories", meta_.block_categories());
  add_string_list_size(usage, "category_metadata_json",
                       meta_.category_metadata_json());
  add_list_size(usage, "block_category_metadata",
                meta_.block_category_metadata());

  if (auto cache = meta_.reg_file_size_cache()) {
    add_list_size(usage, "inode_size_cache", cache->size_lookup());
    add_list_size(usage, "inode_allocated_size_cache",
                  cache->allocated_size_lookup());
  }

  if (auto list = meta_.metadata_version_history()) {
    size_t history_size = list->itemDataSize();
    for (auto const& entry : *list) {
      if (entry.dwarfs_version()) {
        history_size += entry.dwarfs_version()->size();
      }
    }
    add_size(usage, "metadata_version_history", list->size(),
             get_list_offset(*list), history_size);
  }

  if (auto version = meta_.dwarfs_version()) {
    // NOLINTNEXTLINE(bugprone-suspicious-stringview-data-usage)
    add_size_unique(usage, "dwarfs_version", get_offset(version->data()),
                    version->size());
  }

  add_list_size(usage, "large_hole_size", meta_.large_hole_size());

  add_size_unique(usage, "metadata_root", 0, meta_.getLayout().size);
  add_size_unique(usage, "padding", total_size_ - LayoutRoot::kPaddingBytes,
                  LayoutRoot::kPaddingBytes);

  insert_sort(usage, [this](auto const& a, auto const& b) {
    if (verbose_) {
      return a.offset < b.offset ||
             (a.offset == b.offset &&
              (a.size < b.size || (a.size == b.size && a.line < b.line)));
    }
    return a.size > b.size || (a.size == b.size && a.line < b.line);
  });

  os << "metadata memory usage:\n";
  if (verbose_) {
    os << fmt::format("  {:08x}..{:08x} ", 0, total_size_);
  }
  os << fmt::format("               {0:.<26}{1:.>16" DWARFS_FMT_L
                    "} bytes       {2:6.1f} bytes/inode\n",
                    "total metadata", total_size_,
                    static_cast<double>(total_size_) / meta_.inodes().size());

  for (auto const& u : usage) {
    if (verbose_) {
      os << fmt::format("  {:08x}..{:08x} ", u.offset, u.offset + u.size);
    }
    os << u.line;
  }
}

} // namespace

metadata_analyzer::metadata_analyzer(
    MappedFrozen<thrift::metadata::metadata> const& meta,
    std::span<uint8_t const> data)
    : meta_{meta}
    , data_{data} {}

void metadata_analyzer::print_layout(std::ostream& os) const {
  meta_.getLayout().print(os, {.includeSchemaLayoutIds = true});
  os << "\n";
}

void metadata_analyzer::print_frozen(std::ostream& os, bool verbose) const {
  frozen_analyzer(meta_, data_, verbose).print(os);
}

} // namespace dwarfs::reader::internal
