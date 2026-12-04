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
#include <bit>
#include <cassert>
#include <numeric>
#include <queue>
#include <utility>

#include <fmt/format.h>

#include <nlohmann/json.hpp>

#include <dwarfs/error_fmt.h>
#include <dwarfs/logger.h>
#include <dwarfs/match.h>
#include <dwarfs/metadata_defs.h>
#include <dwarfs/util.h>

#include <dwarfs/internal/features.h>
#include <dwarfs/internal/fsst.h>
#include <dwarfs/internal/metadata_utils.h>
#include <dwarfs/internal/sparse_chunk_codec.h>
#include <dwarfs/reader/internal/metadata_types.h>

#include <dwarfs/gen-cpp-lite/metadata_types.h>

namespace dwarfs::reader::internal {

using namespace dwarfs::internal;
using namespace ::apache::thrift;

namespace {

template <typename T>
class shared_ptr_ctor {
 public:
  template <typename... Args>
  auto operator()(Args&&... args) {
    return std::make_shared<T>(std::forward<Args>(args)...);
  }
};

template <typename T>
class stack_ctor {
 public:
  template <typename... Args>
  auto operator()(Args&&... args) {
    return T(std::forward<Args>(args)...);
  }
};

bool dir_has_self_entry(global_metadata::Meta const& meta) {
  // If there is only the root directory (plus the sentinel), there
  // are no bits allocated for self_entry. The self_entry for the
  // root directory is always 0, and for the sentinel it is unused.
  if (meta.directories().size() <= 2) {
    return true;
  }

  return meta.directories().itemLayout().self_entry_layout().bits > 0;
}

std::optional<global_metadata::bundled_directories_view>
unpack_directories(logger& lgr, global_metadata::Meta const& meta) {
  auto opts = meta.options();
  auto dep = meta.dir_entries();

  if ((!opts or !opts->packed_directories()) and
      (!dep or dir_has_self_entry(meta))) {
    return std::nullopt;
  }

  LOG_PROXY(debug_logger_policy, lgr);

  auto td = LOG_TIMED_DEBUG;

  auto metadir = meta.directories();

  if (!dep || dep->empty() || metadir.size() < 2) {
    DWARFS_THROW(runtime_error, "missing directory entries or directory table");
  }

  auto dirent = *dep;
  auto const num_dir_inodes = metadir.size() - 1;

  thrift::metadata::metadata::directories_member_type directories;

  if (opts && opts->packed_directories()) {
    directories.resize(metadir.size());

    // delta-decode first entries first
    {
      auto tt = LOG_TIMED_TRACE;

      uint64_t first_entry{0};

      for (size_t i = 0; i < directories.size(); ++i) {
        first_entry += metadir[i].first_entry();

        if (first_entry > dirent.size() ||
            first_entry > std::numeric_limits<uint32_t>::max()) {
          DWARFS_THROW(runtime_error,
                       "packed directory first_entry out of range");
        }

        directories[i].first_entry() = static_cast<uint32_t>(first_entry);
      }

      tt << "delta-decoded " << directories.size() << " first entries";
    }

    // then traverse to recover parent entries
    {
      auto tt = LOG_TIMED_TRACE;

      std::vector<bool> seen(num_dir_inodes, false);
      std::queue<uint32_t> queue;
      queue.push(0);

      while (!queue.empty()) {
        auto parent = queue.front();
        queue.pop();

        auto p_ino = dirent[parent].inode_num();

        if (p_ino >= num_dir_inodes) {
          DWARFS_THROWF(runtime_error, "invalid parent inode number {} >= {}",
                        p_ino, num_dir_inodes);
        }

        if (seen[p_ino]) {
          DWARFS_THROW(runtime_error,
                       "cycle or duplicate inode in packed directories");
        }

        seen[p_ino] = true;

        auto beg = directories[p_ino].first_entry().value();
        auto end = directories[p_ino + 1].first_entry().value();

        for (auto e = beg; e < end; ++e) {
          if (auto e_ino = dirent[e].inode_num(); e_ino < num_dir_inodes) {
            directories[e_ino].parent_entry() = parent;
            queue.push(e);
          }
        }
      }

      tt << "recovered " << directories.size() << " parent entries";
    }
  } else {
    auto tt = LOG_TIMED_TRACE;

    directories = metadir.thaw();

    tt << "thawed " << directories.size() << " directories";
  }

  // finally, set self entries
  {
    auto tt = LOG_TIMED_TRACE;

    size_t count{0};
    std::vector<bool> seen(num_dir_inodes, false);

    for (size_t i = 0; i < dirent.size(); ++i) {
      auto const ino = dirent[i].inode_num();

      if (ino < num_dir_inodes) {
        if (seen[ino]) {
          DWARFS_THROW(
              runtime_error,
              "could not recover all self entries: duplicate directory inode");
        }

        seen[ino] = true;
        directories[ino].self_entry() = i;
        ++count;
      }
    }

    if (count != num_dir_inodes) {
      DWARFS_THROWF(runtime_error,
                    "could not recover all self entries, expected {} got {}",
                    num_dir_inodes, count);
    }

    tt << "recovered " << count << " self entries from " << dirent.size()
       << " dir entries";
  }

  // freeze to save memory
  auto view = [&] {
    auto tt = LOG_TIMED_TRACE;

    auto v = frozen::freeze(directories);

    tt << "froze " << directories.size() << " directories ("
       << size_with_unit(sizeof(thrift::metadata::directory) *
                         directories.size())
       << ")";

    return v;
  }();

  td << "unpacked directories table with " << directories.size() << " entries ("
     << size_with_unit(metadir.itemDataSize()) << " -> "
     << size_with_unit(view.itemDataSize()) << ")";

  return view;
}

int mode_rank(uint32_t mode) { return static_cast<int>(get_inode_rank(mode)); }

void check_empty_tables(global_metadata::Meta const& meta) {
  if (meta.inodes().empty()) {
    DWARFS_THROW(runtime_error, "empty inodes table");
  }

  if (meta.directories().empty()) {
    DWARFS_THROW(runtime_error, "empty directories table");
  }

  if (meta.chunk_table().empty()) {
    DWARFS_THROW(runtime_error, "empty chunk_table table");
  }

  if (auto de = meta.dir_entries()) {
    if (de->empty()) {
      DWARFS_THROW(runtime_error, "empty dir_entries table");
    }
    if (!meta.entry_table_v2_2().empty()) {
      DWARFS_THROW(runtime_error,
                   "both dir_entries and entry_table_v2_2 tables are present");
    }
  } else {
    if (meta.entry_table_v2_2().empty()) {
      DWARFS_THROW(runtime_error, "empty entry_table_v2_2 table");
    }
  }

  if (meta.modes().empty()) {
    DWARFS_THROW(runtime_error, "empty modes table");
  }
}

void check_index_range(global_metadata::Meta const& meta) {
  auto const num_modes = meta.modes().size();
  auto const num_uids = meta.uids().size();
  auto const num_gids = meta.gids().size();
  auto num_names = meta.names().size();
  auto const num_inodes = meta.inodes().size();
  auto const num_directories = meta.directories().size();
  bool const v2_2 = !static_cast<bool>(meta.dir_entries());
  auto const max_names = v2_2 ? num_inodes : meta.dir_entries()->size();
  auto const max_inodes =
      v2_2 ? std::numeric_limits<uint32_t>::max() : meta.dir_entries()->size();

  if (num_modes > num_inodes) {
    DWARFS_THROWF(runtime_error, "invalid number of modes: {} > {}", num_modes,
                  num_inodes);
  }

  if (num_uids > num_inodes) {
    DWARFS_THROWF(runtime_error, "invalid number of uids: {} > {}", num_uids,
                  num_inodes);
  }

  if (num_gids > num_inodes) {
    DWARFS_THROWF(runtime_error, "invalid number of gids: {} > {}", num_gids,
                  num_inodes);
  }

  if (num_names > max_names) {
    DWARFS_THROWF(runtime_error, "invalid number of names: {} > {}", num_names,
                  max_names);
  }

  if (num_inodes > max_inodes) {
    DWARFS_THROWF(runtime_error, "invalid number of inodes: {} > {}",
                  num_inodes, max_inodes);
  }

  for (auto ino : meta.inodes()) {
    if (ino.mode_index() >= num_modes) {
      DWARFS_THROWF(runtime_error, "mode_index out of range: {} >= {}",
                    ino.mode_index(), num_modes);
    }
    // Special handling for legacy filesystems built with --set-owner
    // where num_uids == 0 is valid and owner_index is used to store
    // the uid.
    if (num_uids > 0) {
      if (auto i = ino.owner_index(); i >= num_uids) {
        DWARFS_THROWF(runtime_error, "owner_index out of range: {} >= {}", i,
                      num_uids);
      }
    }
    // Special handling for legacy filesystems built with --set-group
    // where num_gids == 0 is valid and group_index is used to store
    // the gid.
    if (num_gids > 0) {
      if (auto i = ino.group_index(); i >= num_gids) {
        DWARFS_THROWF(runtime_error, "group_index out of range: {} >= {}", i,
                      num_gids);
      }
    }
    if (v2_2) {
      if (auto i = ino.name_index_v2_2(); i >= num_names && i > 0) {
        DWARFS_THROWF(runtime_error, "name_index_v2_2 out of range: {} >= {}",
                      i, num_names);
      }
    }
  }

  if (auto dep = meta.dir_entries()) {
    if (dep->size() >= std::numeric_limits<uint32_t>::max()) {
      DWARFS_THROWF(runtime_error, "invalid number of dir_entries: {} >= {}",
                    dep->size(), std::numeric_limits<uint32_t>::max());
    }

    if (auto cn = meta.compact_names()) {
      num_names = cn->index().size();
      if (!cn->packed_index()) {
        if (num_names == 0) {
          DWARFS_THROW(runtime_error, "empty compact_names index");
        }
        --num_names;
      }
    }

    if (auto const root_ino = dep->front().inode_num();
        root_ino >= num_directories) {
      DWARFS_THROWF(runtime_error, "root inode number out of range: {} >= {}",
                    root_ino, num_directories);
    }

    for (auto de : *dep) {
      if (auto i = de.name_index(); i >= num_names && i > 0) {
        DWARFS_THROWF(runtime_error, "name_index out of range: {} >= {}", i,
                      num_names);
      }
      if (auto i = de.inode_num(); i >= num_inodes) {
        DWARFS_THROWF(runtime_error, "inode_num out of range: {} >= {}", i,
                      num_inodes);
      }
    }
  } else {
    if (meta.entry_table_v2_2().size() >=
        std::numeric_limits<uint32_t>::max()) {
      DWARFS_THROWF(runtime_error, "invalid number of entries: {} >= {}",
                    meta.entry_table_v2_2().size(),
                    std::numeric_limits<uint32_t>::max());
    }

    if (auto iv = meta.inodes().at(0);
        iv.inode_v2_2() >= meta.directories().size()) {
      DWARFS_THROWF(runtime_error, "root inode number out of range: {} >= {}",
                    iv.inode_v2_2(), meta.directories().size());
    }

    for (auto ent : meta.entry_table_v2_2()) {
      if (ent >= num_inodes) {
        DWARFS_THROWF(runtime_error,
                      "entry_table_v2_2 value out of range: {} >= {}", ent,
                      num_inodes);
      }
    }
  }
}

void check_packed_tables(logger& lgr, global_metadata::Meta const& meta) {
  LOG_PROXY(debug_logger_policy, lgr);

  auto const num_inodes = meta.inodes().size();

  if (meta.directories().size() > num_inodes + 1) {
    DWARFS_THROWF(runtime_error, "invalid number of directories: {} > {}",
                  meta.directories().size(), num_inodes + 1);
  }

  // strictly, the chunk table can only one entry per regular file,
  // plus the sentinel entry at the end
  if (meta.chunk_table().size() > num_inodes) {
    DWARFS_THROWF(runtime_error,
                  "invalid number of chunk_table entries: {} > {}",
                  meta.chunk_table().size(), num_inodes);
  }

  if (auto opt = meta.options(); opt and opt->packed_directories()) {
    if (std::ranges::any_of(meta.directories(),
                            [](auto i) { return i.parent_entry() != 0; })) {
      DWARFS_THROW(runtime_error, "parent_entry set in packed directory");
    }
    if (std::ranges::any_of(meta.directories(),
                            [](auto i) { return i.self_entry() != 0; })) {
      DWARFS_THROW(runtime_error, "self_entry set in packed directory");
    }
    if (auto expected =
            std::accumulate(meta.directories().begin(),
                            meta.directories().end(), static_cast<size_t>(0),
                            [](auto n, auto d) { return n + d.first_entry(); });
        expected != meta.dir_entries()->size()) {
      DWARFS_THROWF(runtime_error,
                    "first_entry inconsistency in packed directories: {} != {}",
                    expected, meta.dir_entries()->size());
    }
  } else {
    bool const has_dir_entries = meta.dir_entries().has_value();

    // In v2.2 metadata, `first_entry` indexes into what is now the `inodes`
    // table (it was called `entries` back then), so the inode count is the
    // exact bound. In v2.3+, it indexes into `dir_entries`.
    size_t const num_entries =
        has_dir_entries ? meta.dir_entries()->size() : meta.inodes().size();

    // In v2.2 metadata, `parent_entry` is really the parent *inode* number
    // (the field was called `parent_inode`), which is resolved through
    // `entry_table_v2_2` by global_metadata::parent_dir_entry(). That table
    // has one element per inode, which can be fewer than the number of
    // entries when hardlinks are present, so it needs its own bound.
    size_t const num_parents = has_dir_entries ? meta.dir_entries()->size()
                                               : meta.entry_table_v2_2().size();

    if (!std::ranges::is_sorted(meta.directories(), [](auto a, auto b) {
          return a.first_entry() < b.first_entry();
        })) {
      DWARFS_THROW(runtime_error, "first_entry values not sorted");
    }

    auto const num_dirs = meta.directories().size();
    auto const has_self = dir_has_self_entry(meta);

    for (size_t i = 0; i < num_dirs; ++i) {
      bool const is_last = i == num_dirs - 1;
      auto const d = meta.directories()[i];
      auto const f = d.first_entry();
      auto const p = d.parent_entry();
      auto const s = d.self_entry();

      if (f > num_entries) {
        DWARFS_THROWF(runtime_error, "[{}] first_entry out of range: {} > {}",
                      i, f, num_entries);
      }

      if (s > num_entries) {
        DWARFS_THROWF(runtime_error, "[{}] self_entry out of range: {} > {}", i,
                      s, num_entries);
      }

      if (p >= num_parents) {
        DWARFS_THROWF(runtime_error, "[{}] parent_entry out of range: {} >= {}",
                      i, p, num_parents);
      }

      // Only meaningful for v2.3+, where both are dir_entries indices; in
      // v2.2, `first_entry` is an entry index and `parent_entry` an inode
      // number, so comparing them is meaningless.
      if (has_dir_entries && f == p) {
        DWARFS_THROWF(runtime_error, "[{}] first_entry == parent_entry", i);
      }

      if (i == 0 || is_last) {
        auto const what = i == 0 ? "root" : "sentinel";
        if (p != 0) {
          DWARFS_THROWF(runtime_error,
                        "[{}] parent_entry {} != 0 for {} directory", i, p,
                        what);
        }
        if (has_self && s != 0) {
          if (is_last) {
            LOG_WARN << "self_entry for sentinel directory should be 0, but is "
                     << s
                     << ", this is harmless and can be fixed by rebuilding the "
                        "metadata";
          } else {
            DWARFS_THROWF(runtime_error,
                          "[{}] self_entry {} != 0 for {} directory", i, s,
                          what);
          }
        }
      } else if (has_self) {
        if (f == s) {
          DWARFS_THROWF(runtime_error, "[{}] first_entry == self_entry", i);
        }

        if (s == p) {
          DWARFS_THROWF(runtime_error, "[{}] self_entry == parent_entry", i);
        }
      }
    }

    // The sentinel directory terminates the last real directory, so its
    // first_entry must cover all directory entries; otherwise there would
    // be unreachable entries at the end of the table, and the entry count
    // of the last directory would be wrong. For packed directories, this
    // is implied by the first_entry sum check above.
    if (auto const last = meta.directories().back().first_entry();
        std::cmp_not_equal(last, num_entries)) {
      DWARFS_THROWF(runtime_error, "sentinel first_entry mismatch: {} != {}",
                    last, num_entries);
    }
  }

  if (auto opt = meta.options(); opt and opt->packed_chunk_table()) {
    if (auto expected =
            std::accumulate(meta.chunk_table().begin(),
                            meta.chunk_table().end(), static_cast<size_t>(0));
        expected != meta.chunks().size()) {
      DWARFS_THROWF(runtime_error, "packed chunk_table inconsistency: {} != {}",
                    expected, meta.chunks().size());
    }
  } else {
    if (!std::ranges::is_sorted(meta.chunk_table())) {
      DWARFS_THROW(runtime_error, "chunk_table values not sorted");
    }
    if (meta.chunk_table().back() != meta.chunks().size()) {
      DWARFS_THROWF(runtime_error, "chunk_table end value mismatch: {} != {}",
                    meta.chunk_table().back(), meta.chunks().size());
    }
  }
}

void check_compact_strings(
    ::apache::thrift::frozen::View<thrift::metadata::string_table> v,
    size_t expected_num, size_t max_item_len, std::string const& what) {
  size_t index_size = v.index().size();

  if (!v.packed_index() && index_size > 0) {
    --index_size;
  }

  if (index_size != expected_num) {
    DWARFS_THROWF(runtime_error, "unexpected number of compact {0}: {1} != {2}",
                  what, index_size, expected_num);
  }

  size_t expected_data_size = 0;
  size_t longest_item_len = 0;
  if (!v.index().empty()) {
    if (v.packed_index()) {
      expected_data_size =
          std::accumulate(v.index().begin(), v.index().end(), size_t{0});
      longest_item_len = *std::max_element(v.index().begin(), v.index().end());
    } else {
      auto idx = v.index();
      if (idx.front() != 0) {
        DWARFS_THROWF(runtime_error, "invalid first compact {0} index: {1}",
                      what, idx.front());
      }
      if (!std::ranges::is_sorted(idx)) {
        DWARFS_THROWF(runtime_error, "compact {0} index not sorted", what);
      }
      expected_data_size = idx.back();
      // waiting for std::ranges::views::adjacent_transform...
      for (size_t i = 1; i < idx.size(); ++i) {
        longest_item_len =
            std::max<size_t>(longest_item_len, idx[i] - idx[i - 1]);
      }
    }
  }

  if (v.buffer().size() != expected_data_size) {
    DWARFS_THROWF(runtime_error,
                  "data size mismatch for compact {0}: {1} != {2}", what,
                  v.buffer().size(), expected_data_size);
  }

  if (longest_item_len > max_item_len) {
    DWARFS_THROWF(runtime_error,
                  "invalid item length in compact {0}: {1} > {2}", what,
                  longest_item_len, max_item_len);
  }

  if (auto dict = v.symtab()) {
    if (dict->empty()) {
      DWARFS_THROWF(runtime_error, "empty dictionary for compact {0}", what);
    }

    if (!fsst_decoder::is_valid_dictionary(*dict)) {
      DWARFS_THROWF(runtime_error, "invalid dictionary for compact {0}", what);
    }

    auto check_compressed_string = [&](std::string_view sv) {
      if (sv.empty()) {
        DWARFS_THROW(runtime_error, "empty compressed string");
      }
      if (!fsst_decoder::is_valid_compressed_string(sv)) {
        DWARFS_THROW(runtime_error, "invalid compressed string");
      }
    };

    if (v.packed_index()) {
      size_t start = 0;

      for (size_t const len : v.index()) {
        std::string_view sv(v.buffer().data() + start, len);
        check_compressed_string(sv);
        start += len;
      }
    } else {
      for (size_t i = 1; i < v.index().size(); ++i) {
        size_t const start = v.index()[i - 1];
        size_t const len = v.index()[i] - start;
        std::string_view sv(v.buffer().data() + start, len);
        check_compressed_string(sv);
      }
    }
  }
}

void check_plain_strings(
    ::apache::thrift::frozen::View<std::vector<std::string>> v,
    size_t expected_num, size_t max_item_len, bool accept_empty,
    std::string const& what) {
  if (v.size() != expected_num) {
    DWARFS_THROWF(runtime_error, "unexpected number of {0}: {1} != {2}", what,
                  v.size(), expected_num);
  }

  for (auto s : v) {
    if (s.size() > max_item_len) {
      DWARFS_THROWF(runtime_error, "invalid item length in {0}: {1} > {2}",
                    what, s.size(), max_item_len);
    }
    if (!accept_empty && s.empty()) {
      DWARFS_THROWF(runtime_error, "empty item in {0} is not allowed", what);
    }
  }
}

void check_string_tables(global_metadata::Meta const& meta) {
  size_t expected_num_names = 0;
  if (auto dep = meta.dir_entries()) {
    if (dep->size() > 1) {
      expected_num_names =
          std::max_element(dep->begin(), dep->end(),
                           [](auto const& a, auto const& b) {
                             return a.name_index() < b.name_index();
                           })
              ->name_index() +
          1;
    }
  } else {
    if (meta.inodes().size() > 1) {
      expected_num_names =
          std::max_element(meta.inodes().begin(), meta.inodes().end(),
                           [](auto const& a, auto const& b) {
                             return a.name_index_v2_2() < b.name_index_v2_2();
                           })
              ->name_index_v2_2() +
          1;
    }
  }

  // max name length is usually 255, but fsst compression, in the worst
  // case, will use 2 bytes per input byte...
  constexpr size_t max_name_len = 512;
  constexpr size_t max_symlink_len = 4096;

  if (auto cn = meta.compact_names()) {
    if (!meta.names().empty()) {
      DWARFS_THROW(runtime_error,
                   "both compact and plain names tables populated");
    }
    check_compact_strings(*cn, expected_num_names, max_name_len, "names");
  } else {
    check_plain_strings(meta.names(), expected_num_names, max_name_len, true,
                        "names");
  }

  size_t num_symlink_strings = 0;
  if (!meta.symlink_table().empty()) {
    num_symlink_strings = *std::max_element(meta.symlink_table().begin(),
                                            meta.symlink_table().end()) +
                          1;
  }

  if (auto cs = meta.compact_symlinks()) {
    if (!meta.symlinks().empty()) {
      DWARFS_THROW(runtime_error,
                   "both compact and plain symlinks tables populated");
    }
    check_compact_strings(*cs, num_symlink_strings, max_symlink_len,
                          "symlink strings");
  } else {
    check_plain_strings(meta.symlinks(), num_symlink_strings, max_symlink_len,
                        false, "symlink strings");
  }
}

void check_chunks(
    global_metadata::Meta const& meta, feature_set const& features,
    std::span<std::optional<std::size_t> const> uncompressed_block_size) {
  auto block_size = meta.block_size();
  bool const has_sparse = features.has(feature::sparsefiles);
  bool const has_new_hole_marker = features.has(feature::sparsefiles_new_lhm);
  auto const hole_ix = meta.hole_block_index();

  for (size_t i = 0; i < uncompressed_block_size.size(); ++i) {
    auto const& bs = uncompressed_block_size[i];
    if (bs.has_value() && *bs > block_size) {
      DWARFS_THROWF(runtime_error,
                    "invalid uncompressed block size for block {}: {} > {}", i,
                    *bs, block_size);
    }
  }

  if (has_new_hole_marker && !has_sparse) {
    DWARFS_THROW(runtime_error,
                 "sparsefiles_new_lhm feature implies sparsefiles feature");
  }

  if (hole_ix.has_value() && !has_sparse) {
    DWARFS_THROW(runtime_error,
                 "hole_block_index set but sparsefiles feature missing");
  }

  if (!hole_ix.has_value() && has_sparse) {
    DWARFS_THROW(runtime_error,
                 "sparsefiles feature set but hole_block_index missing");
  }

  // The hole block is virtual; it must not alias a real block, or data
  // chunks in that block would silently be interpreted as holes.
  if (hole_ix.has_value() &&
      std::cmp_less(*hole_ix, uncompressed_block_size.size())) {
    DWARFS_THROWF(runtime_error,
                  "hole_block_index {} references a real block (block "
                  "count is {})",
                  *hole_ix, uncompressed_block_size.size());
  }

  if (!std::has_single_bit(block_size)) {
    DWARFS_THROWF(runtime_error, "invalid block size: {}", block_size);
  }

  auto const large_hole_sizes = meta.large_hole_size();
  sparse_chunk_codec const codec{
      block_size, hole_ix.toStdOptional(), features,
      large_hole_sizes ? large_hole_size_view::by_value(*large_hole_sizes)
                       : large_hole_size_view{}};

  // chunks().size() is already covered by check_packed_tables()

  for (auto c : meta.chunks()) {
    auto const b = c.block();
    auto const o = c.offset();
    auto const s = c.size();

    if (auto const chunk = codec.classify(b, o, s)) {
      if (chunk->size() == 0) {
        DWARFS_THROWF(runtime_error,
                      "chunk size is zero: block={} offset={} size={}", b, o,
                      s);
      }

      if (chunk->is_data()) {
        if (chunk->block() >= uncompressed_block_size.size()) {
          DWARFS_THROWF(runtime_error,
                        "chunk block index {} out of range (raw "
                        "chunk: block={}, offset={}, size={})",
                        chunk->block(), b, o, s);
        }

        if (auto bs = uncompressed_block_size[chunk->block()]) {
          if (std::cmp_greater(chunk->offset() + chunk->size(), *bs)) {
            DWARFS_THROWF(runtime_error,
                          "chunk end outside of uncompressed block: {} + {} "
                          "> {} (raw chunk: block={}, offset={}, size={})",
                          chunk->offset(), chunk->size(), *bs, b, o, s);
          }
        }
      }
    } else {
      switch (chunk.error()) {
      case sparse_chunk_codec::error::data_offset_out_of_range:
        DWARFS_THROWF(runtime_error, "chunk offset out of range: {} >= {}", o,
                      block_size);
        break;
      case sparse_chunk_codec::error::data_size_out_of_range:
        if (s > block_size) {
          DWARFS_THROWF(runtime_error, "chunk size out of range: {} > {}", s,
                        block_size);
        }
        DWARFS_THROWF(runtime_error, "chunk end outside of block: {} + {} > {}",
                      o, s, block_size);
        break;
      case sparse_chunk_codec::error::hole_remainder_out_of_range:
        DWARFS_THROWF(runtime_error,
                      "hole chunk size remainder exceeds block size: {} >= {}",
                      o, block_size);
        break;
      case sparse_chunk_codec::error::large_hole_list_missing:
        DWARFS_THROW(runtime_error,
                     "large hole chunk but no large_hole_size set");
        break;
      case sparse_chunk_codec::error::large_hole_index_out_of_range:
        DWARFS_THROWF(runtime_error,
                      "large hole chunk size index out of range: {} >= {}", s,
                      large_hole_sizes->size());
        break;
      case sparse_chunk_codec::error::large_hole_size_out_of_range:
        DWARFS_THROWF(runtime_error,
                      "large hole chunk size out of range: {} > {}",
                      (*large_hole_sizes)[s], kChunkBitsSizeMask);
        break;
      }

      // NB: deliberately no `default:` label above, so that -Wswitch flags
      //     any newly added error enumerator at compile time.
      DWARFS_PANIC(fmt::format("unexpected sparse_chunk_codec error: {}",
                               std::to_underlying(chunk.error())));
    }
  }
}

void check_categories(global_metadata::Meta const& meta) {
  auto categories = meta.block_categories();
  auto catnames = meta.category_names();

  if (categories.has_value() != catnames.has_value()) {
    DWARFS_THROW(
        runtime_error,
        "categories and category_names must be both present or both absent");
  }

  if (categories) {
    if (categories->empty()) {
      DWARFS_THROW(runtime_error, "categories table is present but empty");
    }

    for (auto cat : *categories) {
      if (cat >= catnames->size()) {
        DWARFS_THROWF(runtime_error, "category index out of range: {} >= {}",
                      cat, catnames->size());
      }
    }
  }

  auto cat_meta_json = meta.category_metadata_json();
  auto cat_meta_index = meta.block_category_metadata();

  if (cat_meta_json.has_value() != cat_meta_index.has_value()) {
    DWARFS_THROW(
        runtime_error,
        "category_metadata_json and block_category_metadata must be both "
        "present or both absent");
  }

  if (cat_meta_json) {
    auto const num_meta = cat_meta_json->size();

    for (auto const& ent : *cat_meta_index) {
      if (auto const index = ent.second(); index >= num_meta) {
        DWARFS_THROWF(runtime_error,
                      "category metadata index out of range: {} >= {}", index,
                      num_meta);
      }
    }

    for (auto const& ent : *cat_meta_json) {
      if (!nlohmann::json::accept(ent)) {
        DWARFS_THROW(runtime_error,
                     "invalid category metadata JSON: " + std::string{ent});
      }
    }
  }
}

std::array<size_t, 6> check_partitioning(global_metadata::Meta const& meta) {
  std::array<size_t, 6> offsets;

  for (int r = 0; std::cmp_less(r, offsets.size()); ++r) {
    if (auto dep = meta.dir_entries()) {
      auto pred = [r, modes = meta.modes()](auto ino) {
        return mode_rank(modes[ino.mode_index()]) < r;
      };
      auto inodes = meta.inodes();

      if (!std::ranges::is_partitioned(inodes, pred)) {
        DWARFS_THROW(runtime_error, "inode table is not partitioned");
      }

      offsets[r] = std::distance(inodes.begin(),
                                 std::ranges::partition_point(inodes, pred));
    } else {
      auto pred = [r, modes = meta.modes(), inodes = meta.inodes()](auto ent) {
        return mode_rank(modes[inodes[ent].mode_index()]) < r;
      };
      auto entries = meta.entry_table_v2_2();

      if (!std::ranges::is_partitioned(entries, pred)) {
        DWARFS_THROW(runtime_error, "entry_table_v2_2 is not partitioned");
      }

      offsets[r] = std::distance(entries.begin(),
                                 std::ranges::partition_point(entries, pred));
    }
  }

  return offsets;
}

void check_options(auto const& opts) {
  if (auto const val = opts.time_resolution_sec()) {
    if (*val <= 0) {
      DWARFS_THROWF(runtime_error, "time_resolution_sec out of range: {}",
                    *val);
    }
  }

  if (auto const val = opts.subsecond_resolution_nsec_multiplier()) {
    if (*val <= 0 || *val >= 1'000'000'000) {
      DWARFS_THROWF(runtime_error,
                    "subsecond_resolution_nsec_multiplier out of range: {}",
                    *val);
    }
  }
}

void check_history(auto const& history) {
  for (auto const& ent : history) {
    if (auto opts = ent.options()) {
      check_options(*opts);
    }
  }
}

std::size_t get_device_count(global_metadata::Meta const& meta) {
  if (meta.devices() && meta.devices_v1()) {
    DWARFS_THROW(runtime_error,
                 "devices_v1 and devices cannot be present at the same time");
  }

  if (meta.devices_v1() && meta.source_system()) {
    DWARFS_THROW(
        runtime_error,
        "devices_v1 and source_system cannot be present at the same time");
  }

  if (meta.devices()) {
    return meta.devices()->size();
  }

  if (meta.devices_v1()) {
    return meta.devices_v1()->size();
  }

  return 0;
}

global_metadata::Meta const& check_metadata(
    logger& lgr, global_metadata::Meta const& meta,
    std::span<std::optional<std::size_t> const> uncompressed_block_size) {
  LOG_PROXY(debug_logger_policy, lgr);

  auto ti = LOG_TIMED_DEBUG;

  ti << "check metadata consistency";

  feature_set features;
  if (auto const feat = meta.features()) {
    features.set(feat->thaw());
  }

  check_empty_tables(meta);
  check_index_range(meta);
  check_packed_tables(lgr, meta);
  check_string_tables(meta);
  check_chunks(meta, features, uncompressed_block_size);
  check_categories(meta);
  auto offsets = check_partitioning(meta);

  auto num_dir = meta.directories().size() - 1;
  auto num_lnk = meta.symlink_table().size();
  auto num_reg_unique = meta.chunk_table().size() - 1;
  size_t num_reg_shared = 0;

  auto opts = meta.options();

  if (opts) {
    check_options(*opts);
  } else {
    if (meta.shared_files_table()) {
      DWARFS_THROW(runtime_error,
                   "shared_files_table present but options missing");
    }

    if (meta.dir_entries()) {
      DWARFS_THROW(runtime_error, "dir_entries present but options missing");
    }

    if (meta.timestamp_base_subsec()) {
      DWARFS_THROW(runtime_error,
                   "timestamp_base_subsec present but options missing");
    }
  }

  if (meta.timestamp_base_subsec()) {
    // ensure the timestamp itself is valid
    get_timestamp_base_nsec(meta);

    auto const& layout = meta.inodes().itemLayout();

    if (layout.mtime_subsec_layout().bits != 0 ||
        layout.atime_subsec_layout().bits != 0 ||
        layout.ctime_subsec_layout().bits != 0 ||
        layout.btime_subsec_layout().bits != 0) {
      DWARFS_THROW(
          runtime_error,
          "allocated inode subsecond field with timestamp_base_subsec");
    }
  }

  if (auto history = meta.metadata_version_history()) {
    check_history(*history);
  }

  if (auto sfp = meta.shared_files_table()) {
    if (opts->packed_shared_files_table()) {
      num_reg_shared =
          std::accumulate(sfp->begin(), sfp->end(), 2 * sfp->size());
      if (std::cmp_greater(sfp->size(), num_reg_unique)) {
        DWARFS_THROW(runtime_error,
                     "too many shared files in packed shared_files_table");
      }
      num_reg_unique -= sfp->size();
    } else {
      if (!std::ranges::is_sorted(*sfp)) {
        DWARFS_THROW(runtime_error,
                     "unpacked shared_files_table is not sorted");
      }
      num_reg_shared = sfp->size();
      if (!sfp->empty()) {
        if (std::cmp_greater(sfp->back() + 1, num_reg_unique)) {
          DWARFS_THROW(runtime_error,
                       "too many shared files in shared_files_table");
        }
        num_reg_unique -= sfp->back() + 1;
      }
    }
  }

  // check_partitioning() only determines partition points for the known
  // inode ranks; make sure no entry has a rank beyond the last one.
  auto const num_partitioned = meta.dir_entries()
                                   ? meta.inodes().size()
                                   : meta.entry_table_v2_2().size();

  if (offsets.back() != num_partitioned) {
    DWARFS_THROWF(runtime_error, "unexpected inode rank in table: {} != {}",
                  offsets.back(), num_partitioned);
  }

  if (num_dir != offsets[1]) {
    DWARFS_THROWF(runtime_error, "wrong number of directories: {} != {}",
                  num_dir, offsets[1]);
  }

  if (num_lnk != offsets[2] - offsets[1]) {
    DWARFS_THROWF(runtime_error, "wrong number of links: {} != {}", num_lnk,
                  offsets[2] - offsets[1]);
  }

  if (num_reg_unique + num_reg_shared != offsets[3] - offsets[2]) {
    DWARFS_THROWF(runtime_error, "wrong number of files: {} + {} != {}",
                  num_reg_unique, num_reg_shared, offsets[3] - offsets[2]);
  }

  size_t const num_dev = get_device_count(meta);

  if (num_dev != offsets[4] - offsets[3]) {
    DWARFS_THROWF(runtime_error, "wrong number of devices: {} != {}", num_dev,
                  offsets[4] - offsets[3]);
  }

  if (!meta.dir_entries()) {
    for (auto ino : meta.inodes()) {
      auto mode = meta.modes()[ino.mode_index()];
      auto i = ino.inode_v2_2();
      int base = mode_rank(mode);

      if (i < offsets[base] || (i >= offsets[base + 1] && i > offsets[base])) {
        DWARFS_THROW(runtime_error, "inode_v2_2 out of range");
      }
    }
  }

  return meta; // NOLINT(bugprone-return-const-ref-from-parameter)
}

template <typename T>
T const& unbundled(frozen::Bundled<T> const& bundle) {
  return bundle;
}

} // namespace

uint32_t
get_timestamp_base_nsec(frozen::View<thrift::metadata::metadata> meta) {
  auto const subsec = meta.timestamp_base_subsec();

  if (!subsec) {
    return 0;
  }

  auto const opts = meta.options();
  auto const multiplier =
      opts ? opts->subsecond_resolution_nsec_multiplier().value_or(0) : 0;
  constexpr uint32_t kNsecPerSec{1'000'000'000};

  if (!opts || opts->time_resolution_sec().value_or(1) != 1 ||
      multiplier == 0 || multiplier >= kNsecPerSec ||
      kNsecPerSec % multiplier != 0) {
    DWARFS_THROW(runtime_error,
                 "timestamp_base_subsec requires a valid subsecond resolution");
  }

  if (*subsec >= kNsecPerSec / multiplier) {
    DWARFS_THROW(runtime_error, "timestamp_base_subsec out of range");
  }

  return static_cast<uint32_t>(*subsec * multiplier);
}

global_metadata::global_metadata(logger& lgr, Meta const& meta)
    : meta_{meta}
    , bundled_directories_{unpack_directories(lgr, meta_)}
    , directories_{bundled_directories_ ? unbundled(*bundled_directories_)
                                        : meta_.directories()}
    , names_{meta_.compact_names()
                 ? string_table(lgr, "names", *meta_.compact_names())
                 : string_table(meta_.names())} {}

void global_metadata::check_consistency(
    logger& lgr, Meta const& meta,
    std::span<std::optional<std::size_t> const> uncompressed_block_size) {
  check_metadata(lgr, meta, uncompressed_block_size);
}

void global_metadata::check_consistency(
    logger& lgr,
    std::span<std::optional<std::size_t> const> uncompressed_block_size) const {
  check_consistency(lgr, meta_, uncompressed_block_size);
}

uint32_t global_metadata::first_dir_entry(uint32_t ino) const {
  return directories_.at(ino).first_entry();
}

uint32_t global_metadata::first_non_empty_dir_entry(uint32_t ino) const {

  // This implements a workaround for the bug described in github issue #370.
  //
  // Building a file system image with --input-list using an input where
  // directories had a trailing slash (e.g. "dir/") caused those directories
  // to each contain a directory entry with an empty name. Since the entries
  // are always sorted, the empty entry — if any — is always going to be the
  // first one. If we detect such an entry, we simply skip it.

  auto entry = first_dir_entry(ino);

  // --input-list was added in v0.7.0, and dir_entries was added in v0.5.0,
  // so we don't need to handle the case where dir_entries is not present.

  if (auto const de = meta_.dir_entries()) {

    // Make sure we don't consider empty directories. If entry == last, we're
    // essentially pointing to the first entry of the next directory.

    auto const last = first_dir_entry(ino + 1);

    if (entry < last) {
      DWARFS_CHECKF(entry < de->size(), "entry index out of range: {} >= {}",
                    entry, de->size());

      auto const dev = (*de)[entry];

      if (auto const name_index = dev.name_index(); name_index == 0)
          [[unlikely]] {
        auto const name = names()[name_index];

        if (name.empty()) {
          ++entry;
        }
      }
    }
  }

  return entry;
}

uint32_t global_metadata::parent_dir_entry(uint32_t ino) const {
  auto const ent = directories_[ino].parent_entry();

  if (meta_.entry_table_v2_2().empty()) {
    return ent;
  }

  return meta_.entry_table_v2_2()[ent];
}

uint32_t global_metadata::self_dir_entry(uint32_t ino) const {
  if (meta_.entry_table_v2_2().empty()) {
    return directories_[ino].self_entry();
  }

  return meta_.entry_table_v2_2()[ino];
}

auto global_metadata::bundled_directories() const
    -> std::optional<directories_view> {
  if (bundled_directories_) {
    return directories_;
  }
  return std::nullopt;
}

auto inode_view_impl::mode() const -> mode_type {
  assert(mode_index() < meta_->modes().size());
  return meta_->modes()[mode_index()];
}

auto inode_view_impl::mode_string() const -> std::string {
  return file_stat::mode_string(mode());
}

auto inode_view_impl::perm_string() const -> std::string {
  return file_stat::perm_string(mode());
}

auto inode_view_impl::getuid() const -> uid_type {
  auto uids = meta_->uids();
  auto ix = owner_index();
  if (!uids.empty()) {
    assert(ix < uids.size());
    return uids[ix];
  }
  // Releases up to and including 0.7.x, when using --set-owner, would store
  // the uid in the owner_index field and leave the uids table empty.
  return ix;
}

auto inode_view_impl::getgid() const -> gid_type {
  auto gids = meta_->gids();
  auto ix = group_index();
  if (!gids.empty()) {
    assert(ix < gids.size());
    return gids[ix];
  }
  // Releases up to and including 0.7.x, when using --set-group, would store
  // the gid in the group_index field and leave the gids table empty.
  return ix;
}

// TODO: pretty certain some of this stuff can be simplified

std::string dir_entry_view_impl::name() const {
  switch (g_.get_data()) {
  case entry_name_type::other:
    break;
  case entry_name_type::self:
    return ".";
  case entry_name_type::parent:
    return "..";
  }

  if (is_root()) {
    return {};
  }

  return v_ |
         match{
             [this](DirEntryView const& dev) {
               return g_->names()[dev.name_index()];
             },
             [this](InodeView const& iv) {
               return std::string(g_->meta().names()[iv.name_index_v2_2()]);
             },
         };
}

template <template <typename...> class Ctor>
auto dir_entry_view_impl::make_inode() const {
  return v_ |
         match{
             [this](DirEntryView const& dev) {
               return Ctor<inode_view_impl>()(
                   g_->meta().inodes()[dev.inode_num()], dev.inode_num(),
                   g_->meta());
             },
             [this](InodeView const& iv) {
               return Ctor<inode_view_impl>()(iv, iv.inode_v2_2(), g_->meta());
             },
         };
}

std::shared_ptr<inode_view_impl> dir_entry_view_impl::inode_shared() const {
  return make_inode<shared_ptr_ctor>();
}

inode_view_impl dir_entry_view_impl::inode() const {
  return make_inode<stack_ctor>();
}

bool dir_entry_view_impl::is_root() const {
  return v_ | match{
                  [](DirEntryView const& dev) { return dev.inode_num() == 0; },
                  [](InodeView const& iv) { return iv.inode_v2_2() == 0; },
              };
}

/**
 * We need a parent index if the dir_entry_view_impl is for a file. For
 * directories, the parent can be determined via the directory's
 * inode, but for files, this isn't possible.
 */

template <template <typename...> class Ctor>
auto dir_entry_view_impl::make_dir_entry_view(uint32_t self_index,
                                              uint32_t parent_index,
                                              global_metadata const& g,
                                              entry_name_type name_type) {
  auto& meta = g.meta();

  if (auto de = meta.dir_entries()) {
    DWARFS_CHECKF(self_index < de->size(),
                  "self_index out of range: {0} >= {1}", self_index,
                  de->size());
    DWARFS_CHECKF(parent_index < de->size(),
                  "parent_index out of range: {0} >= {1}", parent_index,
                  de->size());

    auto dev = (*de)[self_index];

    return Ctor<dir_entry_view_impl>()(dev, self_index, parent_index, g,
                                       name_type);
  }

  DWARFS_CHECKF(self_index < meta.inodes().size(),
                "self_index out of range: {0} >= {1}", self_index,
                meta.inodes().size());
  DWARFS_CHECKF(parent_index < meta.inodes().size(),
                "parent_index out of range: {0} >= {1}", parent_index,
                meta.inodes().size());

  auto iv = meta.inodes()[self_index];

  return Ctor<dir_entry_view_impl>()(iv, self_index, parent_index, g,
                                     name_type);
}

template <template <typename...> class Ctor>
auto dir_entry_view_impl::make_dir_entry_view(uint32_t self_index,
                                              global_metadata const& g,
                                              entry_name_type name_type) {
  auto& meta = g.meta();

  if (auto de = meta.dir_entries()) {
    DWARFS_CHECKF(self_index < de->size(),
                  "self_index out of range: {0} >= {1}", self_index,
                  de->size());
    auto dev = (*de)[self_index];
    DWARFS_CHECKF(dev.inode_num() < meta.directories().size(),
                  "inode_num out of range: {0} >= {1}", dev.inode_num(),
                  meta.directories().size());
    return Ctor<dir_entry_view_impl>()(
        dev, self_index, g.parent_dir_entry(dev.inode_num()), g, name_type);
  }

  DWARFS_CHECKF(self_index < meta.inodes().size(),
                "self_index out of range: {0} >= {1}", self_index,
                meta.inodes().size());
  auto iv = meta.inodes()[self_index];

  DWARFS_CHECKF(iv.inode_v2_2() < meta.directories().size(),
                "inode_v2_2 out of range: {0} >= {1}", iv.inode_v2_2(),
                meta.directories().size());
  return Ctor<dir_entry_view_impl>()(
      iv, self_index,
      meta.entry_table_v2_2()[meta.directories()[iv.inode_v2_2()]
                                  .parent_entry()],
      g, name_type);
}

std::shared_ptr<dir_entry_view_impl>
dir_entry_view_impl::from_dir_entry_index_shared(uint32_t self_index,
                                                 uint32_t parent_index,
                                                 global_metadata const& g,
                                                 entry_name_type name_type) {
  return make_dir_entry_view<shared_ptr_ctor>(self_index, parent_index, g,
                                              name_type);
}

std::shared_ptr<dir_entry_view_impl>
dir_entry_view_impl::from_dir_entry_index_shared(uint32_t self_index,
                                                 global_metadata const& g,
                                                 entry_name_type name_type) {
  return make_dir_entry_view<shared_ptr_ctor>(self_index, g, name_type);
}

dir_entry_view_impl
dir_entry_view_impl::from_dir_entry_index(uint32_t self_index,
                                          uint32_t parent_index,
                                          global_metadata const& g,
                                          entry_name_type name_type) {
  return make_dir_entry_view<stack_ctor>(self_index, parent_index, g,
                                         name_type);
}

dir_entry_view_impl
dir_entry_view_impl::from_dir_entry_index(uint32_t self_index,
                                          global_metadata const& g,
                                          entry_name_type name_type) {
  return make_dir_entry_view<stack_ctor>(self_index, g, name_type);
}

std::shared_ptr<dir_entry_view_impl> dir_entry_view_impl::parent() const {
  if (is_root()) {
    return nullptr;
  }

  return from_dir_entry_index_shared(parent_index_, *g_);
}

std::string
dir_entry_view_impl::name(uint32_t index, global_metadata const& g) {
  if (auto de = g.meta().dir_entries()) {
    DWARFS_CHECK(index < de->size(), "index out of range");
    auto dev = (*de)[index];
    return g.names()[dev.name_index()];
  }

  DWARFS_CHECK(index < g.meta().inodes().size(), "index out of range");
  auto iv = g.meta().inodes()[index];
  return std::string(g.meta().names()[iv.name_index_v2_2()]);
}

std::string dir_entry_view_impl::path() const {
  // paths in metadata are guaranteed to be valid UTF-8
  return u8string_to_string(fs_path().u8string());
}

std::string dir_entry_view_impl::unix_path() const {
  std::string p;
  append_to(p);
  return p;
}

std::wstring dir_entry_view_impl::wpath() const { return fs_path().wstring(); }

std::filesystem::path dir_entry_view_impl::fs_path() const {
  std::filesystem::path p;
  append_to(p);
  return p;
}

void dir_entry_view_impl::append_to(std::filesystem::path& p) const {
  if (!is_root()) {
    auto ev = from_dir_entry_index(parent_index_, *g_);
    if (!ev.is_root()) {
      ev.append_to(p);
    }
    p /= string_to_u8string(name());
  }
}

void dir_entry_view_impl::append_to(std::string& p) const {
  if (!is_root()) {
    auto ev = from_dir_entry_index(parent_index_, *g_);
    if (!ev.is_root()) {
      ev.append_to(p);
      p += '/';
    }
    p += name();
  }
}

data_order_dir_entry_range::data_order_dir_entry_range(
    ordered_entries_type&& entries, global_metadata const& g)
    : entries_{std::move(entries)}
    , g_{g}
    , dir_count_{static_cast<size_t>(g.meta().directories().size() - 1)} {}

dir_entry_view data_order_dir_entry_range::at(size_t index) const {
  auto const& [self_index, parent_index] = entries_.at(index);
  return dir_entry_view{dir_entry_view_impl::from_dir_entry_index_shared(
      self_index, parent_index, g_)};
}

void data_order_dir_entry_range::filter(
    dir_entry_view_iterable::filter_type const& predicate) try {
  if (dir_count_ > entries_.size()) {
    DWARFS_THROW(runtime_error, "invalid directory prefix in data order");
  }

  if (entries_.empty()) {
    return;
  }

  auto const dir_count =
      static_cast<size_t>(g_.meta().directories().size() - 1);
  std::vector<bool> selected(dir_count, false);

  auto const directory_inode = [&](uint32_t index) {
    auto const ino = dir_entry_view_impl::from_dir_entry_index(index, g_)
                         .inode()
                         .inode_num();

    if (ino >= dir_count) {
      DWARFS_THROW(runtime_error, "invalid directory inode");
    }

    return ino;
  };

  // Compact matching non-directory entries and mark their ancestors.
  size_t end = dir_count_;

  for (size_t i = dir_count_; i < entries_.size(); ++i) {
    if (!predicate(at(i))) {
      continue;
    }

    auto const [self, parent] = entries_[i];
    entries_[end++] = {self, parent};

    // Stop at the first marked directory: its ancestors are marked too.
    auto index = parent;

    for (;;) {
      auto const ino = directory_inode(index);

      if (selected[ino]) {
        break;
      }

      selected[ino] = true;

      if (ino == 0) {
        break;
      }

      index = g_.parent_dir_entry(ino);
    }
  }

  entries_.resize(end);

  // Remove unselected directories without changing their relative order.
  auto const dirs_end = std::remove_if(
      entries_.begin(), entries_.begin() + dir_count_, [&](auto const& entry) {
        return !selected[directory_inode(entry.first)];
      });

  auto const new_dir_count = static_cast<size_t>(dirs_end - entries_.begin());

  entries_.erase(dirs_end, entries_.begin() + dir_count_);

  dir_count_ = new_dir_count;

  if (entries_.size() < entries_.capacity() / 2) {
    entries_.shrink_to_fit();
  }
} catch (...) {
  // Filtering may have partially compacted the range.
  entries_.clear();
  dir_count_ = 0;
  throw;
}

dir_entry_view directories_dir_entry_range::at(size_t index) const {
  if (index < count_) {
    auto const self_index = g_.self_dir_entry(index);
    auto const parent_index = g_.parent_dir_entry(index);
    return dir_entry_view{dir_entry_view_impl::from_dir_entry_index_shared(
        self_index, parent_index, g_)};
  }

  throw std::out_of_range(
      fmt::format("index {} out of range (size={})", index, count_));
}

void directories_dir_entry_range::filter(
    dir_entry_view_iterable::filter_type const&) {
  DWARFS_PANIC("filtering is not supported for directories_dir_entry_range");
}

} // namespace dwarfs::reader::internal
