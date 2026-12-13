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

#include <array>
#include <atomic>
#include <bit>
#include <cassert>
#include <cerrno>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <deque>
#include <exception>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <utility>

#include <boost/chrono/thread_clock.hpp>
#include <boost/uuid/uuid_generators.hpp>

#include <dwarfs/block_decompressor.h>
#include <dwarfs/checksum.h>
#include <dwarfs/error_fmt.h>
#include <dwarfs/logger.h>
#include <dwarfs/malloc_byte_buffer.h>
#include <dwarfs/superblock_editor.h>
#include <dwarfs/thread_pool.h>
#include <dwarfs/util.h>
#include <dwarfs/writer/compression_metadata_requirements.h>
#include <dwarfs/writer/filesystem_writer.h>
#include <dwarfs/writer/filesystem_writer_options.h>
#include <dwarfs/writer/writer_progress.h>

#include <dwarfs/internal/completion_gate.h>
#include <dwarfs/internal/fs_section.h>
#include <dwarfs/internal/thread_util.h>
#include <dwarfs/internal/worker_group.h>
#include <dwarfs/writer/internal/filesystem_writer_detail.h>
#include <dwarfs/writer/internal/multi_queue_block_merger.h>
#include <dwarfs/writer/internal/progress.h>

namespace dwarfs::writer {

namespace internal {

using namespace dwarfs::internal;

namespace {

size_t copy_stream(std::istream& is, std::ostream& os) {
  std::streambuf* rdbuf = is.rdbuf();
  std::streamsize count{0};
  std::streamsize transferred;
  std::array<char, 1024> buffer;

  while ((transferred = rdbuf->sgetn(buffer.data(), buffer.size())) > 0) {
    os.write(buffer.data(), transferred);
    count += transferred;
  }

  return count;
}

std::string get_friendly_section_name(section_type type) {
  switch (type) {
  case section_type::METADATA_V2_SCHEMA:
    return "schema";
  case section_type::METADATA_V2:
    return "metadata";
  case section_type::HISTORY:
    return "history";
  case section_type::BLOCK:
    return "block";
  case section_type::SECTION_INDEX:
    return "index";
  case section_type::SUPERBLOCK:
    return "superblock";
  case section_type::PADDING:
    return "padding";
  }

  return get_section_name(type);
}

class segment_byte_buffer : public byte_buffer_interface {
 public:
  segment_byte_buffer(std::span<uint8_t const> data, file_segment&& segment)
      : data_{data}
      , segment_{std::move(segment)} {}

  ~segment_byte_buffer() override {
    std::error_code ec;
    segment_.advise(io_advice::dontneed, ec);
  }

  std::span<uint8_t const> span() const override {
    advise_sequential_once();
    return data_;
  }

  uint8_t const* data() const override {
    advise_sequential_once();
    return data_.data();
  }

  size_t size() const override { return data_.size(); }
  size_t capacity() const override { return data_.size(); }

 private:
  void advise_sequential_once() const {
    std::call_once(advise_flag_,
                   [this] { segment_.advise(io_advice::sequential); });
  }

  std::span<uint8_t const> data_;
  file_segment segment_;
  std::once_flag mutable advise_flag_;
};

class compression_progress : public progress::context {
 public:
  using progress::context::status;

  compression_progress() = default;

  status get_status() const override {
    status st;
    st.color = termcolor::RED;
    st.context = "[compressing] ";
    auto bin = bytes_in.load();
    auto bout = bytes_out.load();
    if (bin > 0 && bout > 0) {
      st.status_string = fmt::format("compressed {} to {} (ratio {:.2f}%)",
                                     size_with_unit(bin), size_with_unit(bout),
                                     100.0 * bout / bin);
    }
    st.processed.emplace(bytes_in.load());
    return st;
  }

  int get_priority() const override { return -1000; }

  std::atomic<size_t> bytes_in{0};
  std::atomic<size_t> bytes_out{0};
};

class fsblock {
 public:
  template <typename T, typename... Args>
  static fsblock create(Args&&... args) {
    return fsblock{std::make_unique<T>(std::forward<Args>(args)...)};
  }

  fsblock(fsblock&&) noexcept = default;
  fsblock& operator=(fsblock&&) noexcept = default;

  void
  compress(worker_group& wg, std::optional<std::string> meta = std::nullopt) {
    impl_->compress(wg, std::move(meta));
  }

  void wait_until_compressed() { impl_->wait_until_compressed(); }
  void set_cancel_flag(std::atomic<bool> const* flag) {
    impl_->set_cancel_flag(flag);
  }
  section_type type() const { return impl_->type(); }
  compression_type compression() const { return impl_->compression(); }
  std::string description() const { return impl_->description(); }
  std::span<uint8_t const> data() const { return impl_->data(); }
  size_t uncompressed_size() const { return impl_->uncompressed_size(); }
  size_t size() const { return impl_->size(); }
  size_t estimated_mem_usage() const { return impl_->estimated_mem_usage(); }
  double compression_time() const { return impl_->compression_time(); }
  void set_section_num(uint32_t number) { impl_->set_section_num(number); }
  uint32_t section_num() const { return impl_->section_num(); }
  section_header_v2 const& header() const { return impl_->header(); }

  template <typename T>
  T& as() {
    return dynamic_cast<T&>(*impl_);
  }

  template <typename T>
  T const& as() const {
    return dynamic_cast<T const&>(*impl_);
  }

  class impl {
   public:
    virtual ~impl() = default;

    virtual void
    compress(worker_group& wg, std::optional<std::string> meta) = 0;

    void wait_until_compressed() { header_ = future_.get(); }

    void set_cancel_flag(std::atomic<bool> const* flag) { cancel_ = flag; }

    section_header_v2 const& header() const { return header_.value(); }

    virtual section_type type() const = 0;
    virtual compression_type compression() const = 0;
    virtual std::string description() const = 0;
    virtual std::span<uint8_t const> data() const = 0;
    virtual size_t uncompressed_size() const = 0;
    virtual size_t size() const = 0;
    virtual size_t estimated_mem_usage() const = 0;
    virtual double compression_time() const = 0;
    virtual void set_section_num(uint32_t number) = 0;
    virtual uint32_t section_num() const = 0;

   protected:
    // NOLINTNEXTLINE(cppcoreguidelines-non-private-member-variables-in-classes)
    std::future<section_header_v2> future_;

    // If the writer has failed, there's no point in compressing more data.
    // Jobs that are already running can't currently be interrupted, though.
    bool cancelled() const {
      return cancel_ && cancel_->load(std::memory_order_relaxed);
    }

    static std::exception_ptr cancelled_error() {
      return std::make_exception_ptr(
          std::runtime_error("block compression cancelled"));
    }

   private:
    std::optional<section_header_v2> header_;
    std::atomic<bool> const* cancel_{nullptr};
  };

  static section_header_v2
  build_section_header(filesystem_writer_options const& opts,
                       fsblock::impl const& fsb,
                       std::optional<fs_section> const& sec = std::nullopt);

 private:
  explicit fsblock(std::unique_ptr<impl> impl)
      : impl_{std::move(impl)} {}

  std::unique_ptr<impl> impl_;
};

class fsblock_merger_policy {
 public:
  explicit fsblock_merger_policy(size_t worst_case_block_size)
      : worst_case_block_size_{worst_case_block_size} {}

  size_t block_size(fsblock const& fsb) const {
    assert(fsb.size() <= worst_case_block_size_);
    return fsb.size();
  }

  size_t worst_case_source_block_size(fragment_category /*source_id*/) const {
    return worst_case_block_size_;
  }

 private:
  size_t worst_case_block_size_;
};

class raw_fsblock : public fsblock::impl {
 public:
  raw_fsblock(filesystem_writer_options const& options, section_type type,
              block_compressor const& bc, shared_byte_buffer data,
              std::shared_ptr<compression_progress> pctx,
              move_only_function<void(size_t)> set_block_cb = nullptr)
      : type_{type}
      , bc_{bc}
      , uncompressed_size_{data.size()}
      , data_{std::move(data)}
      , comp_type_{bc_.type()}
      , pctx_{std::move(pctx)}
      , set_block_cb_{std::move(set_block_cb)}
      , options_{options} {
    DWARFS_CHECK(bc_, "block_compressor must not be null");
  }

  void compress(worker_group& wg, std::optional<std::string> meta) override {
    future_ = header_promise_.get_future();

    wg.add_job([this, meta = std::move(meta)] mutable {
      if (cancelled()) {
        header_promise_.set_exception(cancelled_error());
        return;
      }

      try {
        shared_byte_buffer tmp;
        auto const start = boost::chrono::thread_clock::now();

        if (meta) {
          tmp = bc_.compress(data_, *meta);
        } else {
          tmp = bc_.compress(data_);
        }

        boost::chrono::duration<double> const duration =
            boost::chrono::thread_clock::now() - start;

        if (pctx_) {
          pctx_->bytes_in += data_.size();
          pctx_->bytes_out += tmp.size();
        }

        {
          std::lock_guard lock(mx_);
          data_.swap(tmp);
          compression_time_ = duration.count();
        }
      } catch (bad_compression_ratio_error const&) {
        comp_type_ = compression_type::NONE;
      } catch (...) {
        header_promise_.set_exception(std::current_exception());
        return;
      }

      header_gate_.arrive([this] { finish_header(); });
    });
  }

  void build_header(worker_group& wg) {
    header_gate_.arrive(
        [this, &wg] { wg.add_job([this] { finish_header(); }); });
  }

  section_type type() const override { return type_; }

  compression_type compression() const override { return comp_type_; }

  std::string description() const override { return bc_.describe(); }

  std::span<uint8_t const> data() const override { return data_.span(); }

  size_t uncompressed_size() const override { return uncompressed_size_; }

  size_t size() const override {
    std::lock_guard lock(mx_);
    return data_.size();
  }

  double compression_time() const override {
    std::lock_guard lock(mx_);
    return compression_time_;
  }

  size_t estimated_mem_usage() const override {
    std::lock_guard lock(mx_);
    return data_.capacity();
  }

  void set_section_num(uint32_t number) override {
    std::lock_guard lock(mx_);
    DWARFS_CHECK(!section_number_.has_value(), "section number already set");
    section_number_ = number;
  }

  void set_block_num(uint32_t number) {
    if (set_block_cb_) {
      set_block_cb_(number);
    }
  }

  uint32_t section_num() const override {
    std::lock_guard lock(mx_);
    return section_number_.value();
  }

 private:
  void finish_header() {
    try {
      header_promise_.set_value(fsblock::build_section_header(options_, *this));
    } catch (...) {
      header_promise_.set_exception(std::current_exception());
    }
  }

  section_type const type_;
  block_compressor const& bc_;
  size_t const uncompressed_size_;
  mutable std::mutex mx_;
  shared_byte_buffer data_;
  std::promise<section_header_v2> header_promise_;
  completion_gate<2> header_gate_;
  std::optional<uint32_t> section_number_;
  compression_type comp_type_;
  std::shared_ptr<compression_progress> pctx_;
  move_only_function<void(size_t)> set_block_cb_;
  double compression_time_{0.0};
  filesystem_writer_options const& options_;
};

class compressed_fsblock : public fsblock::impl {
 public:
  compressed_fsblock(filesystem_writer_options const& options,
                     section_type type, compression_type compression,
                     std::span<uint8_t const> range)
      : type_{type}
      , compression_{compression}
      , range_{range}
      , options_{options} {}

  compressed_fsblock(filesystem_writer_options const& options, fs_section sec,
                     file_segment segment,
                     std::shared_ptr<compression_progress> pctx)
      : type_{sec.type()}
      , compression_{sec.compression()}
      , range_{sec.data(segment)}
      , segment_{std::move(segment)}
      , pctx_{std::move(pctx)}
      , sec_{std::move(sec)}
      , options_{options} {
    if (segment_) {
      segment_.advise(io_advice::sequential);
    }
  }

  ~compressed_fsblock() override {
    if (segment_) {
      std::error_code ec;
      segment_.advise(io_advice::dontneed, ec);
    }
  }

  void
  compress(worker_group& wg, std::optional<std::string> /* meta */) override {
    std::promise<section_header_v2> prom;
    future_ = prom.get_future();

    wg.add_job([this, prom = std::move(prom)] mutable {
      try {
        auto sh = fsblock::build_section_header(options_, *this, sec_);
        if (pctx_) {
          pctx_->bytes_in += size();
          pctx_->bytes_out += size();
        }
        prom.set_value(sh);
      } catch (...) {
        prom.set_exception(std::current_exception());
      }
    });
  }

  section_type type() const override { return type_; }
  compression_type compression() const override { return compression_; }

  // TODO
  std::string description() const override { return "<compressed>"; }

  std::span<uint8_t const> data() const override { return range_; }

  size_t uncompressed_size() const override { return range_.size(); }
  size_t size() const override { return range_.size(); }
  double compression_time() const override { return 0.0; }
  size_t estimated_mem_usage() const override { return range_.size(); }

  void set_section_num(uint32_t number) override { number_ = number; }
  uint32_t section_num() const override { return number_.value(); }

 private:
  section_type const type_;
  compression_type const compression_;
  std::span<uint8_t const> range_;
  // This is only used to keep the file segment data alive.
  file_segment segment_;
  std::optional<uint32_t> number_;
  std::shared_ptr<compression_progress> pctx_;
  std::optional<fs_section> sec_;
  filesystem_writer_options const& options_;
};

class rewritten_fsblock : public fsblock::impl {
 public:
  rewritten_fsblock(filesystem_writer_options const& options, section_type type,
                    block_compressor const& bc, delayed_data_fn_type data,
                    size_t compressed_size, size_t uncompressed_size,
                    std::shared_ptr<compression_progress> pctx,
                    std::mutex& queue_mx,
                    std::condition_variable& space_available)
      : type_{type}
      , bc_{bc}
      , data_{std::move(data)}
      , comp_type_{bc_.type()}
      , pctx_{std::move(pctx)}
      , compressed_size_{compressed_size}
      , uncompressed_size_{uncompressed_size}
      , compressor_mem_usage_{bc.estimate_memory_usage(uncompressed_size)}
      , queue_mx_{queue_mx}
      , space_available_{space_available}
      , options_{options} {
    DWARFS_CHECK(bc_, "block_compressor must not be null");
  }

  void compress(worker_group& wg, std::optional<std::string> meta) override {
    DWARFS_CHECK(!meta,
                 "metadata not supported for rewritten_fsblock::compress");

    std::promise<section_header_v2> prom;
    future_ = prom.get_future();

    wg.add_job([this, prom = std::move(prom)] mutable {
      compress_job(std::move(prom));
    });
  }

  section_type type() const override { return type_; }

  compression_type compression() const override { return comp_type_; }

  std::string description() const override { return bc_.describe(); }

  std::span<uint8_t const> data() const override {
    std::lock_guard lock(mx_);
    return block_data_.value().span();
  }

  size_t uncompressed_size() const override { return uncompressed_size_; }

  size_t size() const override {
    std::lock_guard lock(mx_);
    DWARFS_CHECK(block_data_.has_value(), "block_data_ not set");
    return block_data_->size();
  }

  double compression_time() const override {
    std::lock_guard lock(mx_);
    return compression_time_;
  }

  size_t estimated_mem_usage() const override {
    {
      std::lock_guard lock(mx_);
      if (block_data_.has_value()) {
        return block_data_->capacity();
      }
    }

    // some worst case estimate before compression is done
    return compressed_size_ + compressor_mem_usage_;
  }

  void set_section_num(uint32_t number) override {
    {
      std::lock_guard lock(mx_);
      DWARFS_CHECK(!number_.has_value(), "block number already set");
      number_ = number;
    }
  }

  uint32_t section_num() const override {
    std::lock_guard lock(mx_);
    return number_.value();
  }

 private:
  void compress_job(std::promise<section_header_v2> prom) {
    if (cancelled()) {
      prom.set_exception(cancelled_error());
      return;
    }

    try {
      auto [block, meta] = data_();

      auto const orig_size = block.size();
      auto const start = boost::chrono::thread_clock::now();

      try {
        if (meta) {
          block = bc_.compress(block, *meta);
        } else {
          block = bc_.compress(block);
        }
      } catch (bad_compression_ratio_error const&) {
        comp_type_ = compression_type::NONE;
      }

      boost::chrono::duration<double> const duration =
          boost::chrono::thread_clock::now() - start;

      if (pctx_) {
        pctx_->bytes_in += orig_size;
        pctx_->bytes_out += block.size();
      }

      {
        std::lock_guard queue_lock(queue_mx_);
        std::lock_guard block_lock(mx_);
        block_data_.emplace(std::move(block));
        compression_time_ = duration.count();
      }

      space_available_.notify_all();

      prom.set_value(fsblock::build_section_header(options_, *this));
    } catch (...) {
      prom.set_exception(std::current_exception());
    }
  }

  section_type const type_;
  block_compressor const& bc_;
  mutable std::mutex mx_;
  delayed_data_fn_type data_;
  std::optional<shared_byte_buffer> block_data_;
  std::optional<uint32_t> number_;
  compression_type comp_type_;
  std::shared_ptr<compression_progress> pctx_;
  size_t const compressed_size_;
  size_t const uncompressed_size_;
  size_t const compressor_mem_usage_;
  double compression_time_{0.0};
  std::mutex& queue_mx_;
  std::condition_variable& space_available_;
  filesystem_writer_options const& options_;
};

section_header_v2
fsblock::build_section_header(filesystem_writer_options const& opts,
                              fsblock::impl const& fsb,
                              std::optional<fs_section> const& sec) {
  section_header_v2 sh{};
  auto range = fsb.data();

  ::memcpy(sh.magic.data(), "DWARFS", 6);
  sh.major = MAJOR_VERSION;
  sh.minor = opts.no_backwards_compat ? MINOR_VERSION_ACCEPTED : MINOR_VERSION;
  sh.number = fsb.section_num();
  sh.type = static_cast<uint16_t>(fsb.type());
  sh.compression = static_cast<uint16_t>(fsb.compression());
  sh.length = range.size();

  if (sec) {
    if (auto const orig_minor = sec->minor_version()) {
      // Don't allow the minor version to be downgraded.
      sh.minor = std::max(sh.minor, orig_minor.value());
    }

    // This isn't just an optimization, it is actually a bit of a safety
    // feature. If we have an existing section header that we've previously
    // validated and we use its checksums, we can be sure that any mistake
    // in copying the data will be detected.

    // If the section number changes, the checksums *must* be recomputed,
    // since the section number is part of the payload.
    if (auto secnum = sec->section_number();
        secnum && secnum.value() == sh.number) {
      auto xxh = sec->xxh3_64_value();
      auto sha = sec->sha2_512_256_value();

      if (xxh && sha && sha->size() == sh.sha2_512_256.size()) {
        sh.xxh3_64 = xxh.value();
        std::ranges::copy(*sha, sh.sha2_512_256.data());
        return sh;
      }
    }
  }

  checksum xxh(checksum::xxh3_64);
  xxh.update(&sh.number,
             sizeof(section_header_v2) - offsetof(section_header_v2, number));
  xxh.update(range.data(), range.size());
  DWARFS_CHECK(xxh.finalize(&sh.xxh3_64), "XXH3-64 checksum failed");

  checksum sha(checksum::sha2_512_256);
  sha.update(&sh.xxh3_64,
             sizeof(section_header_v2) - offsetof(section_header_v2, xxh3_64));
  sha.update(range.data(), range.size());
  DWARFS_CHECK(sha.finalize(sh.sha2_512_256.data()),
               "SHA512/256 checksum failed");

  return sh;
}

} // namespace

template <typename LoggerPolicy>
class filesystem_writer_ final : public filesystem_writer_detail {
 public:
  using filesystem_writer_detail::physical_block_cb_type;

  filesystem_writer_(logger& lgr, std::ostream& os, worker_group& wg,
                     progress& prog, filesystem_writer_options const& options,
                     std::istream* header);
  ~filesystem_writer_() noexcept override;

  void add_default_compressor(block_compressor bc) override;
  void add_category_compressor(fragment_category::value_type cat,
                               block_compressor bc) override;
  void add_section_compressor(section_type type, block_compressor bc) override;
  compression_constraints
  get_compression_constraints(fragment_category::value_type cat,
                              std::string const& metadata) const override;
  block_compressor const& get_compressor(
      section_type type,
      std::optional<fragment_category::value_type> cat) const override;
  void configure(std::vector<fragment_category> const& expected_categories,
                 size_t max_active_slots) override;
  void configure_rewrite(size_t filesystem_size, size_t block_count) override;
  void start_write_filesystem() override;
  void copy_header(file_extents_iterable header) override;
  void write_block(fragment_category cat, shared_byte_buffer data,
                   physical_block_cb_type physical_block_cb,
                   std::optional<std::string> meta) override;
  void finish_category(fragment_category cat) override;
  void write_metadata_v2_schema(shared_byte_buffer data) override;
  void write_metadata_v2(shared_byte_buffer data) override;
  void write_history(shared_byte_buffer data) override;
  void check_block_compression(compression_type compression,
                               std::span<uint8_t const> data,
                               std::optional<fragment_category::value_type> cat,
                               std::optional<std::string> cat_metadata,
                               block_compression_info* info) override;
  void
  rewrite_section(dwarfs::internal::fs_section const& sec, file_segment segment,
                  std::optional<fragment_category::value_type> cat,
                  std::optional<std::string> cat_metadata) override;
  void rewrite_block(delayed_data_fn_type data, size_t uncompressed_size,
                     std::optional<fragment_category::value_type> cat) override;
  void write_compressed_section(fs_section const& sec,
                                file_segment segment) override;
  void flush() override;
  size_t size() const override { return image_size_; }
  bool failed() const noexcept override {
    return failed_.load(std::memory_order_acquire);
  }
  void throw_if_failed() const override;
  void abort() noexcept override;

 private:
  using block_merger_type = multi_queue_block_merger<fragment_category, fsblock,
                                                     fsblock_merger_policy>;
  using block_holder_type = block_merger_type::block_holder_type;

  void write_superblock();
  void
  write_uncompressed_section(section_type type, std::span<uint8_t const> data);
  void pad_to_alignment();
  block_compressor const&
  compressor_for_category(fragment_category::value_type cat) const;
  void
  write_block_impl(fragment_category cat, shared_byte_buffer data,
                   block_compressor const& bc, std::optional<std::string> meta,
                   physical_block_cb_type physical_block_cb);
  void rewrite_section_delayed_data(
      section_type type, delayed_data_fn_type data, size_t compressed_size,
      size_t uncompressed_size,
      std::optional<fragment_category::value_type> cat);
  void on_block_merged(block_holder_type holder);
  void write_section_impl(section_type type, shared_byte_buffer data);
  std::shared_ptr<compression_progress> ensure_progress_context_nolock();
  void write(fsblock const& fsb);
  void write(char const* data, size_t size);
  [[noreturn]] void throw_stream_error(char const* what, int err);
  void fail(std::exception_ptr error) noexcept;
  template <typename T>
  void write(T const& obj);
  void write(std::span<uint8_t const> range);
  void writer_thread();
  void push_section_index(section_type type);
  void write_section_index();
  size_t mem_used() const;

  std::ostream& os_;
  size_t image_size_{0};
  std::istream* header_;
  worker_group& wg_;
  progress& prog_;
  std::optional<block_compressor> default_bc_;
  std::unordered_map<fragment_category::value_type, block_compressor>
      category_bc_;
  std::unordered_map<section_type, block_compressor> section_bc_;
  filesystem_writer_options const options_;
  LOG_PROXY_DECL(LoggerPolicy);
  std::deque<block_holder_type> queue_;
  std::shared_ptr<compression_progress> pctx_;
  mutable std::mutex mx_;
  std::condition_variable work_available_;
  std::condition_variable space_available_;
  bool stop_requested_{false};
  std::exception_ptr error_;
  std::atomic<bool> failed_{false};
  std::thread writer_thread_;
  uint32_t section_number_{0};
  uint32_t block_number_{0};
  std::vector<uint64le_t> section_index_;
  std::ostream::pos_type header_size_{0};
  std::unique_ptr<block_merger_type> merger_;
};

// TODO: Maybe we can factor out the logic to find the right compressor
//       into something that gets passed a (section_type, category) pair?
template <typename LoggerPolicy>
filesystem_writer_<LoggerPolicy>::filesystem_writer_(
    logger& lgr, std::ostream& os, worker_group& wg, progress& prog,
    filesystem_writer_options const& options, std::istream* header)
    : os_(os)
    , header_(header)
    , wg_(wg)
    , prog_(prog)
    , options_(options)
    , LOG_PROXY_INIT(lgr) {
  if (header_) {
    if (options_.remove_header) {
      LOG_WARN << "header will not be written because remove_header is set";
    } else {
      image_size_ = header_size_ = copy_stream(*header_, os_);
    }
  }

  writer_thread_ = std::thread(&filesystem_writer_::writer_thread, this);
}

template <typename LoggerPolicy>
filesystem_writer_<LoggerPolicy>::~filesystem_writer_() noexcept {
  try {
    flush();
  } catch (...) {
    // Last resort if noone else has caught the exception before.
    if (!failed()) {
      DWARFS_PANIC(
          fmt::format("exception thrown in filesystem_writer destructor: {}",
                      exception_str(std::current_exception())));
    }
  }
}

template <typename LoggerPolicy>
void filesystem_writer_<LoggerPolicy>::writer_thread() {
  set_thread_name("writer");

  for (;;) {
    block_holder_type* holder{nullptr};

    {
      std::unique_lock lock(mx_);

      work_available_.wait(
          lock, [this] { return stop_requested_ || !queue_.empty(); });

      if (queue_.empty() || failed()) {
        break;
      }

      holder = &queue_.front();
    }

    auto& fsb = holder->value();

    try {
      fsb.wait_until_compressed();

      LOG_DEBUG << get_friendly_section_name(fsb.type()) << " ["
                << fsb.section_num() << "] compressed from "
                << size_with_unit(fsb.uncompressed_size()) << " to "
                << size_with_unit(fsb.size()) << " [" << fsb.description()
                << "] in " << time_with_unit(fsb.compression_time());

      write(fsb);
    } catch (...) {
      // Stop right away. Queued blocks are dropped once all background jobs
      // are done (see flush()).
      fail(std::current_exception());
      break;
    }

    {
      std::optional<block_holder_type> tmp;

      {
        std::lock_guard lock(mx_);
        tmp.emplace(std::move(queue_.front()));
        queue_.pop_front();
      }
    }

    space_available_.notify_all();
  }
}

template <typename LoggerPolicy>
size_t filesystem_writer_<LoggerPolicy>::mem_used() const {
  size_t s = 0;

  for (auto const& holder : queue_) {
    s += holder.value().estimated_mem_usage();
  }

  return s;
}

template <typename LoggerPolicy>
void filesystem_writer_<LoggerPolicy>::write(char const* data, size_t size) {
  errno = 0;
  os_.write(data, size);
  // Catch write errors early.
  if (!os_) [[unlikely]] {
    throw_stream_error("failed to write filesystem image", errno);
  }
  image_size_ += size;
  prog_.compressed_size += size;
}

template <typename LoggerPolicy>
template <typename T>
void filesystem_writer_<LoggerPolicy>::write(T const& obj) {
  write(reinterpret_cast<char const*>(&obj), sizeof(T));
}

template <typename LoggerPolicy>
void filesystem_writer_<LoggerPolicy>::write(std::span<uint8_t const> range) {
  write(reinterpret_cast<char const*>(range.data()), range.size());
}

template <typename LoggerPolicy>
void filesystem_writer_<LoggerPolicy>::write(fsblock const& fsb) {
  if (fsb.type() != section_type::SECTION_INDEX) {
    push_section_index(fsb.type());
  }

  write(fsb.header());
  write(fsb.data());

  if (fsb.type() == section_type::BLOCK) {
    prog_.blocks_written++;
  }
}

template <typename LoggerPolicy>
block_compressor const&
filesystem_writer_<LoggerPolicy>::compressor_for_category(
    fragment_category::value_type cat) const {
  if (auto it = category_bc_.find(cat); it != category_bc_.end()) {
    LOG_DEBUG << "using compressor (" << it->second.describe()
              << ") for category " << cat;
    return it->second;
  }
  LOG_DEBUG << "using default compressor (" << default_bc_.value().describe()
            << ") for category " << cat;
  return default_bc_.value();
}

template <typename LoggerPolicy>
std::shared_ptr<compression_progress>
filesystem_writer_<LoggerPolicy>::ensure_progress_context_nolock() {
  if (prog_.tracks_contexts() && !pctx_) {
    pctx_ = prog_.create_context<compression_progress>();
  }
  return pctx_;
}

template <typename LoggerPolicy>
void filesystem_writer_<LoggerPolicy>::write_block_impl(
    fragment_category cat, shared_byte_buffer data, block_compressor const& bc,
    std::optional<std::string> meta, physical_block_cb_type physical_block_cb) {
  DWARFS_CHECK(merger_, "filesystem_writer not configured");

  throw_if_failed();

  std::shared_ptr<compression_progress> pctx;

  if (prog_.tracks_contexts()) {
    std::lock_guard lock(mx_);

    pctx = ensure_progress_context_nolock();
  }

  LOG_DEBUG << "compressor memory usage: "
            << size_with_unit(bc.estimate_memory_usage(data.size()))
            << " (block size " << size_with_unit(data.size()) << ")";

  auto fsb = fsblock::create<raw_fsblock>(options_, section_type::BLOCK, bc,
                                          std::move(data), pctx,
                                          std::move(physical_block_cb));

  fsb.set_cancel_flag(&failed_);
  fsb.compress(wg_, std::move(meta));

  // Throws if the writer fails while we're waiting for the merger.
  merger_->add(cat, std::move(fsb));
}

template <typename LoggerPolicy>
void filesystem_writer_<LoggerPolicy>::on_block_merged(
    block_holder_type holder) {
  uint32_t number;

  {
    std::lock_guard lock(mx_);

    assert(!stop_requested_);

    // TODO: move all section_number_ stuff to writer thread
    //       we probably can't do that if we want to build
    //       metadata in the background as we need to know
    //       the section numbers for that
    number = section_number_;
    holder.value().set_section_num(section_number_++);
    auto& raw = holder.value().as<raw_fsblock>();
    raw.set_block_num(block_number_++);
    raw.build_header(wg_);

    queue_.emplace_back(std::move(holder));
  }

  LOG_DEBUG << "merged block " << number;

  work_available_.notify_one();
}

template <typename LoggerPolicy>
void filesystem_writer_<LoggerPolicy>::finish_category(fragment_category cat) {
  DWARFS_CHECK(merger_, "filesystem_writer not configured");
  merger_->finish(cat);
}

template <typename LoggerPolicy>
void filesystem_writer_<LoggerPolicy>::write_section_impl(
    section_type type, shared_byte_buffer data) {
  throw_if_failed();

  auto& bc = get_compressor(type, std::nullopt);

  uint32_t number;

  {
    std::lock_guard lock(mx_);

    assert(!stop_requested_);

    auto pctx = ensure_progress_context_nolock();
    auto fsb =
        fsblock::create<raw_fsblock>(options_, type, bc, std::move(data), pctx);

    number = section_number_;
    fsb.set_section_num(section_number_++);
    fsb.set_cancel_flag(&failed_);
    fsb.compress(wg_);
    fsb.template as<raw_fsblock>().build_header(wg_);

    queue_.emplace_back(std::move(fsb));
  }

  LOG_DEBUG << "write section " << number;

  work_available_.notify_one();
}

template <typename LoggerPolicy>
void filesystem_writer_<LoggerPolicy>::check_block_compression(
    compression_type compression, std::span<uint8_t const> data,
    std::optional<fragment_category::value_type> cat,
    std::optional<std::string> cat_metadata, block_compression_info* info) {
  auto const& bc = cat ? compressor_for_category(*cat) : default_bc_.value();

  block_decompressor bd(compression, data);

  if (!cat_metadata) {
    cat_metadata = bd.metadata();
  }

  if (auto reqstr = bc.metadata_requirements(); !reqstr.empty()) {
    auto req = compression_metadata_requirements<nlohmann::json>{reqstr};

    try {
      req.check(cat_metadata);
    } catch (std::exception const& e) {
      auto msg = fmt::format(
          "cannot compress {} compressed block with compressor '{}' because "
          "the following metadata requirements are not met: {}",
          get_compression_name(compression), bc.describe(), e.what());
      DWARFS_THROW(runtime_error, msg);
    }
  }

  if (info) {
    info->uncompressed_size = bd.uncompressed_size();
    info->metadata = std::move(cat_metadata);
    if (info->metadata) {
      info->constraints = bc.get_compression_constraints(*info->metadata);
    }
  }
}

template <typename LoggerPolicy>
void filesystem_writer_<LoggerPolicy>::rewrite_section_delayed_data(
    section_type type, delayed_data_fn_type data, size_t compressed_size,
    size_t uncompressed_size,
    std::optional<fragment_category::value_type> cat) {
  {
    std::unique_lock lock(mx_);

    auto pctx = ensure_progress_context_nolock();
    auto& bc = get_compressor(type, cat);
    space_available_.wait(
        lock,
        [this, this_section_mem = compressed_size +
                                  bc.estimate_memory_usage(uncompressed_size)] {
          // The writer thread no longer drains the queue after an error.
          if (queue_.empty() || error_) {
            return true;
          }

          auto mem = mem_used();

          if (mem + this_section_mem <= options_.max_queue_size) {
            return true;
          }

          LOG_VERBOSE << "waiting for queue to drain (" << queue_.size()
                      << " jobs, " << size_with_unit(mem) << " + "
                      << size_with_unit(this_section_mem) << " > "
                      << size_with_unit(options_.max_queue_size) << ")";

          return false;
        });

    if (error_) {
      std::rethrow_exception(error_);
    }

    assert(!stop_requested_);

    auto fsb = fsblock::create<rewritten_fsblock>(
        options_, type, bc, std::move(data), compressed_size, uncompressed_size,
        pctx, mx_, space_available_);

    fsb.set_section_num(section_number_++);
    fsb.set_cancel_flag(&failed_);
    fsb.compress(wg_);

    queue_.emplace_back(std::move(fsb));
  }

  work_available_.notify_one();
}

template <typename LoggerPolicy>
void filesystem_writer_<LoggerPolicy>::rewrite_section(
    dwarfs::internal::fs_section const& sec, file_segment segment,
    std::optional<fragment_category::value_type> cat,
    std::optional<std::string> cat_metadata) {
  auto const type = sec.type();
  auto const compression = sec.compression();
  segment.advise(io_advice::random); // TODO: check if this makes sense
  auto const data = sec.data(segment);
  std::optional<block_decompressor> bd;
  size_t const compressed_size{data.size()};
  size_t uncompressed_size{0};
  if (compression != compression_type::NONE) {
    bd.emplace(compression, data);
    uncompressed_size = bd->uncompressed_size();
    if (!cat_metadata) {
      cat_metadata = bd->metadata();
    }
  } else {
    uncompressed_size = data.size();
  }

  // We *must* keep the segment alive since it owns the underlying data,
  // so we move-capture it in the lambda.
  rewrite_section_delayed_data(
      type,
      [data, bd = std::move(bd), meta = std::move(cat_metadata),
       segment = std::move(segment)] mutable {
        shared_byte_buffer block;
        if (bd.has_value()) {
          block = bd->start_decompression(malloc_byte_buffer::create());
          segment.advise(io_advice::sequential);
          bd->decompress_frame(bd->uncompressed_size());
          segment.advise(io_advice::dontneed);
          bd.reset();
        } else {
          block = shared_byte_buffer(
              std::make_shared<segment_byte_buffer>(data, std::move(segment)));
        }
        return std::pair{std::move(block), meta};
      },
      compressed_size, uncompressed_size, cat);
}

template <typename LoggerPolicy>
void filesystem_writer_<LoggerPolicy>::rewrite_block(
    delayed_data_fn_type data, size_t uncompressed_size,
    std::optional<fragment_category::value_type> cat) {
  rewrite_section_delayed_data(section_type::BLOCK, std::move(data),
                               uncompressed_size, uncompressed_size, cat);
}

template <typename LoggerPolicy>
void filesystem_writer_<LoggerPolicy>::write_compressed_section(
    fs_section const& sec, file_segment segment) {
  throw_if_failed();

  {
    std::lock_guard lock(mx_);

    assert(!stop_requested_);

    auto pctx = ensure_progress_context_nolock();
    auto fsb = fsblock::create<compressed_fsblock>(options_, sec,
                                                   std::move(segment), pctx);

    fsb.set_section_num(section_number_++);
    fsb.compress(wg_);

    queue_.emplace_back(std::move(fsb));
  }

  work_available_.notify_one();
}

template <typename LoggerPolicy>
void filesystem_writer_<LoggerPolicy>::add_default_compressor(
    block_compressor bc) {
  DWARFS_CHECK(bc, "block_compressor must not be null");

  LOG_DEBUG << "adding default compressor (" << bc.describe() << ")";

  DWARFS_CHECK(!default_bc_, "default compressor registered more than once");

  default_bc_ = std::move(bc);
}

template <typename LoggerPolicy>
void filesystem_writer_<LoggerPolicy>::add_category_compressor(
    fragment_category::value_type cat, block_compressor bc) {
  DWARFS_CHECK(bc, "block_compressor must not be null");

  LOG_DEBUG << "adding compressor (" << bc.describe() << ") for category "
            << cat;

  DWARFS_CHECKF(category_bc_.emplace(cat, std::move(bc)).second,
                "compressor registered more than once for category {}", cat);
}

template <typename LoggerPolicy>
void filesystem_writer_<LoggerPolicy>::add_section_compressor(
    section_type type, block_compressor bc) {
  DWARFS_CHECK(bc, "block_compressor must not be null");

  LOG_DEBUG << "adding compressor (" << bc.describe() << ") for section type "
            << get_friendly_section_name(type);

  DWARFS_CHECK(type != section_type::SECTION_INDEX,
               "SECTION_INDEX is always uncompressed");

  if (auto reqstr = bc.metadata_requirements(); !reqstr.empty()) {
    try {
      auto req = compression_metadata_requirements<nlohmann::json>{reqstr};
      req.check(std::nullopt);
    } catch (std::exception const& e) {
      auto msg =
          fmt::format("cannot use '{}' for {} compression because compression "
                      "metadata requirements are not met: {}",
                      bc.describe(), get_friendly_section_name(type), e.what());
      DWARFS_THROW(runtime_error, msg);
    }
  }

  DWARFS_CHECKF(section_bc_.emplace(type, std::move(bc)).second,
                "compressor registered more than once for section type {}",
                get_friendly_section_name(type));
}

template <typename LoggerPolicy>
auto filesystem_writer_<LoggerPolicy>::get_compression_constraints(
    fragment_category::value_type cat, std::string const& metadata) const
    -> compression_constraints {
  return compressor_for_category(cat).get_compression_constraints(metadata);
}

template <typename LoggerPolicy>
block_compressor const& filesystem_writer_<LoggerPolicy>::get_compressor(
    section_type type, std::optional<fragment_category::value_type> cat) const {
  if (cat) {
    DWARFS_CHECK(type == section_type::BLOCK,
                 "category-specific compressors are only supported for blocks");
    return compressor_for_category(*cat);
  }

  if (auto it = section_bc_.find(type); it != section_bc_.end()) {
    return it->second;
  }

  return default_bc_.value();
}

template <typename LoggerPolicy>
void filesystem_writer_<LoggerPolicy>::configure(
    std::vector<fragment_category> const& expected_categories,
    size_t max_active_slots) {
  DWARFS_CHECK(!merger_, "filesystem_writer already configured");

  merger_ = std::make_unique<block_merger_type>(
      max_active_slots, options_.max_queue_size, expected_categories,
      [this](auto&& holder) {
        on_block_merged(std::forward<decltype(holder)>(holder));
      },
      fsblock_merger_policy{options_.worst_case_block_size});
}

template <typename LoggerPolicy>
void filesystem_writer_<LoggerPolicy>::configure_rewrite(size_t filesystem_size,
                                                         size_t block_count) {
  prog_.original_size = filesystem_size;
  prog_.filesystem_size = filesystem_size;
  prog_.block_count = block_count;
}

template <typename LoggerPolicy>
void filesystem_writer_<LoggerPolicy>::start_write_filesystem() {
  if (!options_.no_superblock && options_.no_backwards_compat) {
    write_superblock();
  }
}

template <typename LoggerPolicy>
void filesystem_writer_<LoggerPolicy>::copy_header(
    file_extents_iterable header) {
  if (options_.remove_header) {
    return;
  }

  if (header_) {
    LOG_WARN << "replacing old header";
    return;
  }

  for (auto const& ext : header) {
    for (auto const& seg : ext.segments()) {
      write(seg.span<uint8_t>());
    }
  }

  header_size_ = size();
}

template <typename LoggerPolicy>
void filesystem_writer_<LoggerPolicy>::write_uncompressed_section(
    section_type type, std::span<uint8_t const> data) {
  auto fsb = fsblock::create<compressed_fsblock>(options_, type,
                                                 compression_type::NONE, data);
  fsb.set_section_num(section_number_++);
  fsb.compress(wg_);
  fsb.wait_until_compressed();
  write(fsb);
}

template <typename LoggerPolicy>
void filesystem_writer_<LoggerPolicy>::write_superblock() {
  DWARFS_CHECK(section_number_ == 0, "superblock must be the first section");

  DWARFS_CHECK(std::has_single_bit(options_.image_size_alignment),
               "image_size_alignment must be a power of two");

  auto ed = superblock_editor::builder();

  ed.set_fs_size_alignment(options_.image_size_alignment);

  if (options_.uuid) {
    ed.set_fs_uuid(*options_.uuid);
  }

  if (!options_.fs_label.empty()) {
    ed.set_fs_label(options_.fs_label);
  }

  if (options_.digests) {
    ed.set_digests(*options_.digests);
  }

  auto buffer = ed.get_payload();

  write_uncompressed_section(section_type::SUPERBLOCK, buffer);
}

template <typename LoggerPolicy>
void filesystem_writer_<LoggerPolicy>::write_block(
    fragment_category cat, shared_byte_buffer data,
    physical_block_cb_type physical_block_cb, std::optional<std::string> meta) {
  write_block_impl(cat, std::move(data), compressor_for_category(cat.value()),
                   std::move(meta), std::move(physical_block_cb));
}

template <typename LoggerPolicy>
void filesystem_writer_<LoggerPolicy>::write_metadata_v2_schema(
    shared_byte_buffer data) {
  write_section_impl(section_type::METADATA_V2_SCHEMA, std::move(data));
}

template <typename LoggerPolicy>
void filesystem_writer_<LoggerPolicy>::write_metadata_v2(
    shared_byte_buffer data) {
  write_section_impl(section_type::METADATA_V2, std::move(data));
}

template <typename LoggerPolicy>
void filesystem_writer_<LoggerPolicy>::write_history(shared_byte_buffer data) {
  write_section_impl(section_type::HISTORY, std::move(data));
}

template <typename LoggerPolicy>
void filesystem_writer_<LoggerPolicy>::flush() {
  {
    std::lock_guard lock(mx_);

    if (stop_requested_) {
      return;
    }

    stop_requested_ = true;
  }

  work_available_.notify_one();

  writer_thread_.join();

  if (failed()) {
    // Ensure any unwritten blocks are dropped by the workers before throwing.
    LOG_INFO << "waiting for compression workers to shut down after failure";
    wg_.wait();
    throw_if_failed();
  }

  pad_to_alignment();

  if (!options_.no_section_index) {
    write_section_index();
  }

  errno = 0;
  os_.flush();
  if (!os_) {
    throw_stream_error("failed to flush filesystem image", errno);
  }
}

template <typename LoggerPolicy>
void filesystem_writer_<LoggerPolicy>::throw_stream_error(char const* what,
                                                          int err) {
  auto error = std::make_exception_ptr(
      std::system_error(err != 0 ? std::error_code(err, std::generic_category())
                                 : std::make_error_code(std::io_errc::stream),
                        what));
  // A broken output stream is always fatal.
  fail(error);
  std::rethrow_exception(error);
}

template <typename LoggerPolicy>
void filesystem_writer_<LoggerPolicy>::fail(std::exception_ptr error) noexcept {
  {
    std::lock_guard lock(mx_);

    if (error_) {
      return;
    }

    error_ = std::move(error);
    failed_.store(true, std::memory_order_release);
  }

  // Wake up all producers waiting for the writer.
  space_available_.notify_all();
  work_available_.notify_one();

  if (merger_) {
    merger_->abort();
  }
}

template <typename LoggerPolicy>
void filesystem_writer_<LoggerPolicy>::throw_if_failed() const {
  if (failed()) {
    std::lock_guard lock(mx_);
    std::rethrow_exception(error_);
  }
}

template <typename LoggerPolicy>
void filesystem_writer_<LoggerPolicy>::abort() noexcept {
  try {
    {
      std::lock_guard lock(mx_);
      stop_requested_ = true;
    }

    work_available_.notify_one();

    if (writer_thread_.joinable()) {
      writer_thread_.join();
    }

    wg_.wait();
  } catch (...) {
    DWARFS_PANIC(fmt::format("exception thrown in filesystem_writer::abort: {}",
                             exception_str(std::current_exception())));
  }
}

template <typename LoggerPolicy>
void filesystem_writer_<LoggerPolicy>::pad_to_alignment() {
  if (options_.image_size_alignment <= 1) {
    return;
  }

  auto section_index_size =
      options_.no_section_index
          ? 0
          : sizeof(section_header_v2) +
                sizeof(section_index_[0]) * (section_index_.size() + 1);
  auto total_size = (size() + section_index_size) - header_size_;
  auto misalignment = total_size % options_.image_size_alignment;

  if (misalignment != 0) {
    total_size += sizeof(section_header_v2);

    if (!options_.no_section_index) {
      section_index_size += sizeof(section_index_[0]);
      total_size += sizeof(section_index_[0]);
    }

    misalignment = total_size % options_.image_size_alignment;

    auto const padding_needed = (options_.image_size_alignment - misalignment) %
                                options_.image_size_alignment;
    std::vector<uint8_t> padding(padding_needed, 0);
    write_uncompressed_section(section_type::PADDING, padding);
  }
}

template <typename LoggerPolicy>
void filesystem_writer_<LoggerPolicy>::push_section_index(section_type type) {
  section_index_.emplace_back((static_cast<uint64_t>(type) << 48) |
                              static_cast<uint64_t>(size() - header_size_));
}

template <typename LoggerPolicy>
void filesystem_writer_<LoggerPolicy>::write_section_index() {
  push_section_index(section_type::SECTION_INDEX);
  auto data = std::span(reinterpret_cast<uint8_t*>(section_index_.data()),
                        sizeof(section_index_[0]) * section_index_.size());

  write_uncompressed_section(section_type::SECTION_INDEX, data);
}

} // namespace internal

filesystem_writer::filesystem_writer(std::ostream& os, logger& lgr,
                                     thread_pool& pool, writer_progress& prog)
    : filesystem_writer(os, lgr, pool, prog, {}) {}

filesystem_writer::filesystem_writer(std::ostream& os, logger& lgr,
                                     thread_pool& pool, writer_progress& prog,
                                     filesystem_writer_options const& options,
                                     std::istream* header)
    : impl_{make_unique_logging_object<internal::filesystem_writer_detail,
                                       internal::filesystem_writer_,
                                       default_logger_policy>(
          lgr, os, pool.get_worker_group(), prog.get_internal(), options,
          header)} {}

filesystem_writer::~filesystem_writer() noexcept = default;
filesystem_writer::filesystem_writer(filesystem_writer&&) noexcept = default;
filesystem_writer&
filesystem_writer::operator=(filesystem_writer&&) noexcept = default;

void filesystem_writer::add_default_compressor(block_compressor bc) {
  impl_->add_default_compressor(std::move(bc));
}

void filesystem_writer::add_category_compressor(
    fragment_category::value_type cat, block_compressor bc) {
  impl_->add_category_compressor(cat, std::move(bc));
}

void filesystem_writer::add_section_compressor(section_type type,
                                               block_compressor bc) {
  impl_->add_section_compressor(type, std::move(bc));
}

} // namespace dwarfs::writer
