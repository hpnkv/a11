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

#ifndef A11_SEARCH_INTERNAL_TREE_SEARCH_H_
#define A11_SEARCH_INTERNAL_TREE_SEARCH_H_
#include "a11/search/tree.h"

namespace a11::search::internal {
struct NativeFilterPlan {
  TreeFilter select;
  std::function<TreeFilter()> fork;
};

absl::StatusOr<NativeFilterPlan> PrepareNativeFilter(TreeProvider& provider,
                                                     FileSelection selection,
                                                     io::Control control);
TreeResult SearchTreeWithFork(TreeProvider& provider, const Query& query,
                              TreeVisitor visit, const TreeOptions& options,
                              TreeFilter filter, IssueVisitor issue,
                              std::function<TreeFilter()> fork);
}  // namespace a11::search::internal
#endif  // A11_SEARCH_INTERNAL_TREE_SEARCH_H_
