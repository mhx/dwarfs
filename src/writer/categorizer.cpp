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

#include <cassert>
#include <iostream>
#include <unordered_map>

#include <fmt/format.h>

#include <nlohmann/json.hpp>

#include <range/v3/range/conversion.hpp>
#include <range/v3/view/enumerate.hpp>
#include <range/v3/view/map.hpp>

#include <dwarfs/command_line.h>
#include <dwarfs/compiler.h>
#include <dwarfs/error_fmt.h>
#include <dwarfs/logger.h>
#include <dwarfs/writer/categorizer.h>
#include <dwarfs/writer/compression_metadata_requirements.h>

#include <dwarfs/internal/sequential_scan_advisor.h>

#include <dwarfs/writer/internal/byte_progress.h>

namespace dwarfs::writer {

namespace fs = std::filesystem;

namespace internal {

using namespace std::placeholders;

class categorizer_manager_private : public categorizer_manager::impl {
 public:
  virtual std::vector<std::shared_ptr<categorizer>> const&
  categorizers() const = 0;
  virtual fragment_category::value_type
  category(std::string_view cat) const = 0;
};

template <typename LoggerPolicy>
class categorizer_job_ final : public categorizer_job::impl {
 public:
  categorizer_job_(logger& lgr, categorizer_manager_private const& mgr,
                   fs::path const& root_path, fs::path const& path,
                   fs::path const* logical_path)
      : LOG_PROXY_INIT(lgr)
      , mgr_{mgr}
      , root_path_{root_path}
      , path_{path}
      , logical_path_{logical_path ? std::optional<fs::path>{*logical_path}
                                   : std::nullopt}
      , cat_mapper_{// NOLINTNEXTLINE(modernize-avoid-bind)
                    std::bind(&categorizer_manager_private::category,
                              std::cref(mgr_), _1)} {}

  void set_total_size(file_size_t total_size) override;
  void categorize_random_access(file_view const& mm) override;
  void categorize_sequential(file_view const& mm, file_size_t chunk_size,
                             internal::byte_progress* progress) override;
  inode_fragments result() override;
  bool best_result_found() const override;

 private:
  LOG_PROXY_DECL(LoggerPolicy);
  categorizer_manager_private const& mgr_;

  inode_fragments best_;
  int index_{-1};
  bool is_global_best_{false};
  file_size_t total_size_{0};
  std::vector<std::pair<int, std::unique_ptr<sequential_categorizer_job>>>
      seq_jobs_;
  fs::path const& root_path_;
  fs::path const path_;
  std::optional<fs::path> logical_path_;
  category_mapper cat_mapper_;
};

template <typename LoggerPolicy>
void categorizer_job_<LoggerPolicy>::set_total_size(file_size_t total_size) {
  total_size_ = total_size;
}

template <typename LoggerPolicy>
void categorizer_job_<LoggerPolicy>::categorize_random_access(
    file_view const& mm) {
  DWARFS_CHECK(index_ < 0,
               "internal error: index already set in categorize_random_access");

  total_size_ = mm.size();

  bool global_best = true;

  file_path_info path_info{root_path_, path_,
                           logical_path_ ? &*logical_path_ : nullptr};

  for (auto&& [index, cat] : ranges::views::enumerate(mgr_.categorizers())) {
    if (auto p = dynamic_cast<random_access_categorizer*>(cat.get())) {
      if (auto c = p->categorize(path_info, mm, cat_mapper_)) {
        best_ = std::move(c);
        index_ = index;
        is_global_best_ = global_best;
        break;
      }
    } else {
      global_best = false;
    }
  }
}

template <typename LoggerPolicy>
void categorizer_job_<LoggerPolicy>::categorize_sequential(
    file_view const& mm, file_size_t chunk_size,
    internal::byte_progress* progress) {
  if (is_global_best_) {
    return;
  }

  if (seq_jobs_.empty()) [[unlikely]] {
    file_path_info path_info{root_path_, path_,
                             logical_path_ ? &*logical_path_ : nullptr};

    for (auto&& [index, cat] : ranges::views::enumerate(mgr_.categorizers())) {
      if (index_ >= 0 && std::cmp_greater_equal(index, index_)) {
        break;
      }

      if (auto p = dynamic_cast<sequential_categorizer*>(cat.get())) {
        if (auto job = p->job(path_info, total_size_, cat_mapper_)) {
          seq_jobs_.emplace_back(index, std::move(job));
        }
      }
    }
  }

  auto advance = [progress](file_size_t bytes) {
    if (progress) {
      progress->advance(bytes);
    }
  };

  // Without any sequential jobs, there's no need to read the whole file.
  if (seq_jobs_.empty()) {
    advance(mm.size());
    return;
  }

  dwarfs::internal::sequential_scan_advisor scan(mm, mm.range());

  for (auto const& ext : mm.extents()) {
    if (ext.kind() == extent_kind::hole) {
      for (auto&& [_, job] : seq_jobs_) {
        job->add_hole(ext);
      }
      advance(ext.size());
    } else {
      for (auto const& seg : ext.segments(chunk_size)) {
        for (auto&& [_, job] : seq_jobs_) {
          job->add_data(seg);
        }
        scan.consumed(seg);
        advance(seg.size());
      }
    }
  }
}

template <typename LoggerPolicy>
inode_fragments categorizer_job_<LoggerPolicy>::result() {
  if (!seq_jobs_.empty()) {
    for (auto&& [index, job] : seq_jobs_) {
      if (auto c = job->result()) {
        assert(index_ < 0 || index < index_);
        best_ = std::move(c);
        break;
      }
    }

    seq_jobs_.clear();
  }

  LOG_TRACE << path_ << " -> "
            << best_.to_string([this](fragment_category::value_type c) {
                 return std::string(mgr_.category_name(c));
               });

  return best_;
}

template <typename LoggerPolicy>
bool categorizer_job_<LoggerPolicy>::best_result_found() const {
  return is_global_best_;
}

template <typename LoggerPolicy>
class categorizer_manager_ final : public categorizer_manager_private {
 public:
  explicit categorizer_manager_(logger& lgr, fs::path const& root)
      : lgr_{lgr}
      , LOG_PROXY_INIT(lgr)
      , root_path_{root} {
    add_category(categorizer::DEFAULT_CATEGORY,
                 std::numeric_limits<size_t>::max());
  }

  void add(std::shared_ptr<categorizer> c) override;
  categorizer_job
  job(fs::path const& path, fs::path const* logical_path) const override;
  std::string_view
  category_name(fragment_category::value_type c) const override;

  std::optional<fragment_category::value_type>
  category_value(std::string_view name) const override {
    std::optional<fragment_category::value_type> rv;
    if (auto it = catmap_.find(name); it != catmap_.end()) {
      rv.emplace(it->second);
    }
    return rv;
  }

  std::string category_metadata(fragment_category c) const override;

  void set_metadata_requirements(fragment_category::value_type c,
                                 std::string_view req) override;

  bool
  deterministic_less(fragment_category a, fragment_category b) const override;

  std::vector<std::shared_ptr<categorizer>> const&
  categorizers() const override {
    return categorizers_;
  }

  fragment_category::value_type category(std::string_view cat) const override {
    auto it = catmap_.find(cat);
    DWARFS_CHECKF(it != catmap_.end(), "unknown category: {}", cat);
    return it->second;
  }

 private:
  void add_category(std::string_view cat, size_t categorizer_index) {
    if (catmap_.emplace(cat, categories_.size()).second) {
      categories_.emplace_back(cat, categorizer_index);
    } else {
      DWARFS_PANIC(fmt::format("internal error: duplicate category: {}", cat));
    }
  }

  logger& lgr_;
  LOG_PROXY_DECL(LoggerPolicy);
  std::vector<std::shared_ptr<categorizer>> categorizers_;
  // TODO: category descriptions?
  std::vector<std::pair<std::string_view, size_t>> categories_;
  std::unordered_map<std::string_view, fragment_category::value_type> catmap_;
  fs::path root_path_;
};

template <typename LoggerPolicy>
void categorizer_manager_<LoggerPolicy>::add(std::shared_ptr<categorizer> c) {
  for (auto const& cat : c->categories()) {
    add_category(cat, categorizers_.size());
  }

  categorizers_.emplace_back(std::move(c));
}

template <typename LoggerPolicy>
categorizer_job
categorizer_manager_<LoggerPolicy>::job(fs::path const& path,
                                        fs::path const* logical_path) const {
  return categorizer_job(
      make_unique_logging_object<categorizer_job::impl, categorizer_job_,
                                 default_logger_policy>(lgr_, *this, root_path_,
                                                        path, logical_path));
}

template <typename LoggerPolicy>
std::string_view categorizer_manager_<LoggerPolicy>::category_name(
    fragment_category::value_type c) const {
  return DWARFS_NOTHROW(categories_.at(c)).first;
}

template <typename LoggerPolicy>
std::string categorizer_manager_<LoggerPolicy>::category_metadata(
    fragment_category c) const {
  if (c.value() == 0) {
    return {};
  }

  auto cat = DWARFS_NOTHROW(categories_.at(c.value()));
  auto categorizer = DWARFS_NOTHROW(categorizers_.at(cat.second));

  return categorizer->category_metadata(cat.first, c);
}

template <typename LoggerPolicy>
void categorizer_manager_<LoggerPolicy>::set_metadata_requirements(
    fragment_category::value_type c, std::string_view req) {
  auto cat = DWARFS_NOTHROW(categories_.at(c));
  auto categorizer = DWARFS_NOTHROW(categorizers_.at(cat.second));

  categorizer->set_metadata_requirements(cat.first, req);
}

template <typename LoggerPolicy>
bool categorizer_manager_<LoggerPolicy>::deterministic_less(
    fragment_category a, fragment_category b) const {
  auto cna = category_name(a.value());
  auto cnb = category_name(b.value());

  if (cna < cnb) {
    return true;
  }

  if (cna > cnb) {
    return false;
  }

  // TODO: the above can be replaced by the following once we have support for
  //       spaceship operator everywhere
  //
  //   auto cmp = category_name(a.value()) <=> category_name(b.value());
  //   if (cmp != 0) {
  //     return cmp < 0;
  //   }

  auto cat = DWARFS_NOTHROW(categories_.at(a.value()));
  auto categorizer = DWARFS_NOTHROW(categorizers_.at(cat.second));
  return categorizer->subcategory_less(a, b);
}

} // namespace internal

fs::path file_path_info::relative_path() const {
  return logical_path_ ? logical_path_->relative_path()
                       : full_path_.lexically_relative(root_path_);
}

std::string category_prefix(std::shared_ptr<categorizer_manager> const& mgr,
                            fragment_category cat) {
  return category_prefix(mgr.get(), cat);
}

std::string
category_prefix(categorizer_manager const* mgr, fragment_category cat) {
  std::string prefix;
  if (mgr) {
    prefix = fmt::format(
        "[{}{}] ", mgr->category_name(cat.value()),
        cat.has_subcategory() ? fmt::format("/{}", cat.subcategory()) : "");
  }
  return prefix;
}

std::string
categorizer::category_metadata(std::string_view, fragment_category) const {
  return {};
}

void categorizer::set_metadata_requirements(std::string_view,
                                            std::string_view requirements) {
  if (!requirements.empty()) {
    compression_metadata_requirements().parse(
        nlohmann::json::parse(requirements));
  }
}

categorizer_job::categorizer_job() = default;

categorizer_job::categorizer_job(std::unique_ptr<impl> impl)
    : impl_{std::move(impl)} {}

categorizer_manager::categorizer_manager(logger& lgr, fs::path const& root)
    : impl_(make_unique_logging_object<impl, internal::categorizer_manager_,
                                       default_logger_policy>(lgr, root)) {}

fragment_category categorizer_manager::default_category() {
  return fragment_category(0);
}

void categorizer_registry::register_factory(
    std::unique_ptr<categorizer_factory>&& factory) {
  auto name = factory->name();

  DWARFS_CHECKF(factories_.emplace(name, std::move(factory)).second,
                "categorizer factory name conflict: {}", name);
}

void categorizer_info::add_library_dependencies(library_dependencies&) const {}

void categorizer_registry::add_library_dependencies(
    library_dependencies& deps) const {
  for (auto const& f : factories_) {
    f.second->add_library_dependencies(deps);
  }
}

std::unique_ptr<categorizer> categorizer_registry::create(
    logger& lgr, std::string const& name,
    std::shared_ptr<file_access const> const& fa) const {
  auto it = factories_.find(name);

  if (it == factories_.end()) {
    DWARFS_THROW(runtime_error, "unknown categorizer: " + name);
  }

  return it->second->create(lgr, fa);
}

void categorizer_factory::add_options(cli::options&) {}

void categorizer_registry::add_options(cli::options& opts) {
  for (auto& f : factories_) {
    f.second->add_options(opts);
  }
}

std::vector<std::string> categorizer_registry::categorizer_names() const {
  return factories_ | ranges::views::keys | ranges::to<std::vector>();
}

categorizer_registry::categorizer_registry() {
  using namespace ::dwarfs::writer::detail;

  binary_categorizer_factory_registrar(*this);
  cdimage_categorizer_factory_registrar(*this);
  fits_categorizer_factory_registrar(*this);
  hotness_categorizer_factory_registrar(*this);
  incompressible_categorizer_factory_registrar(*this);
#ifdef DWARFS_HAVE_LIBMAGIC
  libmagic_categorizer_factory_registrar(*this);
#endif
  pcmaudio_categorizer_factory_registrar(*this);
}

categorizer_registry::~categorizer_registry() = default;

} // namespace dwarfs::writer
