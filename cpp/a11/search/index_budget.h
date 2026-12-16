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
 * @brief Bound and replenish coarse index computation and storage accounting.
 *
 * Work units count bytes, key/posting visits and sorting allowances, not CPU
 * nanoseconds. A budget can be shared across worker operations and
 * replenished. Failed work reservations leave the allowance unchanged;
 * completed work stays charged. Memory quotas account documented storage
 * charges, not process RSS or externally retained generations. Control
 * supplies independent time deadlines.
 */

#ifndef A11_SEARCH_INDEX_BUDGET_H_
#define A11_SEARCH_INDEX_BUDGET_H_
#include <limits>
#include <optional>

#include "a11/io/source.h"
#include "thread/boost_primitives.h"

namespace a11::search {
enum class IndexBudgetKind { kMemory, kWork };

namespace internal {
absl::Status BudgetExceeded(IndexBudgetKind kind);
}

/// Identifies ResourceExhausted statuses produced by index budget checks.
std::optional<IndexBudgetKind> IndexBudgetFailure(const absl::Status& status);

struct IndexWorkUsage {
  io::Offset consumed = 0;
  io::Offset remaining = 0;
};

/// Shareable, replenishable allowance for index work. Units charge bytes
/// examined, tree/key/posting visits, and logarithmic sorting allowances. They
/// are deterministic accounting units, not measured CPU time. Control deadlines
/// remain independent. Failed reservations consume no units; earlier completed
/// work remains charged. Reservations precede a stage; cancellation can leave
/// reserved units unused. Methods synchronize once per chunk or coarse stage.
/// The default UINT64_MAX allowance is unlimited: remaining stays at that
/// sentinel while consumed continues to account reserved work.
class IndexWorkBudget {
 public:
  explicit IndexWorkBudget(
      io::Offset allowance = std::numeric_limits<io::Offset>::max())
      : remaining_(allowance) {}

  /// Atomically reserves all units or returns the tagged work-budget error.
  /// A failed reservation leaves both usage counters unchanged.
  absl::Status Consume(io::Offset units);
  /// Adds allowance without resetting consumption; overflow returns OutOfRange
  /// without changing the allowance. Safe during concurrent reservations.
  absl::Status Grant(io::Offset units);
  /// Returns a synchronized snapshot, without holding a lock for the caller.
  IndexWorkUsage usage() const;

 private:
  mutable thread::Mutex mu_;
  io::Offset remaining_ ABSL_GUARDED_BY(mu_);
  io::Offset consumed_ ABSL_GUARDED_BY(mu_) = 0;
};
}  // namespace a11::search
#endif  // A11_SEARCH_INDEX_BUDGET_H_
