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
 * @brief Index projected keys and rank bounded fuzzy lookup results.
 *
 * SortedIndex retains Key and Id values, without imposing an application
 * object model. Borrowed Key types keep their usual lifetime requirements.
 * Equality, range and prefix queries return spans borrowing the immutable
 * index. Fuzzy lookup uses explicit byte semantics and optional ASCII folding,
 * with bounded result counts and edit distance. Caller projections execute
 * inline.
 */

#ifndef A11_SEARCH_KEYS_H_
#define A11_SEARCH_KEYS_H_

#include <algorithm>
#include <bit>
#include <functional>
#include <span>
#include <string>
#include <type_traits>
#include <vector>

#include "a11/exception_guard.h"
#include "a11/search/index.h"
#include "a11/search/sorted_table.h"

namespace a11::search {
/// Immutable sorted projected keys. Objects remain caller-owned. Returned spans
/// borrow this index; replacement is performed by publishing a new index.
/// Build/Project budgets charge twice the entry-array size for sorting space;
/// allocations owned inside arbitrary Key/Id/Compare values remain separate.
/// Work charges projected entries and logarithmic sorting units.
template <class Key, class Id = DocumentId, class Compare = std::less<Key>>
class SortedIndex {
 public:
  using Table = SortedTable<Key, Id, Compare>;
  using Entry = typename Table::Entry;

  /// Owns and stably sorts extracted keys/IDs. Budget checks precede sorting;
  /// a failing call publishes no index. Duplicate keys preserve input order.
  static absl::StatusOr<SortedIndex> Build(std::vector<Entry> entries,
                                           size_t max_entries = 1000000,
                                           Compare compare = {},
                                           IndexQueryOptions budget = {},
                                           const io::Control& control = {}) {
    if (entries.size() > max_entries) {
      return absl::ResourceExhaustedError("Key index entry limit exceeded");
    }
    ABSL_RETURN_IF_ERROR(control.Check());
    if (entries.size() > budget.max_memory_bytes / (2 * sizeof(Entry))) {
      return internal::BudgetExceeded(IndexBudgetKind::kMemory);
    }
    if (budget.work != nullptr) {
      const auto count = static_cast<io::Offset>(entries.size());
      const auto factor = static_cast<io::Offset>(std::bit_width(count) + 1);
      if (count > std::numeric_limits<io::Offset>::max() / factor) {
        return absl::OutOfRangeError("Key sort work overflow");
      }
      ABSL_RETURN_IF_ERROR(budget.work->Consume(count * factor));
    }
    std::optional<Table> table;
    ABSL_RETURN_IF_ERROR(exception_guard::Attempt(
        [&] {
          table.emplace(Table::Build(std::move(entries), std::move(compare)));
        },
        "key index comparator"));
    ABSL_RETURN_IF_ERROR(control.Check());
    return SortedIndex(std::move(*table));
  }

  /// Projections run inline and are discarded. Key, Id and Compare values
  /// retain their usual ownership semantics; borrowed key types need backing
  /// that outlives the index.
  template <class T, class KeyOf, class IdOf>
  static absl::StatusOr<SortedIndex> Project(std::span<const T> objects,
                                             KeyOf key, IdOf id,
                                             size_t max_entries = 1000000,
                                             Compare compare = {},
                                             IndexQueryOptions budget = {},
                                             const io::Control& control = {}) {
    if (objects.size() > max_entries) {
      return absl::ResourceExhaustedError("Key index entry limit exceeded");
    }
    ABSL_RETURN_IF_ERROR(control.Check());
    if (objects.size() > budget.max_memory_bytes / (2 * sizeof(Entry))) {
      return internal::BudgetExceeded(IndexBudgetKind::kMemory);
    }
    if (budget.work != nullptr) {
      ABSL_RETURN_IF_ERROR(budget.work->Consume(objects.size()));
    }
    std::vector<Entry> entries;
    entries.reserve(objects.size());
    ABSL_RETURN_IF_ERROR(exception_guard::Attempt(
        [&] {
          for (const T& object : objects) {
            entries.push_back({key(object), id(object)});
          }
        },
        "key index projection"));
    return Build(std::move(entries), max_entries, std::move(compare), budget,
                 control);
  }

  std::span<const Entry> entries() const { return table_.entries(); }

  /// Borrows all equivalent-key entries; comparator calls must not throw.
  std::span<const Entry> Equal(const Key& key) const {
    return table_.Equal(key);
  }

  /// Borrows entries in [from, until). Empty/reversed intervals are empty.
  std::span<const Entry> Range(const Key& from, const Key& until) const {
    return table_.Range(from, until);
  }

  /// Borrows byte-prefix matches; an empty prefix selects all entries.
  std::span<const Entry> Prefix(std::string_view prefix) const
      requires(std::is_same_v<Key, std::string>&&
                   std::is_same_v<Compare, std::less<Key>>) {
    return table_.Prefix(prefix);
  }

 private:
  explicit SortedIndex(Table table) : table_(std::move(table)) {}

  Table table_;
};

/// Byte edit distance bounded by max_distance (at most 256). Nullopt exceeds
/// that distance. ASCII folding is explicit; no Unicode normalization occurs.
/// Work is O(max_distance * input bytes), memory O(shorter input bytes).
absl::StatusOr<std::optional<unsigned>> EditDistance(
    io::Bytes left, io::Bytes right, unsigned max_distance,
    bool ascii_fold = false, const io::Control& control = {});

struct FuzzyKeyMatch {
  DocumentId id = 0;
  std::uint64_t score = 0;
};
enum class FuzzyMode { kSubsequence, kEditDistance };

struct FuzzyOptions {
  FuzzyMode mode = FuzzyMode::kSubsequence;
  unsigned max_distance = 2;
  size_t max_results = 50;
  bool ascii_fold = true;
  io::Control control = {};
  /// Temporary result/DP storage and coarse key-comparison work allowance.
  IndexQueryOptions budget = {};
};

/// Bounded top-k selection, ordered by score then ID. The immutable index can
/// serve concurrent queries; each query owns only its rows and O(k) results.
/// Scores are mode-specific (edit counts or subsequence penalties). This scans
/// projected keys, with byte semantics and optional ASCII folding.
absl::StatusOr<std::vector<FuzzyKeyMatch>> FuzzyLookup(
    const SortedIndex<std::string>& index, io::Bytes pattern,
    const FuzzyOptions& options = {});
}  // namespace a11::search
#endif  // A11_SEARCH_KEYS_H_
