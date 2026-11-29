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

#include <dwarfs/file_util.h>
#include <dwarfs/reader/fsinfo_options.h>
#include <dwarfs/string.h>
#include <dwarfs/util.h>

#include <dwarfs_tool_main.h>

#include "test_tool_main_tester.h"

namespace dwarfs::test {

namespace fs = std::filesystem;

namespace {

struct locale_setup_helper {
  locale_setup_helper() { setup_default_locale(); }
};

inline void setup_locale() { static locale_setup_helper helper; }

void add_root_dir_to(test::os_access_mock& os) {
  os.add("", {1, 040755, 1, 0, 0, 10, kNoRdev, 0, 0, 0});
}

std::shared_ptr<test::os_access_mock>
make_image_os(std::string image, std::string const& image_file) {
  auto os = std::make_shared<test::os_access_mock>();
  add_root_dir_to(*os);
  os->add_file(image_file, std::move(image));
  return os;
}

template <typename Tester>
Tester
make_tester_with_image(std::string image, std::string const& image_file) {
  auto t = Tester{make_image_os(image, image_file)};
  t.fa->set_file(image_file, std::move(image));
  return t;
}

} // namespace

fs::path const test_dir = fs::path(TEST_DATA_DIR).make_preferred();
fs::path const audio_data_dir = test_dir / "pcmaudio";
fs::path const fits_data_dir = test_dir / "fits";
fs::path const binary_data_dir = test_dir / "binary";

std::ostream& operator<<(std::ostream& os, input_mode m) {
  switch (m) {
  case input_mode::from_file:
    os << "from_file";
    break;
  case input_mode::from_stdin:
    os << "from_stdin";
    break;
  }
  return os;
}

std::ostream& operator<<(std::ostream& os, path_type m) {
  switch (m) {
  case path_type::relative:
    os << "relative";
    break;
  case path_type::absolute:
    os << "absolute";
    break;
  case path_type::mixed:
    os << "mixed";
    break;
  }
  return os;
}

tester_common::tester_common(main_ptr_t mp, std::string toolname,
                             std::shared_ptr<test::os_access_mock> pos)
    : fa{std::make_shared<test::test_file_access>()}
    , os{std::move(pos)}
    , iol{std::make_unique<test::test_iolayer>(os, fa)}
    , main_{mp}
    , toolname_{std::move(toolname)} {
  setup_locale();
}

int tester_common::run(std::vector<std::string> args) {
  args.insert(args.begin(), toolname_);
  return tool::main_adapter(main_)(args, iol->get());
}

int tester_common::run(std::initializer_list<std::string> args) {
  return run(std::vector<std::string>(args));
}

int tester_common::run(std::string const& args) {
  return run(test::parse_args(args));
}

void tester_common::add_root_dir() { add_root_dir_to(*os); }

std::string tester_common::get_file(std::string const& path) const {
  auto contents = fa->get_file(path);
  if (!contents) {
    throw std::runtime_error("file not found: " + path);
  }
  return std::move(contents.value());
}

std::string
tester_common::set_input_list(input_mode mode, std::string const& list) {
  switch (mode) {
  case input_mode::from_file: {
    std::string const input_file{"input_list.txt"};
    fa->set_file(input_file, list);
    return input_file;
  }

  case input_mode::from_stdin:
    iol->set_in(list);
    return "-";
  }

  throw std::runtime_error("invalid input mode");
}

std::string tester_common::safe_log_level_opt(logger::level_type level) const {
  level = std::min(level, kMaxSupportedLogLevel);
  return "--log-level=" + std::string{logger::level_name(level)};
}

mkdwarfs_tester::mkdwarfs_tester(std::shared_ptr<test::os_access_mock> pos)
    : tester_common(tool::mkdwarfs_main, "mkdwarfs", std::move(pos)) {}

mkdwarfs_tester::mkdwarfs_tester()
    : mkdwarfs_tester(test::os_access_mock::create_test_instance()) {}

mkdwarfs_tester mkdwarfs_tester::create_empty() {
  return mkdwarfs_tester(std::make_shared<test::os_access_mock>());
}

mkdwarfs_tester
mkdwarfs_tester::create_with_image(std::string image,
                                   std::string const& image_file) {
  return make_tester_with_image<mkdwarfs_tester>(std::move(image), image_file);
}

void tester_common::add_stream_logger(std::ostream& st,
                                      logger::level_type level) {
  level = std::min(level, kMaxSupportedLogLevel);
  lgr = std::make_unique<stream_logger>(std::make_shared<test::test_terminal>(),
                                        st, *os,
                                        logger_options{.threshold = level});
}

void mkdwarfs_tester::add_special_files(bool with_regular_files) {
  if (with_regular_files) {
    static constexpr file_stat::off_type const size = 10;
    std::string data(size, 'x');
    os->add("suid", {1001, 0104755, 1, 0, 0, size, kNoRdev, 3333, 2222, 1111},
            data);
    os->add("sgid", {1002, 0102755, 1, 0, 0, size, kNoRdev, 0, 0, 0}, data);
    os->add("sticky", {1003, 0101755, 1, 0, 0, size, kNoRdev, 0, 0, 0}, data);
  }
  os->add("block", {1004, 060666, 1, 0, 0, 0, {0, 77}, 0, 0, 0}, std::string{});
  os->add("sock", {1005, 0140666, 1, 0, 0, 0, kNoRdev, 0, 0, 0}, std::string{});
}

std::vector<std::pair<fs::path, std::string>>
mkdwarfs_tester::add_random_file_tree(random_file_tree_options const& opt) {
  size_t max_size{128 * static_cast<size_t>(opt.avg_size)};
  std::mt19937_64 rng{42};
  std::exponential_distribution<> size_dist{1 / opt.avg_size};
  std::uniform_int_distribution<> path_comp_size_dist{0, opt.max_name_len};
  std::uniform_int_distribution<> invalid_dist{0, 1};
  std::vector<std::pair<fs::path, std::string>> paths;

  auto random_path_component = [&] {
    auto size = path_comp_size_dist(rng);
    if (opt.with_invalid_utf8 && invalid_dist(rng) == 0) {
      return test::create_random_string(size, 96, 255, rng);
    }
    return test::create_random_string(size, 'A', 'Z', rng);
  };

  test::lz_params text_lzp{};
  test::lz_params binary_lzp{};
  text_lzp.text_mode = true;
  binary_lzp.text_mode = false;
  text_lzp.seed = rng();
  binary_lzp.seed = rng();
  test::lz_synthetic_generator text_gen{text_lzp};
  test::lz_synthetic_generator binary_gen{binary_lzp};

  for (int x = 0; x < opt.dimension; ++x) {
    fs::path d1{random_path_component() + std::to_string(x)};
    os->add_dir(d1);

    for (int y = 0; y < opt.dimension; ++y) {
      fs::path d2{d1 / (random_path_component() + std::to_string(y))};
      os->add_dir(d2);

      for (int z = 0; z < opt.dimension; ++z) {
        fs::path f{d2 / (random_path_component() + std::to_string(z))};
        auto const size = std::clamp(static_cast<size_t>(size_dist(rng)),
                                     opt.min_size, max_size);
        std::string data;

        auto const choice = opt.only_random_contents ? 0 : rng() % 4;
        switch (choice) {
        case 0:
          data = test::create_random_string(size, rng);
          break;
        case 1:
          data = test::loremipsum(size);
          break;
        case 2:
          data = text_gen.generate(size);
          break;
        case 3:
          data = binary_gen.generate(size);
          break;
        }

        os->add_file(f, data);
        paths.emplace_back(f, data);

        if (opt.with_errors) {
          auto failpath = fs::path{"/"} / f;
          if (rng() % 4 == 0) {
            os->set_map_file_error(
                failpath,
                std::make_exception_ptr(std::runtime_error("map_file_error")),
                rng() % 4);
          }
        }
      }
    }
  }

  return paths;
}

void mkdwarfs_tester::add_test_file_tree(bool with_regular_files) {
  for (auto const& [stat, name] : test::test_dirtree()) {
    auto path = name.substr(name.size() == 5 ? 5 : 6);

    switch (stat.type()) {
    case posix_file_type::regular:
      if (with_regular_files) {
        os->add(path, stat,
                [size = stat.size] { return test::loremipsum(size); });
      }
      break;
    case posix_file_type::symlink:
      os->add(path, stat, test::loremipsum(stat.size));
      break;
    default:
      os->add(path, stat);
      break;
    }
  }
}

reader::filesystem_v2
tester_common::fs_from_data(std::string data,
                            reader::filesystem_options const& opt) {
  if (!lgr) {
    lgr = std::make_unique<test::test_logger>();
  }
  auto mm = test::make_mock_file_view(std::move(data));
  return reader::filesystem_v2(*lgr, *os, mm, opt);
}

reader::filesystem_v2
tester_common::fs_from_file(std::string path,
                            reader::filesystem_options const& opt) {
  auto fsimage = fa->get_file(path);
  if (!fsimage) {
    throw std::runtime_error("file not found: " + path);
  }
  return fs_from_data(std::move(fsimage.value()), opt);
}

reader::filesystem_v2
tester_common::fs_from_stdout(reader::filesystem_options const& opt) {
  return fs_from_data(out(), opt);
}

dwarfsck_tester::dwarfsck_tester(std::shared_ptr<test::os_access_mock> pos)
    : tester_common(tool::dwarfsck_main, "dwarfsck", std::move(pos)) {}

dwarfsck_tester::dwarfsck_tester()
    : dwarfsck_tester(std::make_shared<test::os_access_mock>()) {}

dwarfsck_tester
dwarfsck_tester::create_with_image(std::string image,
                                   std::string const& image_file) {
  return make_tester_with_image<dwarfsck_tester>(std::move(image), image_file);
}

dwarfsck_tester dwarfsck_tester::create_with_image() {
  return create_with_image(build_test_image());
}

dwarfsextract_tester::dwarfsextract_tester(
    std::shared_ptr<test::os_access_mock> pos)
    : tester_common(tool::dwarfsextract_main, "dwarfsextract", std::move(pos)) {
}

dwarfsextract_tester::dwarfsextract_tester()
    : dwarfsextract_tester(std::make_shared<test::os_access_mock>()) {}

dwarfsextract_tester
dwarfsextract_tester::create_with_image(std::string image,
                                        std::string const& image_file) {
  return make_tester_with_image<dwarfsextract_tester>(std::move(image),
                                                      image_file);
}

dwarfsextract_tester dwarfsextract_tester::create_with_image() {
  return create_with_image(build_test_image());
}

std::string
build_test_image(std::vector<std::string> extra_args,
                 std::map<std::string, std::string> const& extra_files) {
  mkdwarfs_tester t;
  for (auto const& [name, contents] : extra_files) {
    t.fa->set_file(name, contents);
  }
  std::vector<std::string> args = {"-i", "/", "-o", "-", "-l1"};
  args.insert(args.end(), extra_args.begin(), extra_args.end());
  if (t.run(args) != 0) {
    throw std::runtime_error("failed to build test image:\n" + t.err());
  }
  return t.out();
}

std::string build_all_hole_test_image(std::optional<bool> hollow) {
  if (!hollow) {
    return read_file(test_dir / "compat" / "sparse-holes-v0.15.3.dwarfs");
  }

  auto t = mkdwarfs_tester::create_empty();
  t.add_root_dir();
  t.os->add_file("/sparse", {{extent_kind::hole, 10'000}});
  t.os->add_symlink("/link", "sparse");
  std::vector<std::string> args{"-i", "/", "-o", "-", "-l1"};

  if (*hollow) {
    args.push_back("--hollow");
  }

  if (t.run(args) != 0) {
    throw std::runtime_error("failed to build all-hole image:\n" + t.err());
  }

  return t.out();
}

std::tuple<std::optional<reader::filesystem_v2>, mkdwarfs_tester>
build_with_args(std::vector<std::string> opt_args,
                bool const sync_output_image) {
  std::string const image_file = "test.dwarfs";
  mkdwarfs_tester t;
  if (sync_output_image) {
    t.fa->sync_files_to(*t.os);
  }
  std::vector<std::string> args = {"-i", "/", "-o", image_file};
  args.insert(args.end(), opt_args.begin(), opt_args.end());
  if (t.run(args) != 0) {
    return {std::nullopt, std::move(t)};
  }
  return {t.fs_from_file(image_file), std::move(t)};
}

std::set<fs::path> get_all_fs_paths(reader::filesystem_v2 const& fs) {
  std::set<fs::path> paths;
  fs.walk([&](auto const& e) { paths.insert(e.fs_path()); });
  return paths;
}

std::set<uint64_t> get_all_fs_times(reader::filesystem_v2 const& fs) {
  std::set<uint64_t> times;
  fs.walk([&](auto const& e) {
    auto st = fs.getattr(e.inode());
    times.insert(st.atime());
    times.insert(st.ctime());
    times.insert(st.mtime());
  });
  return times;
}

std::set<uint64_t> get_all_fs_uids(reader::filesystem_v2 const& fs) {
  std::set<uint64_t> uids;
  fs.walk([&](auto const& e) {
    auto st = fs.getattr(e.inode());
    uids.insert(st.uid());
  });
  return uids;
}

std::set<uint64_t> get_all_fs_gids(reader::filesystem_v2 const& fs) {
  std::set<uint64_t> gids;
  fs.walk([&](auto const& e) {
    auto st = fs.getattr(e.inode());
    gids.insert(st.gid());
  });
  return gids;
}

std::unordered_map<std::string, std::string>
get_md5_checksums(std::string image) {
  auto t = dwarfsck_tester::create_with_image(std::move(image));
  if (t.run({"image.dwarfs", "--checksum=md5"}) != 0) {
    throw std::runtime_error("Failed to run dwarfsck: " + t.err());
  }
  auto out = t.out();

  std::unordered_map<std::string, std::string> checksums;

  for (auto line : split_to<std::vector<std::string_view>>(out, '\n')) {
    if (line.empty()) {
      continue;
    }
    auto pos = line.find("  ");
    if (pos == std::string::npos) {
      throw std::runtime_error("Invalid checksum line: " + std::string(line));
    }
    auto hash = line.substr(0, pos);
    auto file = line.substr(pos + 2);
    checksums.emplace(file, hash);
  }

  return checksums;
}

nlohmann::json fsinfo_json(reader::filesystem_v2 const& fs, int level) {
  return fs.info_as_json(
      {.features = reader::fsinfo_features::for_level(level)});
}

nlohmann::json fsinfo_json_features(reader::filesystem_v2 const& fs) {
  return fs.info_as_json(
      {.features = {reader::fsinfo_feature::metadata_summary}})["features"];
}

nlohmann::json fsinfo_json_metadata(reader::filesystem_v2 const& fs) {
  return fs.info_as_json(
      {.features = {
           reader::fsinfo_feature::metadata_full_dump}})["full_metadata"];
}

std::string fsinfo_dump(reader::filesystem_v2 const& fs, int level) {
  return fs.dump({.features = reader::fsinfo_features::for_level(level)});
}

} // namespace dwarfs::test
