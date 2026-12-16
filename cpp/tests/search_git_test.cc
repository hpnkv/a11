/*
 * Copyright 2026 The A11 Authors
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include <filesystem>
#include <random>

#include <git2.h>
#include <gtest/gtest.h>

#include "a11/search/git_tree.h"

namespace a11::search {
namespace {
TEST(SearchGit, LooseAndPackedImmutableTrees) {
  ASSERT_GE(git_libgit2_init(), 0);
  const auto directory =
      std::filesystem::temp_directory_path() /
      ("a11-git-test-" + std::to_string(std::random_device{}()));
  git_repository* raw = nullptr;
  ASSERT_EQ(git_repository_init(&raw, directory.string().c_str(), 1), 0);
  std::unique_ptr<git_repository, decltype(&git_repository_free)> repository(
      raw, git_repository_free);
  git_oid blob{};
  constexpr std::string_view content = "prefix needle\nneedle suffix\n";
  ASSERT_EQ(git_blob_create_frombuffer(&blob, repository.get(), content.data(),
                                       content.size()),
            0);
  git_treebuilder* raw_builder = nullptr;
  ASSERT_EQ(git_treebuilder_new(&raw_builder, repository.get(), nullptr), 0);
  std::unique_ptr<git_treebuilder, decltype(&git_treebuilder_free)> builder(
      raw_builder, git_treebuilder_free);
  ASSERT_EQ(git_treebuilder_insert(nullptr, builder.get(), "file.txt", &blob,
                                   GIT_FILEMODE_BLOB),
            0);
  ASSERT_EQ(git_treebuilder_insert(nullptr, builder.get(), "symlink", &blob,
                                   GIT_FILEMODE_LINK),
            0);
  git_oid root{};
  ASSERT_EQ(git_treebuilder_write(&root, builder.get()), 0);
  char revision[GIT_OID_HEXSZ + 1]{};
  git_oid_tostr(revision, sizeof(revision), &root);
  auto query = Query::Compile("needle", {.kind = PatternKind::kLiteral});
  ASSERT_TRUE(query.ok());
  for (bool packed : {false, true}) {
    if (packed) {
      git_packbuilder* raw_pack = nullptr;
      ASSERT_EQ(git_packbuilder_new(&raw_pack, repository.get()), 0);
      std::unique_ptr<git_packbuilder, decltype(&git_packbuilder_free)> pack(
          raw_pack, git_packbuilder_free);
      ASSERT_EQ(git_packbuilder_insert_tree(pack.get(), &root), 0);
      ASSERT_EQ(git_packbuilder_write(pack.get(), nullptr, 0, nullptr, nullptr),
                0);
      for (const auto& item :
           std::filesystem::directory_iterator(directory / "objects")) {
        if (item.path().filename().string().size() == 2) {
          std::filesystem::remove_all(item.path());
        }
      }
    }
    auto tree = GitTree(directory.string(), revision);
    ASSERT_TRUE(tree.ok()) << tree.status();
    std::vector<std::string> names;
    auto result = SearchTree(
        **tree, *query, [&](const TreeMatch& match) -> absl::StatusOr<bool> {
          names.emplace_back(match.relative_path);
          EXPECT_EQ(match.entry.revision.size(), GIT_OID_HEXSZ);
          return true;
        });
    EXPECT_TRUE(result.complete()) << result.status;
    EXPECT_EQ(result.matches, 2);
    EXPECT_EQ(names, (std::vector<std::string>{"file.txt", "file.txt"}));
    if (packed) {
      auto limited = GitTree(directory.string(), revision,
                             {.max_materialized_blob_bytes = 1});
      ASSERT_TRUE(limited.ok());
      auto incomplete = SearchTree(**limited, *query);
      EXPECT_FALSE(incomplete.complete());
      EXPECT_EQ(incomplete.issues, 1);
    }
  }
  builder.reset();
  repository.reset();
  git_libgit2_shutdown();
  std::filesystem::remove_all(directory);
}
}  // namespace
}  // namespace a11::search
