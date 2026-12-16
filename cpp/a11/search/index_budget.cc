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

#include "a11/search/index_budget.h"

#include <absl/strings/cord.h>

#include "a11/search/internal/index_budget.h"

namespace a11::search {
namespace {
constexpr std::string_view kPayload = "a11.search.index-budget/v1";
}

std::optional<IndexBudgetKind> IndexBudgetFailure(const absl::Status& status) {
  if (!absl::IsResourceExhausted(status)) {
    return std::nullopt;
  }
  auto payload = status.GetPayload(kPayload);
  if (!payload) {
    return std::nullopt;
  }
  if (*payload == "memory") {
    return IndexBudgetKind::kMemory;
  }
  if (*payload == "work") {
    return IndexBudgetKind::kWork;
  }
  return std::nullopt;
}

absl::Status internal::BudgetExceeded(IndexBudgetKind kind) {
  auto status = absl::ResourceExhaustedError(
      kind == IndexBudgetKind::kMemory ? "Index memory budget exhausted"
                                       : "Index work budget exhausted");
  status.SetPayload(
      kPayload,
      absl::Cord(kind == IndexBudgetKind::kMemory ? "memory" : "work"));
  return status;
}

absl::Status IndexWorkBudget::Consume(io::Offset units) {
  thread::MutexLock lock(&mu_);
  if (units > remaining_) {
    return internal::BudgetExceeded(IndexBudgetKind::kWork);
  }
  if (units > std::numeric_limits<io::Offset>::max() - consumed_) {
    return absl::OutOfRangeError("Index work accounting overflow");
  }
  if (remaining_ != std::numeric_limits<io::Offset>::max()) {
    remaining_ -= units;
  }
  consumed_ += units;
  return {};
}

absl::Status IndexWorkBudget::Grant(io::Offset units) {
  thread::MutexLock lock(&mu_);
  if (remaining_ == std::numeric_limits<io::Offset>::max()) {
    return {};
  }
  if (units > std::numeric_limits<io::Offset>::max() - remaining_) {
    return absl::OutOfRangeError("Index work grant overflow");
  }
  remaining_ += units;
  return {};
}

IndexWorkUsage IndexWorkBudget::usage() const {
  thread::MutexLock lock(&mu_);
  return {consumed_, remaining_};
}
}  // namespace a11::search
