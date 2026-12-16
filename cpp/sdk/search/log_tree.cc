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

#include "sdk/search/log_tree.h"

#include <absl/container/flat_hash_set.h>
#include <absl/status/status_macros.h>

namespace a11::sdk::search {
absl::StatusOr<std::unique_ptr<a11::search::TreeProvider>> LogTree(
    std::span<const RetainedLogEntry> records, const LogSelection& selection) {
  if (records.size() > selection.max_records) {
    return absl::ResourceExhaustedError("Log tree record limit exceeded");
  }
  auto tree = std::make_unique<a11::search::MemoryTree>();
  absl::flat_hash_set<a11::search::DocumentId> ids;
  io::Offset metadata = 0;
  for (const auto& entry : records) {
    ABSL_RETURN_IF_ERROR(selection.control.Check());
    if (!entry.chunk) {
      return absl::InvalidArgumentError("Null retained log chunk");
    }
    const auto record = actions::LogRecordFromChunk(
        *entry.chunk, entry.action_name, entry.action_id);
    if ((selection.minimum_level && record.level < *selection.minimum_level) ||
        (selection.internal && record.internal != *selection.internal) ||
        (selection.channel && record.channel != *selection.channel) ||
        (selection.action_id && record.action_id != *selection.action_id)) {
      continue;
    }
    const auto charge = 512ULL + entry.revision.size();
    if (metadata > selection.max_metadata_bytes ||
        charge > selection.max_metadata_bytes - metadata) {
      return absl::ResourceExhaustedError("Log tree metadata limit exceeded");
    }
    if (!ids.insert(entry.id).second) {
      return absl::AlreadyExistsError("Duplicate retained log ID");
    }
    metadata += charge;
    const auto identity = std::to_string(entry.id);
    auto bytes =
        std::shared_ptr<const std::string>(entry.chunk, &entry.chunk->data);
    ABSL_RETURN_IF_ERROR(tree->AddFile("root", identity, identity,
                                       std::move(bytes), entry.id,
                                       entry.revision));
  }
  return std::unique_ptr<a11::search::TreeProvider>(std::move(tree));
}
}  // namespace a11::sdk::search
