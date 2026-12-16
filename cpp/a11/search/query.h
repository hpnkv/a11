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
 * @brief Prepare reusable literal, regular-expression, glob and fuzzy
 * matchers.
 *
 * Queries are immutable and share compiled state across workers. Ranges use
 * byte offsets, including in UTF-8 mode. Literal byte matching and RE2 text
 * folding have distinct documented semantics. Glob rules are path-byte rules.
 * Computational matchers run inline; execution policy belongs to
 * Scan/SearchTree.
 */

#ifndef A11_SEARCH_QUERY_H_
#define A11_SEARCH_QUERY_H_

#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "a11/io/buffer.h"

namespace a11::search {
enum class PatternKind { kLiteral, kRegex };
enum class CaseMode { kSensitive, kInsensitive, kSmart };
/// Controls RE2 decoding/folding and zero-length scan advancement. Sensitive
/// single-literal matching stays byte-exact and performs no UTF-8 validation.
enum class Encoding { kUtf8, kBytes };

struct QueryOptions {
  PatternKind kind = PatternKind::kRegex;
  CaseMode case_mode = CaseMode::kSensitive;
  Encoding encoding = Encoding::kUtf8;
  bool whole_word = false;
  /// Permits conservative record filters: exact prefixes, required RE2 atoms
  /// or byte anchors covering literal alternatives. Scan verifies admitted
  /// records with the original matcher. False disables these filters; the
  /// sensitive single-literal path remains a prepared byte matcher.
  bool literal_prefilter = true;
};

/// Zero-based, half-open logical byte range [offset, offset + length).
struct Range {
  io::Offset offset = 0;
  io::Offset length = 0;
  bool operator==(const Range&) const = default;
};

struct Match {
  Range range;
  /// Empty unless requested. Entry zero is the entire match; nullopt is absent.
  std::vector<std::optional<Range>> captures;
};
enum class Strategy { kLiteral, kRe2, kLiteralPrefilter, kIndexedCandidates };

class Literal;

/// Immutable prepared query, safely shared across workers. Multiple patterns
/// form ordered alternatives. Find returns leftmost, non-overlapping matches;
/// equal starts use pattern order. Literal bytes use exact byte semantics;
/// insensitive matching uses RE2 folding in the selected encoding. Smart case
/// checks ASCII uppercase in the pattern. Whole words use ASCII [A-Za-z0-9_].
class Query {
 public:
  /// Copies/prepares 1..4096 patterns with a combined limit of 1 MiB. Invalid
  /// RE2 syntax returns InvalidArgument; no borrowed pattern data is retained.
  /// Reuse the resulting query across sources to amortize preparation.
  static absl::StatusOr<Query> Compile(std::span<const std::string> patterns,
                                       QueryOptions options = {});
  static absl::StatusOr<Query> Compile(std::string pattern,
                                       QueryOptions options = {});
  /// Searches at or after start in the complete supplied byte view. Anchors
  /// still refer to that view; captures use view-relative byte ranges. Nullopt
  /// means no match. Empty matches can occur at bytes.size(); Find itself does
  /// not advance start. Use Scan for non-overlapping enumeration and limits.
  absl::StatusOr<std::optional<Match>> Find(io::Bytes bytes, size_t start = 0,
                                            bool captures = false) const;
  /// Prepared scan strategy; tree execution can additionally use an index.
  Strategy strategy() const;
  /// Whether FindCandidate has a conservative record filter. Folded atoms and
  /// byte anchors can provide one without an exact prefilter_literal.
  bool has_prefilter() const;
  /// A necessary exact byte sequence, when safe for candidate indexing. The
  /// view borrows this query's compiled state; nullopt permits no exclusion.
  std::optional<io::Bytes> index_literal() const;
  Encoding encoding() const;
  /// Borrows prepared state for bounded streaming of one sensitive literal.
  /// Word-boundary queries use the record-aware execution path.
  const Literal* absl_nullable stream_literal() const;
  /// A conservative exact prefix for record prefiltering, when available.
  std::optional<io::Bytes> prefilter_literal() const;
  /// Locates a candidate byte/atom/prefix, without exact verification. The
  /// range need not start at the eventual match. Scan verifies the whole
  /// containing record. Consult has_prefilter first: nullopt also occurs when
  /// no filter is prepared. Find itself executes the original matcher.
  std::optional<Range> FindCandidate(io::Bytes bytes, size_t start = 0) const;

 private:
  struct State;

  explicit Query(std::shared_ptr<const State> state)
      : state_(std::move(state)) {}

  std::shared_ptr<const State> state_;
};

/// Prepared worst-case-linear literal matcher, reusable over arbitrary
/// segments. Pattern and prefix table are owned, immutable, and shareable.
/// Empty patterns match every byte boundary, including the initial boundary
/// exactly once.
class Literal {
 public:
  /// Owns pattern bytes and prepares an O(pattern length) KMP prefix table.
  explicit Literal(std::string pattern);

  io::Bytes pattern() const { return pattern_; }

  /// Needles of 2..4096 bytes use selected byte-pair filtering with a bounded
  /// verification allowance. Dense candidates and longer needles use KMP.
  /// Both paths stay within the supplied view and use O(input + pattern) work.
  std::optional<Range> Find(io::Bytes bytes, size_t start = 0) const;

  /// One stream's consumed position and matched-prefix length. Initialize with
  /// State{} for a new stream and keep one state per reader. Share the Literal,
  /// not mutable State. A state is valid only with its original pattern.
  struct State {
    io::Offset offset = 0;
    size_t matched = 0;
    bool started = false;
  };

  /// Emits overlapping matches. State advances only through consumed bytes.
  /// False stops normally; callback failure preserves the consumed prefix.
  /// To resume, remove state.offset's increase from the supplied chunk and feed
  /// only the unread suffix. Input and callable are borrowed through return.
  absl::StatusOr<bool> Feed(
      State& state, io::Bytes bytes,
      std::function<absl::StatusOr<bool>(Range)> emit) const;

 private:
  std::string pattern_;
  std::vector<size_t> prefix_;
  size_t first_ = 0;
  size_t second_ = 0;
};

/// Ordered glob matching on '/' paths: *, ?, ** and bracket byte classes.
/// Patterns compile to RE2 once. Backslash escapes one byte; no locale folding.
/// Matches covers the entire supplied path. A single * excludes '/', while **
/// spans directory components. This matcher does not read ignore files.
class Glob {
 public:
  static absl::StatusOr<Glob> Compile(io::Bytes pattern);
  bool Matches(io::Bytes path) const;

 private:
  explicit Glob(Query query) : query_(std::move(query)) {}

  Query query_;
};

/// Byte subsequence score for interactive path/symbol projections. Nullopt
/// means no match; lower scores prefer compact, early matches. ASCII folding
/// optional.
std::optional<std::uint64_t> SubsequenceScore(io::Bytes text, io::Bytes pattern,
                                              bool ascii_fold = true);

}  // namespace a11::search
#endif  // A11_SEARCH_QUERY_H_
