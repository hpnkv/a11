// Copyright 2026 The A11 Authors
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#ifndef A11_FLOW_FUZZY_H_
#define A11_FLOW_FUZZY_H_

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <absl/status/statusor.h>

namespace a11::flow {

// Half-open UTF-8 byte range [begin, end) in an original candidate string.
struct ByteSpan {
  size_t begin = 0;
  size_t end = 0;
  friend bool operator==(const ByteSpan&, const ByteSpan&) = default;
};

// Match quality tiers in strictly ascending score order.
enum class FuzzyTier : std::uint8_t {
  kSubsequence = 0,
  kBoundarySubsequence = 1,
  kSubstring = 2,
  kCaseInsensitivePrefix = 3,
  kCaseSensitivePrefix = 4,
  kExact = 5,
};

struct FuzzyOptions {
  // Award bonus points when original candidate casing matches query casing.
  bool prefer_case_match = true;
  // Award bonus points for matches inside the final path segment.
  bool prefer_basename = true;
  // Candidate scalar cap for optimal DP alignment before greedy fallback.
  size_t max_dp_scalars = 256;
};

struct FuzzyMatch {
  std::int64_t score = 0;
  FuzzyTier tier = FuzzyTier::kSubsequence;
  // Merged, non-overlapping, ascending UTF-8 byte spans in the original
  // (unfolded) candidate string.
  std::vector<ByteSpan> spans;
};

// Pre-compiled fuzzy query with one-time Unicode full case folding.
class FuzzyQuery {
 public:
  FuzzyQuery() = default;

  // Compiles and case-folds `query` once. Returns InvalidArgument when `query`
  // is not well-formed UTF-8.
  static absl::StatusOr<FuzzyQuery> Create(std::string_view query);

  [[nodiscard]] bool empty() const { return raw_.empty(); }

  [[nodiscard]] std::string_view raw() const { return raw_; }

  [[nodiscard]] std::string_view folded() const { return folded_; }

  [[nodiscard]] bool is_ascii() const { return ascii_; }

  [[nodiscard]] size_t scalar_count() const { return folded_scalars_.size(); }

  // Matches `candidate` against this compiled query. An empty query matches
  // any candidate with score 0 and empty spans. Returns std::nullopt on
  // non-match or invalid UTF-8 in a non-ASCII candidate.
  [[nodiscard]] std::optional<FuzzyMatch> Match(
      std::string_view candidate, FuzzyOptions options = {}) const;

 private:
  struct Scalar {
    std::uint32_t codepoint = 0;
    size_t begin = 0;
    size_t end = 0;
  };

  [[nodiscard]] std::optional<FuzzyMatch> MatchAscii(
      std::string_view candidate, FuzzyOptions options) const;
  [[nodiscard]] std::optional<FuzzyMatch> MatchUnicode(
      std::string_view candidate, FuzzyOptions options) const;

  std::string raw_;
  std::string folded_;
  std::vector<Scalar> raw_scalars_;
  std::vector<Scalar> folded_scalars_;
  bool ascii_ = true;
  bool has_non_ascii_folded_ = false;
};

// Stateful fuzzy matcher owning a pre-compiled FuzzyQuery.
class FuzzyMatcher {
 public:
  FuzzyMatcher() = default;

  explicit FuzzyMatcher(FuzzyQuery query) : query_(std::move(query)) {}

  static absl::StatusOr<FuzzyMatcher> Create(std::string_view query);

  [[nodiscard]] const FuzzyQuery& query() const { return query_; }

  [[nodiscard]] std::optional<FuzzyMatch> Match(
      std::string_view candidate, FuzzyOptions options = {}) const {
    return query_.Match(candidate, options);
  }

  // Convenience one-shot match compiling `query` for a single candidate.
  static absl::StatusOr<std::optional<FuzzyMatch>> MatchOnce(
      std::string_view query, std::string_view candidate,
      FuzzyOptions options = {});

 private:
  FuzzyQuery query_;
};

}  // namespace a11::flow

#endif  // A11_FLOW_FUZZY_H_
