/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once

#include <atomic>
#include <filesystem>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include <dwarfs/container/string_like_hash.h>
#include <dwarfs/file_access.h>

#include "cue_sheet.h"

namespace dwarfs::writer::cdimage {

bool has_extension(std::filesystem::path const& p, std::string_view ext);

// Absolute names (starting with a path separator or a drive letter, with
// either separator style) are not supported: they refer to where the disc was
// once ripped, not to a file of the archive.
bool is_absolute_name(std::string_view name);

// The file named by a FILE entry of a cue sheet in `cue_dir`. Names are
// relative to `cue_dir`, and either path separator is accepted. There is no
// result for absolute and empty names.
std::optional<std::filesystem::path>
resolve_referenced_path(std::filesystem::path const& cue_dir,
                        std::string_view name);

// The key under which a path is looked up: absolute, without `.` and `..`,
// and in lower case.
std::string make_path_key(std::filesystem::path const& p);

constexpr inline size_t kDefaultMaxCacheBytes{16 << 20};

class cue_index {
 public:
  using warn_function = std::function<void(std::string const&)>;

  cue_index(warn_function warn, std::shared_ptr<file_access const> fa,
            size_t max_cache_bytes = kDefaultMaxCacheBytes);

  // Finds the cue sheet that describes a file. Only the cue sheets in the
  // directory of the file and in each of its parent directories, up to the root
  // of the archive, are considered. Directories are listed, never recursed
  // into, so nothing below the file's own directory chain is visited. Parsed
  // cue sheets are cached. Entries that cannot be used are reported once
  // through `warn`.
  std::optional<cue_file> find(std::filesystem::path const& file,
                               std::filesystem::path const& root) const;

 private:
  struct entry {
    std::string key;
    cue_file file;
  };

  bool try_charge_bytes(size_t num_bytes) const;
  bool is_exhausted() const { return is_exhausted_.load(); }

  std::vector<std::filesystem::path> const&
  get_cue_sheets_in(std::filesystem::path const& dir) const;

  std::vector<entry> const&
  get_entries_of(std::filesystem::path const& sheet,
                 std::filesystem::path const& abs_root) const;

  std::vector<entry> load_entries(std::filesystem::path const& sheet,
                                  std::filesystem::path const& abs_root) const;

  warn_function warn_;

  std::shared_ptr<file_access const> file_access_;

  size_t max_cache_bytes_;
  mutable std::atomic<size_t> cached_bytes_{0};
  mutable std::atomic<bool> is_exhausted_{false};

  mutable std::mutex budget_mutex_; // guards cached_bytes_ and is_exhausted_

  mutable std::mutex cache_mutex_; // guards dirs_ and sheets_
  mutable std::unordered_map<std::string, std::vector<std::filesystem::path>,
                             dwarfs::container::string_like_hash,
                             std::equal_to<>>
      cue_sheets_by_dir_;

  mutable std::unordered_map<std::string, std::vector<entry>,
                             dwarfs::container::string_like_hash,
                             std::equal_to<>>
      entries_by_sheet_;
};

} // namespace dwarfs::writer::cdimage
