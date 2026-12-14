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

#include <unordered_set>

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <dwarfs/util.h>
#include <dwarfs/writer/inode_fragments.h>
#include <dwarfs/writer/inode_options.h>

#include <dwarfs/writer/internal/entry_id_vector.h>
#include <dwarfs/writer/internal/entry_storage.h>
#include <dwarfs/writer/internal/inode_manager.h>
#include <dwarfs/writer/internal/inode_types.h>
#include <dwarfs/writer/internal/progress.h>
#include <dwarfs/writer/internal/provisional_entry.h>

#include "test_helpers.h"
#include "test_logger.h"

using namespace dwarfs;
namespace fs = std::filesystem;
namespace wi = writer::internal;

namespace {

using wi::entry;
using wi::entry_storage;
using wi::entry_type;
using wi::progress;
using wi::scoped_inode_id;

using dwarfs::test::os_access_mock;
using dwarfs::test::test_logger;

fs::path make_root_path() {
#ifdef _WIN32
  return fs::path(std::wstring(1, fs::path::preferred_separator));
#else
  return fs::path(std::string(1, fs::path::preferred_separator));
#endif
}

struct recording_visitor final : wi::entry_handle_visitor {
  std::vector<std::string> events;

  void visit(wi::file_handle h) override {
    events.push_back("file:" + h.unix_dpath());
  }
  void visit(wi::device_handle h) override {
    events.push_back("device:" + h.unix_dpath());
  }
  void visit(wi::other_handle h) override {
    events.push_back("other:" + h.unix_dpath());
  }
  void visit(wi::link_handle h) override {
    events.push_back("link:" + h.unix_dpath());
  }
  void visit(wi::dir_handle h) override {
    events.push_back("dir:" + h.unix_dpath());
  }
};

} // namespace

struct entry_test : public ::testing::Test {
  fs::path sep{
#ifdef _WIN32
      std::wstring
#else
      std::string
#endif
      (1, fs::path::preferred_separator)};
  std::shared_ptr<os_access_mock> os;

  void SetUp() override { os = os_access_mock::create_test_instance(); }

  void TearDown() override { os.reset(); }

  wi::entry_handle
  create_entry(entry_storage& tree, os_access& osa, fs::path const& path) {
    return wi::provisional_entry(osa, path).commit(tree);
  }

  wi::entry_handle create_entry(entry_storage& tree, os_access& osa,
                                fs::path const& path, wi::entry_handle parent) {
    return wi::provisional_entry(osa, path, parent.as_dir()).commit(tree);
  }

  wi::entry_handle create_entry(entry_storage& tree, fs::path const& path) {
    return create_entry(tree, *os, path);
  }

  wi::entry_handle create_entry(entry_storage& tree, fs::path const& path,
                                wi::entry_handle parent) {
    return create_entry(tree, *os, path, parent);
  }
};

TEST_F(entry_test, path) {
  auto tree = entry_storage{};
  auto e1 = create_entry(tree, sep);
  auto e2 = create_entry(tree, sep / "somelink", e1);
  auto e3 = create_entry(tree, sep / "somedir", e1);
  auto e4 = create_entry(tree, sep / "somedir" / "ipsum.py", e3);

  EXPECT_FALSE(e1.has_parent());
  EXPECT_EQ(e1.type(), entry_type::E_DIR);
  EXPECT_TRUE(e1.is_dir());

  EXPECT_EQ(sep.string(), e1.name());
  EXPECT_EQ(sep, e1.fs_path());
  EXPECT_EQ(sep.string(), e1.path_as_string());
  EXPECT_EQ("/", e1.unix_dpath());

  EXPECT_TRUE(e2.has_parent());
  EXPECT_FALSE(e2.is_dir());
  EXPECT_EQ(e2.type(), entry_type::E_LINK);
  EXPECT_TRUE(e2.is_link());

  EXPECT_EQ("somelink", e2.name());
  EXPECT_EQ(sep / "somelink", e2.fs_path());
  EXPECT_EQ((sep / "somelink").string(), e2.path_as_string());
  EXPECT_EQ("/somelink", e2.unix_dpath());

  EXPECT_TRUE(e3.has_parent());
  EXPECT_EQ(e3.type(), entry_type::E_DIR);
  EXPECT_TRUE(e3.is_dir());

  EXPECT_EQ("somedir", e3.name());
  EXPECT_EQ(sep / "somedir", e3.fs_path());
  EXPECT_EQ((sep / "somedir").string(), e3.path_as_string());
  EXPECT_EQ("/somedir/", e3.unix_dpath());

  EXPECT_TRUE(e4.has_parent());
  EXPECT_FALSE(e4.is_dir());
  EXPECT_EQ(e4.type(), entry_type::E_FILE);
  EXPECT_TRUE(e4.is_file());

  EXPECT_EQ("ipsum.py", e4.name());
  EXPECT_EQ(sep / "somedir" / "ipsum.py", e4.fs_path());
  EXPECT_EQ((sep / "somedir" / "ipsum.py").string(), e4.path_as_string());
  EXPECT_EQ("/somedir/ipsum.py", e4.unix_dpath());
}

TEST_F(entry_test, logical_paths) {
  auto local_os = std::make_shared<os_access_mock>();
  auto const physical_root = sep / "physical-source";
  local_os->add_dir(sep);
  local_os->add_dir(physical_root);
  local_os->add_dir(physical_root / "nested");
  local_os->add_file(physical_root / "nested" / "file.txt", "contents");

  // provisional_entry retains a reference to its path; these must outlive
  // the uncommitted entries below.
  auto const nested_path = physical_root / "nested";
  auto const file_path = nested_path / "file.txt";

  auto tree = entry_storage{};
  auto root_candidate = wi::provisional_entry(*local_os, physical_root);
  EXPECT_EQ("/", root_candidate.logical_path());
  EXPECT_EQ(physical_root.generic_string() + "/", root_candidate.unix_dpath());
  auto root = root_candidate.commit(tree).as_dir();

  auto dir_candidate = wi::provisional_entry(*local_os, nested_path, root);
  EXPECT_EQ("/nested/", dir_candidate.logical_path());
  auto dir = dir_candidate.commit(tree).as_dir();

  auto file_candidate = wi::provisional_entry(*local_os, file_path, dir);
  EXPECT_EQ("/nested/file.txt", file_candidate.logical_path());
  auto file = file_candidate.commit(tree);

  auto check_paths = [&] {
    EXPECT_EQ("/", root.logical_path());
    EXPECT_EQ("/nested/", dir.logical_path());
    EXPECT_EQ("/nested/file.txt", file.logical_path());
    EXPECT_EQ(sep, root.logical_fs_path());
    EXPECT_EQ(sep / "nested", dir.logical_fs_path());
    EXPECT_EQ(sep / "nested" / "file.txt", file.logical_fs_path());
    EXPECT_EQ(physical_root / "nested" / "file.txt", file.fs_path());
  };

  check_paths();
  test_logger lgr;
  progress prog{};
  tree.freeze_entries(lgr, prog);
  check_paths();
  tree.compress_path_components(lgr, prog);
  check_paths();
}

TEST_F(entry_test, physical_path_mappings) {
  auto local_os = std::make_shared<os_access_mock>();
  auto const source_b = sep / "source-b";

  local_os->add_dir(sep);
  local_os->add_dir(sep / "shared");
  local_os->add_file(sep / "shared" / "first.txt", "first");
  local_os->add_dir(source_b);
  local_os->add_dir(source_b / "shared");
  local_os->add_file(source_b / "shared" / "second.txt", "second");

  auto tree = entry_storage{};
  auto root = create_entry(tree, *local_os, sep).as_dir();
  auto shared = create_entry(tree, *local_os, sep / "shared", root).as_dir();
  auto first =
      create_entry(tree, *local_os, sep / "shared" / "first.txt", shared);

  // An all-zero physical-mapping field has no per-entry packed payload.
  EXPECT_EQ(std::string::npos, tree.dump_entries().find("physical mapping:"));
  EXPECT_EQ(0, tree.add_physical_path_mapping(sep, root.id()));

  auto const source_b_index =
      tree.add_physical_path_mapping(source_b, root.id());
  EXPECT_EQ(1, source_b_index);
  EXPECT_EQ(source_b_index,
            tree.add_physical_path_mapping(source_b, root.id()));

  // The logical parent belongs to root 0, but this file belongs to root 1.
  auto second =
      wi::provisional_entry(*local_os, source_b / "shared" / "second.txt",
                            shared, source_b_index)
          .commit(tree);

  auto check_paths = [&] {
    EXPECT_EQ(sep, root.fs_path());
    EXPECT_EQ(sep / "shared", shared.fs_path());
    EXPECT_EQ(sep / "shared" / "first.txt", first.fs_path());
    EXPECT_EQ(source_b / "shared" / "second.txt", second.fs_path());
    EXPECT_EQ("/shared/first.txt", first.unix_dpath());
    EXPECT_EQ("/shared/second.txt", second.unix_dpath());
    EXPECT_EQ("/shared/first.txt", first.logical_path());
    EXPECT_EQ("/shared/second.txt", second.logical_path());
    EXPECT_EQ(sep, root.logical_fs_path());
    EXPECT_EQ(sep / "shared", shared.logical_fs_path());
    EXPECT_EQ(sep / "shared" / "first.txt", first.logical_fs_path());
    EXPECT_EQ(sep / "shared" / "second.txt", second.logical_fs_path());
  };

  check_paths();
  EXPECT_NE(std::string::npos, tree.dump_entries().find("physical mapping:"));

  test_logger lgr;
  progress prog{};
  tree.freeze_entries(lgr, prog);
  check_paths();

  tree.compress_path_components(lgr, prog);
  check_paths();
}

TEST_F(entry_test, manifest_hardlinks_preserve_inode_identity) {
  auto const source = sep / "source";
  os->add_file(source, "contents");

  auto tree = entry_storage{};
  auto root = create_entry(tree, sep).as_dir();
  auto stat = os->symlink_info(source);
  stat.set_nlink(2);

  auto const regular_path = sep / "regular";
  auto regular = wi::provisional_entry(regular_path, stat, root, source)
                     .commit(tree)
                     .as_file();
  EXPECT_TRUE(
      std::holds_alternative<std::monostate>(regular.get_inode_identity()));

  auto const manifest_path = sep / "manifest";
  auto manifest = wi::provisional_entry(manifest_path, stat, root,
                                        wi::hardlink_source_mapping{source})
                      .commit(tree)
                      .as_file();
  EXPECT_TRUE(std::holds_alternative<wi::unique_inode_id>(
      manifest.get_inode_identity()));

  auto const alias_path = sep / "alias";
  wi::provisional_entry provisional(alias_path, root, manifest);
  EXPECT_EQ(entry_type::E_FILE, provisional.type());
  EXPECT_EQ("/alias", provisional.logical_path());
  auto alias = provisional.commit(tree).as_file();
  EXPECT_EQ(source, alias.fs_path());
  EXPECT_EQ(manifest.get_inode_identity(), alias.get_inode_identity());
  EXPECT_EQ(manifest.num_hard_links(), alias.num_hard_links());
}

TEST_F(entry_test, independent_physical_mappings) {
  auto local_os = std::make_shared<os_access_mock>();
  auto const source_a = sep / "first";
  auto const source_b = sep / "second";
  auto const target = sep / "blobs" / "opaque-hash";
  local_os->add_dir(sep);
  local_os->add_dir(source_a);
  local_os->add_dir(source_b);
  local_os->add_dir(source_a / "bar");
  local_os->add_dir(source_b / "bar");
  local_os->add_dir(source_a / "bar" / "common");
  local_os->add_dir(source_b / "bar" / "common");
  local_os->add_file(source_a / "bar" / "common" / "first.txt", "first");
  local_os->add_file(source_b / "bar" / "common" / "second.txt", "second");
  local_os->add_dir(sep / "blobs");
  local_os->add_file(target, "blob");

  auto tree = entry_storage{};
  auto root = create_entry(tree, *local_os, source_a).as_dir();
  auto bar = create_entry(tree, *local_os, source_a / "bar", root).as_dir();
  auto common =
      create_entry(tree, *local_os, source_a / "bar" / "common", bar).as_dir();

  // Both mappings have the *same* logical anchor, even though their
  // physical directories are different and /bar/common is merged.
  auto const first_mapping =
      tree.add_physical_path_mapping(source_a / "bar", bar.id());
  auto const second_mapping =
      tree.add_physical_path_mapping(source_b / "bar", bar.id());
  auto const first =
      wi::provisional_entry(
          source_a / "bar" / "common" / "first.txt",
          local_os->symlink_info(source_a / "bar" / "common" / "first.txt"),
          common, first_mapping)
          .commit(tree);
  auto const second =
      wi::provisional_entry(
          source_b / "bar" / "common" / "second.txt",
          local_os->symlink_info(source_b / "bar" / "common" / "second.txt"),
          common, second_mapping)
          .commit(tree);

  // An exact physical override is registered together with its new entry.
  auto const relocated =
      wi::provisional_entry(source_a / "bar" / "relocated.txt",
                            local_os->symlink_info(target), bar, target)
          .commit(tree);

  auto const relocated_dir_path = source_a / "bar" / "relocated-dir";
  auto const relocated_dir_source = source_b / "bar" / "common";
  auto relocated_dir =
      wi::provisional_entry(relocated_dir_path,
                            local_os->symlink_info(relocated_dir_source), bar,
                            relocated_dir_source)
          .commit(tree)
          .as_dir();
  auto const relocated_mapping = tree.physical_mapping_id(relocated_dir.id());
  auto const relocated_child =
      wi::provisional_entry(
          relocated_dir_source / "second.txt",
          local_os->symlink_info(relocated_dir_source / "second.txt"),
          relocated_dir, relocated_mapping)
          .commit(tree);

  auto check_paths = [&] {
    EXPECT_EQ(source_a / "bar" / "common" / "first.txt", first.fs_path());
    EXPECT_EQ(source_b / "bar" / "common" / "second.txt", second.fs_path());
    EXPECT_EQ(target, relocated.fs_path());
    EXPECT_EQ(relocated_dir_source, relocated_dir.fs_path());
    EXPECT_EQ(relocated_dir_source / "second.txt", relocated_child.fs_path());
    EXPECT_EQ(sep / "bar" / "relocated-dir" / "second.txt",
              relocated_child.logical_fs_path());
    EXPECT_EQ(relocated_mapping, tree.physical_mapping_id(relocated_dir.id()));
    EXPECT_EQ(sep / "bar" / "relocated.txt", relocated.logical_fs_path());
    EXPECT_EQ("/bar/common/second.txt", second.logical_path());
    auto const first_identity = first.get_inode_identity();
    auto const second_identity = second.get_inode_identity();
    ASSERT_TRUE(std::holds_alternative<scoped_inode_id>(first_identity));
    ASSERT_TRUE(std::holds_alternative<scoped_inode_id>(second_identity));
    EXPECT_EQ(first_mapping, std::get<scoped_inode_id>(first_identity).mapping);
    EXPECT_EQ(second_mapping,
              std::get<scoped_inode_id>(second_identity).mapping);
    EXPECT_TRUE(
        std::holds_alternative<std::monostate>(relocated.get_inode_identity()));
    EXPECT_TRUE(std::holds_alternative<std::monostate>(
        relocated_dir.get_inode_identity()));
    EXPECT_TRUE(std::holds_alternative<scoped_inode_id>(
        relocated_child.get_inode_identity()));
  };

  check_paths();

  test_logger lgr;
  progress prog{};

  tree.freeze_entries(lgr, prog);
  check_paths();

  tree.compress_path_components(lgr, prog);
  check_paths();
}

TEST_F(entry_test, factory_creates_expected_entry_kinds) {
  auto tree = entry_storage{};

  auto root = create_entry(tree, sep);
  ASSERT_TRUE(root);
  EXPECT_EQ(entry_type::E_DIR, root.type());
  EXPECT_TRUE(root.is_dir());

  auto test_pl = create_entry(tree, sep / "test.pl", root);
  ASSERT_TRUE(test_pl);
  EXPECT_EQ(entry_type::E_FILE, test_pl.type());
  EXPECT_FALSE(test_pl.is_dir());
  EXPECT_TRUE(test_pl.is_file());

  auto somelink = create_entry(tree, sep / "somelink", root);
  ASSERT_TRUE(somelink);
  EXPECT_EQ(entry_type::E_LINK, somelink.type());
  EXPECT_FALSE(somelink.is_dir());
  EXPECT_TRUE(somelink.is_link());

  auto somedir = create_entry(tree, sep / "somedir", root);
  ASSERT_TRUE(somedir);
  EXPECT_EQ(entry_type::E_DIR, somedir.type());
  EXPECT_TRUE(somedir.is_dir());

  auto ipsum_py = create_entry(tree, sep / "somedir" / "ipsum.py", somedir);
  ASSERT_TRUE(ipsum_py);
  EXPECT_EQ(entry_type::E_FILE, ipsum_py.type());
  EXPECT_FALSE(ipsum_py.is_dir());
  EXPECT_TRUE(ipsum_py.is_file());

  auto null_dev = create_entry(tree, sep / "somedir" / "null", somedir);
  ASSERT_TRUE(null_dev);
  EXPECT_EQ(entry_type::E_DEVICE, null_dev.type());
  EXPECT_FALSE(null_dev.is_dir());
  EXPECT_TRUE(null_dev.is_device());

  auto zero_dev = create_entry(tree, sep / "somedir" / "zero", somedir);
  ASSERT_TRUE(zero_dev);
  EXPECT_EQ(entry_type::E_DEVICE, zero_dev.type());
  EXPECT_FALSE(zero_dev.is_dir());
  EXPECT_TRUE(zero_dev.is_device());

  auto pipe = create_entry(tree, sep / "somedir" / "pipe", somedir);
  ASSERT_TRUE(pipe);
  EXPECT_EQ(entry_type::E_OTHER, pipe.type());
  EXPECT_FALSE(pipe.is_dir());
  EXPECT_TRUE(pipe.is_other());
}

TEST_F(entry_test, parent_roundtrip_and_less_revpath_work) {
  auto local_os = std::make_shared<os_access_mock>();
  auto root_path = make_root_path();

  local_os->add_dir(root_path);
  local_os->add_dir(root_path / "a");
  local_os->add_dir(root_path / "b");
  local_os->add_file(root_path / "a" / "x", "ax");
  local_os->add_file(root_path / "b" / "x", "bx");

  auto tree = entry_storage{};
  auto root = create_entry(tree, *local_os, root_path);
  auto a = create_entry(tree, *local_os, root_path / "a", root);
  auto b = create_entry(tree, *local_os, root_path / "b", root);
  auto ax = create_entry(tree, *local_os, root_path / "a" / "x", a);
  auto bx = create_entry(tree, *local_os, root_path / "b" / "x", b);

  ASSERT_TRUE(root);
  ASSERT_TRUE(a);
  ASSERT_TRUE(b);
  ASSERT_TRUE(ax);
  ASSERT_TRUE(bx);

  EXPECT_FALSE(root.has_parent());
  EXPECT_TRUE(a.has_parent());
  EXPECT_TRUE(ax.has_parent());

  EXPECT_EQ(root, a.parent());
  EXPECT_EQ(a, ax.parent());
  ASSERT_TRUE(ax.parent().parent());
  EXPECT_EQ(root, ax.parent().parent());

  test_logger lgr;
  progress prog{};
  tree.freeze_entries(lgr, prog);

  EXPECT_TRUE(a.less_revpath(b));
  EXPECT_FALSE(b.less_revpath(a));

  // Same basename, different parents.
  EXPECT_TRUE(ax.less_revpath(bx));
  EXPECT_FALSE(bx.less_revpath(ax));

  // A smaller index implies `less_revpath()`, equal ones imply nothing.
  EXPECT_LE(a.revpath_index(), b.revpath_index());
  EXPECT_EQ(ax.revpath_index(), bx.revpath_index());
}

TEST_F(entry_test, walk_visits_preorder_in_insertion_order) {
  auto local_os = std::make_shared<os_access_mock>();
  auto root_path = make_root_path();

  local_os->add_dir(root_path);
  local_os->add_dir(root_path / "a");
  local_os->add_file(root_path / "b", "b");
  local_os->add_file(root_path / "a" / "c", "c");

  auto tree = entry_storage{};
  auto root = create_entry(tree, *local_os, root_path).as_dir();
  auto a = create_entry(tree, *local_os, root_path / "a", root).as_dir();
  auto b = create_entry(tree, *local_os, root_path / "b", root);
  auto c = create_entry(tree, *local_os, root_path / "a" / "c", a);

  ASSERT_TRUE(root);
  ASSERT_TRUE(a);
  ASSERT_TRUE(b);
  ASSERT_TRUE(c);

  progress prog{};
  test_logger lgr;
  tree.freeze_entries(lgr, prog);

  std::vector<std::string> visited;
  root.walk([&](wi::entry_handle e) { visited.push_back(e.unix_dpath()); });

  EXPECT_EQ((std::vector<std::string>{
                "/",
                "/a/",
                "/a/c",
                "/b",
            }),
            visited);
}

TEST_F(entry_test, accept_visits_dirs_pre_and_post_in_current_order) {
  auto local_os = std::make_shared<os_access_mock>();
  auto root_path = make_root_path();

  local_os->add_dir(root_path);
  local_os->add_dir(root_path / "a");
  local_os->add_file(root_path / "b", "b");
  local_os->add_file(root_path / "a" / "c", "c");

  auto tree = entry_storage{};
  auto root = create_entry(tree, *local_os, root_path).as_dir();
  auto a = create_entry(tree, *local_os, root_path / "a", root).as_dir();
  auto b = create_entry(tree, *local_os, root_path / "b", root);
  auto c = create_entry(tree, *local_os, root_path / "a" / "c", a);

  ASSERT_TRUE(root);
  ASSERT_TRUE(a);
  ASSERT_TRUE(b);
  ASSERT_TRUE(c);

  progress prog{};
  test_logger lgr;
  tree.freeze_entries(lgr, prog);

  recording_visitor pre;
  root.accept(pre, true);
  EXPECT_EQ((std::vector<std::string>{
                "dir:/",
                "dir:/a/",
                "file:/a/c",
                "file:/b",
            }),
            pre.events);

  recording_visitor post;
  root.accept(post, false);
  EXPECT_EQ((std::vector<std::string>{
                "file:/a/c",
                "dir:/a/",
                "file:/b",
                "dir:/",
            }),
            post.events);
}

TEST_F(entry_test, find_works_below_and_above_lookup_threshold) {
  {
    auto tree = entry_storage{};
    auto root = create_entry(tree, sep).as_dir();
    ASSERT_TRUE(root);

    create_entry(tree, sep / "somelink", root);
    create_entry(tree, sep / "somedir", root);
    create_entry(tree, sep / "test.pl", root);

    auto found_small = root.find("somelink");
    ASSERT_TRUE(found_small);
    EXPECT_EQ("somelink", found_small.name());
    EXPECT_EQ(entry_type::E_LINK, found_small.type());
    EXPECT_FALSE(root.find("does-not-exist").valid());
  }

  {
    // Synthetic large directory to force the lookup-table path.
    auto local_os = std::make_shared<os_access_mock>();
    auto root_path = make_root_path();

    local_os->add_dir(root_path);
    for (int i = 0; i < 20; ++i) {
      local_os->add_file(root_path / ("f" + std::to_string(i)), "x");
    }

    auto tree = entry_storage{};
    auto big_root = create_entry(tree, *local_os, root_path).as_dir();
    ASSERT_TRUE(big_root);

    for (int i = 0; i < 20; ++i) {
      create_entry(tree, *local_os, root_path / ("f" + std::to_string(i)),
                   big_root);
    }

    auto found_first = big_root.find("f0");
    auto found_mid = big_root.find("f11");
    auto found_last = big_root.find("f19");

    ASSERT_TRUE(found_first);
    ASSERT_TRUE(found_mid);
    ASSERT_TRUE(found_last);

    EXPECT_EQ("f0", found_first.name());
    EXPECT_EQ("f11", found_mid.name());
    EXPECT_EQ("f19", found_last.name());
    EXPECT_FALSE(big_root.find("f20"));
  }
}

TEST_F(entry_test,
       remove_empty_dirs_removes_recursively_and_keeps_nonempty_subtrees) {
  auto local_os = std::make_shared<os_access_mock>();
  auto root_path = make_root_path();

  local_os->add_dir(root_path);
  local_os->add_dir(root_path / "keep");
  local_os->add_file(root_path / "keep" / "file.txt", "payload");
  local_os->add_dir(root_path / "empty_a");
  local_os->add_dir(root_path / "nested");
  local_os->add_dir(root_path / "nested" / "empty_b");

  auto tree = entry_storage{};
  auto root = create_entry(tree, *local_os, root_path).as_dir();
  auto keep = create_entry(tree, *local_os, root_path / "keep", root).as_dir();
  auto keep_file =
      create_entry(tree, *local_os, root_path / "keep" / "file.txt", keep);
  auto empty_a =
      create_entry(tree, *local_os, root_path / "empty_a", root).as_dir();
  auto nested =
      create_entry(tree, *local_os, root_path / "nested", root).as_dir();
  auto empty_b =
      create_entry(tree, *local_os, root_path / "nested" / "empty_b", nested)
          .as_dir();

  ASSERT_TRUE(root);
  ASSERT_TRUE(keep);
  ASSERT_TRUE(keep_file);
  ASSERT_TRUE(empty_a);
  ASSERT_TRUE(nested);
  ASSERT_TRUE(empty_b);

  progress prog{};
  prog.dirs_scanned = 4;
  prog.dirs_found = 4;

  tree.remove_empty_dirs(prog);

  test_logger lgr;
  tree.freeze_entries(lgr, prog);

  std::vector<std::string> after;
  root.walk([&](wi::entry_handle e) { after.push_back(e.unix_dpath()); });
  EXPECT_EQ((std::vector<std::string>{
                "/",
                "/keep/",
                "/keep/file.txt",
            }),
            after);

  // We started with 4 non-root dirs: keep, empty_a, nested, empty_b.
  // empty_a, nested, and empty_b should be removed.
  EXPECT_EQ(1, prog.dirs_scanned);
  EXPECT_EQ(1, prog.dirs_found);
}

TEST_F(entry_test, link_scan_reads_link_target_and_updates_counters) {
  auto tree = entry_storage{};
  auto root = create_entry(tree, sep);
  ASSERT_TRUE(root);

  auto somelink = create_entry(tree, sep / "somelink", root).as_link();
  auto somedir = create_entry(tree, sep / "somedir", root).as_dir();
  auto bad = create_entry(tree, sep / "somedir" / "bad", somedir).as_link();

  ASSERT_TRUE(somelink);
  ASSERT_TRUE(somedir);
  ASSERT_TRUE(bad);

  progress prog1{};
  somelink.scan(*os, prog1);
  EXPECT_EQ(fs::path{"somedir"} / "ipsum.py", fs::path{somelink.linkname()});
  EXPECT_EQ(somelink.size(), prog1.original_size);
  EXPECT_EQ(somelink.size_info().allocated, prog1.allocated_original_size);
  EXPECT_EQ(somelink.size(), prog1.symlink_size);

  progress prog2{};
  bad.scan(*os, prog2);
  EXPECT_EQ(fs::path{".."} / "foo", fs::path{bad.linkname()});
  EXPECT_EQ(bad.size(), prog2.original_size);
  EXPECT_EQ(bad.size_info().allocated, prog2.allocated_original_size);
  EXPECT_EQ(bad.size(), prog2.symlink_size);
}

TEST_F(entry_test, root_dir_must_be_a_directory) {
  auto tree = entry_storage{};

  EXPECT_THAT([&] { create_entry(tree, sep / "somelink"); },
              testing::ThrowsMessage<dwarfs::runtime_error>(
                  testing::HasSubstr("must be a directory")));
}

TEST_F(entry_test, file_create_data_initializes_file_state) {
  auto tree = entry_storage{};

  auto root = create_entry(tree, sep);
  ASSERT_TRUE(root);

  auto empty = create_entry(tree, sep / "empty", root);
  ASSERT_TRUE(empty);

  auto f = empty.as_file();
  ASSERT_TRUE(f);

  f.create_data();

  EXPECT_FALSE(f.is_invalid());
  EXPECT_EQ(1, f.hardlink_count());
  EXPECT_FALSE(f.inode_num().has_value());
  EXPECT_TRUE(f.digest().empty());
}

TEST_F(entry_test, file_hardlink_shares_invalid_state) {
  auto tree = entry_storage{};

  auto root = create_entry(tree, sep);
  ASSERT_TRUE(root);

  auto foo_entry = create_entry(tree, sep / "foo.pl", root);
  auto bar_entry = create_entry(tree, sep / "bar.pl", root);
  ASSERT_TRUE(foo_entry);
  ASSERT_TRUE(bar_entry);

  auto foo = foo_entry.as_file();
  auto bar = bar_entry.as_file();
  ASSERT_TRUE(foo);
  ASSERT_TRUE(bar);

  foo.create_data();

  progress prog{};
  bar.hardlink(foo, prog);

  EXPECT_FALSE(foo.is_invalid());
  EXPECT_FALSE(bar.is_invalid());

  foo.set_invalid();

  EXPECT_TRUE(foo.is_invalid());
  EXPECT_TRUE(bar.is_invalid());
}

TEST_F(entry_test, file_hardlink_shares_inode_num_state) {
  auto tree = entry_storage{};

  auto root = create_entry(tree, sep);
  ASSERT_TRUE(root);

  auto foo_entry = create_entry(tree, sep / "foo.pl", root);
  auto bar_entry = create_entry(tree, sep / "bar.pl", root);
  ASSERT_TRUE(foo_entry);
  ASSERT_TRUE(bar_entry);

  auto foo = foo_entry.as_file();
  auto bar = bar_entry.as_file();
  ASSERT_TRUE(foo);
  ASSERT_TRUE(bar);

  foo.create_data();

  progress prog{};
  bar.hardlink(foo, prog);

  EXPECT_FALSE(foo.inode_num().has_value());
  EXPECT_FALSE(bar.inode_num().has_value());

  foo.set_inode_num(1234);

  ASSERT_TRUE(foo.inode_num().has_value());
  ASSERT_TRUE(bar.inode_num().has_value());
  EXPECT_EQ(1234, *foo.inode_num());
  EXPECT_EQ(1234, *bar.inode_num());
}

TEST_F(entry_test, file_hardlink_count_increments_and_is_shared) {
  auto tree = entry_storage{};

  auto root = create_entry(tree, sep);
  ASSERT_TRUE(root);

  auto foo_entry = create_entry(tree, sep / "foo.pl", root);
  auto bar_entry = create_entry(tree, sep / "bar.pl", root);
  ASSERT_TRUE(foo_entry);
  ASSERT_TRUE(bar_entry);

  auto foo = foo_entry.as_file();
  auto bar = bar_entry.as_file();
  ASSERT_TRUE(foo);
  ASSERT_TRUE(bar);

  foo.create_data();

  EXPECT_EQ(1, foo.hardlink_count());

  progress prog{};
  auto const [foo_size, foo_allocated_size] = foo.size_info();

  bar.hardlink(foo, prog);

  EXPECT_EQ(2, foo.hardlink_count());
  EXPECT_EQ(2, bar.hardlink_count());

  EXPECT_EQ(foo_size, prog.hardlink_size);
  EXPECT_EQ(foo_allocated_size, prog.allocated_hardlink_size);
  EXPECT_EQ(1, prog.hardlinks);
}

TEST_F(entry_test, file_hardlink_shares_hash_state) {
  auto tree = entry_storage{};

  auto root = create_entry(tree, sep);
  ASSERT_TRUE(root);

  auto foo_entry = create_entry(tree, sep / "foo.pl", root);
  auto bar_entry = create_entry(tree, sep / "bar.pl", root);
  ASSERT_TRUE(foo_entry);
  ASSERT_TRUE(bar_entry);

  auto foo = foo_entry.as_file();
  auto bar = bar_entry.as_file();
  ASSERT_TRUE(foo);
  ASSERT_TRUE(bar);

  foo.create_data();

  progress prog{};
  bar.hardlink(foo, prog);

  auto mm = os->open_file(sep / "foo.pl");
  foo.scan(mm, prog, true);

  EXPECT_EQ(hexlify(foo.digest()), hexlify(bar.digest()));
  EXPECT_FALSE(foo.digest().empty());
}

TEST_F(entry_test, file_inode_num_requires_data) {
  auto tree = entry_storage{};

  auto root = create_entry(tree, sep);
  ASSERT_TRUE(root);

  auto empty_entry = create_entry(tree, sep / "empty", root);
  ASSERT_TRUE(empty_entry);

  auto f = empty_entry.as_file();
  ASSERT_TRUE(f);

  ASSERT_DEATH(
      { [[maybe_unused]] auto const& ino = f.inode_num(); }, "file data unset");
}

TEST_F(entry_test, file_set_inode_num_requires_data) {
  auto tree = entry_storage{};

  auto root = create_entry(tree, sep);
  ASSERT_TRUE(root);

  auto empty_entry = create_entry(tree, sep / "empty", root);
  ASSERT_TRUE(empty_entry);

  auto f = empty_entry.as_file();
  ASSERT_TRUE(f);

  ASSERT_DEATH(f.set_inode_num(1), "file data unset");
}

TEST_F(entry_test, file_set_inode_num_only_once) {
  auto tree = entry_storage{};

  auto root = create_entry(tree, sep);
  ASSERT_TRUE(root);

  auto empty_entry = create_entry(tree, sep / "empty", root);
  ASSERT_TRUE(empty_entry);

  auto f = empty_entry.as_file();
  ASSERT_TRUE(f);

  f.create_data();
  f.set_inode_num(1234);

  ASSERT_DEATH(f.set_inode_num(5678),
               "attempt to set inode number more than once");
}

TEST_F(entry_test, file_set_inode_rejects_second_assignment) {
  auto tree = entry_storage{};

  auto root = create_entry(tree, sep);
  ASSERT_TRUE(root);

  auto empty_entry = create_entry(tree, sep / "empty", root);
  ASSERT_TRUE(empty_entry);

  auto f = empty_entry.as_file();
  ASSERT_TRUE(f);

  auto ino1 = tree.create_inode();
  auto ino2 = tree.create_inode();

  f.set_inode(ino1.id());

  ASSERT_DEATH(f.set_inode(ino2.id()), "inode already set for file");
}

TEST_F(entry_test, inode_number_order) {
  for (auto const& numbers : std::vector<std::vector<uint32_t>>{
           {}, {0}, {0, 1, 2, 3}, {3, 0, 5, 1, 4, 2}}) {
    SCOPED_TRACE(numbers.size());

    auto tree = entry_storage{};
    progress prog{};
    test_logger lgr;
    wi::inode_manager im(lgr, tree, prog, writer::inode_options{}, false);

    for (auto num : numbers) {
      tree.create_inode().set_num(num);
    }

    size_t next = 0;
    im.for_each_inode_in_order([&](wi::const_inode_handle ino) {
      ASSERT_LT(next, numbers.size());
      EXPECT_EQ(next, ino.num());
      EXPECT_EQ(next, numbers.at(ino.id().index()));
      ++next;
    });
    EXPECT_EQ(numbers.size(), next);
  }
}

TEST_F(entry_test, append_inode_chunks) {
  auto tree = entry_storage{};
  constexpr file_size_t large_hole = INT64_C(1) << 40;

  auto empty = tree.create_inode();
  auto data = tree.create_inode();
  auto sparse = tree.create_inode();
  auto inconsistent = tree.create_inode();

  writer::inode_fragments frags;
  frags.emplace_back(writer::fragment_category(0), 10);
  frags.emplace_back(writer::fragment_category(1), 0);
  tree.set_inode_fragments(data.id(), frags);
  data.fragments_view()[0].add_chunk(1, 20, 4);
  data.fragments_view()[0].add_chunk(2, 30, 6);

  frags.clear();
  frags.emplace_back(writer::fragment_category(0), large_hole);
  frags.emplace_back(writer::fragment_category(1), 7);
  tree.set_inode_fragments(sparse.id(), frags);
  tree.set_inode_fragments(inconsistent.id(), frags);
  sparse.fragments_view()[0].add_hole(large_hole);
  sparse.fragments_view()[1].add_chunk(3, 40, 7);
  inconsistent.fragments_view()[0].add_hole(large_hole);
  inconsistent.fragments_view()[1].add_chunk(3, 40, 6);

  // Exercise both the synchronized and frozen storage implementations.
  for (bool frozen : {false, true}) {
    SCOPED_TRACE(frozen);

    if (frozen) {
      tree.freeze_inodes();
    }

    thrift::metadata::metadata::chunks_member_type chunks;
    std::optional<wi::inode_hole_mapper> hole_mapper;
    EXPECT_TRUE(empty.append_chunks_to(chunks, hole_mapper));
    EXPECT_TRUE(chunks.empty());

    ASSERT_TRUE(data.append_chunks_to(chunks, hole_mapper));
    ASSERT_EQ(2, chunks.size());
    EXPECT_EQ(1, chunks[0].block().value());
    EXPECT_EQ(20, chunks[0].offset().value());
    EXPECT_EQ(4, chunks[0].size().value());
    EXPECT_EQ(2, chunks[1].block().value());
    EXPECT_EQ(30, chunks[1].offset().value());
    EXPECT_EQ(6, chunks[1].size().value());

    hole_mapper.emplace(4, 4096, 4096);

    EXPECT_FALSE(inconsistent.append_chunks_to(chunks, hole_mapper));
    EXPECT_EQ(2, chunks.size());
    EXPECT_FALSE(hole_mapper->has_holes());
    EXPECT_TRUE(hole_mapper->large_hole_sizes().empty());

    ASSERT_TRUE(sparse.append_chunks_to(chunks, hole_mapper));
    ASSERT_EQ(4, chunks.size());
    EXPECT_TRUE(hole_mapper->is_hole(chunks[2]));
    EXPECT_THAT(hole_mapper->large_hole_sizes(),
                ::testing::ElementsAre(large_hole));
    EXPECT_EQ(3, chunks[3].block().value());
    EXPECT_EQ(40, chunks[3].offset().value());
    EXPECT_EQ(7, chunks[3].size().value());
  }
}

TEST_F(entry_test, storage_file_hash_size_must_be_consistent) {
  auto tree = entry_storage{};

  auto root = create_entry(tree, sep);
  auto foo = create_entry(tree, sep / "foo.pl", root).as_file();
  auto bar = create_entry(tree, sep / "bar.pl", root).as_file();

  ASSERT_TRUE(root);
  ASSERT_TRUE(foo);
  ASSERT_TRUE(bar);

  tree.create_packed_file_data(foo.id());
  tree.create_packed_file_data(bar.id());

  std::array<std::byte, 16> foo_digest{};
  std::array<std::byte, 32> bar_digest{};

  tree.set_file_digest(foo.id(), foo_digest);

  EXPECT_DEATH(tree.set_file_digest(bar.id(), bar_digest),
               "digest buffer size mismatch: expected 16, got 32");

  auto foo_hash = tree.get_file_digest(foo.id());

  EXPECT_EQ(16, foo_hash.size());
}

TEST_F(entry_test, frozen_panic) {
  auto tree = entry_storage{};

  auto root = create_entry(tree, sep);
  auto file = create_entry(tree, sep / "foo.pl", root).as_file();
  auto link = create_entry(tree, sep / "somelink", root).as_link();

  progress prog{};
  test_logger lgr;
  tree.freeze_entries(lgr, prog);

  EXPECT_DEATH(tree.freeze_entries(lgr, prog), "entry_storage is frozen");
  EXPECT_DEATH(create_entry(tree, sep / "foo.pl", root),
               "entry_storage is frozen");
  EXPECT_DEATH(tree.create_packed_file_data(file.id()),
               "entry_storage is frozen");
  EXPECT_DEATH(tree.find_in_dir(root.as_dir().id(), "foo.pl"),
               "entry_storage is frozen");
  EXPECT_DEATH(tree.set_file_digest(file.id(), std::array<std::byte, 32>{}),
               "entry_storage is frozen");

  EXPECT_DEATH(tree.set_link_target(link.id(), "target", prog),
               "entry_storage is frozen");
  EXPECT_DEATH(tree.remove_empty_dirs(prog), "entry_storage is frozen");
  EXPECT_DEATH(tree.create_hardlink(file.id(), file.id(), prog),
               "entry_storage is frozen");

  auto inode = tree.create_inode();

  tree.freeze_inodes();

  EXPECT_DEATH(tree.freeze_inodes(), "entry_storage is frozen");
  EXPECT_DEATH(tree.create_inode(), "entry_storage is frozen");
  EXPECT_DEATH(tree.set_inode_scan_error(
                   inode.id(), file.id(),
                   std::make_exception_ptr(std::runtime_error("scan error"))),
               "entry_storage is frozen");

  writer::inode_fragments frags;
  EXPECT_DEATH(tree.set_inode_fragments(inode.id(), frags),
               "entry_storage is frozen");

  std::array<writer::internal::inode_similarity_hash_data, 1> hash_data{{
      {writer::fragment_category(0), 42},
  }};
  EXPECT_DEATH(tree.set_inode_similarity(inode.id(), hash_data),
               "entry_storage is frozen");
}

TEST_F(entry_test, synchronized_storage_operations) {
  auto tree = entry_storage{};

  auto root = create_entry(tree, sep);
  auto file = create_entry(tree, sep / "foo.pl", root).as_file();
  auto dir = create_entry(tree, sep / "somedir", root).as_dir();

  tree.set_entry_index(dir.id(), 42);
  EXPECT_EQ(42, tree.get_entry_index(dir.id()).value());
  EXPECT_FALSE(tree.get_entry_index(root.as_dir().id()).has_value());

  tree.set_file_order_index(file.id(), 17);
  EXPECT_EQ(17, tree.get_file_order_index(file.id()));

  EXPECT_FALSE(tree.has_bulk_compressed_path_components());

  EXPECT_DEATH(
      tree.for_each_entry_in_dir(root.as_dir().id(), [](wi::entry_id) {}),
      "entry_storage is not frozen");

  EXPECT_DEATH(tree.entry_less_revpath(file.id(), file.id()),
               "entry_storage is not frozen");

  EXPECT_DEATH(tree.entry_revpath_index(file.id()),
               "entry_storage is not frozen");

  EXPECT_DEATH(tree.get_sorted_path_components(),
               "entry_storage is not frozen");

  EXPECT_DEATH(tree.get_path_component_index(root.id()),
               "entry_storage is not frozen");

  EXPECT_DEATH(tree.steal_bulk_compressed_path_components(),
               "entry_storage is not frozen");

  EXPECT_DEATH(tree.drop_file_digests(), "entry_storage is not frozen");

  {
    wi::file_id_vector vec;
    EXPECT_DEATH(tree.sort_file_id_vector(vec), "entry_storage is not frozen");
  }

  auto inode = tree.create_inode();

  tree.set_inode_num(inode.id(), 1234);
  EXPECT_EQ(1234, tree.get_inode_num(inode.id()).value());

  writer::inode_fragments frags;
  frags.emplace_back(writer::fragment_category(0), 42);
  tree.set_inode_fragments(inode.id(), frags);

  tree.inode_fragment_add_data_chunk(inode.id(), 0, 0, 0, 1024);
  tree.inode_fragment_add_hole_chunk(inode.id(), 0, 1024);

  auto const& chunks = tree.get_inode_fragment_packed_chunks(inode.id(), 0);
  EXPECT_EQ(2, chunks.size());

  auto const nsh = writer::internal::nilsimsa::hash_type{1, 2, 3, 4};
  std::array<writer::internal::inode_similarity_hash_data, 2> hash_data{{
      {writer::fragment_category(0), 42},
      {writer::fragment_category(1, 7), nsh},
  }};
  tree.set_inode_similarity(inode.id(), hash_data);

  EXPECT_EQ(42, tree.get_inode_similarity_hash(inode.id(),
                                               writer::fragment_category{0})
                    .value());
  auto ptr =
      tree.get_inode_nilsimsa_hash(inode.id(), writer::fragment_category{1, 7});
  ASSERT_NE(ptr, nullptr);
  EXPECT_EQ(nsh, *ptr);

  std::ostringstream oss;
  tree.dump_inode_similarity(inode.id(), oss,
                             [](writer::fragment_category cat) {
                               auto str = std::to_string(cat.value());
                               if (cat.has_subcategory()) {
                                 str += "/" + std::to_string(cat.subcategory());
                               }
                               return str + " ";
                             });
  EXPECT_THAT(oss.str(), testing::HasSubstr("similarity hashes:"));
  EXPECT_THAT(oss.str(), testing::HasSubstr("0 basic"));
  EXPECT_THAT(oss.str(), testing::HasSubstr("1/7 nilsimsa"));
}

TEST_F(entry_test, directory_entry_index_after_freeze) {
  auto tree = entry_storage{};
  auto root = create_entry(tree, sep).as_dir();
  auto dir = create_entry(tree, sep / "somedir", root).as_dir();
  create_entry(tree, sep / "foo.pl", root);

  EXPECT_FALSE(root.entry_index().has_value());
  EXPECT_FALSE(dir.entry_index().has_value());

  progress prog{};
  test_logger lgr;
  tree.freeze_entries(lgr, prog);

  root.set_entry_index(0);
  dir.set_entry_index(42);

  wi::const_dir_handle const croot = root;
  wi::const_dir_handle const cdir = dir;
  EXPECT_EQ(0, croot.entry_index().value());
  EXPECT_EQ(42, cdir.entry_index().value());
  EXPECT_DEATH(dir.set_entry_index(43),
               "attempt to set entry index more than once");
}

namespace {

struct entry_handle_test : entry_test {
  entry_storage storage;

  wi::entry_handle root;
  wi::file_handle file;
  wi::dir_handle somedir;
  wi::link_handle link;
  wi::device_handle dev;
  wi::other_handle other;
  wi::entry_handle nested_file;
  wi::entry_handle nested_dev;

  void SetUp() override {
    entry_test::SetUp();

    root = create_entry(storage, sep);
    ASSERT_TRUE(root);

    file = create_entry(storage, sep / "test.pl", root).as_file();
    somedir = create_entry(storage, sep / "somedir", root).as_dir();
    link = create_entry(storage, sep / "somelink", root).as_link();
    dev = create_entry(storage, sep / "somedir" / "null", somedir).as_device();
    other = create_entry(storage, sep / "somedir" / "pipe", somedir).as_other();
    nested_file = create_entry(storage, sep / "somedir" / "ipsum.py", somedir);
    nested_dev = create_entry(storage, sep / "somedir" / "null", somedir);

    ASSERT_TRUE(file);
    ASSERT_TRUE(somedir);
    ASSERT_TRUE(link);
    ASSERT_TRUE(dev);
    ASSERT_TRUE(other);
    ASSERT_TRUE(nested_file);
    ASSERT_TRUE(nested_dev);
  }

  void scan_link_target() {
    progress prog{};
    link.scan(*os, prog);
  }
};

} // namespace

TEST_F(entry_handle_test, typed_handles_convert_to_const_typed_handles) {
  scan_link_target();

  auto cfile = static_cast<wi::const_file_handle>(file);
  auto cdir = static_cast<wi::const_dir_handle>(somedir);
  auto clink = static_cast<wi::const_link_handle>(link);
  auto cdev = static_cast<wi::const_device_handle>(dev);
  auto cother = static_cast<wi::const_other_handle>(other);

  ASSERT_TRUE(cfile);
  ASSERT_TRUE(cdir);
  ASSERT_TRUE(clink);
  ASSERT_TRUE(cdev);
  ASSERT_TRUE(cother);

  EXPECT_EQ(file.name(), cfile.name());
  EXPECT_EQ(file.path_as_string(), cfile.path_as_string());

  EXPECT_EQ(somedir.name(), cdir.name());
  EXPECT_EQ("/somedir/", cdir.unix_dpath());

  EXPECT_EQ(link.name(), clink.name());
  EXPECT_EQ(fs::path{"somedir"} / "ipsum.py", fs::path{clink.linkname()});
}

TEST_F(entry_handle_test, mutable_typed_handles_construct_const_entry_handles) {
  wi::const_entry_handle ce_file(file);
  wi::const_entry_handle ce_dir(somedir);
  wi::const_entry_handle ce_link(link);
  wi::const_entry_handle ce_dev(dev);
  wi::const_entry_handle ce_other(other);

  ASSERT_TRUE(ce_file);
  ASSERT_TRUE(ce_dir);
  ASSERT_TRUE(ce_link);
  ASSERT_TRUE(ce_dev);
  ASSERT_TRUE(ce_other);

  EXPECT_TRUE(ce_file.is_file());
  EXPECT_TRUE(ce_dir.is_dir());
  EXPECT_TRUE(ce_link.is_link());
  EXPECT_TRUE(ce_dev.is_device());
  EXPECT_TRUE(ce_other.is_other());

  EXPECT_FALSE(ce_file.is_dir());
  EXPECT_FALSE(ce_dir.is_file());
  EXPECT_FALSE(ce_link.is_device());
  EXPECT_FALSE(ce_dev.is_link());
  EXPECT_FALSE(ce_other.is_file());

  ASSERT_TRUE(ce_file.as_file());
  ASSERT_TRUE(ce_dir.as_dir());
  ASSERT_TRUE(ce_link.as_link());
  ASSERT_TRUE(ce_dev.as_device());
  ASSERT_TRUE(ce_other.as_other());

  EXPECT_FALSE(ce_file.as_link());
  EXPECT_FALSE(ce_link.as_file());
  EXPECT_FALSE(ce_dir.as_device());

  EXPECT_TRUE(ce_dev.as_device());
  EXPECT_FALSE(ce_other.as_device());
  EXPECT_FALSE(ce_dev.as_other());
  EXPECT_TRUE(ce_other.as_other());
}

TEST_F(entry_handle_test, const_handles_preserve_parent_information) {
  wi::const_entry_handle cf(nested_file);
  wi::const_entry_handle cd(nested_dev);

  ASSERT_TRUE(cf.has_parent());
  ASSERT_TRUE(cd.has_parent());

  auto file_parent = cf.parent();
  auto dev_parent = cd.parent();

  ASSERT_TRUE(file_parent);
  ASSERT_TRUE(dev_parent);

  EXPECT_TRUE(file_parent.is_dir());
  EXPECT_TRUE(dev_parent.is_dir());

  EXPECT_EQ("/somedir/", file_parent.unix_dpath());
  EXPECT_EQ("/somedir/", dev_parent.unix_dpath());

  ASSERT_TRUE(file_parent.parent());
  EXPECT_EQ("/", file_parent.parent().unix_dpath());
}

TEST_F(entry_handle_test, handle_hash_support_works_for_all_types) {
  std::unordered_set<wi::entry_handle> entries;
  entries.insert(root);
  entries.insert(root);
  EXPECT_EQ(1, entries.size());

  std::unordered_set<wi::file_handle> files;
  files.insert(file);
  files.insert(file);
  EXPECT_EQ(1, files.size());

  std::unordered_set<wi::dir_handle> dirs;
  dirs.insert(somedir);
  dirs.insert(somedir);
  EXPECT_EQ(1, dirs.size());

  std::unordered_set<wi::link_handle> links;
  links.insert(link);
  links.insert(link);
  EXPECT_EQ(1, links.size());

  std::unordered_set<wi::device_handle> devices;
  devices.insert(dev);
  devices.insert(dev);
  EXPECT_EQ(1, devices.size());

  std::unordered_set<wi::other_handle> others;
  others.insert(other);
  others.insert(other);
  EXPECT_EQ(1, others.size());
}

TEST(entry_id_test, entry_id_convertibility) {
  wi::entry_id id1{entry_type::E_FILE, 42};

  EXPECT_EQ(entry_type::E_FILE, id1.type());
  EXPECT_EQ(42, id1.index());

  wi::file_id fid1(id1);
  wi::dir_id did1(id1);

  ASSERT_TRUE(fid1.valid());
  EXPECT_EQ(entry_type::E_FILE, fid1.type());
  EXPECT_EQ(42, fid1.index());

  EXPECT_FALSE(did1.valid());

  wi::entry_id id2 = fid1;
  wi::entry_id id3 = did1;

  EXPECT_EQ(id1, id2);
  EXPECT_FALSE(id3.valid());
}

TEST(entry_id_vector_test, value_packing) {
  wi::entry_id_vector vec;
  vec.push_back(wi::entry_id{entry_type::E_FILE, 42});
  vec.push_back(wi::entry_id{entry_type::E_DIR, 17});

  EXPECT_TRUE(vec.is_inline());

  EXPECT_THAT(vec, testing::ElementsAre(wi::entry_id{entry_type::E_FILE, 42},
                                        wi::entry_id{entry_type::E_DIR, 17}));

  wi::file_id_vector fvec;
  fvec.push_back(wi::file_id{wi::entry_id{entry_type::E_FILE, 42}});
  fvec.push_back(wi::file_id{wi::entry_id{entry_type::E_FILE, 43}});

  EXPECT_TRUE(fvec.is_inline());

  EXPECT_THAT(fvec, testing::ElementsAre(wi::entry_id{entry_type::E_FILE, 42},
                                         wi::entry_id{entry_type::E_FILE, 43}));
}

TEST(inode_fragments_test, to_string_without_category_mapper) {
  writer::inode_fragments fragments;
  fragments.emplace_back(writer::fragment_category{7, 3}, 12);

  EXPECT_EQ(fragments.to_string(), "[(7/3, 12)]");
}
