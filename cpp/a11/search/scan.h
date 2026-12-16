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
 * @brief Search buffers, segments and incremental sources with structured
 * results.
 *
 * Callbacks run inline and borrow event/context views until return. Count and
 * existence modes avoid result construction. Ordinary regex scanning retains
 * complete records; multiline mode explicitly bounds complete materialization.
 * A single sensitive literal streams across arbitrary read boundaries and long
 * records. StopReason distinguishes successful limits from full completion.
 */

#ifndef A11_SEARCH_SCAN_H_
#define A11_SEARCH_SCAN_H_

#include <functional>
#include <limits>
#include <optional>
#include <string_view>

#include "a11/io/source.h"
#include "a11/search/query.h"

namespace a11::search {

/// Matches emits details; count only counts; exists stops at the first match;
/// sources emits at most one matching-source event. Limits can stop any mode.
enum class ResultMode { kMatches, kCount, kExists, kSources };
/// Stop treats NUL as binary and preserves already emitted provisional hits.
/// Search accepts arbitrary bytes; Query encoding still governs regex matching.
enum class BinaryMode { kSearch, kStop };
/// Complete means exhausted input. ResultLimit, Visitor, ByteBudget and Binary
/// can accompany status OK while leaving input unsearched. Work/MemoryBudget
/// identify indexing quotas; ordinary scan failures report Error plus status.
enum class StopReason {
  kComplete,
  kResultLimit,
  kVisitor,
  kByteBudget,
  kBinary,
  kError,
  kWorkBudget,
  kMemoryBudget
};

/// Borrowed whole-line delivery. Match offsets remain on the ordinary Event
/// callback. Context rows are deduplicated across overlapping neighborhoods.
struct ContextLine {
  std::string_view source;
  io::Record record;
  bool matched = false;
  bool group_start = false;
};

using ContextVisitor = std::function<absl::StatusOr<bool>(const ContextLine&)>;

struct ContextOptions {
  size_t before = 0;
  size_t after = 0;
  /// Bounds payload bytes retained for before-context. Current-record storage,
  /// read buffers and metadata have separate bounds. No before lines are
  /// silently dropped to satisfy this quota; exhaustion returns an error.
  size_t max_retained_bytes = 16 * 1024 * 1024;
  /// Runs before the first match callback for a matching line. Views expire on
  /// return. False requests early termination. Count/exists modes omit it.
  ContextVisitor visit = {};
};

struct ScanOptions {
  io::Control control = {};
  ResultMode mode = ResultMode::kMatches;
  BinaryMode binary = BinaryMode::kStop;
  /// Counts exact match occurrences, including zero-length matches. Zero stops
  /// without reading. A reached limit can stop before requested after-context.
  io::Offset max_matches = std::numeric_limits<io::Offset>::max();
  io::Offset max_bytes = std::numeric_limits<io::Offset>::max();
  size_t buffer_bytes = 64 * 1024;
  /// Bound for retained records. Streaming sensitive literals retain no record.
  size_t max_record_bytes = 16 * 1024 * 1024;
  /// Maximum per-match snippet bytes, within the matching record (at most
  /// 1 MiB). Independent of whole-line before/after context below.
  size_t context_bytes = 0;
  bool line_numbers = true;  ///< One-based lines; offsets remain zero-based.
  bool captures = false;
  /// Entire input is one record and must fit max_record_bytes. Streaming regex
  /// across arbitrary chunks uses this explicit bounded materialization mode.
  bool multiline = false;
  ContextOptions context = {};
};

struct Event {
  /// Caller-supplied identity, borrowed through this callback.
  std::string_view source;
  Match match;
  std::optional<io::Offset> line;
  io::Offset record_offset = 0;
  /// Optional bounded snippet; borrows input only until visitor returns.
  io::Bytes context;
  io::Offset context_offset = 0;
};

using Visitor = std::function<absl::StatusOr<bool>(const Event&)>;

/// Counters survive early stops and errors. bytes_read includes read-ahead;
/// bytes_processed describes the examined logical prefix. Neither successful
/// callbacks nor status OK alone establish complete source coverage.
struct ScanResult {
  io::Offset bytes_read = 0;
  io::Offset bytes_processed = 0;
  io::Offset matches = 0;
  io::Offset emitted = 0;
  io::Offset context_lines_emitted = 0;
  StopReason stop = StopReason::kComplete;
  absl::Status status = {};

  bool complete() const { return stop == StopReason::kComplete && status.ok(); }
};

/// Synchronous record-oriented scan. Mutable sources yield provisional results.
/// False from visit is successful early termination; errors retain statistics.
/// Count/exists modes omit callbacks and capture/context construction. Sources
/// mode emits the first hit and stops that source. No scheduler is required.
/// Records exclude LF and retain CR; anchors see each record separately.
/// Empty input has no records, and trailing LF adds no synthetic empty record.
/// Zero-length matches advance past UTF-8 continuation bytes in UTF-8 mode or
/// one byte in byte mode, with at most one terminal empty match per record.
/// Source, query, identity and Control ancestors remain live through return.
ScanResult Scan(io::Source& source, const Query& query, Visitor visit = {},
                const ScanOptions& options = {},
                std::string_view identity = {});
/// Direct borrowed-memory path, with no I/O adapter or input copy.
ScanResult Scan(io::Bytes bytes, const Query& query, Visitor visit = {},
                const ScanOptions& options = {},
                std::string_view identity = {});
/// Segmented input uses bounded buffering and never coalesces the whole input.
ScanResult Scan(const io::SegmentedView& bytes, const Query& query,
                Visitor visit = {}, const ScanOptions& options = {},
                std::string_view identity = {});

}  // namespace a11::search
#endif  // A11_SEARCH_SCAN_H_
