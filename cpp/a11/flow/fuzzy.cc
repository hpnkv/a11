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

#include "a11/flow/fuzzy.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <absl/status/status.h>

#include "a11/flow/casefold.h"
#include "a11/utf8.h"

namespace a11::flow {
namespace {

constexpr std::int64_t kTierStride = 1000000LL;
constexpr std::int64_t kMaxIntraTier = 400000LL;
constexpr std::int64_t kMinIntraTier = -400000LL;
constexpr std::int32_t kNegInf = std::numeric_limits<std::int32_t>::min() / 4;

constexpr std::int32_t kPathBoundaryBonus = 100;
constexpr std::int32_t kStartBoundaryBonus = 85;
constexpr std::int32_t kWordBoundaryBonus = 80;
constexpr std::int32_t kCamelBoundaryBonus = 70;
constexpr std::int32_t kDigitBoundaryBonus = 50;
constexpr std::int32_t kConsecutiveBonus = 30;
constexpr std::int32_t kBasenameBonus = 24;
constexpr std::int32_t kCaseMatchBonus = 12;
constexpr std::int32_t kGapOpenPenalty = 6;
constexpr std::int32_t kGapPenalty = 1;
constexpr size_t kMaxDpQueryScalars = 64;
constexpr size_t kStackDpCells = 4096;
constexpr size_t kStackAsciiCap = 256;

enum class BoundaryKind : std::uint8_t {
  kNone = 0,
  kDigit = 1,
  kCamel = 2,
  kWord = 3,
  kStart = 4,
  kPath = 5,
};

constexpr std::int64_t TierBase(FuzzyTier tier) {
  return static_cast<std::int64_t>(tier) * kTierStride;
}

constexpr std::int64_t MakeScore(FuzzyTier tier, std::int64_t detail) {
  const std::int64_t clamped = std::clamp(detail, kMinIntraTier, kMaxIntraTier);
  return TierBase(tier) + clamped;
}

inline char AsciiLower(unsigned char byte) {
  return byte >= 'A' && byte <= 'Z' ? static_cast<char>(byte | 0x20U)
                                    : static_cast<char>(byte);
}

inline bool IsAsciiUpper(unsigned char byte) {
  return byte >= 'A' && byte <= 'Z';
}

inline bool IsAsciiLower(unsigned char byte) {
  return byte >= 'a' && byte <= 'z';
}

inline bool IsAsciiDigit(unsigned char byte) {
  return byte >= '0' && byte <= '9';
}

inline bool IsPathSeparator(std::uint32_t cp) {
  return cp == '/' || cp == '\\';
}

inline bool IsWordSeparator(std::uint32_t cp) {
  switch (cp) {
    case '/':
    case '\\':
    case '_':
    case '-':
    case '.':
    case ' ':
    case '\t':
    case ':':
    case ';':
    case ',':
    case '$':
    case '(':
    case ')':
    case '[':
    case ']':
    case '{':
    case '}':
    case '<':
    case '>':
      return true;
    default:
      return false;
  }
}

bool IsAllAscii(std::string_view text) {
  const char* data = text.data();
  size_t len = text.size();
  size_t i = 0;
  constexpr std::uint64_t kHighMask = 0x8080808080808080ULL;
  while (i + 8 <= len) {
    std::uint64_t word = 0;
    std::memcpy(&word, data + i, sizeof(word));
    if ((word & kHighMask) != 0ULL) {
      return false;
    }
    i += 8;
  }
  while (i < len) {
    if ((static_cast<unsigned char>(data[i]) & 0x80U) != 0U) {
      return false;
    }
    ++i;
  }
  return true;
}

std::uint32_t DecodeScalar(std::string_view text, size_t at, size_t width) {
  const auto lead = static_cast<unsigned char>(text[at]);
  if (width == 1) {
    return lead;
  }
  const unsigned mask = width == 2 ? 0x1FU : (width == 3 ? 0x0FU : 0x07U);
  std::uint32_t point = lead & mask;
  for (size_t i = 1; i < width; ++i) {
    point = (point << 6U) | (static_cast<unsigned char>(text[at + i]) & 0x3FU);
  }
  return point;
}

std::int32_t BoundaryBonus(BoundaryKind kind) {
  switch (kind) {
    case BoundaryKind::kPath:
      return kPathBoundaryBonus;
    case BoundaryKind::kStart:
      return kStartBoundaryBonus;
    case BoundaryKind::kWord:
      return kWordBoundaryBonus;
    case BoundaryKind::kCamel:
      return kCamelBoundaryBonus;
    case BoundaryKind::kDigit:
      return kDigitBoundaryBonus;
    case BoundaryKind::kNone:
      return 0;
  }
  return 0;
}

BoundaryKind ClassifyAsciiBoundary(std::string_view text, size_t index) {
  if (index == 0) {
    return BoundaryKind::kStart;
  }
  const auto prev = static_cast<unsigned char>(text[index - 1]);
  const auto curr = static_cast<unsigned char>(text[index]);
  if (IsPathSeparator(prev)) {
    return BoundaryKind::kPath;
  }
  if (IsWordSeparator(prev) && !IsWordSeparator(curr)) {
    return BoundaryKind::kWord;
  }
  if (IsAsciiLower(prev) && IsAsciiUpper(curr)) {
    return BoundaryKind::kCamel;
  }
  if (IsAsciiUpper(prev) && IsAsciiUpper(curr) && index + 1 < text.size() &&
      IsAsciiLower(static_cast<unsigned char>(text[index + 1]))) {
    return BoundaryKind::kCamel;
  }
  if (!IsAsciiDigit(prev) && IsAsciiDigit(curr)) {
    return BoundaryKind::kDigit;
  }
  if (IsAsciiDigit(prev) && (IsAsciiLower(curr) || IsAsciiUpper(curr))) {
    return BoundaryKind::kDigit;
  }
  return BoundaryKind::kNone;
}

size_t FindBasenameStartAscii(std::string_view text) {
  const size_t sep = text.find_last_of("/\\");
  return sep == std::string_view::npos ? 0 : sep + 1;
}

// Reconstructs optimal subsequence alignment using affine-gap DP over O(M*N)
// cells. Callers pass an accessor returning folded codepoints and match bonus.
template <typename FoldedAt, typename CharBonusAt>
bool AlignSubsequenceDp(size_t m, size_t n, FoldedAt&& folded_at,
                        const std::uint32_t* query_folded,
                        CharBonusAt&& char_bonus_at, size_t* out_positions,
                        std::int64_t* out_score) {
  // Compute tight earliest/latest match bounds per query position.
  std::array<size_t, kMaxDpQueryScalars> min_pos{};
  std::array<size_t, kMaxDpQueryScalars> max_pos{};
  {
    size_t qi = 0;
    for (size_t ci = 0; ci < n && qi < m; ++ci) {
      if (folded_at(ci) == query_folded[qi]) {
        min_pos[qi] = ci;
        ++qi;
      }
    }
    if (qi < m) {
      return false;
    }
  }
  {
    size_t qi = m;
    for (size_t ci = n; ci > 0 && qi > 0; --ci) {
      if (folded_at(ci - 1) == query_folded[qi - 1]) {
        max_pos[qi - 1] = ci - 1;
        --qi;
      }
    }
  }

  const size_t cells = m * n;
  std::array<std::int32_t, kStackDpCells> stack_dp{};
  std::array<std::int16_t, kStackDpCells> stack_parent{};
  std::vector<std::int32_t> heap_dp;
  std::vector<std::int16_t> heap_parent;

  std::int32_t* dp = nullptr;
  std::int16_t* parent = nullptr;
  if (cells <= kStackDpCells) {
    dp = stack_dp.data();
    parent = stack_parent.data();
  } else {
    heap_dp.resize(cells);
    heap_parent.resize(cells);
    dp = heap_dp.data();
    parent = heap_parent.data();
  }

  // Row 0: match query[0] anywhere in [min_pos[0], max_pos[0]].
  const std::uint32_t q0 = query_folded[0];
  std::fill_n(dp + min_pos[0], max_pos[0] - min_pos[0] + 1, kNegInf);
  for (size_t ci = min_pos[0]; ci <= max_pos[0]; ++ci) {
    if (folded_at(ci) == q0) {
      const std::int32_t lead_penalty =
          static_cast<std::int32_t>(std::min<size_t>(ci, 200)) * kGapPenalty;
      dp[ci] = char_bonus_at(0, ci, false) - lead_penalty;
      parent[ci] = -1;
    }
  }

  // Rows 1..m-1: Gotoh affine-gap transitions in O(1) per cell.
  for (size_t qi = 1; qi < m; ++qi) {
    const std::int32_t* prev_row = dp + (qi - 1) * n;
    std::int32_t* curr_row = dp + qi * n;
    std::int16_t* curr_parent = parent + qi * n;
    const std::uint32_t qch = query_folded[qi];
    const size_t lo = min_pos[qi];
    const size_t hi = max_pos[qi];
    const size_t prev_lo = min_pos[qi - 1];
    const size_t prev_hi = max_pos[qi - 1];
    std::fill_n(curr_row + lo, hi - lo + 1, kNegInf);

    // Maintain best non-contiguous predecessor p <= ci - 2 already decayed by
    // kGapOpenPenalty + kGapPenalty * (ci - 1 - p).
    std::int32_t gap_best = kNegInf;
    std::int16_t gap_src = -1;
    const size_t init_end = std::min(prev_hi + 1, lo > 0 ? lo - 1 : size_t{0});
    for (size_t p = prev_lo; p < init_end; ++p) {
      if (prev_row[p] > kNegInf / 2) {
        const auto dist = static_cast<std::int32_t>(lo - 1 - p);
        const std::int32_t val =
            prev_row[p] - kGapOpenPenalty - dist * kGapPenalty;
        if (val >= gap_best) {
          gap_best = val;
          gap_src = static_cast<std::int16_t>(p);
        }
      }
    }

    for (size_t ci = lo; ci <= hi; ++ci) {
      if (ci > lo) {
        if (gap_best > kNegInf / 2) {
          gap_best -= kGapPenalty;
        }
        if (ci >= 2 && ci - 2 >= prev_lo && ci - 2 <= prev_hi &&
            prev_row[ci - 2] > kNegInf / 2) {
          const std::int32_t fresh =
              prev_row[ci - 2] - kGapOpenPenalty - kGapPenalty;
          if (fresh >= gap_best) {
            gap_best = fresh;
            gap_src = static_cast<std::int16_t>(ci - 2);
          }
        }
      }
      if (folded_at(ci) != qch) {
        continue;
      }
      std::int32_t best = kNegInf;
      std::int16_t best_prev = -1;
      if (ci > 0 && ci - 1 >= prev_lo && ci - 1 <= prev_hi &&
          prev_row[ci - 1] > kNegInf / 2) {
        const std::int32_t contig =
            prev_row[ci - 1] + kConsecutiveBonus + char_bonus_at(qi, ci, true);
        best = contig;
        best_prev = static_cast<std::int16_t>(ci - 1);
      }
      if (gap_best > kNegInf / 2) {
        const std::int32_t jumped = gap_best + char_bonus_at(qi, ci, false);
        if (jumped > best) {
          best = jumped;
          best_prev = gap_src;
        }
      }
      curr_row[ci] = best;
      curr_parent[ci] = best_prev;
    }
  }

  const std::int32_t* last_row = dp + (m - 1) * n;
  std::int32_t best_end_score = kNegInf;
  size_t best_end_ci = max_pos[m - 1];
  for (size_t ci = min_pos[m - 1]; ci <= max_pos[m - 1]; ++ci) {
    if (last_row[ci] > best_end_score) {
      best_end_score = last_row[ci];
      best_end_ci = ci;
    }
  }
  if (best_end_score <= kNegInf / 2) {
    return false;
  }

  size_t cursor = best_end_ci;
  for (size_t qi = m; qi > 0; --qi) {
    out_positions[qi - 1] = cursor;
    const std::int16_t prev = parent[(qi - 1) * n + cursor];
    if (qi > 1) {
      if (prev < 0) {
        return false;
      }
      cursor = static_cast<size_t>(prev);
    }
  }
  *out_score = static_cast<std::int64_t>(best_end_score);
  return true;
}

template <typename FoldedAt, typename CharBonusAt>
bool AlignSubsequenceGreedy(size_t m, size_t n, FoldedAt&& folded_at,
                            const std::uint32_t* query_folded,
                            CharBonusAt&& char_bonus_at, size_t* out_positions,
                            std::int64_t* out_score) {
  std::int64_t total = 0;
  size_t ci = 0;
  for (size_t qi = 0; qi < m; ++qi) {
    const std::uint32_t target = query_folded[qi];
    while (ci < n && folded_at(ci) != target) {
      ++ci;
    }
    if (ci == n) {
      return false;
    }
    const bool contiguous = qi > 0 && out_positions[qi - 1] + 1 == ci;
    if (contiguous) {
      total += kConsecutiveBonus;
    } else if (qi > 0) {
      total -= kGapOpenPenalty +
               static_cast<std::int64_t>(ci - out_positions[qi - 1] - 1) *
                   kGapPenalty;
    }
    total += char_bonus_at(qi, ci, contiguous);
    out_positions[qi] = ci;
    ++ci;
  }
  *out_score = total;
  return true;
}

struct FoldedUnit {
  std::uint32_t folded_cp = 0;
  std::uint32_t raw_cp = 0;
  size_t orig_begin = 0;
  size_t orig_end = 0;
  bool is_expansion_tail = false;
  bool changed_on_fold = false;
};

BoundaryKind ClassifyUnicodeBoundary(const std::vector<FoldedUnit>& units,
                                     size_t index) {
  if (units[index].is_expansion_tail) {
    return BoundaryKind::kNone;
  }
  if (index == 0) {
    return BoundaryKind::kStart;
  }
  const auto& prev = units[index - 1];
  const auto& curr = units[index];
  if (IsPathSeparator(prev.raw_cp)) {
    return BoundaryKind::kPath;
  }
  if (IsWordSeparator(prev.raw_cp) && !IsWordSeparator(curr.raw_cp)) {
    return BoundaryKind::kWord;
  }
  const bool prev_ascii = prev.raw_cp < 0x80U;
  const bool curr_ascii = curr.raw_cp < 0x80U;
  if (prev_ascii && curr_ascii) {
    const auto p = static_cast<unsigned char>(prev.raw_cp);
    const auto c = static_cast<unsigned char>(curr.raw_cp);
    if (IsAsciiLower(p) && IsAsciiUpper(c)) {
      return BoundaryKind::kCamel;
    }
    if (IsAsciiUpper(p) && IsAsciiUpper(c) && index + 1 < units.size() &&
        units[index + 1].raw_cp < 0x80U &&
        IsAsciiLower(static_cast<unsigned char>(units[index + 1].raw_cp))) {
      return BoundaryKind::kCamel;
    }
    if (!IsAsciiDigit(p) && IsAsciiDigit(c)) {
      return BoundaryKind::kDigit;
    }
    if (IsAsciiDigit(p) && (IsAsciiLower(c) || IsAsciiUpper(c))) {
      return BoundaryKind::kDigit;
    }
  } else {
    // Non-ASCII camelCase: previous scalar was lowercase/caseless and current
    // scalar folded to a distinct representation.
    if (!prev.changed_on_fold && curr.changed_on_fold &&
        !IsWordSeparator(prev.raw_cp)) {
      return BoundaryKind::kCamel;
    }
  }
  return BoundaryKind::kNone;
}

void AppendMergedSpan(std::vector<ByteSpan>* spans, size_t begin, size_t end) {
  if (begin >= end) {
    return;
  }
  if (!spans->empty() && begin <= spans->back().end) {
    spans->back().end = std::max(spans->back().end, end);
    return;
  }
  spans->push_back(ByteSpan{.begin = begin, .end = end});
}

}  // namespace

absl::StatusOr<FuzzyQuery> FuzzyQuery::Create(std::string_view query) {
  if (!utf8::IsValid(query)) {
    return absl::InvalidArgumentError("FuzzyQuery requires valid UTF-8");
  }
  FuzzyQuery result;
  result.raw_.assign(query.data(), query.size());
  result.ascii_ = IsAllAscii(query);
  if (result.ascii_) {
    result.folded_.resize(query.size());
    result.raw_scalars_.reserve(query.size());
    result.folded_scalars_.reserve(query.size());
    for (size_t i = 0; i < query.size(); ++i) {
      const auto byte = static_cast<unsigned char>(query[i]);
      const char lower = AsciiLower(byte);
      result.folded_[i] = lower;
      result.raw_scalars_.push_back(
          Scalar{.codepoint = byte, .begin = i, .end = i + 1});
      result.folded_scalars_.push_back(Scalar{
          .codepoint = static_cast<unsigned char>(lower),
          .begin = i,
          .end = i + 1,
      });
    }
    return result;
  }

  auto folded = CasefoldUtf8(query);
  if (!folded.ok()) {
    return folded.status();
  }
  result.folded_ = std::move(*folded);
  result.has_non_ascii_folded_ = !IsAllAscii(result.folded_);

  for (size_t at = 0; at < result.raw_.size();) {
    const size_t width = utf8::SequenceWidth(result.raw_[at]);
    result.raw_scalars_.push_back(Scalar{
        .codepoint = DecodeScalar(result.raw_, at, width),
        .begin = at,
        .end = at + width,
    });
    at += width;
  }
  for (size_t at = 0; at < result.folded_.size();) {
    const size_t width = utf8::SequenceWidth(result.folded_[at]);
    result.folded_scalars_.push_back(Scalar{
        .codepoint = DecodeScalar(result.folded_, at, width),
        .begin = at,
        .end = at + width,
    });
    at += width;
  }
  return result;
}

std::optional<FuzzyMatch> FuzzyQuery::Match(std::string_view candidate,
                                            FuzzyOptions options) const {
  if (folded_scalars_.empty()) {
    return FuzzyMatch{
        .score = 0,
        .tier = candidate.empty() ? FuzzyTier::kExact : FuzzyTier::kSubsequence,
        .spans = {},
    };
  }
  if (candidate.empty()) {
    return std::nullopt;
  }
  if (!ascii_) {
    if (has_non_ascii_folded_ && IsAllAscii(candidate)) {
      return std::nullopt;
    }
    return MatchUnicode(candidate, options);
  }

  const char* const q = folded_.data();
  const size_t qlen = folded_.size();
  const char* const c = candidate.data();
  const size_t clen = candidate.size();

  if (clen < qlen) {
    if (IsAllAscii(candidate)) {
      return std::nullopt;
    }
    return MatchUnicode(candidate, options);
  }

  // Single-pass zero-allocation ASCII subsequence filter + high-bit check.
  size_t qi = 0;
  char target = q[0];
  unsigned char high_bits = 0;
  size_t i = 0;
  for (; i < clen; ++i) {
    const auto byte = static_cast<unsigned char>(c[i]);
    high_bits |= byte;
    if (AsciiLower(byte) == target) {
      ++qi;
      if (qi == qlen) {
        ++i;
        break;
      }
      target = q[qi];
    }
  }
  if ((high_bits & 0x80U) != 0U) {
    return MatchUnicode(candidate, options);
  }
  if (qi < qlen) {
    return std::nullopt;
  }
  if (i < clen && !IsAllAscii(candidate.substr(i))) {
    return MatchUnicode(candidate, options);
  }
  return MatchAscii(candidate, options);
}

std::optional<FuzzyMatch> FuzzyQuery::MatchAscii(std::string_view candidate,
                                                 FuzzyOptions options) const {
  const size_t qlen = folded_.size();
  const size_t clen = candidate.size();
  const char* const q = folded_.data();
  const char* const raw_q = raw_.data();
  const char* const c = candidate.data();
  const size_t basename_start =
      options.prefer_basename ? FindBasenameStartAscii(candidate) : 0;

  // 1. Exact match (case-sensitive > case-insensitive).
  if (clen == qlen) {
    std::int64_t detail = 0;
    if (options.prefer_case_match) {
      if (candidate == raw_) {
        detail += 1000;
      }
      for (size_t k = 0; k < qlen; ++k) {
        if (c[k] == raw_q[k]) {
          detail += kCaseMatchBonus;
        }
      }
    }
    return FuzzyMatch{
        .score = MakeScore(FuzzyTier::kExact, detail),
        .tier = FuzzyTier::kExact,
        .spans = {ByteSpan{.begin = 0, .end = clen}},
    };
  }

  // 2. Prefix match (case-sensitive > case-insensitive).
  bool is_prefix = true;
  for (size_t k = 0; k < qlen; ++k) {
    if (AsciiLower(static_cast<unsigned char>(c[k])) != q[k]) {
      is_prefix = false;
      break;
    }
  }
  if (is_prefix) {
    const bool exact_case = candidate.substr(0, qlen) == raw_;
    const FuzzyTier tier = exact_case ? FuzzyTier::kCaseSensitivePrefix
                                      : FuzzyTier::kCaseInsensitivePrefix;
    std::int64_t detail = 0;
    if (options.prefer_case_match) {
      for (size_t k = 0; k < qlen; ++k) {
        if (c[k] == raw_q[k]) {
          detail += kCaseMatchBonus;
        }
      }
    }
    if (qlen < clen &&
        ClassifyAsciiBoundary(candidate, qlen) != BoundaryKind::kNone) {
      detail += 40;
    }
    detail -= static_cast<std::int64_t>(std::min<size_t>(clen - qlen, 10000));
    return FuzzyMatch{
        .score = MakeScore(tier, detail),
        .tier = tier,
        .spans = {ByteSpan{.begin = 0, .end = qlen}},
    };
  }

  // 3. Contiguous substring match (best occurrence by boundary/basename/case).
  bool found_substring = false;
  size_t best_sub_pos = 0;
  std::int64_t best_sub_score = std::numeric_limits<std::int64_t>::min();
  const char first_q = q[0];
  for (size_t pos = 1; pos + qlen <= clen; ++pos) {
    if (AsciiLower(static_cast<unsigned char>(c[pos])) != first_q) {
      continue;
    }
    bool match = true;
    for (size_t k = 1; k < qlen; ++k) {
      if (AsciiLower(static_cast<unsigned char>(c[pos + k])) != q[k]) {
        match = false;
        break;
      }
    }
    if (!match) {
      continue;
    }
    std::int64_t occ_score =
        BoundaryBonus(ClassifyAsciiBoundary(candidate, pos)) * 4;
    if (pos + qlen == clen ||
        ClassifyAsciiBoundary(candidate, pos + qlen) != BoundaryKind::kNone) {
      occ_score += 40;
    }
    if (options.prefer_basename && pos >= basename_start) {
      occ_score += kBasenameBonus * 4;
    }
    if (options.prefer_case_match) {
      for (size_t k = 0; k < qlen; ++k) {
        if (c[pos + k] == raw_q[k]) {
          occ_score += kCaseMatchBonus;
        }
      }
    }
    occ_score -= static_cast<std::int64_t>(std::min<size_t>(pos, 10000));
    occ_score -=
        static_cast<std::int64_t>(std::min<size_t>(clen - qlen, 10000));
    if (!found_substring || occ_score > best_sub_score) {
      found_substring = true;
      best_sub_pos = pos;
      best_sub_score = occ_score;
    }
  }
  if (found_substring) {
    return FuzzyMatch{
        .score = MakeScore(FuzzyTier::kSubstring, best_sub_score),
        .tier = FuzzyTier::kSubstring,
        .spans = {ByteSpan{.begin = best_sub_pos, .end = best_sub_pos + qlen}},
    };
  }

  // 4 & 5. Subsequence alignment (boundary subsequence > general subsequence).
  std::array<BoundaryKind, kStackAsciiCap> stack_kinds{};
  std::vector<BoundaryKind> heap_kinds;
  BoundaryKind* kinds = nullptr;
  if (clen <= kStackAsciiCap) {
    kinds = stack_kinds.data();
  } else {
    heap_kinds.resize(clen);
    kinds = heap_kinds.data();
  }
  for (size_t idx = 0; idx < clen; ++idx) {
    kinds[idx] = ClassifyAsciiBoundary(candidate, idx);
  }

  std::array<std::uint32_t, kMaxDpQueryScalars> stack_q{};
  std::vector<std::uint32_t> heap_q;
  std::uint32_t* q_cps = nullptr;
  if (qlen <= kMaxDpQueryScalars) {
    q_cps = stack_q.data();
  } else {
    heap_q.resize(qlen);
    q_cps = heap_q.data();
  }
  for (size_t k = 0; k < qlen; ++k) {
    q_cps[k] = static_cast<unsigned char>(q[k]);
  }

  const auto folded_at = [c](size_t idx) -> std::uint32_t {
    return static_cast<unsigned char>(
        AsciiLower(static_cast<unsigned char>(c[idx])));
  };
  const auto bonus_at = [&](size_t qi_idx, size_t ci_idx,
                            bool contiguous) -> std::int32_t {
    std::int32_t b = 0;
    if (!contiguous) {
      b += BoundaryBonus(kinds[ci_idx]);
    } else if (kinds[ci_idx] == BoundaryKind::kPath) {
      b += kPathBoundaryBonus / 2;
    }
    if (options.prefer_basename && ci_idx >= basename_start) {
      b += kBasenameBonus;
    }
    if (options.prefer_case_match && c[ci_idx] == raw_q[qi_idx]) {
      b += kCaseMatchBonus;
    }
    return b;
  };

  std::array<size_t, kMaxDpQueryScalars> stack_positions{};
  std::vector<size_t> heap_positions;
  size_t* positions = nullptr;
  if (qlen <= kMaxDpQueryScalars) {
    positions = stack_positions.data();
  } else {
    heap_positions.resize(qlen);
    positions = heap_positions.data();
  }
  std::int64_t align_score = 0;
  const size_t max_dp = std::min<size_t>(options.max_dp_scalars, 30000);
  const bool use_dp = qlen <= kMaxDpQueryScalars && clen <= max_dp;
  const bool ok =
      use_dp ? AlignSubsequenceDp(qlen, clen, folded_at, q_cps, bonus_at,
                                  positions, &align_score)
             : AlignSubsequenceGreedy(qlen, clen, folded_at, q_cps, bonus_at,
                                      positions, &align_score);
  if (!ok) {
    return std::nullopt;
  }

  bool all_runs_on_boundary = true;
  bool any_boundary = false;
  for (size_t k = 0; k < qlen; ++k) {
    const size_t idx = positions[k];
    const bool contiguous = k > 0 && positions[k - 1] + 1 == idx;
    if (kinds[idx] != BoundaryKind::kNone) {
      any_boundary = true;
    } else if (!contiguous &&
               !IsWordSeparator(static_cast<unsigned char>(c[idx]))) {
      all_runs_on_boundary = false;
    }
  }
  const FuzzyTier tier = all_runs_on_boundary && any_boundary
                             ? FuzzyTier::kBoundarySubsequence
                             : FuzzyTier::kSubsequence;
  align_score -=
      static_cast<std::int64_t>(std::min<size_t>(clen - qlen, 10000));

  std::vector<ByteSpan> spans;
  spans.reserve(qlen);
  for (size_t k = 0; k < qlen; ++k) {
    const size_t idx = positions[k];
    AppendMergedSpan(&spans, idx, idx + 1);
  }
  return FuzzyMatch{
      .score = MakeScore(tier, align_score),
      .tier = tier,
      .spans = std::move(spans),
  };
}

std::optional<FuzzyMatch> FuzzyQuery::MatchUnicode(std::string_view candidate,
                                                   FuzzyOptions options) const {
  if (!utf8::IsValid(candidate)) {
    return std::nullopt;
  }

  std::vector<FoldedUnit> units;
  units.reserve(candidate.size());
  for (size_t at = 0; at < candidate.size();) {
    const auto lead = static_cast<unsigned char>(candidate[at]);
    if (lead < 0x80U) {
      const char lower = AsciiLower(lead);
      units.push_back(FoldedUnit{
          .folded_cp = static_cast<unsigned char>(lower),
          .raw_cp = lead,
          .orig_begin = at,
          .orig_end = at + 1,
          .is_expansion_tail = false,
          .changed_on_fold = static_cast<unsigned char>(lower) != lead,
      });
      ++at;
      continue;
    }
    const size_t width = utf8::SequenceWidth(candidate[at]);
    const std::string_view scalar_view = candidate.substr(at, width);
    const std::uint32_t raw_cp = DecodeScalar(candidate, at, width);
    auto folded_scalar = CasefoldUtf8(scalar_view);
    if (!folded_scalar.ok()) {
      return std::nullopt;
    }
    const bool changed = *folded_scalar != scalar_view;
    bool first_unit = true;
    for (size_t f = 0; f < folded_scalar->size();) {
      const size_t fwidth = utf8::SequenceWidth((*folded_scalar)[f]);
      units.push_back(FoldedUnit{
          .folded_cp = DecodeScalar(*folded_scalar, f, fwidth),
          .raw_cp = first_unit ? raw_cp : 0U,
          .orig_begin = at,
          .orig_end = at + width,
          .is_expansion_tail = !first_unit,
          .changed_on_fold = changed,
      });
      first_unit = false;
      f += fwidth;
    }
    at += width;
  }

  const size_t m = folded_scalars_.size();
  const size_t n = units.size();
  if (n < m) {
    return std::nullopt;
  }

  // Fast subsequence rejection before scoring.
  {
    size_t qi = 0;
    for (size_t ci = 0; ci < n && qi < m; ++ci) {
      if (units[ci].folded_cp == folded_scalars_[qi].codepoint) {
        ++qi;
      }
    }
    if (qi < m) {
      return std::nullopt;
    }
  }

  size_t basename_start = 0;
  if (options.prefer_basename) {
    for (size_t ci = n; ci > 0; --ci) {
      if (IsPathSeparator(units[ci - 1].raw_cp)) {
        basename_start = ci;
        break;
      }
    }
  }

  const bool one_to_one_query = raw_scalars_.size() == folded_scalars_.size();

  // 1. Exact match.
  if (n == m) {
    std::int64_t detail = 0;
    if (options.prefer_case_match) {
      if (candidate == raw_) {
        detail += 1000;
      }
      if (one_to_one_query) {
        for (size_t k = 0; k < m; ++k) {
          if (units[k].raw_cp == raw_scalars_[k].codepoint) {
            detail += kCaseMatchBonus;
          }
        }
      }
    }
    return FuzzyMatch{
        .score = MakeScore(FuzzyTier::kExact, detail),
        .tier = FuzzyTier::kExact,
        .spans = {ByteSpan{.begin = 0, .end = candidate.size()}},
    };
  }

  // 2. Prefix match.
  bool is_prefix = true;
  for (size_t k = 0; k < m; ++k) {
    if (units[k].folded_cp != folded_scalars_[k].codepoint) {
      is_prefix = false;
      break;
    }
  }
  if (is_prefix) {
    const size_t prefix_end = units[m - 1].orig_end;
    const bool exact_case = candidate.substr(0, prefix_end) == raw_;
    const FuzzyTier tier = exact_case ? FuzzyTier::kCaseSensitivePrefix
                                      : FuzzyTier::kCaseInsensitivePrefix;
    std::int64_t detail = 0;
    if (options.prefer_case_match && one_to_one_query) {
      for (size_t k = 0; k < m; ++k) {
        if (units[k].raw_cp == raw_scalars_[k].codepoint) {
          detail += kCaseMatchBonus;
        }
      }
    }
    if (m < n && ClassifyUnicodeBoundary(units, m) != BoundaryKind::kNone) {
      detail += 40;
    }
    detail -= static_cast<std::int64_t>(std::min<size_t>(n - m, 10000));
    return FuzzyMatch{
        .score = MakeScore(tier, detail),
        .tier = tier,
        .spans = {ByteSpan{.begin = 0, .end = prefix_end}},
    };
  }

  // 3. Contiguous substring match.
  bool found_substring = false;
  size_t best_sub_pos = 0;
  std::int64_t best_sub_score = std::numeric_limits<std::int64_t>::min();
  const std::uint32_t first_q = folded_scalars_[0].codepoint;
  for (size_t pos = 1; pos + m <= n; ++pos) {
    if (units[pos].folded_cp != first_q) {
      continue;
    }
    bool match = true;
    for (size_t k = 1; k < m; ++k) {
      if (units[pos + k].folded_cp != folded_scalars_[k].codepoint) {
        match = false;
        break;
      }
    }
    if (!match) {
      continue;
    }
    std::int64_t occ_score =
        BoundaryBonus(ClassifyUnicodeBoundary(units, pos)) * 4;
    if (pos + m == n ||
        ClassifyUnicodeBoundary(units, pos + m) != BoundaryKind::kNone) {
      occ_score += 40;
    }
    if (options.prefer_basename && pos >= basename_start) {
      occ_score += kBasenameBonus * 4;
    }
    if (options.prefer_case_match && one_to_one_query) {
      for (size_t k = 0; k < m; ++k) {
        if (units[pos + k].raw_cp == raw_scalars_[k].codepoint) {
          occ_score += kCaseMatchBonus;
        }
      }
    }
    occ_score -= static_cast<std::int64_t>(std::min<size_t>(pos, 10000));
    occ_score -= static_cast<std::int64_t>(std::min<size_t>(n - m, 10000));
    if (!found_substring || occ_score > best_sub_score) {
      found_substring = true;
      best_sub_pos = pos;
      best_sub_score = occ_score;
    }
  }
  if (found_substring) {
    std::vector<ByteSpan> spans;
    AppendMergedSpan(&spans, units[best_sub_pos].orig_begin,
                     units[best_sub_pos + m - 1].orig_end);
    return FuzzyMatch{
        .score = MakeScore(FuzzyTier::kSubstring, best_sub_score),
        .tier = FuzzyTier::kSubstring,
        .spans = std::move(spans),
    };
  }

  // 4 & 5. Subsequence alignment.
  std::vector<BoundaryKind> kinds(n);
  for (size_t idx = 0; idx < n; ++idx) {
    kinds[idx] = ClassifyUnicodeBoundary(units, idx);
  }
  std::vector<std::uint32_t> q_cps(m);
  for (size_t k = 0; k < m; ++k) {
    q_cps[k] = folded_scalars_[k].codepoint;
  }

  const auto folded_at = [&units](size_t idx) -> std::uint32_t {
    return units[idx].folded_cp;
  };
  const auto bonus_at = [&](size_t qi_idx, size_t ci_idx,
                            bool contiguous) -> std::int32_t {
    std::int32_t b = 0;
    if (!contiguous) {
      b += BoundaryBonus(kinds[ci_idx]);
    } else if (kinds[ci_idx] == BoundaryKind::kPath) {
      b += kPathBoundaryBonus / 2;
    }
    if (options.prefer_basename && ci_idx >= basename_start) {
      b += kBasenameBonus;
    }
    if (options.prefer_case_match && one_to_one_query &&
        units[ci_idx].raw_cp == raw_scalars_[qi_idx].codepoint) {
      b += kCaseMatchBonus;
    }
    return b;
  };

  std::vector<size_t> positions(m);
  std::int64_t align_score = 0;
  const size_t max_dp = std::min<size_t>(options.max_dp_scalars, 30000);
  const bool use_dp = m <= kMaxDpQueryScalars && n <= max_dp;
  const bool ok =
      use_dp ? AlignSubsequenceDp(m, n, folded_at, q_cps.data(), bonus_at,
                                  positions.data(), &align_score)
             : AlignSubsequenceGreedy(m, n, folded_at, q_cps.data(), bonus_at,
                                      positions.data(), &align_score);
  if (!ok) {
    return std::nullopt;
  }

  bool all_runs_on_boundary = true;
  bool any_boundary = false;
  for (size_t k = 0; k < positions.size(); ++k) {
    const size_t idx = positions[k];
    const bool contiguous =
        k > 0 && (positions[k - 1] + 1 == idx ||
                  units[positions[k - 1]].orig_end == units[idx].orig_begin);
    if (kinds[idx] != BoundaryKind::kNone) {
      any_boundary = true;
    } else if (!contiguous && !IsWordSeparator(units[idx].raw_cp)) {
      all_runs_on_boundary = false;
    }
  }
  const FuzzyTier tier = all_runs_on_boundary && any_boundary
                             ? FuzzyTier::kBoundarySubsequence
                             : FuzzyTier::kSubsequence;
  align_score -= static_cast<std::int64_t>(std::min<size_t>(n - m, 10000));

  std::vector<ByteSpan> spans;
  spans.reserve(positions.size());
  for (const size_t idx : positions) {
    AppendMergedSpan(&spans, units[idx].orig_begin, units[idx].orig_end);
  }
  return FuzzyMatch{
      .score = MakeScore(tier, align_score),
      .tier = tier,
      .spans = std::move(spans),
  };
}

absl::StatusOr<FuzzyMatcher> FuzzyMatcher::Create(std::string_view query) {
  auto compiled = FuzzyQuery::Create(query);
  if (!compiled.ok()) {
    return compiled.status();
  }
  return FuzzyMatcher(std::move(*compiled));
}

absl::StatusOr<std::optional<FuzzyMatch>> FuzzyMatcher::MatchOnce(
    std::string_view query, std::string_view candidate, FuzzyOptions options) {
  auto compiled = FuzzyQuery::Create(query);
  if (!compiled.ok()) {
    return compiled.status();
  }
  return compiled->Match(candidate, options);
}

}  // namespace a11::flow
