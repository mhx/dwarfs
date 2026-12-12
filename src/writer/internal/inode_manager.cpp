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
#include <atomic>
#include <cassert>
#include <concepts>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <exception>
#include <limits>
#include <numeric>
#include <ostream>
#include <ranges>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

#include <fmt/format.h>

#include <dwarfs/compiler.h>
#include <dwarfs/error.h>
#include <dwarfs/file_view.h>
#include <dwarfs/logger.h>
#include <dwarfs/os_access.h>
#include <dwarfs/sort.h>
#include <dwarfs/util.h>
#include <dwarfs/writer/categorizer.h>
#include <dwarfs/writer/inode_options.h>

#include <dwarfs/internal/worker_group.h>
#include <dwarfs/writer/internal/entry_storage.h>
#include <dwarfs/writer/internal/inode_manager.h>
#include <dwarfs/writer/internal/inode_ordering.h>
#include <dwarfs/writer/internal/progress.h>
#include <dwarfs/writer/internal/promise_receiver.h>
#include <dwarfs/writer/internal/similarity_ordering.h>

namespace dwarfs::writer::internal {

using namespace dwarfs::internal;

template <typename LoggerPolicy>
class inode_manager_ final : public inode_manager::impl {
 public:
  inode_manager_(logger& lgr, entry_storage& storage, progress& prog,
                 inode_options const& opts, bool list_mode)
      : LOG_PROXY_INIT(lgr)
      , storage_(storage)
      , prog_(prog)
      , opts_{opts}
      , inodes_need_scanning_{inodes_need_scanning(opts_)}
      , list_mode_{list_mode} {}

  size_t count() const override { return storage_.inode_count(); }

  void
  for_each_inode_in_order(inode_manager::inode_cb const& fn) const override {
    auto span = sortable_span();
    auto& index = span.index();
    auto const n = span.raw_size();

    if (n == 0) {
      return;
    }

    index.reset(index.required_bits(n - 1), n);

    for (size_t i = 0; i < n; ++i) {
      auto const num = span.raw_handle(i).num();
      assert(num < n);
      index[num] = i;
    }

    for (auto const& i : span) {
      fn(i);
    }
  }

  inode_manager::fragment_infos fragment_category_info() const override {
    inode_manager::fragment_infos rv;

    std::unordered_map<fragment_category::value_type, std::pair<size_t, size_t>>
        tmp;

    for (auto const& ino : all_inodes()) {
      if (auto fragments = ino.fragments_view(); !fragments.empty()) {
        for (auto const& frag : fragments) {
          auto s = frag.size();
          auto& mv = tmp[frag.category().value()];
          ++mv.first;
          mv.second += s;
          rv.category_size[frag.category()] += s;
          rv.total_size += s;
        }
      }
    }

    rv.info.reserve(tmp.size());

    for (auto const& [k, v] : tmp) {
      rv.info.emplace_back(k, v.first, v.second);
    }

    rv.categories.reserve(rv.category_size.size());

    for (auto cs : rv.category_size) {
      rv.categories.emplace_back(cs.first);
    }

    insert_sort(rv.info, [](auto const& a, auto const& b) {
      return a.total_size > b.total_size ||
             (a.total_size == b.total_size && a.category < b.category);
    });

    if (opts_.categorizer_mgr) {
      insert_sort(rv.categories,
                  [&catmgr = *opts_.categorizer_mgr](auto a, auto b) {
                    return catmgr.deterministic_less(a, b);
                  });
    } else {
      insert_sort(rv.categories);
    }

    return rv;
  }

  void scan(os_access const& os, inode_handle ino, file_handle p,
            dwarfs::internal::worker_group* wg) const override;

  bool has_invalid_inodes() const override;

  size_t num_scan_errors() const override { return num_scan_errors_.load(); }

  void try_scan_invalid(worker_group& wg, os_access const& os) override;

  void dump(std::ostream& os) const override;

  sortable_inode_span sortable_span() const override {
    return sortable_inode_span(storage_);
  }

  sortable_inode_span
  ordered_span(fragment_category cat, worker_group& wg) const override;

  size_t get_max_data_chunk_size() const override;

 private:
  auto all_inodes() {
    using index_t = std::uint64_t;
    return std::views::iota(index_t{0}, storage_.inode_count()) |
           std::views::transform([this](index_t i) -> decltype(auto) {
             return inode_handle{storage_, inode_id{i}};
           });
  }

  auto all_inodes() const {
    using index_t = std::uint64_t;
    return std::views::iota(index_t{0}, storage_.inode_count()) |
           std::views::transform([this](index_t i) -> decltype(auto) {
             return const_inode_handle{storage_, inode_id{i}};
           });
  }

  void
  scan_inode(inode_handle ino, file_view const& mm, const_file_handle p) const {
    try {
      ino.scan(mm, p, opts_, prog_);
      update_prog(ino, p);
    } catch (...) {
      // A failed scan may have populated fragments, so we can't retry it.
      LOG_ERROR << "failed to scan file " << p.path_as_string() << ": "
                << exception_str(std::current_exception());
      ++num_scan_errors_;
    }
  }

  void update_prog(const_inode_handle ino, const_file_handle p) const {
    if (p.size() > 0 && !p.is_invalid()) {
      prog_.fragments_found += ino.fragments_view().size();
    }
    ++prog_.inodes_scanned;
    ++prog_.files_scanned;
  }

  static bool inodes_need_scanning(inode_options const& opts) {
    if (opts.categorizer_mgr) {
      return true;
    }

    return opts.fragment_order.any_is([](auto const& order) {
      return order.mode == fragment_order_mode::SIMILARITY ||
             order.mode == fragment_order_mode::NILSIMSA;
    });
  }

  LOG_PROXY_DECL(LoggerPolicy);
  entry_storage& storage_;
  progress& prog_;
  inode_options opts_;
  bool const inodes_need_scanning_;
  bool const list_mode_;
  std::atomic<size_t> mutable num_invalid_inodes_{0};
  std::atomic<size_t> mutable num_scan_errors_{0};
};

template <typename LoggerPolicy>
void inode_manager_<LoggerPolicy>::scan(
    os_access const& os, inode_handle ino, file_handle p,
    dwarfs::internal::worker_group* wg) const {
  // TODO: I think the size check makes everything more complex.
  //       If we don't check the size, we get the code to run
  //       that ensures `fragments_` is updated. Also, there
  //       should only ever be one empty inode, so the check
  //       doesn't actually make much of a difference.
  if (inodes_need_scanning_ /* && p->size() > 0 */) {
    auto scan_job = [this, &os, ino, p] mutable {
      auto const size = p.size();
      file_view mm;

      if (size > 0 && !p.is_invalid()) {
        try {
          mm = os.open_file(p.fs_path());
        } catch (...) {
          p.set_invalid();
          // If this file *was* successfully mapped before, there's a slight
          // chance that there's another file with the same hash. We can only
          // figure this out later when all files have been hashed, so we
          // save the error and try again later (in `try_scan_invalid()`).
          ino.set_scan_error(p, std::current_exception());
          ++num_invalid_inodes_;
          return;
        }

        if (mm.size() != size) {
          ino.set_scan_error(
              p, std::make_exception_ptr(std::runtime_error(fmt::format(
                     "file size changed: was {}, now {}", size, mm.size()))));
          p.set_invalid();
          ++num_invalid_inodes_;
          return;
        }
      }

      scan_inode(ino, mm, p);
    };

    if (wg) {
      wg->add_job(std::move(scan_job));
    } else {
      scan_job();
    }
  } else {
    ino.populate(p.size());
    update_prog(ino, p);
  }
}

template <typename LoggerPolicy>
bool inode_manager_<LoggerPolicy>::has_invalid_inodes() const {
  assert(inodes_need_scanning_ || num_invalid_inodes_.load() == 0);
  return num_invalid_inodes_.load() > 0;
}

template <typename LoggerPolicy>
void inode_manager_<LoggerPolicy>::try_scan_invalid(worker_group& wg,
                                                    os_access const& os) {
  LOG_VERBOSE << "trying to scan " << num_invalid_inodes_.load()
              << " invalid inodes...";

  for (auto ino : all_inodes()) {
    if (auto scan_err = ino.get_scan_error()) {
      assert(ino.fragments_view().empty());

      std::vector<std::pair<const_file_handle, std::exception_ptr>> errors;
      auto const& fv = ino.all();

      if (fv.size() > 1) {
        auto [mm, p, err] = ino.mmap_any(os);

        if (mm) {
          LOG_DEBUG << "successfully opened: " << p.path_as_string();

          // TODO: p = p is a workaround for older Clang versions
          wg.add_job([this, p = p, ino, mm = std::move(mm)] mutable {
            scan_inode(ino, mm, p);
          });

          continue;
        }

        errors = std::move(err);
      }

      assert(ino.any().is_invalid());

      ino.scan({}, ino.any(), opts_, prog_);
      update_prog(ino, ino.any());

      errors.emplace_back(scan_err.value());

      for (auto const& [fp, ep] : errors) {
        LOG_ERROR << "failed to map file \"" << fp.path_as_string()
                  << "\": " << exception_str(ep) << ", creating empty inode";
        ++prog_.errors;
      }
    }
  }
}

template <typename LoggerPolicy>
void inode_manager_<LoggerPolicy>::dump(std::ostream& os) const {
  for_each_inode_in_order(
      [this, &os](auto const& ino) { ino.dump(os, opts_); });
}

template <typename LoggerPolicy>
auto inode_manager_<LoggerPolicy>::ordered_span(fragment_category cat,
                                                worker_group& wg) const
    -> sortable_inode_span {
  auto prefix = category_prefix(opts_.categorizer_mgr, cat);
  auto opts = opts_.fragment_order.get(cat);

  auto span = sortable_span();
  span.select([cat](const_inode_handle v) { return v.has_category(cat); });

  inode_ordering order(LOG_GET_LOGGER, opts_);

  switch (opts.mode) {
  case fragment_order_mode::NONE:
    if (list_mode_) {
      LOG_VERBOSE << prefix << "ordering " << span.size()
                  << " inodes by input list order...";
      auto tv = LOG_CPU_TIMED_VERBOSE;
      order.by_input_order(span);
      tv << prefix << span.size() << " inodes ordered";
    } else {
      LOG_VERBOSE << prefix << "keeping inode order";
    }
    break;

  case fragment_order_mode::PATH: {
    LOG_VERBOSE << prefix << "ordering " << span.size()
                << " inodes by path name...";
    auto tv = LOG_CPU_TIMED_VERBOSE;
    order.by_path(span);
    tv << prefix << span.size() << " inodes ordered";
  } break;

  case fragment_order_mode::REVPATH: {
    LOG_VERBOSE << prefix << "ordering " << span.size()
                << " inodes by reverse path name...";
    auto tv = LOG_CPU_TIMED_VERBOSE;
    order.by_reverse_path(span);
    tv << prefix << span.size() << " inodes ordered";
  } break;

  case fragment_order_mode::SIMILARITY: {
    LOG_VERBOSE << prefix << "ordering " << span.size()
                << " inodes by similarity...";
    auto tv = LOG_CPU_TIMED_VERBOSE;
    order.by_similarity(span, cat);
    tv << prefix << span.size() << " inodes ordered";
  } break;

  case fragment_order_mode::NILSIMSA: {
    LOG_VERBOSE << prefix << "ordering " << span.size()
                << " inodes using nilsimsa similarity...";
    similarity_ordering_options soo;
    soo.context = prefix;
    soo.prog = &prog_;
    soo.passes = opts.nilsimsa_passes;
    soo.window = opts.nilsimsa_window;
    soo.offset_bits = opts.nilsimsa_offset_bits;
    soo.seed = opts.nilsimsa_seed;
    auto tv = LOG_TIMED_VERBOSE;
    order.by_nilsimsa(wg, soo, span, cat);
    tv << prefix << span.size() << " inodes ordered";
  } break;

  case fragment_order_mode::EXPLICIT: {
    LOG_VERBOSE << prefix << "ordering " << span.size()
                << " inodes by explicit order...";
    auto tv = LOG_CPU_TIMED_VERBOSE;
    order.by_explicit_order(span, opts);
    tv << prefix << span.size() << " inodes ordered";
  } break;
  }

  return span;
}

template <typename LoggerPolicy>
size_t inode_manager_<LoggerPolicy>::get_max_data_chunk_size() const {
  file_size_t max_chunk_size{0};

  for (auto const& ino : all_inodes()) {
    for (auto const& frag : ino.fragments_view()) {
      for (auto const& chk : frag.chunks()) {
        if (chk.is_data()) {
          max_chunk_size = std::max(max_chunk_size, chk.size());
        }
      }
    }
  }

  return max_chunk_size;
}

inode_manager::inode_manager(logger& lgr, entry_storage& storage,
                             progress& prog, inode_options const& opts,
                             bool list_mode)
    : impl_(make_unique_logging_object<impl, internal::inode_manager_,
                                       default_logger_policy>(
          lgr, storage, prog, opts, list_mode)) {}

} // namespace dwarfs::writer::internal
