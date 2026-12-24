/* SPDX-License-Identifier: GPL-3.0-or-later */

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <optional>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <dwarfs/file_access.h>
#include <dwarfs/file_access_generic.h>

#include "../src/writer/categorizer/cdimage/cue_index.h"

using namespace dwarfs::writer::cdimage;
using testing::HasSubstr;
using testing::IsEmpty;

namespace fs = std::filesystem;

namespace {

constexpr int kSheetCount{20};
constexpr size_t kCommentLength{1020};
constexpr size_t kCommentLines{1000}; // about 1 MB per sheet
constexpr size_t kTinyCacheBudget{1024};

// Deletes its directory on destruction, so a failed test leaves nothing behind.
class temp_cue_dir {
 public:
  temp_cue_dir()
      : path_{fs::temp_directory_path() /
              ("cdimage-cue-" + std::to_string(std::chrono::steady_clock::now()
                                                   .time_since_epoch()
                                                   .count()))} {
    fs::create_directories(path_);
  }
  ~temp_cue_dir() {
    std::error_code ec;
    fs::remove_all(path_, ec);
  }
  temp_cue_dir(temp_cue_dir const&) = delete;
  temp_cue_dir& operator=(temp_cue_dir const&) = delete;

  fs::path const& path() const { return path_; }

 private:
  fs::path path_;
};

// A sheet of about 1 MB that names track_<index>.bin. The padding is REM
// comments, so the parsed content stays a single FILE entry.
void write_sheet(fs::path const& p, int index) {
  std::ofstream out{p, std::ios::binary};
  std::string const comment = "REM " + std::string(kCommentLength, 'x') + "\n";
  for (size_t i = 0; i < kCommentLines; ++i) {
    out << comment;
  }
  out << "FILE \"track_" << index << ".bin\" BINARY\n"
      << "  TRACK 01 MODE1/2352\n"
      << "    INDEX 01 00:00:00\n";
}

std::string
cue_for(std::string const& file_entry, std::string const& mode = "MODE1/2352") {
  return "FILE " + file_entry + " BINARY\n  TRACK 01 " + mode +
         "\n    INDEX 01 00:00:00\n";
}

std::shared_ptr<dwarfs::file_access const> real_file_access() {
  return dwarfs::create_file_access_generic(); // unique_ptr converts on return
}

} // namespace

// --- parsing a FILE line --------------------------------------------------

TEST(cdimage_cue_parse, unquoted_name_may_contain_spaces) {
  auto const files = parse_cue_sheet(cue_for("my game (disc 1).bin"));
  ASSERT_EQ(1, files.size());
  EXPECT_EQ("my game (disc 1).bin", files[0].name);
  EXPECT_EQ("BINARY", files[0].type);
}

TEST(cdimage_cue_parse, quoted_name_and_crlf) {
  auto const files = parse_cue_sheet("FILE \"a b.bin\" BINARY\r\n"
                                     "  TRACK 01 AUDIO\r\n"
                                     "    INDEX 01 00:00:00\r\n");
  ASSERT_EQ(1, files.size());
  EXPECT_EQ("a b.bin", files[0].name);
  EXPECT_EQ("BINARY", files[0].type);
}

TEST(cdimage_cue_parse, any_extension_is_a_name_like_another) {
  for (auto const* name : {"game.img", "game", "DISC.ISO", "t.dat"}) {
    EXPECT_EQ(
        name,
        parse_cue_sheet(cue_for(std::string{"\""} + name + "\""))[0].name);
  }
}

TEST(cdimage_cue_parse, path_separators_are_kept_as_written) {
  EXPECT_EQ("tracks\\t 1.bin",
            parse_cue_sheet(cue_for("\"tracks\\t 1.bin\""))[0].name);
  EXPECT_EQ("../x/y.bin", parse_cue_sheet(cue_for("\"../x/y.bin\""))[0].name);
}

TEST(cdimage_cue_parse, rejects_malformed_file_lines) {
  EXPECT_THROW(parse_cue_sheet("FILE\n"), cue_error);
  EXPECT_THROW(parse_cue_sheet("FILE BINARY\n"), cue_error);
  EXPECT_THROW(parse_cue_sheet("FILE \"unterminated BINARY\n"), cue_error);
  EXPECT_THROW(parse_cue_sheet("FILE \"\" BINARY\n"), cue_error);
  EXPECT_THROW(parse_cue_sheet("FILE \"a.bin\" BINARY EXTRA\n"), cue_error);
}

// --- names ------------------------------------------------------------------

TEST(cdimage_cue_names, relative_names_are_relative_to_the_cue) {
  fs::path const dir{"/discs/game"};
  EXPECT_EQ(dir / "game.bin", resolve_referenced_path(dir, "game.bin"));
  EXPECT_EQ(dir / "bin/game.bin", resolve_referenced_path(dir, "bin/game.bin"));
  EXPECT_EQ(dir / "./game.bin", resolve_referenced_path(dir, "./game.bin"));
  EXPECT_EQ(dir / "../other/game.bin",
            resolve_referenced_path(dir, "../other/game.bin"));
}

TEST(cdimage_cue_names, backslashes_separate_directories) {
  fs::path const dir{"/discs/game"};
  EXPECT_EQ(dir / "tracks/Track 01.bin",
            resolve_referenced_path(dir, "tracks\\Track 01.bin"));
}

TEST(cdimage_cue_names, absolute_names_are_not_supported) {
  for (auto const* name :
       {"/old/place/game.bin", "\\game.bin", "C:\\Games\\Disc\\game.bin",
        "d:/x/game.bin", "c:game.bin", "\\\\nas\\share\\game.bin",
        "//nas/share/game.bin"}) {
    EXPECT_TRUE(is_absolute_name(name)) << name;
    EXPECT_FALSE(resolve_referenced_path("/discs/game", name)) << name;
  }
}

TEST(cdimage_cue_names, relative_names_are_not_absolute) {
  for (auto const* name : {"game.bin", "a/b.bin", "./b.bin", "../b.bin",
                           "dir\\b.bin", "x", "my game.bin"}) {
    EXPECT_FALSE(is_absolute_name(name)) << name;
  }
}

TEST(cdimage_cue_names, empty_names_point_nowhere) {
  EXPECT_FALSE(resolve_referenced_path("/d", ""));
}

TEST(cdimage_cue_names, path_keys_ignore_dots_and_case) {
  EXPECT_EQ(make_path_key("/a/b/game.bin"), make_path_key("/a/b/game.bin"));
  EXPECT_EQ(make_path_key("/a/b/../b/./game.bin"),
            make_path_key("/a/b/game.bin"));
  EXPECT_EQ(make_path_key("/a/b/GAME.BIN"), make_path_key("/a/b/game.bin"));
  EXPECT_NE(make_path_key("/a/b/game.bin"), make_path_key("/a/c/game.bin"));
  EXPECT_NE(make_path_key("/a/b/game.bin"), make_path_key("/a/b/game2.bin"));
}

// --- the index --------------------------------------------------------------

class cdimage_cue_index : public ::testing::Test {
 protected:
  void SetUp() override {
    root =
        fs::temp_directory_path() /
        ("cdimage_cue_index_" +
         std::to_string(
             std::hash<std::thread::id>{}(std::this_thread::get_id())) +
         "_" + ::testing::UnitTest::GetInstance()->current_test_info()->name());
    fs::remove_all(root);
    fs::create_directories(root);
  }

  void TearDown() override { fs::remove_all(root); }

  fs::path write(std::string const& rel, std::string const& content = "x") {
    auto const p = root / rel;
    fs::create_directories(p.parent_path());
    std::ofstream{p, std::ios::binary} << content;
    return p;
  }

  cue_index make_index() {
    return cue_index{[this](std::string const& m) { warnings.push_back(m); },
                     real_file_access()};
  }

  // the first mode of the entry that describes `file`
  std::optional<std::string>
  find(fs::path const& file, std::optional<fs::path> limit = std::nullopt) {
    auto const index = make_index();
    auto const entry = index.find(file, limit.value_or(root));
    return entry ? std::optional<std::string>{entry->tracks.at(0).mode}
                 : std::nullopt;
  }

  fs::path root;
  std::vector<std::string> warnings;
};

TEST_F(cdimage_cue_index, cue_next_to_the_file) {
  write("game.cue", cue_for("\"game.bin\""));
  EXPECT_EQ("MODE1/2352", find(write("game.bin")));
}

TEST_F(cdimage_cue_index, the_cue_decides_not_the_name_of_the_file) {
  for (auto const* name :
       {"game.img", "game", "DISC.ISO", "track01.dat", "a b.xyz", "game.bin"}) {
    write("d/game.cue", cue_for(std::string{"\""} + name + "\""));
    EXPECT_TRUE(find(write(std::string{"d/"} + name))) << name;
    fs::remove_all(root / "d");
  }
}

TEST_F(cdimage_cue_index, files_the_cue_does_not_name_are_not_described) {
  write("game.cue", cue_for("\"game.img\""));
  EXPECT_TRUE(find(write("game.img")));
  EXPECT_FALSE(find(write("other.bin")));
  EXPECT_FALSE(find(write("readme.txt")));
  EXPECT_FALSE(find(write("game.cue")));
}

TEST_F(cdimage_cue_index, extension_of_the_cue_may_have_any_case) {
  write("a/GAME.CUE", cue_for("\"a.img\""));
  write("b/game.Cue", cue_for("\"b.img\""));
  EXPECT_TRUE(find(write("a/a.img")));
  EXPECT_TRUE(find(write("b/b.img")));
}

TEST_F(cdimage_cue_index, a_cue_without_the_extension_is_not_a_cue) {
  write("game.cue.txt", cue_for("\"game.img\""));
  write("gamecue", cue_for("\"game.img\""));
  EXPECT_FALSE(find(write("game.img")));
}

TEST_F(cdimage_cue_index, cue_in_a_parent_names_a_subdirectory) {
  write("game.cue", cue_for("\"bin/game.bin\""));
  EXPECT_TRUE(find(write("bin/game.bin")));
}

TEST_F(cdimage_cue_index, cue_in_a_parent_of_the_file) {
  write("game.cue", cue_for("\"sub/game.bin\""));
  EXPECT_TRUE(find(write("sub/game.bin")));
}

TEST_F(cdimage_cue_index, cue_in_a_subdirectory_names_a_parent_file) {
  write("sub/game.cue", cue_for("\"../game.bin\""));
  EXPECT_FALSE(find(write("game.bin"))); // cues below the file are not seen
}

TEST_F(cdimage_cue_index, cue_and_file_in_sibling_directories_are_not_linked) {
  write("cues/game.cue", cue_for("\"../bins/game.img\""));
  EXPECT_FALSE(find(write("bins/game.img")));
  EXPECT_THAT(warnings, IsEmpty());
}

TEST_F(cdimage_cue_index, dot_slash_and_dot_dot) {
  write("game.cue", cue_for("\"./sub/../game.bin\""));
  EXPECT_TRUE(find(write("game.bin")));
}

TEST_F(cdimage_cue_index, backslashes_in_relative_names) {
  write("disc/game.cue", cue_for("\"a\\b\\game.bin\""));
  EXPECT_TRUE(find(write("disc/a/b/game.bin")));
}

TEST_F(cdimage_cue_index, names_differing_in_case) {
  write("GAME.CUE", cue_for("\"Game.Bin\""));
  EXPECT_TRUE(find(write("game.bin")));
}

TEST_F(cdimage_cue_index, unquoted_name_with_spaces) {
  write("game.cue", cue_for("my game.bin"));
  EXPECT_TRUE(find(write("my game.bin")));
}

TEST_F(cdimage_cue_index, a_name_matches_only_in_its_own_directory) {
  write("a/game.cue", cue_for("\"game.bin\""));
  EXPECT_TRUE(find(write("a/game.bin")));
  EXPECT_FALSE(find(write("b/game.bin")));
}

TEST_F(cdimage_cue_index, one_cue_with_several_files) {
  write("game.cue", "FILE \"t1.bin\" BINARY\n  TRACK 01 MODE1/2352\n"
                    "    INDEX 01 00:00:00\n"
                    "FILE \"t2.img\" BINARY\n  TRACK 02 AUDIO\n"
                    "    INDEX 01 00:00:00\n");
  EXPECT_EQ("MODE1/2352", find(write("t1.bin")));
  EXPECT_EQ("AUDIO", find(write("t2.img")));
}

TEST_F(cdimage_cue_index, the_first_cue_in_path_order_wins) {
  write("b.cue", cue_for("\"game.bin\"", "AUDIO"));
  write("a.cue", cue_for("\"game.bin\"", "MODE1/2352"));
  EXPECT_EQ("MODE1/2352", find(write("game.bin")));
}

TEST_F(cdimage_cue_index, case_distinct_cue_sheets_have_separate_entries) {
  auto const upper = write("A.cue", cue_for("first.bin"));
  auto const lower = write("a.cue", cue_for("second.BIN", "AUDIO"));
  if (fs::equivalent(upper, lower)) {
    GTEST_SKIP() << "case insensitive filesystem";
  }
  auto const first = write("first.bin");
  auto const second = write("second.bin");

  auto const index = make_index();
  EXPECT_TRUE(index.find(first, root));
  auto const entry = index.find(second, root);
  ASSERT_TRUE(entry);
  EXPECT_EQ("AUDIO", entry->tracks.at(0).mode);
}

TEST_F(cdimage_cue_index, a_cue_removed_after_listing_is_skipped) {
  write("a.cue", cue_for("first.bin"));
  auto const removed = write("b.cue", cue_for("second.bin"));
  auto const first = write("first.bin");
  auto const second = write("second.bin");

  auto const index = make_index();
  ASSERT_TRUE(
      index.find(first, root)); // cache the listing without loading b.cue
  ASSERT_TRUE(fs::remove(removed));
  EXPECT_FALSE(index.find(second, root));
  EXPECT_FALSE(index.find(second, root));
  ASSERT_EQ(1, warnings.size());
  EXPECT_THAT(warnings.front(), HasSubstr("ignoring the cue sheet"));
}

// --- what is not supported --------------------------------------------------

TEST_F(cdimage_cue_index, absolute_names_never_match) {
  auto const bin = write("elsewhere/game.bin");

  // not even the name of this very file
  write("game.cue", cue_for("\"" + bin.string() + "\""));
  EXPECT_FALSE(find(bin));
  EXPECT_FALSE(find(write("game.bin"))); // nor the same name next to the cue

  write("win/game.cue", cue_for("\"C:\\Games\\Disc\\game.bin\""));
  EXPECT_FALSE(find(write("win/game.bin")));

  write("unc/game.cue", cue_for("\"\\\\nas\\share\\game.bin\""));
  EXPECT_FALSE(find(write("unc/game.bin")));
}

TEST_F(cdimage_cue_index, absolute_names_are_reported_once_per_entry) {
  write("game.cue", "FILE \"/old/a.bin\" BINARY\n  TRACK 01 AUDIO\n"
                    "    INDEX 01 00:00:00\n"
                    "FILE \"C:\\old\\b.bin\" BINARY\n  TRACK 02 AUDIO\n"
                    "    INDEX 01 00:00:00\n"
                    "FILE \"c.img\" BINARY\n  TRACK 03 AUDIO\n"
                    "    INDEX 01 00:00:00\n");
  auto const a = write("a.bin");
  auto const c = write("c.img");

  auto const index = make_index();

  for (int i = 0; i < 3; ++i) {
    EXPECT_FALSE(index.find(a, root));
    EXPECT_TRUE(index.find(c, root)); // the relative entry still works
  }

  ASSERT_EQ(2, warnings.size());
  EXPECT_THAT(warnings[0], HasSubstr("game.cue"));
  EXPECT_THAT(warnings[0], HasSubstr("/old/a.bin"));
  EXPECT_THAT(warnings[1], HasSubstr("C:\\old\\b.bin"));
}

TEST_F(cdimage_cue_index, relative_names_are_not_reported) {
  write("game.cue", cue_for("\"bin/game.bin\""));
  EXPECT_TRUE(find(write("bin/game.bin")));
  EXPECT_THAT(warnings, IsEmpty());
}

TEST_F(cdimage_cue_index, cache_budget_bounds_many_large_sheets) {
  temp_cue_dir dir;
  for (int i = 0; i < kSheetCount; ++i) {
    write_sheet(dir.path() / ("sheet_" + std::to_string(i) + ".cue"), i);
  }

  auto const last =
      dir.path() / ("track_" + std::to_string(kSheetCount - 1) + ".bin");
  auto const first = dir.path() / "track_0.bin";

  // with the tiny budget, the sheets are not all loaded: the last one, which
  // names `last`, is never reached, and the first one is still found
  {
    std::vector<std::string> warnings;
    cue_index const index{[&](std::string const& m) { warnings.push_back(m); },
                          real_file_access(), kTinyCacheBudget};

    EXPECT_FALSE(index.find(last, dir.path()).has_value());
    EXPECT_TRUE(index.find(first, dir.path()).has_value());
    EXPECT_THAT(warnings,
                testing::Contains(testing::HasSubstr("cache limit reached")));
  }

  // with the default budget, every 1 MB sheet is read and parsed
  {
    std::vector<std::string> warnings;
    cue_index const index{[&](std::string const& m) { warnings.push_back(m); },
                          real_file_access()};

    EXPECT_TRUE(index.find(last, dir.path()).has_value());
    EXPECT_TRUE(warnings.empty());
  }
}

TEST_F(cdimage_cue_index, names_leading_out_of_the_archive_are_ignored) {
  // the cue sheet is in the archive (below root/in), the file it names is not
  write("in/game.cue", cue_for("\"../outside/game.bin\""));
  write("outside/game.bin");
  auto const file = write("in/game.bin"); // same chain as the cue

  EXPECT_FALSE(find(file, root / "in"));
  ASSERT_EQ(1, warnings.size());
  EXPECT_THAT(warnings[0], HasSubstr("outside of the archive"));
}

TEST_F(cdimage_cue_index, cue_sheets_above_the_root_are_not_used) {
  write("game.cue", cue_for("\"sub/game.bin\""));
  auto const bin = write("sub/game.bin");
  EXPECT_TRUE(find(bin));
  EXPECT_FALSE(find(bin, root / "sub"));
}

TEST_F(cdimage_cue_index, unusable_cue_sheets_are_reported_once_and_skipped) {
  write("broken/game.cue", "not a cue sheet\n");
  write("good/game.cue", cue_for("\"game.bin\""));
  auto const bin = write("good/game.bin");
  auto const other = write("broken/game.bin");

  auto const index = make_index();
  for (int i = 0; i < 3; ++i) {
    EXPECT_TRUE(index.find(bin, root));
    EXPECT_FALSE(index.find(other, root));
  }

  ASSERT_EQ(1, warnings.size());
  EXPECT_THAT(warnings[0], HasSubstr("broken"));
  EXPECT_THAT(warnings[0], HasSubstr("ignoring the cue sheet"));
}

TEST_F(cdimage_cue_index, nothing_is_found_without_a_usable_root) {
  write("game.cue", cue_for("\"game.bin\""));
  auto const bin = write("game.bin");

  auto const index = make_index();
  EXPECT_FALSE(index.find(bin, fs::path{}));
  cue_index const other{[](std::string const&) {}, real_file_access()};
  EXPECT_FALSE(other.find(bin, root / "does-not-exist"));

  cue_index const third{[](std::string const&) {}, real_file_access()};
  EXPECT_FALSE(third.find(bin, bin)); // not a directory
}

TEST_F(cdimage_cue_index, symbolic_links_are_not_followed) {
  write("game.cue", cue_for("\"game.bin\""));
  auto const bin = write("game.bin");

  std::error_code ec;
  fs::create_directory_symlink(root, root / "loop", ec);
  if (ec) {
    GTEST_SKIP() << "no symbolic links: " << ec.message();
  }

  EXPECT_TRUE(find(bin)); // and no endless recursion
}

TEST_F(cdimage_cue_index, concurrent_lookups_share_one_index) {
  for (int i = 0; i < 20; ++i) {
    auto const d = "d" + std::to_string(i);
    write(d + "/game.cue", cue_for("\"game.img\""));
    write(d + "/game.img");
  }

  auto const index = make_index();
  std::atomic<int> found{0};
  std::vector<std::thread> threads;

  for (int t = 0; t < 8; ++t) {
    threads.emplace_back([&] {
      for (int i = 0; i < 20; ++i) {
        if (index.find(root / ("d" + std::to_string(i)) / "game.img", root)) {
          ++found;
        }
      }
    });
  }

  for (auto& t : threads) {
    t.join();
  }

  EXPECT_EQ(8 * 20, found);
  EXPECT_THAT(warnings, IsEmpty());
}
