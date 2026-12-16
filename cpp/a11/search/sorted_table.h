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
 * @brief Own immutable ordered keys and caller identifiers without link costs.
 *
 * Values need no A11 object model. Copies own their keys and identifiers;
 * borrowed Key/Id types retain their own backing-lifetime requirements.
 */
#ifndef A11_SEARCH_SORTED_TABLE_H_
#define A11_SEARCH_SORTED_TABLE_H_
#include <algorithm>
#include <functional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace a11::search {
/// Lightweight immutable table. Build sorts stably, preserving duplicate-key
/// order. Returned spans borrow the table until it is moved or destroyed.
/// Callers bound input/storage before Build. Key/Id/Compare retain their
/// ordinary value semantics. A comparator supplied to an A11 translation unit
/// must not throw. Concurrent readers additionally require a thread-safe const
/// comparator. The budgeted SortedIndex wrapper adds status/control checks.
template <class Key, class Id, class Compare = std::less<Key>>
class SortedTable {
 public:
  struct Entry {
    Key key;
    Id id;
  };

  SortedTable() = default;

  /// Takes the entry array by value and sorts in O(n log n) comparisons with
  /// ordinary stable_sort workspace. Equal keys preserve their input order.
  /// Key-owned allocations and construction limits remain caller policy.
  static SortedTable Build(std::vector<Entry> entries, Compare compare = {}) {
    std::stable_sort(
        entries.begin(), entries.end(),
        [&](const Entry& a, const Entry& b) { return compare(a.key, b.key); });
    return SortedTable(std::move(entries), std::move(compare));
  }

  std::span<const Entry> entries() const { return entries_; }

  /// Returns equivalent keys in O(log n) comparisons. A transparent comparator
  /// such as std::less<> permits string_view lookup into owned string keys.
  template <class Query>
  std::span<const Entry> Equal(const Query& key) const {
    const auto first = Lower(key);
    const auto last =
        std::upper_bound(first, entries_.end(), key,
                         [&](const Query& value, const Entry& entry) {
                           return compare_(value, entry.key);
                         });
    return {first, last};
  }

  /// Half-open interval; reversed or empty intervals return an empty span.
  std::span<const Entry> Range(const Key& from, const Key& until) const {
    if (!compare_(from, until)) {
      return {};
    }
    return {Lower(from), Lower(until)};
  }

  /// Byte-lexicographic prefix lookup with the ordinary string comparator.
  /// Empty prefix selects all entries. Temporary storage is O(prefix bytes);
  /// returned spans borrow the table, including for embedded NUL/0xff bytes.
  std::span<const Entry> Prefix(std::string_view prefix) const
      requires(std::is_same_v<Key, std::string>&&
                   std::is_same_v<Compare, std::less<Key>>) {
    const auto first = Lower(std::string(prefix));
    std::string successor(prefix);
    while (!successor.empty() &&
           static_cast<unsigned char>(successor.back()) == 255) {
      successor.pop_back();
    }
    if (successor.empty()) {
      return {first, entries_.end()};
    }
    successor.back() =
        static_cast<char>(static_cast<unsigned char>(successor.back()) + 1);
    return {first, Lower(successor)};
  }

 private:
  SortedTable(std::vector<Entry> entries, Compare compare)
      : entries_(std::move(entries)), compare_(std::move(compare)) {}

  template <class Query>
  auto Lower(const Query& key) const {
    return std::lower_bound(entries_.begin(), entries_.end(), key,
                            [&](const Entry& entry, const Query& value) {
                              return compare_(entry.key, value);
                            });
  }

  std::vector<Entry> entries_;
  Compare compare_ = {};
};
}  // namespace a11::search
#endif  // A11_SEARCH_SORTED_TABLE_H_
