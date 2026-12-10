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

#pragma once

#include <atomic>
#include <exception>
#include <filesystem>
#include <functional>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <set>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <variant>
#include <vector>

#include <dwarfs/device_number.h>
#include <dwarfs/file_access.h>
#include <dwarfs/file_stat.h>
#include <dwarfs/file_view.h>
#include <dwarfs/os_access.h>
#include <dwarfs/portability/jthread.h>
#include <dwarfs/terminal.h>
#include <dwarfs/tool/iolayer.h>
#include <dwarfs/types.h>
#include <dwarfs/writer/entry_filter.h>

#include "test_file_data.h"

#if defined(__has_feature)
#if __has_feature(address_sanitizer)
#define DWARFS_TEST_RUNNING_ON_ASAN 1
#endif
#if __has_feature(thread_sanitizer)
#define DWARFS_TEST_RUNNING_ON_TSAN 1
#endif
#if __has_feature(memory_sanitizer)
#define DWARFS_TEST_RUNNING_ON_MSAN 1
#endif
#endif

namespace dwarfs::test {

extern std::error_code const kMlockQuotaError;

static constexpr device_number kNoRdev{0, 0};

struct simplestat {
  struct timespec_wrapper {
    constexpr timespec_wrapper() = default;
    constexpr explicit(false) timespec_wrapper(file_stat::time_type s)
        : ts{s, 0} {}
    constexpr timespec_wrapper(file_stat::time_type s, uint32_t ns)
        : ts{s, ns} {}

    file_stat::timespec_type ts;
  };

  file_stat::ino_type ino{0};
  file_stat::mode_type mode{0};
  file_stat::nlink_type nlink{1};
  file_stat::uid_type uid{0};
  file_stat::gid_type gid{0};
  file_stat::off_type size{0};
  device_number rdev{0, 0};
  timespec_wrapper atim{};
  timespec_wrapper mtim{};
  timespec_wrapper ctim{};
  std::optional<file_stat::off_type> allocated_size{};
  file_stat::dev_type dev{0};

  posix_file_type::value type() const {
    return static_cast<posix_file_type::value>(mode & posix_file_type::mask);
  }
};

struct add_file_options {
  std::optional<file_stat::ino_type> ino{};
  std::optional<file_stat::nlink_type> nlink{};
  std::optional<file_stat::timespec_type> atim{};
  std::optional<file_stat::timespec_type> mtim{};
  std::optional<file_stat::timespec_type> ctim{};
  std::optional<file_stat::dev_type> dev{};
};

class os_access_mock : public os_access {
 private:
  struct mock_directory;
  struct mock_dirent;

 public:
  using value_variant_type =
      std::variant<std::monostate, std::string, test_file_data,
                   std::function<std::string()>,
                   std::unique_ptr<mock_directory>>;

  using executable_resolver_type =
      std::function<std::filesystem::path(std::filesystem::path const&)>;

  using thread_get_cpu_time_type = std::function<std::chrono::nanoseconds(
      std::thread::id tid, std::error_code& ec)>;

  os_access_mock();
  ~os_access_mock();

  static std::shared_ptr<os_access_mock> create_test_instance();

  file_size_t size() const;

  void
  add_entries(std::span<std::pair<std::string_view, simplestat> const> entries,
              std::function<std::string(std::string_view)> link_resolver = {});

  void add(std::filesystem::path const& path, simplestat const& st);
  void add(std::filesystem::path const& path, simplestat const& st,
           std::string const& contents);
  void add(std::filesystem::path const& path, simplestat const& st,
           test_file_data const& data);
  void add(std::filesystem::path const& path, simplestat const& st,
           std::function<std::string()> generator);

  void
  add_dir(std::filesystem::path const& path, add_file_options const& opts = {});
  void add_symlink(std::filesystem::path const& path,
                   std::filesystem::path const& target,
                   add_file_options const& opts = {});
  simplestat add_file(std::filesystem::path const& path, file_size_t size,
                      bool random = false, add_file_options const& opts = {});
  simplestat
  add_file(std::filesystem::path const& path, std::string const& contents,
           add_file_options const& opts = {});
  simplestat
  add_file(std::filesystem::path const& path, test_file_data const& data,
           add_file_options const& opts = {});
  void
  add_file_sync(std::filesystem::path const& path, std::string const& contents);

  void add_local_files(std::filesystem::path const& path);

  void set_access_fail(std::filesystem::path const& path);
  void set_open_fail(std::filesystem::path const& path);
  bool is_open_fail(std::filesystem::path const& path) const;

  void set_map_file_error(std::span<std::filesystem::path const> paths,
                          std::exception_ptr ep, int after_n_attempts = 0);
  void set_map_file_error(std::filesystem::path const& path,
                          std::exception_ptr ep, int after_n_attempts = 0) {
    set_map_file_error(std::span<std::filesystem::path const>{&path, 1}, ep,
                       after_n_attempts);
  }
  void set_map_file_delay(std::filesystem::path const& path,
                          std::chrono::nanoseconds delay);

  void set_map_file_delay_min_size(file_size_t size) {
    map_file_delay_min_size_ = size;
  }

  void set_thread_get_cpu_time_impl(
      std::optional<thread_get_cpu_time_type> impl = std::nullopt) {
    thread_get_cpu_time_impl_ = std::move(impl);
  }

  void setenv(std::string name, std::string value);

  std::unique_ptr<dir_reader>
  opendir(std::filesystem::path const& path) const override;

  file_stat symlink_info(std::filesystem::path const& path) const override;
  std::filesystem::path
  read_symlink(std::filesystem::path const& path) const override;

  file_view open_file_opts(std::filesystem::path const& path,
                           open_file_options const& options) const override;
  readonly_memory_mapping map_empty_readonly(size_t size) const override;
  memory_mapping map_empty(size_t size) const override;

  int access(std::filesystem::path const&, int) const override;

  std::filesystem::path
  canonical(std::filesystem::path const& path) const override;
  std::filesystem::path strict_canonical(std::filesystem::path const& path,
                                         std::error_code& ec) const override;

  std::filesystem::path current_path() const override;

  std::optional<std::string> getenv(std::string_view name) const override;

  void thread_set_affinity(std::thread::id tid, std::span<int const> cpus,
                           std::error_code& ec) const override;

  std::chrono::nanoseconds
  thread_get_cpu_time(std::thread::id tid, std::error_code& ec) const override;

  std::filesystem::path
  find_executable(std::filesystem::path const& name) const override;

  std::chrono::nanoseconds native_file_time_resolution() const override {
    return native_file_time_resolution_;
  }

  void set_native_file_time_resolution(std::chrono::nanoseconds res) {
    native_file_time_resolution_ = res;
  }

  void set_executable_resolver(executable_resolver_type resolver);

  std::set<std::filesystem::path> get_failed_paths() const;

  void set_dir_reader_delay(std::chrono::nanoseconds delay) {
    dir_reader_delay_ = delay;
  }

  std::vector<
      std::tuple<std::thread::id, std::vector<int>>> mutable set_affinity_calls;

 private:
  struct error_info {
    std::exception_ptr ep{};
    std::atomic<int> mutable remaining_successful_attempts{0};
  };

  simplestat make_simplestat(add_file_options const& opts);
  simplestat make_reg_simplestat(add_file_options const& opts);
  static std::vector<std::string> splitpath(std::filesystem::path const& path);
  struct mock_dirent* find(std::filesystem::path const& path) const;
  struct mock_dirent* find(std::vector<std::string> parts) const;
  void add_internal(std::filesystem::path const& path, simplestat const& st,
                    value_variant_type var, bool sync = false);

  using file_id_type = std::pair<file_stat::dev_type, file_stat::ino_type>;

  std::mutex mutable mx_;
  std::unique_ptr<mock_dirent> root_;
  std::map<file_id_type, value_variant_type> file_contents_;
  size_t ino_{1000000};
  std::set<std::filesystem::path> access_fail_set_;
  std::map<std::filesystem::path, std::shared_ptr<error_info>> map_file_errors_;
  std::map<std::string, std::string> env_;
  std::shared_ptr<os_access> real_os_;
  executable_resolver_type executable_resolver_;
  std::chrono::nanoseconds dir_reader_delay_{0};
  std::map<std::filesystem::path, std::chrono::nanoseconds> map_file_delays_;
  file_size_t map_file_delay_min_size_{0};
  std::chrono::nanoseconds native_file_time_resolution_{1};
  std::optional<thread_get_cpu_time_type> thread_get_cpu_time_impl_;
};

struct filter_transformer_data {
  struct entry_data {
    entry_data(writer::entry_interface const& ei)
        : path{ei.unix_dpath()} {}

    std::string path;
  };

  std::vector<entry_data> filter_calls;
};

class mock_filter : public writer::entry_filter {
 public:
  mock_filter(std::shared_ptr<filter_transformer_data> data)
      : data_{std::move(data)} {}

  writer::filter_action
  filter(writer::entry_interface const& ei) const override {
    data_->filter_calls.emplace_back(ei);
    return writer::filter_action::keep;
  }

 private:
  std::shared_ptr<filter_transformer_data> data_;
};

class test_terminal : public terminal {
 public:
  test_terminal();

  void set_fancy(bool fancy) { fancy_ = fancy; }
  void set_is_tty(bool is_tty) { is_tty_ = is_tty; }
  void set_width(size_t width) { dimensions_.columns = width; }
  void set_height(size_t height) { dimensions_.rows = height; }

  terminal_dimensions dimensions() const override;
  bool is_tty(std::ostream& os) const override;
  bool is_fancy() const override;
  std::string_view bgcolor(termcolor color) const override;
  std::string_view color(termcolor color, termstyle style) const override;
  std::string colored(std::string text, termcolor color, bool enable,
                      termstyle style) const override;
  std::string_view carriage_return() const override;
  std::string_view rewind_line() const override;
  std::string_view clear_line() const override;

 private:
  bool fancy_{false};
  bool is_tty_{false};
  terminal_dimensions dimensions_{80, 24};
};

class test_file_access : public file_access {
 public:
  bool exists(std::filesystem::path const& path) const override;
  bool
  equivalent(std::filesystem::path const& p1, std::filesystem::path const& p2,
             std::error_code& ec) const override;

  std::unique_ptr<input_stream> open_input(std::filesystem::path const& path,
                                           std::error_code& ec) const override;
  std::unique_ptr<input_stream>
  open_input(std::filesystem::path const& path) const override;

  std::unique_ptr<input_stream>
  open_input_binary(std::filesystem::path const& path,
                    std::error_code& ec) const override;
  std::unique_ptr<input_stream>
  open_input_binary(std::filesystem::path const& path) const override;

  std::unique_ptr<output_stream>
  open_output(std::filesystem::path const& path,
              std::error_code& ec) const override;
  std::unique_ptr<output_stream>
  open_output(std::filesystem::path const& path) const override;

  std::unique_ptr<output_stream>
  open_output_binary(std::filesystem::path const& path,
                     std::error_code& ec) const override;
  std::unique_ptr<output_stream>
  open_output_binary(std::filesystem::path const& path) const override;

  std::unique_ptr<input_output_stream>
  open(std::filesystem::path const& path,
       std::ios_base::openmode mode) const override;
  std::unique_ptr<input_output_stream>
  open(std::filesystem::path const& path, std::ios_base::openmode mode,
       std::error_code& ec) const override;

  void set_file(std::filesystem::path const& path, std::string contents) const;
  std::optional<std::string> get_file(std::filesystem::path const& path) const;

  size_t output_binary_open_count() const { return output_binary_open_count_; }

  void
  set_open_error(std::filesystem::path const& path, std::error_code ec) const;
  void
  set_close_error(std::filesystem::path const& path, std::error_code ec) const;

  std::optional<std::error_code>
  get_open_error(std::filesystem::path const& path) const;
  std::optional<std::error_code>
  get_close_error(std::filesystem::path const& path) const;

  // TODO: this is a hack; os_access_mock and test_file_access should ideally
  //       be merged into a single class
  void sync_files_to(os_access_mock& os);

 private:
  std::map<std::filesystem::path, std::string> mutable files_;
  std::map<std::filesystem::path, std::error_code> mutable open_errors_;
  std::map<std::filesystem::path, std::error_code> mutable close_errors_;
  mutable size_t output_binary_open_count_{0};
  os_access_mock* sync_os_{nullptr};
};

class test_iolayer {
 public:
  test_iolayer();
  test_iolayer(std::shared_ptr<os_access const> os);
  test_iolayer(std::shared_ptr<os_access const> os,
               std::shared_ptr<file_access const> fa);
  ~test_iolayer();

  tool::iolayer const& get();

  std::string out() const;
  std::string err() const;

  void use_real_terminal(bool use);
  void set_in(std::string in);
  void set_terminal_is_tty(bool is_tty);
  void set_terminal_fancy(bool fancy);
  void set_terminal_width(size_t width);
  void set_terminal_height(size_t height);

  std::istream& in_stream() { return in_; }
  std::ostream& out_stream() { return out_; }
  std::ostream& err_stream() { return err_; }

 private:
  std::shared_ptr<os_access const> os_;
  std::shared_ptr<test_terminal> term_;
  std::shared_ptr<file_access const> fa_;
  std::istringstream in_;
  std::ostringstream out_;
  std::ostringstream err_;
  std::unique_ptr<tool::iolayer> iol_;
  std::shared_ptr<terminal const> real_term_;
};

// Avoid std::async (https://github.com/microsoft/STL/issues/6583)
template <typename F>
auto run_async(compat::jthread& thread, F&& fn) {
  std::packaged_task task(std::forward<F>(fn));
  auto future = task.get_future();
  thread = compat::jthread(std::move(task));
  return future;
}

extern std::map<std::string, simplestat> statmap;

std::optional<std::filesystem::path> find_binary(std::string_view name);

std::span<std::pair<simplestat, std::string_view> const> test_dirtree();

std::vector<std::string> parse_args(std::string_view args);

std::string create_random_string(size_t size, uint8_t min, uint8_t max,
                                 std::mt19937_64& gen);
std::string create_random_string(size_t size, std::mt19937_64& gen);
std::string create_random_string(size_t size, size_t seed = 0);

std::vector<
    std::pair<std::string, std::unordered_map<std::string, std::string>>>
parse_mtree(std::string_view mtree);

file_view make_real_file_view(std::filesystem::path const& path);

struct archive_format_info {
  std::string_view name;
  bool supports_devices;
  bool supports_specials;
  bool is_disk{false};
};

std::ostream& operator<<(std::ostream& os, archive_format_info const& info);

std::span<archive_format_info const>
supported_libarchive_formats(bool with_disk = false);

bool skip_slow_tests();

#define DWARFS_SLOW_TEST()                                                     \
  do {                                                                         \
    if (::dwarfs::test::skip_slow_tests()) {                                   \
      GTEST_SKIP() << "skipping slow test";                                    \
    }                                                                          \
  } while (0)

#define DWARFS_SLOW_FIXTURE                                                    \
  void SetUp() override { DWARFS_SLOW_TEST(); }

} // namespace dwarfs::test
