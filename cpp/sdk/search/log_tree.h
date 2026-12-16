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
 * @brief Adapt an authorized retained log collection to native
 * search/indexing.
 *
 * The host supplies exactly the records it permits a reader to access. No
 * process log sink or Action stream is observed implicitly. Construction runs
 * outside logging; SearchTree and IndexTree operate on the returned provider.
 */
#ifndef A11_SDK_SEARCH_LOG_TREE_H_
#define A11_SDK_SEARCH_LOG_TREE_H_
#include "a11/actions/log.h"
#include "a11/search/tree.h"

namespace a11::sdk::search {
/// Retains one immutable serialized log chunk. IDs remain stable across
/// collection updates. A nonempty revision promises immutable exact contents;
/// an empty revision produces observed coverage, which never excludes a source.
struct RetainedLogEntry {
  a11::search::DocumentId id = 0;
  std::string revision;
  std::shared_ptr<const data::Chunk> chunk;
  std::string action_name;
  std::string action_id;
};

/// Additive selection over existing log metadata, decoded by
/// LogRecordFromChunk.
/// Empty fields apply no filter. This object is not an authorization policy.
struct LogSelection {
  std::optional<actions::LogLevel> minimum_level;
  std::optional<bool> internal;
  std::optional<std::string> channel;
  std::optional<std::string> action_id;
  size_t max_records = 1000000;
  io::Offset max_metadata_bytes = 64 * 1024 * 1024;
  io::Control control = {};
};

/// Builds a read-only tree without copying payload bytes. The provider retains
/// selected chunks through aliasing shared_ptrs. Releasing it releases those
/// references; source handles retain their own bytes. The host budgets payload
/// retention independently of max_metadata_bytes and pins against mutation.
///
/// Removed records disappear on replacement of this provider. Use
/// IndexTreeOptions.previous_documents to remove retired index IDs after a full
/// rebuild, or TrigramBuilder::Remove explicitly. Missing/stale coverage scans.
/// Searching serialized binary logs searches their bytes, not a decoded model.
absl::StatusOr<std::unique_ptr<a11::search::TreeProvider>> LogTree(
    std::span<const RetainedLogEntry> records,
    const LogSelection& selection = {});
}  // namespace a11::sdk::search
#endif  // A11_SDK_SEARCH_LOG_TREE_H_
