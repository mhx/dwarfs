/* SPDX-License-Identifier: GPL-3.0-or-later */

#include "cue_index.h"

#include <algorithm>
#include <cctype>
#include <istream>
#include <iterator>
#include <numeric>
#include <vector>

namespace dwarfs::writer::cdimage {

namespace fs = std::filesystem;

namespace {

constexpr uintmax_t kMaxCueSizeBytes{1 << 20};

std::string to_lower(std::string s) {
  std::ranges::transform(s, s.begin(),
                         [](unsigned char c) { return std::tolower(c); });
  return s;
}

fs::path make_absolute_normal(fs::path const& p) {
  std::error_code ec;
  auto abs = fs::absolute(p, ec);
  return (ec ? p : abs).lexically_normal();
}

bool is_inside(fs::path const& path, fs::path const& root) {
  auto const rel = path.lexically_relative(root);
  return !rel.empty() && rel.begin()->string() != "..";
}

// `dir` and its parents up to and including `root`; empty if `dir` is not
// below `root`
std::vector<fs::path>
make_directory_chain(fs::path const& dir, fs::path const& root) {
  std::vector<fs::path> chain;
  bool outside{false};

  for (auto d = dir; d != root; d = d.parent_path()) {
    if (!is_inside(d, root)) {
      outside = true;
      break;
    }
    chain.push_back(d);
  }

  if (outside) {
    chain.clear();
  } else {
    chain.push_back(root);
  }
  return chain;
}

// cue sheets directly in `dir`; subdirectories are not entered
std::vector<fs::path> list_cue_sheets(fs::path const& dir) {
  std::vector<fs::path> sheets;
  std::error_code ec;

  // symbolic links are not followed, just as the scanner does not follow them
  // This is the one place we deliberately bypass file_access.
  for (fs::directory_iterator
           it{dir, fs::directory_options::skip_permission_denied, ec},
       end;
       !ec && it != end; it.increment(ec)) {
    std::error_code ignored;
    if (has_extension(it->path(), ".cue") &&
        it->symlink_status(ignored).type() == fs::file_type::regular) {
      sheets.push_back(it->path());
    }
  }

  std::ranges::sort(sheets);
  return sheets;
}

std::string read_cue(file_access const& fa, fs::path const& p) {
  std::error_code ec;
  auto input = fa.open_input_binary(p, ec);
  if (ec || !input) {
    throw cue_error("cannot read cue sheet");
  }

  // one byte past the limit, so an oversized file is detected in one read
  auto& is = input->is();
  std::string out(kMaxCueSizeBytes + 1, '\0');
  is.read(out.data(), static_cast<std::streamsize>(out.size()));
  if (is.bad()) {
    throw cue_error("cannot read cue sheet");
  }

  out.resize(static_cast<size_t>(is.gcount()));
  if (out.size() > kMaxCueSizeBytes) {
    throw cue_error("cue sheet too large");
  }
  return out;
}

} // namespace

bool has_extension(fs::path const& p, std::string_view ext) {
  return std::ranges::equal(p.extension().string(), ext, [](char a, char b) {
    return std::tolower(static_cast<unsigned char>(a)) == b;
  });
}

bool is_absolute_name(std::string_view name) {
  return name.starts_with('/') || name.starts_with('\\') ||
         (name.size() >= 2 &&
          std::isalpha(static_cast<unsigned char>(name[0])) && name[1] == ':');
}

std::optional<fs::path>
resolve_referenced_path(fs::path const& cue_dir, std::string_view name) {
  if (name.empty() || is_absolute_name(name)) {
    return std::nullopt;
  }

  std::string n{name};
  std::ranges::replace(n, '\\', '/');

  return cue_dir / n;
}

std::string make_path_key(fs::path const& p) {
  return to_lower(make_absolute_normal(p).string());
}

cue_index::cue_index(warn_function warn, std::shared_ptr<file_access const> fa,
                     size_t max_cache_bytes)
    : warn_{std::move(warn)}
    , file_access_{std::move(fa)}
    , max_cache_bytes_{max_cache_bytes} {}

bool cue_index::try_charge_bytes(size_t num_bytes) const {
  if (auto const before = cached_bytes_.fetch_add(num_bytes);
      before <= max_cache_bytes_ && num_bytes <= max_cache_bytes_ - before) {
    return true;
  }
  if (!is_exhausted_.exchange(true) && warn_) {
    warn_("cue sheet cache limit reached, cue sheets beyond it are ignored");
  }
  return false;
}

std::vector<fs::path> const&
cue_index::get_cue_sheets_in(fs::path const& dir) const {
  static std::vector<fs::path> const none;
  auto key = dir.string();
  std::scoped_lock lock{cache_mutex_};

  if (auto it = cue_sheets_by_dir_.find(key); it != cue_sheets_by_dir_.end()) {
    return it->second;
  }
  if (is_exhausted()) {
    return none;
  }

  auto sheets = list_cue_sheets(dir);

  if (!try_charge_bytes(std::accumulate(sheets.begin(), sheets.end(),
                                        key.size(),
                                        [](size_t sum, fs::path const& p) {
                                          return sum + p.string().size();
                                        }))) {
    return none;
  }
  return cue_sheets_by_dir_.try_emplace(std::move(key), std::move(sheets))
      .first->second;
}

std::vector<cue_index::entry>
cue_index::load_entries(fs::path const& sheet, fs::path const& abs_root) const {
  auto warn = [this, &sheet](std::string const& msg) {
    if (warn_) {
      warn_("cue sheet " + sheet.string() + ": " + msg);
    }
  };

  std::vector<entry> entries;
  std::vector<cue_file> files;

  try {
    files = parse_cue_sheet(read_cue(*file_access_, sheet));
  } catch (cue_error const& e) {
    warn(std::string{e.what()} + ", ignoring the cue sheet");
    return entries;
  }

  for (auto& file : files) {
    if (is_absolute_name(file.name)) {
      warn("absolute path '" + file.name +
           "' is not supported, ignoring the entry");
      continue;
    }

    auto const target = resolve_referenced_path(sheet.parent_path(), file.name);

    if (!target) {
      continue;
    }

    auto const normal = target->lexically_normal();

    if (!is_inside(normal, abs_root)) {
      warn("'" + file.name + "' is outside of the archive, ignoring the entry");
      continue;
    }

    entries.emplace_back(make_path_key(normal), std::move(file));
  }

  return entries;
}

std::vector<cue_index::entry> const&
cue_index::get_entries_of(fs::path const& sheet,
                          fs::path const& abs_root) const {
  static std::vector<entry> const none;
  auto key = make_absolute_normal(sheet)
                 .string(); // exact path: case distinguishes sheets
  std::scoped_lock lock{cache_mutex_};

  if (auto it = entries_by_sheet_.find(key); it != entries_by_sheet_.end()) {
    return it->second;
  }
  if (is_exhausted()) {
    return none;
  }

  auto entries = load_entries(sheet, abs_root);

  if (!try_charge_bytes(
          std::accumulate(entries.begin(), entries.end(), key.size(),
                          [](size_t sum, entry const& e) {
                            return sum + e.key.size() + e.file.name.size();
                          }))) {
    return none;
  }
  return entries_by_sheet_.try_emplace(std::move(key), std::move(entries))
      .first->second;
}

std::optional<cue_file>
cue_index::find(fs::path const& file, fs::path const& root) const {
  if (root.empty()) {
    return std::nullopt;
  }

  auto const abs_root = make_absolute_normal(root);
  auto const abs_file = make_absolute_normal(file);
  auto const chain = make_directory_chain(abs_file.parent_path(), abs_root);

  if (chain.empty()) {
    return std::nullopt;
  }

  std::vector<fs::path> sheets;

  for (auto const& dir : chain) {
    auto const& in_dir = get_cue_sheets_in(dir);
    sheets.insert(sheets.end(), in_dir.begin(), in_dir.end());
  }

  // the first cue sheet (in path order) that names the file wins
  std::ranges::sort(sheets);

  auto const key = make_path_key(abs_file);

  for (auto const& sheet : sheets) {
    for (auto const& e : get_entries_of(sheet, abs_root)) {
      if (e.key == key) {
        return e.file;
      }
    }
  }

  return std::nullopt;
}

} // namespace dwarfs::writer::cdimage
