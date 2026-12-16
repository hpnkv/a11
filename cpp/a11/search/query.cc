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

#include "a11/search/query.h"

#include <algorithm>
#include <array>
#include <bitset>
#include <cstring>
#include <limits>
#include <utility>

#include <absl/status/status_macros.h>
#include <absl/strings/match.h>

#include "a11/exception_guard.h"
#include "a11/internal/regex.h"
#include "a11/utf8.h"

namespace a11::search {
namespace {
bool Word(unsigned char c) {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
         (c >= '0' && c <= '9') || c == '_';
}

size_t Next(io::Bytes bytes, size_t offset, Encoding encoding) {
  ++offset;
  if (encoding == Encoding::kUtf8) {
    while (offset < bytes.size() && utf8::IsContinuation(bytes[offset])) {
      ++offset;
    }
  }
  return offset;
}

std::string Quote(io::Bytes literal) {
  std::string out;
  for (char byte : literal) {
    if (absl::StrContains("\\.^$|()[]{}*+?", byte)) {
      out += '\\';
    }
    out += byte;
  }
  return out;
}

unsigned char Fold(unsigned char c) {
  return c >= 'A' && c <= 'Z' ? static_cast<unsigned char>(c + ('a' - 'A')) : c;
}

size_t ByteRarity(unsigned char byte) {
  constexpr std::string_view common = " etaoinshrdlcumwfgypbvkjxqz";
  const auto found = common.find(static_cast<char>(Fold(byte)));
  return found == std::string_view::npos ? common.size() : found;
}

std::string LiteralAnchors(std::span<const std::string> patterns) {
  if (patterns.size() > 256) {
    return {};
  }
  std::vector<std::bitset<256>> remaining;
  for (const auto& pattern : patterns) {
    std::bitset<256> bytes;
    for (char value : pattern) {
      const auto byte = static_cast<unsigned char>(value);
      if (byte > 32 && byte < 127) {
        bytes.set(byte);
      }
    }
    if (bytes.none()) {
      return {};
    }
    remaining.push_back(bytes);
  }
  std::string anchors;
  for (size_t round = 0; round < 4; ++round) {
    unsigned char best = 0;
    size_t coverage = 0, rarity = 0;
    for (unsigned byte = 33; byte < 127; ++byte) {
      size_t count = 0;
      for (const auto& pattern : remaining) {
        count += pattern[byte] ? 1U : 0U;
      }
      const auto rank = ByteRarity(static_cast<unsigned char>(byte));
      if (count > coverage || (count == coverage && rank > rarity)) {
        best = static_cast<unsigned char>(byte);
        coverage = count;
        rarity = rank;
      }
    }
    if (coverage == 0) {
      return {};
    }
    anchors.push_back(static_cast<char>(best));
    // Each pattern contains a selected byte; this only admits candidate lines.
    std::erase_if(remaining,
                  [best](const auto& pattern) { return pattern[best]; });
    if (remaining.empty()) {
      return anchors;
    }
  }
  return {};
}
}  // namespace

struct Query::State {
  QueryOptions options;
  std::optional<Literal> literal;
  std::optional<Literal> prefilter;
  std::optional<internal::Regex> folded_prefilter;
  std::string candidate_bytes;
  bool direct = false;
  std::optional<internal::Regex> regex;
  std::optional<internal::Regex> word_continuation;
};

absl::StatusOr<Query> Query::Compile(std::string pattern,
                                     QueryOptions options) {
  const std::array<std::string, 1> patterns{std::move(pattern)};
  return Compile(patterns, options);
}

absl::StatusOr<Query> Query::Compile(std::span<const std::string> patterns,
                                     QueryOptions options) {
  if (patterns.empty() || patterns.size() > 4096) {
    return absl::InvalidArgumentError("Expected 1..4096 patterns");
  }
  size_t total = 0;
  bool uppercase = false;
  for (const auto& pattern : patterns) {
    if (pattern.size() > 1024 * 1024 - total) {
      return absl::ResourceExhaustedError("Query exceeds 1 MiB");
    }
    total += pattern.size();
    for (char c : pattern) {
      uppercase |= c >= 'A' && c <= 'Z';
    }
  }
  if (options.case_mode == CaseMode::kSmart) {
    options.case_mode =
        uppercase ? CaseMode::kSensitive : CaseMode::kInsensitive;
  }
  auto state = std::make_shared<State>();
  state->options = options;
  state->direct = patterns.size() == 1 &&
                  options.kind == PatternKind::kLiteral &&
                  options.case_mode == CaseMode::kSensitive;
  if (state->direct) {
    state->literal.emplace(patterns[0]);
  } else {
    std::string combined;
    for (const auto& pattern : patterns) {
      if (!combined.empty()) {
        combined += '|';
      }
      combined += "(?:";
      combined +=
          options.kind == PatternKind::kLiteral ? Quote(pattern) : pattern;
      combined += ')';
    }
    if (options.whole_word) {
      const std::string suffix = "(" + combined + ")(?:\\z|[^A-Za-z0-9_])";
      ABSL_ASSIGN_OR_RETURN(
          auto continuation,
          internal::CompileRegex(
              "[^A-Za-z0-9_]" + suffix,
              {.case_sensitive = options.case_mode == CaseMode::kSensitive,
               .utf8 = options.encoding == Encoding::kUtf8,
               .literal = false}));
      state->word_continuation.emplace(std::move(continuation));
      combined = "(?:\\A|[^A-Za-z0-9_])" + suffix;
    }
    ABSL_ASSIGN_OR_RETURN(
        auto regex, internal::CompileRegex(
                        combined, {.case_sensitive = options.case_mode ==
                                                     CaseMode::kSensitive,
                                   .utf8 = options.encoding == Encoding::kUtf8,
                                   .literal = false}));
    // Context assertions keep matching against the complete record in RE2.
    bool assertions_possible = options.whole_word;
    for (const auto& pattern : patterns) {
      assertions_possible |= pattern.find_first_of("\\^$") != std::string::npos;
    }
    if (options.literal_prefilter && !assertions_possible) {
      auto prefix = regex.PossiblePrefix();
      if (prefix.size() >= 3 && !absl::StrContains(prefix, '\n')) {
        state->prefilter.emplace(std::move(prefix));
      }
    }
    if (options.literal_prefilter && !state->prefilter &&
        options.kind == PatternKind::kLiteral &&
        options.case_mode == CaseMode::kSensitive) {
      state->candidate_bytes = LiteralAnchors(patterns);
    }
    if (options.literal_prefilter && !state->prefilter &&
        state->candidate_bytes.empty() &&
        (absl::StrContains(combined, ".*") ||
         absl::StrContains(combined, ".+"))) {
      const auto atoms = regex.RequiredLiteralAlternatives();
      std::string alternatives;
      for (const auto& atom : atoms) {
        if (!alternatives.empty()) {
          alternatives += '|';
        }
        alternatives += "(?:" + Quote(atom) + ')';
      }
      if (!alternatives.empty()) {
        auto accelerated = internal::CompileRegex(
            alternatives, {.case_sensitive = false,
                           .utf8 = options.encoding == Encoding::kUtf8,
                           .literal = false});
        if (accelerated.ok()) {
          state->folded_prefilter.emplace(std::move(*accelerated));
        }
      }
    }
    state->regex.emplace(std::move(regex));
  }
  return Query(std::move(state));
}

Strategy Query::strategy() const {
  return state_->direct    ? Strategy::kLiteral
         : has_prefilter() ? Strategy::kLiteralPrefilter
                           : Strategy::kRe2;
}

bool Query::has_prefilter() const {
  return state_->prefilter.has_value() ||
         state_->folded_prefilter.has_value() ||
         !state_->candidate_bytes.empty();
}

std::optional<io::Bytes> Query::prefilter_literal() const {
  return state_->prefilter
             ? std::optional<io::Bytes>(state_->prefilter->pattern())
             : std::nullopt;
}

std::optional<Range> Query::FindCandidate(io::Bytes bytes, size_t start) const {
  if (!state_->candidate_bytes.empty()) {
    if (start > bytes.size()) {
      return std::nullopt;
    }
    const auto found =
        io::FindAnyByte(bytes.substr(start), state_->candidate_bytes);
    return found == io::Bytes::npos
               ? std::nullopt
               : std::optional<Range>(Range{start + found, 1});
  }
  if (state_->folded_prefilter) {
    const auto candidate = state_->folded_prefilter->FindRange(bytes, start);
    if (!candidate.ok()) {
      return Range{start, 0};
    }
    return *candidate ? std::optional<Range>(
                            Range{(*candidate)->first,
                                  (*candidate)->second - (*candidate)->first})
                      : std::nullopt;
  }
  return state_->prefilter ? state_->prefilter->Find(bytes, start)
                           : std::nullopt;
}

const Literal* Query::stream_literal() const {
  return state_->direct && !state_->options.whole_word ? &*state_->literal
                                                       : nullptr;
}

Encoding Query::encoding() const {
  return state_->options.encoding;
}

std::optional<io::Bytes> Query::index_literal() const {
  if (state_->direct) {
    return state_->literal->pattern();
  }
  if (state_->prefilter) {
    return state_->prefilter->pattern();
  }
  return std::nullopt;
}

absl::StatusOr<std::optional<Match>> Query::Find(io::Bytes bytes, size_t start,
                                                 bool captures) const {
  while (start <= bytes.size()) {
    size_t begin, end;
    std::optional<internal::RegexMatch> detail;
    if (state_->direct) {
      const auto match = state_->literal->Find(bytes, start);
      if (!match) {
        return std::nullopt;
      }
      begin = static_cast<size_t>(match->offset);
      end = begin + static_cast<size_t>(match->length);
    } else if (captures) {
      const auto& regex = state_->options.whole_word && start != 0
                              ? state_->word_continuation
                              : state_->regex;
      const size_t scan_start =
          state_->options.whole_word && start != 0 ? start - 1 : start;
      ABSL_ASSIGN_OR_RETURN(detail, regex->Find(bytes, scan_start));
      if (!detail) {
        return std::nullopt;
      }
      if (state_->options.whole_word) {
        detail->groups.erase(detail->groups.begin());
        begin = *detail->groups[0].offset;
        end = begin + detail->groups[0].extent;
      } else {
        begin = detail->start;
        end = detail->end;
      }
    } else {
      const auto& regex = state_->options.whole_word && start != 0
                              ? state_->word_continuation
                              : state_->regex;
      const size_t scan_start =
          state_->options.whole_word && start != 0 ? start - 1 : start;
      ABSL_ASSIGN_OR_RETURN(
          auto range, regex->FindRange(bytes, scan_start,
                                       state_->options.whole_word ? 1 : 0));
      if (!range) {
        return std::nullopt;
      }
      begin = range->first;
      end = range->second;
    }
    if (state_->direct && state_->options.whole_word &&
        ((begin != 0 && Word(static_cast<unsigned char>(bytes[begin - 1]))) ||
         (end < bytes.size() &&
          Word(static_cast<unsigned char>(bytes[end]))))) {
      if (begin == bytes.size()) {
        return std::nullopt;
      }
      start = Next(bytes, begin, state_->options.encoding);
      continue;
    }
    Match found{{begin, end - begin}, {}};
    if (captures) {
      if (detail) {
        for (const auto& group : detail->groups) {
          found.captures.push_back(
              group.offset
                  ? std::optional<Range>(Range{*group.offset, group.extent})
                  : std::nullopt);
        }
      } else {
        found.captures.emplace_back(found.range);
      }
    }
    return found;
  }
  return std::nullopt;
}

Literal::Literal(std::string pattern)
    : pattern_(std::move(pattern)), prefix_(pattern_.size()) {
  if (pattern_.size() >= 2) {
    // Rarer ASCII bytes reduce pair candidates; matching remains byte-exact.
    auto rank = [&](size_t i) {
      return ByteRarity(static_cast<unsigned char>(pattern_[i]));
    };
    first_ = 0;
    second_ = 1;
    for (size_t i = 2; i < pattern_.size(); ++i) {
      if (rank(i) > rank(first_)) {
        second_ = first_;
        first_ = i;
      } else if (rank(i) > rank(second_)) {
        second_ = i;
      }
    }
    if (first_ > second_) {
      std::swap(first_, second_);
    }
  }
  size_t matched = 0;
  for (size_t i = 1; i < pattern_.size(); ++i) {
    while (matched != 0 && pattern_[i] != pattern_[matched]) {
      matched = prefix_[matched - 1];
    }
    if (pattern_[i] == pattern_[matched]) {
      ++matched;
    }
    prefix_[i] = matched;
  }
}

std::optional<Range> Literal::Find(io::Bytes bytes, size_t start) const {
  if (start > bytes.size()) {
    return std::nullopt;
  }
  if (pattern_.size() < 2) {
    const size_t at = bytes.find(pattern_, start);
    if (at == io::Bytes::npos) {
      return std::nullopt;
    }
    return Range{at, pattern_.size()};
  }
  if (pattern_.size() <= 4096) {
    // Verification is charged to forward progress; dense candidates use KMP.
    const size_t origin = start;
    const size_t allowance = bytes.size() - origin;
    size_t verified = 0;
    while (pattern_.size() <= bytes.size() - start) {
      const size_t candidates = bytes.size() - start - pattern_.size() + 1;
      const auto region =
          bytes.substr(start + first_, candidates + second_ - first_);
      const size_t found = io::FindBytePair(
          region, pattern_[first_], pattern_[second_], second_ - first_);
      if (found == io::Bytes::npos) {
        return std::nullopt;
      }
      start += found;
      if (pattern_.size() > allowance - verified ||
          (verified > pattern_.size() &&
           (verified - pattern_.size()) / 2 > start - origin)) {
        break;
      }
      verified += pattern_.size();
      if (std::memcmp(bytes.data() + start, pattern_.data(), pattern_.size()) ==
          0) {
        return Range{start, pattern_.size()};
      }
      ++start;
    }
  }
  size_t matched = 0;
  for (size_t i = start; i < bytes.size(); ++i) {
    while (matched != 0 && bytes[i] != pattern_[matched]) {
      matched = prefix_[matched - 1];
    }
    if (bytes[i] == pattern_[matched]) {
      ++matched;
    }
    if (matched == pattern_.size()) {
      return Range{i + 1 - matched, matched};
    }
  }
  return std::nullopt;
}

absl::StatusOr<bool> Literal::Feed(
    State& state, io::Bytes bytes,
    std::function<absl::StatusOr<bool>(Range)> emit) const {
  if (!emit || state.matched > pattern_.size() ||
      (!pattern_.empty() && state.matched == pattern_.size())) {
    return absl::InvalidArgumentError("Invalid literal state or callback");
  }
  if (bytes.size() > std::numeric_limits<io::Offset>::max() - state.offset) {
    return absl::OutOfRangeError("Literal stream offset overflow");
  }
  auto visitor =
      exception_guard::WrapNoexcept(std::move(emit), "literal visitor");
  if (!state.started) {
    state.started = true;
    if (pattern_.empty()) {
      ABSL_ASSIGN_OR_RETURN(bool next, visitor({state.offset, 0}));
      if (!next) {
        return false;
      }
    }
  }
  for (char c : bytes) {
    ++state.offset;
    if (pattern_.empty()) {
      ABSL_ASSIGN_OR_RETURN(bool next, visitor({state.offset, 0}));
      if (!next) {
        return false;
      }
      continue;
    }
    while (state.matched != 0 && c != pattern_[state.matched]) {
      state.matched = prefix_[state.matched - 1];
    }
    if (c == pattern_[state.matched]) {
      ++state.matched;
    }
    if (state.matched == pattern_.size()) {
      // The longest proper suffix preserves overlapping matches across feeds.
      state.matched = prefix_[state.matched - 1];
      ABSL_ASSIGN_OR_RETURN(bool next, visitor({state.offset - pattern_.size(),
                                                pattern_.size()}));
      if (!next) {
        return false;
      }
    }
  }
  return true;
}

absl::StatusOr<Glob> Glob::Compile(io::Bytes pattern) {
  std::string regex = "(?s)\\A(?:";
  for (size_t i = 0; i < pattern.size(); ++i) {
    const char c = pattern[i];
    if (c == '*') {
      size_t end = i + 1;
      while (end < pattern.size() && pattern[end] == '*') {
        ++end;
      }
      const bool globstar = end - i == 2 && (i == 0 || pattern[i - 1] == '/') &&
                            (end == pattern.size() || pattern[end] == '/');
      i = end - 1;
      if (globstar && end < pattern.size()) {
        ++i;
        regex += "(?:.*/)?";
      } else {
        regex += globstar ? ".*" : "[^/]*";
      }
    } else if (c == '?') {
      regex += "[^/]";
    } else if (c == '[') {
      size_t cursor = i + 1;
      const bool negate = cursor < pattern.size() &&
                          (pattern[cursor] == '!' || pattern[cursor] == '^');
      if (negate) {
        ++cursor;
      }
      std::array<bool, 256> allowed{};
      std::vector<std::pair<unsigned char, bool>> tokens;
      if (cursor < pattern.size() && pattern[cursor] == ']') {
        tokens.emplace_back(static_cast<unsigned char>(pattern[cursor++]),
                            false);
      }
      while (cursor < pattern.size() && pattern[cursor] != ']') {
        if (pattern[cursor] == '[' && cursor + 1 < pattern.size() &&
            pattern[cursor + 1] == ':') {
          const size_t end = pattern.find(":]", cursor + 2);
          if (end == io::Bytes::npos) {
            return absl::InvalidArgumentError("Unclosed POSIX class");
          }
          const auto name = pattern.substr(cursor + 2, end - cursor - 2);
          constexpr std::array<std::string_view, 12> names{
              "alnum", "alpha", "blank", "cntrl", "digit", "graph",
              "lower", "print", "punct", "space", "upper", "xdigit"};
          if (std::find(names.begin(), names.end(), name) == names.end()) {
            return absl::InvalidArgumentError("Unknown POSIX class");
          }
          for (unsigned value = 0; value < 128; ++value) {
            const bool lower = value >= 'a' && value <= 'z',
                       upper = value >= 'A' && value <= 'Z';
            const bool alpha = lower || upper,
                       digit = value >= '0' && value <= '9';
            const bool space = value == ' ' || (value >= '\t' && value <= '\r');
            const bool graph = value >= 33 && value <= 126;
            const bool selected =
                (name == "alnum" && (alpha || digit)) ||
                (name == "alpha" && alpha) ||
                (name == "blank" && (value == ' ' || value == '\t')) ||
                (name == "cntrl" && (value < 32 || value == 127)) ||
                (name == "digit" && digit) || (name == "graph" && graph) ||
                (name == "lower" && lower) ||
                (name == "print" && value >= 32 && value <= 126) ||
                (name == "punct" && graph && !alpha && !digit) ||
                (name == "space" && space) || (name == "upper" && upper) ||
                (name == "xdigit" && (digit || (value >= 'a' && value <= 'f') ||
                                      (value >= 'A' && value <= 'F')));
            if (selected) {
              allowed[value] = true;
            }
          }
          cursor = end + 2;
          continue;
        }
        const bool escaped = pattern[cursor] == '\\';
        if (escaped && ++cursor == pattern.size()) {
          break;
        }
        tokens.emplace_back(static_cast<unsigned char>(pattern[cursor++]),
                            escaped);
      }
      if (cursor == pattern.size() ||
          (tokens.empty() && std::none_of(allowed.begin(), allowed.end(),
                                          [](bool value) { return value; }))) {
        return absl::InvalidArgumentError("Unclosed or empty glob class");
      }
      for (size_t token = 0; token < tokens.size();) {
        unsigned first = tokens[token].first, last = first;
        if (token + 2 < tokens.size() && tokens[token + 1].first == '-' &&
            !tokens[token + 1].second) {
          last = tokens[token + 2].first;
          token += 3;
          if (last < first) {
            return absl::InvalidArgumentError("Reversed glob range");
          }
        } else {
          ++token;
        }
        for (unsigned value = first; value <= last; ++value) {
          allowed[value] = true;
        }
      }
      if (negate) {
        for (auto& value : allowed) {
          value = !value;
        }
      }
      allowed[static_cast<unsigned char>('/')] = false;
      constexpr std::string_view hex = "0123456789abcdef";
      auto escape = [&](unsigned value) {
        regex += "\\x";
        regex += hex[value >> 4U];
        regex += hex[value & 15U];
      };
      if (std::none_of(allowed.begin(), allowed.end(),
                       [](bool value) { return value; })) {
        regex += "[^\\x00-\\xff]";
      } else {
        regex += '[';
        for (unsigned value = 0; value < allowed.size(); ++value) {
          if (!allowed[value]) {
            continue;
          }
          const unsigned first = value;
          while (value + 1 < allowed.size() && allowed[value + 1]) {
            ++value;
          }
          escape(first);
          if (value > first) {
            regex += '-';
            escape(value);
          }
        }
        regex += ']';
      }
      i = cursor;
    } else if (c == '\\') {
      if (++i == pattern.size()) {
        return absl::InvalidArgumentError("Trailing glob escape");
      }
      regex += Quote(pattern.substr(i, 1));
    } else {
      regex += Quote(pattern.substr(i, 1));
    }
  }
  regex += ")\\z";
  ABSL_ASSIGN_OR_RETURN(
      auto query,
      Query::Compile(std::move(regex), {.kind = PatternKind::kRegex,
                                        .case_mode = CaseMode::kSensitive,
                                        .encoding = Encoding::kBytes,
                                        .whole_word = false}));
  return Glob(std::move(query));
}

bool Glob::Matches(io::Bytes path) const {
  auto found = query_.Find(path);
  return found.ok() && found->has_value();
}

std::optional<std::uint64_t> SubsequenceScore(io::Bytes text, io::Bytes pattern,
                                              bool ascii_fold) {
  size_t position = 0;
  std::uint64_t score = 0;
  for (char byte : pattern) {
    const auto c = static_cast<unsigned char>(byte);
    const size_t begin = position;
    while (position < text.size() &&
           (ascii_fold
                ? Fold(static_cast<unsigned char>(text[position])) != Fold(c)
                : static_cast<unsigned char>(text[position]) != c)) {
      ++position;
    }
    if (position == text.size()) {
      return std::nullopt;
    }
    const auto gap = static_cast<std::uint64_t>(position - begin);
    if (gap > std::numeric_limits<std::uint64_t>::max() - score) {
      return std::nullopt;
    }
    score += gap;
    ++position;
  }
  return score;
}
}  // namespace a11::search
