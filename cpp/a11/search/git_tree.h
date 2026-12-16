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

/**
 * @file
 * @brief Search and index pinned Git object trees without a worktree.
 *
 * Provided by the optional a11::search_git target. Repository and object
 * handles remain retained by cursors and opened sources. Revision resolution
 * happens once; blob OIDs identify immutable contents. Loose blobs can stream;
 * packed blob fallback materialization is bounded. Submodules and symlinks are
 * skipped. No network operation, subprocess or checkout participates.
 */

#ifndef A11_SEARCH_GIT_TREE_H_
#define A11_SEARCH_GIT_TREE_H_
#include "a11/search/tree.h"

namespace a11::search {
struct GitTreeOptions {
  /// Bounds materialized packed blobs. Loose backends may stream larger blobs.
  size_t max_materialized_blob_bytes = 64 * 1024 * 1024;
};

/// Native immutable Git revision adapter, provided by a11::search_git. Opens
/// exactly the supplied repository and resolves a revision once. No processes,
/// network access, worktree reads or global Git configuration are required.
/// Blob OIDs are revisions; names and tree identities remain separate.
/// Cursors/sources retain repository state. OpenContent can return
/// ResourceExhausted for a packed blob beyond the configured materialization
/// bound; other files remain independently searchable through tree prefabs.
absl::StatusOr<std::unique_ptr<TreeProvider>> GitTree(
    std::string repository, std::string revision = "HEAD",
    GitTreeOptions options = {});
}  // namespace a11::search
#endif  // A11_SEARCH_GIT_TREE_H_
