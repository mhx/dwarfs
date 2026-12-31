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

#pragma once

#include <cassert>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <iterator>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include <thrift/lib/cpp2/frozen/FrozenUtil.h>

#include <dwarfs/file_stat.h>
#include <dwarfs/file_type.h>
#include <dwarfs/reader/metadata_types.h>
#include <dwarfs/types.h>

#include <dwarfs/internal/packed_ptr.h>
#include <dwarfs/internal/sparse_chunk_codec.h>
#include <dwarfs/internal/string_table.h>

#include <dwarfs/gen-cpp-lite/metadata_layouts.h>

namespace dwarfs {

class logger;

namespace reader::internal {

class metadata_v2_data;

uint32_t get_timestamp_base_nsec(
    ::apache::thrift::frozen::View<thrift::metadata::metadata> meta);

class global_metadata {
 public:
  using Meta =
      ::apache::thrift::frozen::MappedFrozen<thrift::metadata::metadata>;

  using directories_view = ::apache::thrift::frozen::Layout<
      thrift::metadata::metadata::directories_member_type>::View;
  using bundled_directories_view =
      ::apache::thrift::frozen::Bundled<directories_view>;

  global_metadata(logger& lgr, Meta const& meta);

  static void check_consistency(
      logger& lgr, Meta const& meta,
      std::span<std::optional<std::size_t> const> uncompressed_block_size);
  void
  check_consistency(logger& lgr, std::span<std::optional<std::size_t> const>
                                     uncompressed_block_size) const;

  Meta const& meta() const { return meta_; }

  uint32_t first_dir_entry(uint32_t ino) const;
  uint32_t first_non_empty_dir_entry(uint32_t ino) const;
  uint32_t parent_dir_entry(uint32_t ino) const;
  uint32_t self_dir_entry(uint32_t ino) const;

  dwarfs::internal::string_table const& names() const { return names_; }

  std::optional<directories_view> bundled_directories() const;

 private:
  Meta const& meta_;
  std::optional<bundled_directories_view> const bundled_directories_;
  directories_view const directories_;
  dwarfs::internal::string_table const names_;
};

class inode_view_impl
    : public ::apache::thrift::frozen::View<thrift::metadata::inode_data> {
  using InodeView =
      ::apache::thrift::frozen::View<thrift::metadata::inode_data>;
  using Meta =
      ::apache::thrift::frozen::MappedFrozen<thrift::metadata::metadata>;

 public:
  using uid_type = file_stat::uid_type;
  using gid_type = file_stat::gid_type;
  using mode_type = file_stat::mode_type;

  inode_view_impl(InodeView iv, uint32_t inode_num_, Meta const& meta)
      : InodeView{iv}
      , inode_num_{inode_num_}
      , meta_{&meta} {}

  mode_type mode() const;
  std::string mode_string() const;
  std::string perm_string() const;
  posix_file_type::value type() const {
    return posix_file_type::from_mode(mode());
  }
  uid_type getuid() const;
  gid_type getgid() const;
  uint32_t inode_num() const { return inode_num_; }
  bool is_directory() const { return type() == posix_file_type::directory; }

 private:
  uint32_t inode_num_;
  Meta const* meta_;
};

class dir_entry_view_impl {
 public:
  using InodeView =
      ::apache::thrift::frozen::View<thrift::metadata::inode_data>;
  using DirEntryView =
      ::apache::thrift::frozen::View<thrift::metadata::dir_entry>;

  enum class entry_name_type : uint8_t {
    other,
    self,
    parent,
  };

  dir_entry_view_impl(DirEntryView v, uint32_t self_index,
                      uint32_t parent_index, global_metadata const& g,
                      entry_name_type name_type)
      : v_{v}
      , self_index_{self_index}
      , parent_index_{parent_index}
      , g_{&g, name_type} {}

  dir_entry_view_impl(InodeView v, uint32_t self_index, uint32_t parent_index,
                      global_metadata const& g, entry_name_type name_type)
      : v_{v}
      , self_index_{self_index}
      , parent_index_{parent_index}
      , g_{&g, name_type} {}

  static std::shared_ptr<dir_entry_view_impl> from_dir_entry_index_shared(
      uint32_t self_index, uint32_t parent_index, global_metadata const& g,
      entry_name_type name_type = entry_name_type::other);
  static std::shared_ptr<dir_entry_view_impl> from_dir_entry_index_shared(
      uint32_t self_index, global_metadata const& g,
      entry_name_type name_type = entry_name_type::other);

  static dir_entry_view_impl
  from_dir_entry_index(uint32_t self_index, uint32_t parent_index,
                       global_metadata const& g,
                       entry_name_type name_type = entry_name_type::other);

  static dir_entry_view_impl
  from_dir_entry_index(uint32_t self_index, global_metadata const& g,
                       entry_name_type name_type = entry_name_type::other);

  static std::string name(uint32_t index, global_metadata const& g);

  std::string name() const;
  std::shared_ptr<inode_view_impl> inode_shared() const;
  inode_view_impl inode() const;

  bool is_root() const;

  std::shared_ptr<dir_entry_view_impl> parent() const;

  std::string path() const;
  std::string unix_path() const;
  std::filesystem::path fs_path() const;
  std::wstring wpath() const;

  void append_to(std::filesystem::path& p) const;
  void append_to(std::string& p) const;

  uint32_t self_index() const { return self_index_; }
  uint32_t parent_index() const { return parent_index_; }

 private:
  template <template <typename...> class Ctor>
  auto make_inode() const;

  template <template <typename...> class Ctor>
  static auto
  make_dir_entry_view(uint32_t self_index, uint32_t parent_index,
                      global_metadata const& g, entry_name_type name_type);

  template <template <typename...> class Ctor>
  static auto make_dir_entry_view(uint32_t self_index, global_metadata const& g,
                                  entry_name_type name_type);

  std::variant<DirEntryView, InodeView> v_;
  uint32_t self_index_, parent_index_;
  dwarfs::internal::packed_ptr<global_metadata const, 2, entry_name_type> const
      g_;
};

class data_order_dir_entry_range final
    : public dir_entry_view_iterable::dir_entry_range {
 public:
  using ordered_entries_type = std::vector<std::pair<uint32_t, uint32_t>>;

  data_order_dir_entry_range(ordered_entries_type&& entries,
                             global_metadata const& g, size_t dir_count,
                             dir_entry_predicate const& predicate);

  size_t size() const noexcept override { return entries_.size(); }
  dir_entry_view at(size_t index) const override;

 private:
  ordered_entries_type entries_;
  global_metadata const& g_;
};

class directories_dir_entry_range final
    : public dir_entry_view_iterable::dir_entry_range {
 public:
  directories_dir_entry_range(size_t count, global_metadata const& g)
      : count_{count}
      , g_{g} {}

  size_t size() const noexcept override { return count_; }
  dir_entry_view at(size_t index) const override;

 private:
  size_t count_;
  global_metadata const& g_;
};

class chunk_range_context {
 public:
  using Meta =
      ::apache::thrift::frozen::MappedFrozen<thrift::metadata::metadata>;
  using Codec = dwarfs::internal::sparse_chunk_codec;

  chunk_range_context(Meta const& meta, Codec const& codec)
      : meta_{&meta}
      , codec_{&codec} {}

  auto decode_chunk(uint32_t chunk_index) const {
    return codec_->decode(meta_->chunks()[chunk_index]);
  }

 private:
  Meta const* meta_;
  Codec const* codec_;
};

class chunk_range {
  friend class internal::metadata_v2_data;

 public:
  class iterator {
   public:
    using iterator_category = std::input_iterator_tag;
    using iterator_concept = std::random_access_iterator_tag;
    using value_type = dwarfs::internal::sparse_chunk;
    using difference_type = std::ptrdiff_t;
    using reference = value_type;

    class arrow_proxy {
     public:
      explicit arrow_proxy(value_type value)
          : value_{value} {}

      value_type const* operator->() const noexcept {
        return std::addressof(value_);
      }

     private:
      value_type value_;
    };

    using pointer = arrow_proxy;

    iterator() = default;

    reference operator*() const { return ctx_->decode_chunk(it_); }

    arrow_proxy operator->() const { return arrow_proxy{operator*()}; }

    reference operator[](difference_type n) const { return *(*this + n); }

    iterator& operator++() {
      ++it_;
      return *this;
    }

    iterator operator++(int) {
      auto copy = *this;
      ++*this;
      return copy;
    }

    iterator& operator--() {
      --it_;
      return *this;
    }

    iterator operator--(int) {
      auto copy = *this;
      --*this;
      return copy;
    }

    iterator& operator+=(difference_type n) {
      it_ = static_cast<uint32_t>(static_cast<difference_type>(it_) + n);
      return *this;
    }

    iterator& operator-=(difference_type n) { return *this += -n; }

    friend iterator operator+(iterator it, difference_type n) {
      it += n;
      return it;
    }

    friend iterator operator+(difference_type n, iterator it) {
      it += n;
      return it;
    }

    friend iterator operator-(iterator it, difference_type n) {
      it -= n;
      return it;
    }

    friend difference_type operator-(iterator const& lhs, iterator const& rhs) {
      assert(lhs.ctx_ == rhs.ctx_);
      return static_cast<difference_type>(lhs.it_) -
             static_cast<difference_type>(rhs.it_);
    }

    friend bool operator==(iterator const& lhs, iterator const& rhs) {
      assert(lhs.ctx_ == rhs.ctx_);
      return lhs.it_ == rhs.it_;
    }

    friend auto operator<=>(iterator const& lhs, iterator const& rhs) {
      assert(lhs.ctx_ == rhs.ctx_);
      return lhs.it_ <=> rhs.it_;
    }

   private:
    friend class chunk_range;

    iterator(chunk_range_context const* ctx, uint32_t it)
        : ctx_{ctx}
        , it_{it} {}

    chunk_range_context const* ctx_{nullptr};
    uint32_t it_{0};
  };

  iterator begin() const { return {ctx_, begin_}; }

  iterator end() const { return {ctx_, end_}; }

  size_t size() const { return end_ - begin_; }

  bool empty() const { return end_ == begin_; }

  std::optional<uint32_t> first_data_block() const {
    for (auto const& chunk : *this) {
      if (chunk.is_data()) {
        return chunk.block();
      }
    }
    return std::nullopt;
  }

 private:
  chunk_range() = default;

  chunk_range(chunk_range_context const& ctx, uint32_t begin, uint32_t end)
      : ctx_{&ctx}
      , begin_{begin}
      , end_{end} {}

  chunk_range_context const* ctx_{nullptr};
  uint32_t begin_{0};
  uint32_t end_{0};
};

static_assert(std::random_access_iterator<chunk_range::iterator>);

} // namespace reader::internal

} // namespace dwarfs
