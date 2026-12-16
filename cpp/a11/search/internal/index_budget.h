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

#ifndef A11_SEARCH_INTERNAL_INDEX_BUDGET_H_
#define A11_SEARCH_INTERNAL_INDEX_BUDGET_H_
#include <bit>

#include "a11/search/index_budget.h"

namespace a11::search::internal {
absl::Status BudgetExceeded(IndexBudgetKind kind);

inline io::Offset SaturatingAdd(io::Offset a, io::Offset b) {
  const auto max = std::numeric_limits<io::Offset>::max();
  return b > max - a ? max : a + b;
}

inline io::Offset SaturatingMultiply(io::Offset a, io::Offset b) {
  const auto max = std::numeric_limits<io::Offset>::max();
  return b != 0 && a > max / b ? max : a * b;
}

inline io::Offset IndexMemoryCharge(size_t documents, size_t lists,
                                    size_t postings, io::Offset revisions) {
  auto charge = SaturatingAdd(512, SaturatingMultiply(documents, 256));
  charge = SaturatingAdd(charge, SaturatingMultiply(lists, 128));
  charge = SaturatingAdd(charge, SaturatingMultiply(postings, 32));
  return SaturatingAdd(charge, revisions);
}

inline io::Offset SortWork(size_t count) {
  return SaturatingMultiply(count,
                            static_cast<io::Offset>(std::bit_width(count) + 1));
}
}  // namespace a11::search::internal
#endif  // A11_SEARCH_INTERNAL_INDEX_BUDGET_H_
