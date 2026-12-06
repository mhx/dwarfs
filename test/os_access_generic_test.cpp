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

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <latch>
#include <random>
#include <sstream>
#include <string>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#ifdef _WIN32
#include <dwarfs/portability/windows.h>
#else
#include <pthread.h>
#include <sys/resource.h>
#endif

#ifdef __FreeBSD__
#include <pthread_np.h>
#endif

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <dwarfs/binary_literals.h>
#include <dwarfs/detail/scoped_env.h>
#include <dwarfs/file_util.h>
#include <dwarfs/os_access_generic.h>

#include <dwarfs/internal/os_access_generic_data.h>
#include <dwarfs/internal/thread_util.h>

#include "sparse_file_builder.h"
#include "test_helpers.h"

using namespace dwarfs::binary_literals;
using dwarfs::internal::os_access_generic_data;

using testing::ElementsAre;
using testing::Property;
using testing::Throws;

namespace fs = std::filesystem;

namespace {

class test_env {
 public:
  void set(std::string const& var, std::string const& value) {
    vars_[var] = value;
  }

  char const* operator()(char const* var) const {
    auto const it = vars_.find(var);
    return it == vars_.end() ? nullptr : it->second.c_str();
  }

 private:
  std::unordered_map<std::string, std::string> vars_;
};

#if !(defined(_WIN32) || defined(__APPLE__))
std::vector<int> get_affinity(std::thread::id tid) {
  cpu_set_t cpuset;
  CPU_ZERO(&cpuset);

  auto handle = dwarfs::internal::std_to_pthread_id(tid);

  if (pthread_getaffinity_np(handle, sizeof(cpu_set_t), &cpuset) != 0) {
    throw std::runtime_error("pthread_getaffinity_np failed");
  }

  std::vector<int> result;

  for (int i = 0; i < CPU_SETSIZE; ++i) {
    if (CPU_ISSET(i, &cpuset)) {
      result.push_back(i);
    }
  }

  return result;
}
#endif

std::chrono::nanoseconds process_cpu_time() {
#ifdef _WIN32
  FILETIME create{}, exit{}, kernel{}, user{};
  if (!::GetProcessTimes(::GetCurrentProcess(), &create, &exit, &kernel,
                         &user)) {
    throw std::system_error(::GetLastError(), std::system_category(),
                            "GetProcessTimes failed");
  }

  ULARGE_INTEGER k{}, u{};
  k.LowPart = kernel.dwLowDateTime;
  k.HighPart = kernel.dwHighDateTime;
  u.LowPart = user.dwLowDateTime;
  u.HighPart = user.dwHighDateTime;

  // FILETIME durations are in 100-ns units
  unsigned long long total_100ns = k.QuadPart + u.QuadPart;
  return std::chrono::nanoseconds(total_100ns * 100ull);
#else
  struct rusage usage{};
  if (getrusage(RUSAGE_SELF, &usage) != 0) {
    throw std::system_error(errno, std::system_category(), "getrusage failed");
  }

  auto const sec = static_cast<unsigned long long>(usage.ru_utime.tv_sec) +
                   static_cast<unsigned long long>(usage.ru_stime.tv_sec);
  auto const usec = static_cast<unsigned long long>(usage.ru_utime.tv_usec) +
                    static_cast<unsigned long long>(usage.ru_stime.tv_usec);

  return std::chrono::seconds(sec) + std::chrono::microseconds(usec);
#endif
}

} // namespace

TEST(os_access_generic_data, empty_environment) {
  test_env env;
  std::ostringstream err;

  os_access_generic_data data{err, env};

  EXPECT_TRUE(err.str().empty());
  EXPECT_EQ(data.max_eager_read_size(), 64_KiB);

  if constexpr (sizeof(void*) == 4) {
    EXPECT_EQ(data.fv_opts().max_eager_map_size, 32_MiB);
  } else {
    EXPECT_EQ(data.fv_opts().max_eager_map_size, 1_TiB);
  }
}

TEST(os_access_generic_data, valid_max_eager_map_size) {
  test_env env;
  env.set("DWARFS_IOLAYER_OPTS", "max_eager_map_size=64M");
  std::ostringstream err;

  os_access_generic_data data{err, env};

  EXPECT_TRUE(err.str().empty());
  EXPECT_EQ(data.fv_opts().max_eager_map_size, 64_MiB);
}

TEST(os_access_generic_data, valid_max_eager_map_size_unlimited) {
  test_env env;
  env.set("DWARFS_IOLAYER_OPTS", "max_eager_map_size=unlimited");
  std::ostringstream err;

  os_access_generic_data data{err, env};

  EXPECT_TRUE(err.str().empty());
  // regardless of architecture
  EXPECT_FALSE(data.fv_opts().max_eager_map_size.has_value());
}

TEST(os_access_generic_data, invalid_max_eager_map_size) {
  test_env env;
  env.set("DWARFS_IOLAYER_OPTS", "max_eager_map_size=123foo");
  std::ostringstream err;

  os_access_generic_data data{err, env};

  if constexpr (sizeof(void*) == 4) {
    EXPECT_EQ(data.fv_opts().max_eager_map_size, 32_MiB);
  } else {
    EXPECT_EQ(data.fv_opts().max_eager_map_size, 1_TiB);
  }

  EXPECT_THAT(err.str(), testing::HasSubstr(
                             "warning: ignoring invalid DWARFS_IOLAYER_OPTS "
                             "option 'max_eager_map_size'"));
}

TEST(os_access_generic_data, max_eager_read_size) {
  for (auto const& [value, expected] :
       std::vector<std::pair<std::string, dwarfs::file_size_t>>{
           {"0", 0},
           {"0g", 0},
           {"123", 123},
           {"16K", 16_KiB},
           {"1048575", 1_MiB - 1},
           {"1048576", 1_MiB},
           {"1024k", 1_MiB},
           {"1m", 1_MiB},
           {"1M", 1_MiB}}) {
    test_env env;
    env.set("DWARFS_IOLAYER_OPTS", "max_eager_read_size=" + value);
    std::ostringstream err;
    os_access_generic_data data{err, env};

    EXPECT_TRUE(err.str().empty());
    EXPECT_EQ(data.max_eager_read_size(), expected);
  }
}

TEST(os_access_generic_data, invalid_max_eager_read_size) {
  for (auto const* value :
       {"", "-1", "123foo", "unlimited", "1048577", "1025k", "2m", "1g", "1t",
        "9223372036854775808", "18014398509481984K", "18014398509481985K",
        "-18014398509481983K", "16777216T", "1048576t"}) {
    test_env env;
    env.set("DWARFS_IOLAYER_OPTS", std::string{"max_eager_read_size="} + value);
    std::ostringstream err;
    os_access_generic_data data{err, env};

    EXPECT_EQ(data.max_eager_read_size(), 64_KiB);
    EXPECT_THAT(err.str(), testing::HasSubstr(
                               "warning: ignoring invalid DWARFS_IOLAYER_OPTS "
                               "option 'max_eager_read_size'"));
  }
}

TEST(os_access_generic_data, unknown_option) {
  test_env env;
  env.set("DWARFS_IOLAYER_OPTS", "foo=bar");
  std::ostringstream err;

  os_access_generic_data data{err, env};

  if constexpr (sizeof(void*) == 4) {
    EXPECT_EQ(data.fv_opts().max_eager_map_size, 32_MiB);
  } else {
    EXPECT_EQ(data.fv_opts().max_eager_map_size, 1_TiB);
  }

  EXPECT_THAT(
      err.str(),
      testing::HasSubstr(
          "warning: ignoring unknown DWARFS_IOLAYER_OPTS option 'foo'"));
}

TEST(os_access_generic_data, extra_options) {
  test_env env;
  env.set("DWARFS_IOLAYER_OPTS", "foo=bar,max_eager_map_size=64K,someflag");
  std::ostringstream err;

  os_access_generic_data data{err, env};

  EXPECT_EQ(data.fv_opts().max_eager_map_size, 64_KiB);

  EXPECT_THAT(
      err.str(),
      testing::HasSubstr(
          "warning: ignoring unknown DWARFS_IOLAYER_OPTS option 'foo'"));

  EXPECT_THAT(
      err.str(),
      testing::HasSubstr(
          "warning: ignoring unknown DWARFS_IOLAYER_OPTS option 'someflag'"));
}

TEST(os_access_generic, set_thread_affinity) {
#if defined(_WIN32) || defined(__APPLE__)
  GTEST_SKIP() << "thread_set_affinity not supported on this platform";
#else
  auto const num_cpus = std::thread::hardware_concurrency();

  if (num_cpus < 2) {
    GTEST_SKIP() << "This test requires at least two CPUs";
  }

  auto const tid = std::this_thread::get_id();
  auto const original_cpus = get_affinity(tid);

  EXPECT_GT(original_cpus.size(), 0);
  EXPECT_LE(original_cpus.size(), num_cpus);

  dwarfs::os_access_generic os;

  std::vector<int> set_cpus;
  for (size_t i = 1; i < num_cpus; i += 2) {
    set_cpus.push_back(static_cast<int>(i));
  }

  std::error_code ec;
  os.thread_set_affinity(tid, set_cpus, ec);

  EXPECT_FALSE(ec) << ec.message();

  auto const new_cpus = get_affinity(tid);
  EXPECT_THAT(new_cpus, testing::ElementsAreArray(set_cpus));

  // restore original affinity
  os.thread_set_affinity(tid, original_cpus, ec);
  EXPECT_FALSE(ec) << ec.message();

  auto const restored_cpus = get_affinity(tid);
  EXPECT_THAT(restored_cpus, testing::ElementsAreArray(original_cpus));
#endif
}

TEST(os_access_generic, get_thread_cpu_time) {
  using namespace std::chrono_literals;
  std::latch loop_done(1);
  std::latch exit_thread(1);

  std::thread burn_cpu([&] {
    auto const end = process_cpu_time() + 60ms;
    while (process_cpu_time() < end) {
      // burn CPU
    }
    loop_done.count_down();
    exit_thread.wait();
  });

  loop_done.wait();

  dwarfs::os_access_generic os;
  std::error_code ec;

  auto const cpu_time = os.thread_get_cpu_time(burn_cpu.get_id(), ec);

  EXPECT_FALSE(ec) << ec.message();

  exit_thread.count_down();
  burn_cpu.join();

  EXPECT_GE(cpu_time, 40ms);

#ifdef _WIN32
  EXPECT_LE(cpu_time, 120ms);
#else
  EXPECT_LE(cpu_time, 80ms);
#endif
}

TEST(os_access_generic, map_empty_readonly) {
  dwarfs::os_access_generic os;

  auto mapping = os.map_empty_readonly(12345);

  EXPECT_TRUE(mapping.valid());
  EXPECT_EQ(mapping.size(), 12345);

  auto span = mapping.const_span<uint8_t>();
  EXPECT_EQ(span.size(), 12345);

  // mapping should be all zeroes
  EXPECT_THAT(span, testing::Each(0));
}

TEST(os_access_generic, getenv) {
  static constexpr auto test_var{"_DWARFS_OS_ACCESS_TEST_"};
  dwarfs::detail::scoped_env env;

  ASSERT_NO_THROW(env.unset(test_var));

  dwarfs::os_access_generic os;

  {
    auto value = os.getenv(test_var);
    EXPECT_FALSE(value.has_value());
  }

  ASSERT_NO_THROW(env.set(test_var, "some_value"));

  {
    auto value = os.getenv(test_var);
    ASSERT_TRUE(value.has_value());
    EXPECT_EQ(*value, "some_value");
  }

#ifndef _WIN32
  ASSERT_NO_THROW(env.set(test_var, ""));

  {
    auto value = os.getenv(test_var);
    ASSERT_TRUE(value.has_value());
    EXPECT_EQ(*value, "");
  }
#endif

  ASSERT_NO_THROW(env.unset(test_var));

  {
    auto value = os.getenv(test_var);
    EXPECT_FALSE(value.has_value());
  }
}

#ifndef _WIN32
TEST(os_access_generic, dir_reader_prefetched_metadata) {
  using namespace dwarfs;
  temporary_directory td;
  auto const dir = td.path() / "dir";
  fs::create_directory(dir);
  write_file(dir / "regular", "hello");
  fs::create_symlink("regular", dir / "symlink");

  os_access_generic os;
  auto reader = os.opendir(dir);
  size_t count = 0;

  for (;;) {
    auto entry = reader->read(directory_metadata::full);
    ASSERT_TRUE(entry.has_value()) << entry.error().message();
    if (!*entry) {
      break;
    }
    ASSERT_TRUE((*entry)->metadata.has_value());
    ASSERT_TRUE((*entry)->metadata->has_value());
    auto const& metadata = (*entry)->metadata->value();
    auto const expected = os.symlink_info((*entry)->path);
    EXPECT_EQ(expected.type(), metadata.type());
    EXPECT_EQ(expected.mode(), metadata.mode());
    EXPECT_EQ(expected.size(), metadata.size());
    EXPECT_EQ(expected.ino(), metadata.ino());
    EXPECT_EQ(expected.nlink(), metadata.nlink());
#if defined(__s390x__) && defined(DWARFS_CROSSCOMPILING_EMULATOR)
    // S390x qemu user emulation does not support nanosecond timestamps.
    // See https://github.com/bytecodealliance/rustix/pull/282/files
    EXPECT_EQ(expected.mtime(), metadata.mtime());
#else
    EXPECT_EQ(expected.mtimespec(), metadata.mtimespec());
#endif
    ++count;
  }

  EXPECT_EQ(2, count);
}
#endif

TEST(os_access_generic, symlink_info_deferred_error) {
  using namespace dwarfs;
  temporary_directory td;
  os_access_generic os;

  auto good = os.symlink_info(td.path());
  EXPECT_FALSE(good.error());

  auto missing = os.symlink_info(td.path() / "no_such_entry");
  EXPECT_TRUE(missing.error());
  EXPECT_THROW(missing.type(), std::system_error);
}

TEST(os_access_generic, canonical_and_strict_canonical) {
  using namespace dwarfs;
  temporary_directory td;
  auto const base = fs::canonical(td.path());
  auto const target = base / "target";
  auto const good = base / "good";
  auto const dangling = base / "dangling";
  auto const loop_a = base / "loop-a";
  auto const loop_b = base / "loop-b";
  auto const not_a_dir = base / "good" / "sub";
  auto const new_output = base / "does-not-exist-yet.tar";

  write_file(target, "data");
  fs::create_symlink("target", good);
  fs::create_symlink("missing", dangling);
  fs::create_symlink("loop-b", loop_a);
  fs::create_symlink("loop-a", loop_b);

  os_access_generic os;

  auto add_prefix = [](std::filesystem::path p) {
#ifdef _WIN32
    p = std::filesystem::path(L"\\\\?\\" + p.wstring());
#endif
    return p;
  };

  // best effort
  EXPECT_EQ(add_prefix(target), os.canonical(good));

  for (auto const& path : {dangling, loop_a, not_a_dir, new_output}) {
    SCOPED_TRACE(path);
    fs::path resolved;
    EXPECT_NO_THROW(resolved = os.canonical(path));
    EXPECT_EQ(add_prefix(path), resolved);
  }

  for (auto const& link : {dangling, loop_a}) {
    SCOPED_TRACE(link);
    EXPECT_EQ(posix_file_type::symlink,
              os.symlink_info(os.canonical(link)).type());
  }

  // strict
  {
    std::error_code ec;
    auto const resolved = os.strict_canonical(good, ec);
    ASSERT_FALSE(ec) << ec.message();
    EXPECT_EQ(add_prefix(target), resolved);
  }

  for (auto const& [path, expected] :
       std::initializer_list<std::pair<fs::path, std::errc>>{
           {dangling, std::errc::no_such_file_or_directory},
           {loop_a, std::errc::too_many_symbolic_link_levels},
           {not_a_dir, std::errc::not_a_directory},
           {new_output, std::errc::no_such_file_or_directory},
       }) {
    SCOPED_TRACE(path);
    std::error_code ec;
    auto const resolved = os.strict_canonical(path, ec);
#ifdef _WIN32
    EXPECT_TRUE(ec);
#else
    EXPECT_TRUE(ec == expected)
        << ec.message() << " != " << std::make_error_code(expected).message();
#endif
    EXPECT_TRUE(resolved.empty());
  }
}

TEST(os_access_generic, symlink_info) {
  using namespace dwarfs;

  temporary_directory td;
  auto const granularity =
      test::sparse_file_builder::hole_granularity(td.path());

  if (!granularity.has_value()) {
    GTEST_SKIP() << "filesystem does not support sparse files";
  }

  std::mt19937_64 rng(42);

  auto const dir = td.path() / "dir";
  auto const file = td.path() / "some_file";
  auto const symlink = td.path() / "some_symlink";
  auto const hardlink = td.path() / "some_hardlink";
  auto const sparse = td.path() / "sparse_file";
  auto const exe_like = td.path() / "some.exe";

  fs::create_directory(dir);
  write_file(file, "hello");
  fs::create_symlink("some_file", symlink);
  fs::create_hard_link(file, hardlink);

  auto sfb = test::sparse_file_builder::create(sparse);
  sfb.truncate(3 * granularity.value());
  sfb.write_data(0, test::create_random_string(granularity.value(), rng));
  sfb.write_data(2 * granularity.value(),
                 test::create_random_string(granularity.value(), rng));
  sfb.punch_hole(granularity.value(), granularity.value());
  sfb.commit();

  write_file(exe_like, "something executable");
  fs::permissions(exe_like,
                  fs::perms::owner_exec | fs::perms::group_exec |
                      fs::perms::others_exec,
                  fs::perm_options::add);

  dwarfs::os_access_generic os;

  auto const st_dir = os.symlink_info(dir);
  auto const st_file = os.symlink_info(file);
  auto const st_symlink = os.symlink_info(symlink);
  auto const st_hardlink = os.symlink_info(hardlink);
  auto const st_sparse = os.symlink_info(sparse);
  auto const st_exe_like = os.symlink_info(exe_like);

  auto is_executable = [](auto const& st) {
    return (fs::perms(st.permissions()) & fs::perms::owner_exec) !=
           fs::perms::none;
  };

  EXPECT_TRUE(st_dir.is_directory());
  EXPECT_TRUE(st_file.is_regular_file());
  EXPECT_TRUE(st_symlink.is_symlink());
  EXPECT_TRUE(st_hardlink.is_regular_file());
  EXPECT_TRUE(st_sparse.is_regular_file());
  EXPECT_TRUE(st_exe_like.is_regular_file());

  EXPECT_GE(st_dir.nlink(), 1);
  EXPECT_EQ(2, st_file.nlink());
  EXPECT_EQ(2, st_hardlink.nlink());
  EXPECT_EQ(1, st_sparse.nlink());
  EXPECT_EQ(1, st_symlink.nlink());
  EXPECT_EQ(1, st_exe_like.nlink());

  EXPECT_TRUE(is_executable(st_dir));
  EXPECT_FALSE(is_executable(st_file));
  EXPECT_TRUE(is_executable(st_symlink));
  EXPECT_FALSE(is_executable(st_hardlink));
  EXPECT_FALSE(is_executable(st_sparse));
  EXPECT_TRUE(is_executable(st_exe_like));

  std::unordered_set<file_stat::dev_type> devs;

  devs.insert(st_dir.dev());
  devs.insert(st_file.dev());
  devs.insert(st_symlink.dev());
  devs.insert(st_hardlink.dev());
  devs.insert(st_sparse.dev());
  devs.insert(st_exe_like.dev());

  EXPECT_EQ(1, devs.size()) << "all files should be on the same device";

  std::unordered_set<file_stat::ino_type> inos;

  inos.insert(st_dir.ino());
  inos.insert(st_file.ino());
  inos.insert(st_symlink.ino());
  inos.insert(st_hardlink.ino());
  inos.insert(st_sparse.ino());
  inos.insert(st_exe_like.ino());

  EXPECT_EQ(st_file.ino(), st_hardlink.ino());
  EXPECT_EQ(5, inos.size()) << "there should be 5 distinct inodes";

  EXPECT_EQ(st_file.size(), 5);
  EXPECT_EQ(st_hardlink.size(), 5);
  EXPECT_EQ(st_sparse.size(), 3 * granularity.value());
  EXPECT_EQ(st_symlink.size(), 9);
  EXPECT_EQ(st_exe_like.size(), 20);

  EXPECT_EQ(st_file.allocated_size(), 5);
  EXPECT_EQ(st_hardlink.allocated_size(), 5);
  EXPECT_EQ(st_sparse.allocated_size(), 2 * granularity.value());
  EXPECT_EQ(st_symlink.allocated_size(), 9);
  EXPECT_EQ(st_exe_like.allocated_size(), 20);

  // directory size is very platform-dependent
  EXPECT_EQ(st_dir.size(), st_dir.allocated_size());
}

class open_file_test : public testing::TestWithParam<std::string> {
 protected:
  void SetUp() override {
    auto const mode = GetParam();
    env.emplace();
    env->set("DWARFS_IOLAYER_OPTS",
             "open_mode=" + mode + ",max_eager_read_size=0");
    td.emplace();
    os.emplace();
  }

  void TearDown() override {
    os.reset();
    td.reset();
    env.reset();
  }

  std::optional<dwarfs::detail::scoped_env> env;
  std::optional<dwarfs::temporary_directory> td;
  std::optional<dwarfs::os_access_generic> os;
};

TEST_P(open_file_test, non_existent_file) {
  auto const expected_code =
#ifdef _WIN32
      std::error_code(ERROR_FILE_NOT_FOUND, std::system_category());
#else
      std::make_error_code(std::errc::no_such_file_or_directory);
#endif
  ;

  auto const path = td->path() / "non_existent_file";

  EXPECT_THAT([&] { os->open_file(path); },
              Throws<std::system_error>(
                  Property(&std::system_error::code, expected_code)));
}

TEST_P(open_file_test, open_regular_file) {
  auto const path = td->path() / "file";

  dwarfs::write_file(path, "Hello World!");

  auto fv = os->open_file(path);

  ASSERT_TRUE(fv.valid());
  EXPECT_EQ(12, fv.size());
  EXPECT_EQ(path, fv.path());
  EXPECT_EQ("World", fv.read_string(6, 5));

  auto extents = fv.extents();
  EXPECT_EQ(1, extents.size());
  EXPECT_THAT(extents, ElementsAre(Property(&dwarfs::file_extent::kind,
                                            dwarfs::extent_kind::data)));
}

TEST_P(open_file_test, extent_free_view_preserves_logical_bytes) {
  using namespace dwarfs;

  auto const path = td->path() / "sparse";

  {
    std::ofstream out(path, std::ios::binary);
    out.write("start", 5);
    out.seekp(64 * 1024);
    out.write("end", 3);
  }

  auto const original = os->open_file(path);
  auto const logical =
      os->open_file_opts(path, {.extents = file_extent_mode::treat_as_data});

  ASSERT_EQ(original.size(), logical.size());

  auto logical_bytes = [](file_view const& view) {
    std::string bytes;

    for (auto const& extent : view.extents()) {
      for (auto const& segment : extent.segments(4096)) {
        auto const data = segment.span();
        bytes.append(reinterpret_cast<char const*>(data.data()), data.size());
      }
    }

    return bytes;
  };

  EXPECT_EQ(logical_bytes(original), logical_bytes(logical));
  EXPECT_EQ(original.read_string(0, original.size()), logical_bytes(logical));

  auto const extents = logical.extents();

  ASSERT_EQ(1, extents.size());

  for (auto const& ext : extents) {
    EXPECT_EQ(extent_kind::data, ext.kind());
    EXPECT_EQ(file_range(0, logical.size()), ext.range());
  }
}

TEST_P(open_file_test, eager_read_size_threshold) {
  using namespace dwarfs;

  auto const path = td->path() / "file";

  for (auto const limit : {0, 16, 17, 18}) {
    SCOPED_TRACE(limit);

    // Disable eager mapping to make the fallback unambiguous in both modes.
    os.reset();
    env->set("DWARFS_IOLAYER_OPTS",
             "open_mode=" + GetParam() +
                 ",max_eager_map_size=0,max_eager_read_size=" +
                 std::to_string(limit));
    os.emplace();

    write_file(path, "0123456789abcdefg");
    auto view = os->open_file(path);
    ASSERT_TRUE(view);
    EXPECT_EQ(view.size(), 17);
    EXPECT_EQ(view.supports_raw_bytes(), limit >= 17);
    EXPECT_EQ(view.read_string(0, 17), "0123456789abcdefg");
    if (view.supports_raw_bytes()) {
      EXPECT_EQ(std::string_view(view.raw_bytes<char>().data(), 17),
                "0123456789abcdefg");
    }
  }
}

TEST_P(open_file_test, eager_read_default_and_maximum) {
  using namespace dwarfs;

  auto const path = td->path() / "file";

  for (auto const limit : {64_KiB, 1_MiB}) {
    SCOPED_TRACE(limit);

    os.reset();
    auto opts = "open_mode=" + GetParam() + ",max_eager_map_size=0";
    if (limit == 1_MiB) {
      opts += ",max_eager_read_size=1m";
    }
    env->set("DWARFS_IOLAYER_OPTS", opts);
    os.emplace();

    for (auto const size : {limit - 1, limit, limit + 1}) {
      SCOPED_TRACE(size);

      std::string const contents(size, 'x');
      write_file(path, contents);

      auto view = os->open_file(path);
      ASSERT_TRUE(view);
      EXPECT_EQ(view.size(), size);
      EXPECT_EQ(view.supports_raw_bytes(), size <= limit);
      EXPECT_EQ(view.read_string(0, size), contents);
    }
  }
}

TEST_P(open_file_test, eager_read_empty_file) {
  using namespace dwarfs;

  os.reset();
  env->set("DWARFS_IOLAYER_OPTS",
           "open_mode=" + GetParam() + ",max_eager_read_size=16");
  os.emplace();

  auto const path = td->path() / "empty";
  write_file(path, "");
  auto view = os->open_file(path);

  ASSERT_TRUE(view);
  EXPECT_EQ(view.size(), 0);
  EXPECT_TRUE(view.supports_raw_bytes());
  EXPECT_TRUE(view.raw_bytes().empty());
  EXPECT_EQ(view.extents().size(), 0);
  EXPECT_FALSE(view.segment_at(0, 1));
}

TEST_P(open_file_test, eager_read_fallback_uses_configured_mode) {
  using namespace dwarfs;

  os.reset();
  env->set("DWARFS_IOLAYER_OPTS",
           "open_mode=" + GetParam() +
               ",max_eager_read_size=4,max_eager_map_size=16");
  os.emplace();

  auto const path = td->path() / "file";
  write_file(path, "abcdefgh");
  auto view = os->open_file(path);

  ASSERT_TRUE(view);
  EXPECT_EQ(view.supports_raw_bytes(), GetParam() == "mmap");
  EXPECT_EQ(view.read_string(0, 8), "abcdefgh");
}

INSTANTIATE_TEST_SUITE_P(iolayer_modes, open_file_test,
                         ::testing::Values("mmap", "read"));

TEST(os_access_generic_data, invalid_open_mode) {
  test_env env;
  env.set("DWARFS_IOLAYER_OPTS", "open_mode=invalid");
  std::ostringstream err;

  os_access_generic_data data{err, env};

  EXPECT_THAT(err.str(), testing::HasSubstr(
                             "warning: ignoring invalid DWARFS_IOLAYER_OPTS "
                             "option 'open_mode': expected 'mmap' or 'read'"));
}
