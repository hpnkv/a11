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

#include "a11/search/keys.h"

#include <algorithm>
#include <limits>
#include <numeric>

#include <absl/status/status_macros.h>

#include "a11/search/internal/index_budget.h"

namespace a11::search {
namespace {
unsigned char Fold(unsigned char byte, bool fold) {
  return fold && byte >= 'A' && byte <= 'Z' ? byte + ('a' - 'A') : byte;
}
}  // namespace

absl::StatusOr<std::optional<unsigned>> EditDistance(
    io::Bytes left, io::Bytes right, unsigned bound, bool fold,
    const io::Control& control) {
  if (bound > 256) {
    return absl::InvalidArgumentError("Edit bound exceeds 256");
  }
  ABSL_RETURN_IF_ERROR(control.Check());
  if (left.size() < right.size()) {
    std::swap(left, right);
  }
  if (left.size() - right.size() > bound) {
    return std::nullopt;
  }
  if (right.empty()) {
    return std::optional<unsigned>(static_cast<unsigned>(left.size()));
  }
  if (right.size() > 1024 * 1024) {
    return absl::ResourceExhaustedError("Fuzzy key exceeds memory limit");
  }
  const unsigned sentinel = bound + 1;
  std::vector<unsigned> previous(right.size() + 1, sentinel), next(previous);
  for (size_t j = 0; j <= std::min<size_t>(bound, right.size()); ++j) {
    previous[j] = static_cast<unsigned>(j);
  }
  for (size_t i = 1; i <= left.size(); ++i) {
    if ((i & 1023U) == 1) {
      ABSL_RETURN_IF_ERROR(control.Check());
    }
    const size_t begin = i > bound ? i - bound : 1;
    const size_t end = std::min(right.size(), i + bound);
    next[0] = i <= bound ? static_cast<unsigned>(i) : sentinel;
    if (begin > 1) {
      next[begin - 1] = sentinel;
    }
    unsigned minimum = next[0];
    for (size_t j = begin; j <= end; ++j) {
      next[j] = std::min(
          {previous[j] + 1, next[j - 1] + 1,
           previous[j - 1] +
               (Fold(static_cast<unsigned char>(left[i - 1]), fold) !=
                Fold(static_cast<unsigned char>(right[j - 1]), fold))});
      minimum = std::min(minimum, next[j]);
    }
    if (end < right.size()) {
      next[end + 1] = sentinel;
    }
    if (minimum > bound) {
      return std::nullopt;
    }
    previous.swap(next);
  }
  return previous.back() <= bound ? std::optional<unsigned>(previous.back())
                                  : std::nullopt;
}

absl::StatusOr<std::vector<FuzzyKeyMatch>> FuzzyLookup(
    const SortedIndex<std::string>& index, io::Bytes pattern,
    const FuzzyOptions& options) {
  if (options.max_results > 1000000) {
    return absl::InvalidArgumentError("Fuzzy result bound exceeds limit");
  }
  std::vector<FuzzyKeyMatch> best;
  if (options.max_results == 0) {
    return best;
  }
  auto less = [](const FuzzyKeyMatch& a, const FuzzyKeyMatch& b) {
    return a.score < b.score || (a.score == b.score && a.id < b.id);
  };
  size_t checked = 0;
  for (const auto& entry : index.entries()) {
    if ((checked++ & 255U) == 0) {
      ABSL_RETURN_IF_ERROR(options.control.Check());
    }
    const auto rows = options.mode == FuzzyMode::kEditDistance
                          ? internal::SaturatingMultiply(
                                std::min(entry.key.size(), pattern.size()) + 1,
                                2 * sizeof(unsigned))
                          : 0;
    const auto results = internal::SaturatingMultiply(
        options.max_results, sizeof(FuzzyKeyMatch) * 2);
    if (internal::SaturatingAdd(rows, results) >
        options.budget.max_memory_bytes) {
      return internal::BudgetExceeded(IndexBudgetKind::kMemory);
    }
    if (options.budget.work != nullptr) {
      auto units = internal::SaturatingAdd(entry.key.size(), pattern.size());
      if (options.mode == FuzzyMode::kEditDistance) {
        units = internal::SaturatingMultiply(
            units, static_cast<io::Offset>(options.max_distance) * 2 + 1);
      }
      ABSL_RETURN_IF_ERROR(options.budget.work->Consume(units));
    }
    std::optional<std::uint64_t> score;
    if (options.mode == FuzzyMode::kSubsequence) {
      score = SubsequenceScore(entry.key, pattern, options.ascii_fold);
    } else {
      ABSL_ASSIGN_OR_RETURN(
          auto distance, EditDistance(entry.key, pattern, options.max_distance,
                                      options.ascii_fold, options.control));
      if (distance) {
        score = *distance;
      }
    }
    if (!score) {
      continue;
    }
    FuzzyKeyMatch match{entry.id, *score};
    if (best.size() < options.max_results) {
      best.push_back(match);
      std::push_heap(best.begin(), best.end(), less);
    } else if (less(match, best.front())) {
      std::pop_heap(best.begin(), best.end(), less);
      best.back() = match;
      std::push_heap(best.begin(), best.end(), less);
    }
  }
  std::sort_heap(best.begin(), best.end(), less);
  return best;
}
}  // namespace a11::search
