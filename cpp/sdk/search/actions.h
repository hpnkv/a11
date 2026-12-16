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
 * @brief Expose authorized native I/O, search and indexing through Actions.
 *
 * Hosts supply opaque-token factories and caller-owned blocking resources.
 * Existing ports carry structured results, issues, progress and index bytes.
 * Registration never grants default filesystem access. This optional target
 * depends on the foundations; the foundations have no Action dependency.
 */

#ifndef A11_SDK_SEARCH_ACTIONS_H_
#define A11_SDK_SEARCH_ACTIONS_H_
#include <functional>

#include "a11/actions/registry.h"
#include "a11/search/indexing.h"

namespace a11::sdk::search {
struct SourceLease {
  std::unique_ptr<io::Source> source;
  /// Nonempty only for a pinned immutable revision; empty grants observed
  /// coverage.
  std::string revision;
  std::optional<a11::search::DocumentId> id;
};

using SourceFactory = std::function<absl::StatusOr<SourceLease>(
    const std::shared_ptr<actions::Action>&, std::string_view)>;
using TreeFactory =
    std::function<absl::StatusOr<std::unique_ptr<a11::search::TreeProvider>>(
        const std::shared_ptr<actions::Action>&, std::string_view)>;
using SinkFactory = std::function<absl::StatusOr<std::unique_ptr<io::Sink>>(
    const std::shared_ptr<actions::Action>&, std::string_view)>;

struct SearchResources {
  /// Factories authorize opaque tokens using the invoking Action's context.
  /// Empty factories register no corresponding action. No path factory exists.
  SourceFactory source;
  TreeFactory tree;
  SinkFactory sink;
  /// Required. The host retains the pool through completion of all actions.
  std::shared_ptr<BlockingPool> pool;
  a11::search::ScanOptions scan;
  a11::search::TreeOptions traversal;
  a11::search::IndexLimits index;
  a11::search::IndexTreeOptions indexing;
};

/// Registers search_content, search_tree, index_content, index_tree, read_range
/// and
/// transfer_bytes where their capabilities exist. The adapter uses existing
/// Action ports, encoding, cancellation and backpressure. Host bounds cannot be
/// widened by request options. Registration captures resources and factories.
absl::Status RegisterSearchActions(actions::ActionRegistry& registry,
                                   SearchResources resources);
}  // namespace a11::sdk::search
#endif  // A11_SDK_SEARCH_ACTIONS_H_
