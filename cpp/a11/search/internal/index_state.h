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

#ifndef A11_SEARCH_INTERNAL_INDEX_STATE_H_
#define A11_SEARCH_INTERNAL_INDEX_STATE_H_
#include <absl/container/flat_hash_map.h>

#include "a11/search/index.h"

namespace a11::search {
namespace internal {
struct IndexedDocument {
  std::string revision;
  std::shared_ptr<const std::vector<std::uint32_t>> grams;
  IndexCoverage coverage = IndexCoverage::kImmutable;
};

struct TrigramState {
  std::uint64_t generation = 0;
  size_t posting_entries = 0;
  size_t immutable_documents = 0;
  io::Offset revision_bytes = 0;
  absl::flat_hash_map<DocumentId, IndexedDocument> documents;
  absl::flat_hash_map<std::uint32_t, std::shared_ptr<std::vector<DocumentId>>>
      postings;
};
}  // namespace internal
}  // namespace a11::search
#endif  // A11_SEARCH_INTERNAL_INDEX_STATE_H_
