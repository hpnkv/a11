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

#include "a11/search/scan.h"

#include <algorithm>
#include <limits>
#include <string>
#include <vector>

#include <absl/status/status_macros.h>
#include <absl/strings/match.h>

#include "a11/exception_guard.h"
#include "a11/search/internal/scan.h"
#include "a11/utf8.h"

namespace a11::search {
namespace {
class Scanner {
 public:
  Scanner(const Query& query, Visitor visitor, const ScanOptions& options,
          std::string_view identity)
      : query_(query),
        visit_(exception_guard::WrapNoexcept(std::move(visitor),
                                             "search visitor")),
        context_(exception_guard::WrapNoexcept(
            options.mode == ResultMode::kMatches ? options.context.visit
                                                 : ContextVisitor{},
            "search line context")),
        options_(options),
        identity_(identity) {}

  ScanResult result;

  [[nodiscard]] bool NeedsPosition() const {
    return context_ || (visit_ && (options_.mode == ResultMode::kMatches ||
                                   options_.mode == ResultMode::kSources));
  }

  [[nodiscard]] bool Batch() const {
    const auto literal = query_.prefilter_literal() ? query_.prefilter_literal()
                                                    : query_.index_literal();
    const bool record_filter =
        query_.has_prefilter() || (literal && !literal->empty() &&
                                   literal->find('\n') == io::Bytes::npos);
    return !context_ && record_filter && options_.context_bytes == 0 &&
           !options_.multiline &&
           options_.max_record_bytes >= options_.buffer_bytes;
  }

  bool Ready() {
    if (options_.context_bytes > 1024 * 1024 ||
        options_.max_record_bytes >
            static_cast<size_t>(std::numeric_limits<int>::max()) ||
        options_.buffer_bytes == 0 ||
        options_.buffer_bytes > 16 * 1024 * 1024) {
      Fail(absl::InvalidArgumentError("Invalid scan memory limits"));
      return false;
    }
    if (options_.context.before > 10000 || options_.context.after > 10000 ||
        options_.context.max_retained_bytes > 1024ULL * 1024 * 1024 ||
        (context_ && options_.multiline) ||
        (options_.mode == ResultMode::kMatches && !context_ &&
         (options_.context.before != 0 || options_.context.after != 0))) {
      Fail(absl::InvalidArgumentError("Invalid line context configuration"));
      return false;
    }
    result.status = options_.control.Check();
    if (!result.status.ok()) {
      result.stop = StopReason::kError;
      return false;
    }
    if (options_.max_matches == 0) {
      result.stop = StopReason::kResultLimit;
      return false;
    }
    return true;
  }

  void Fail(absl::Status status) {
    result.status = std::move(status);
    result.stop = StopReason::kError;
  }

  absl::StatusOr<bool> Record(const io::Record& record) {
    if (context_) {
      return ContextRecord(record);
    }
    if (!Batch() || !query_.has_prefilter()) {
      return MatchRecord(record);
    }
    if (options_.binary == BinaryMode::kStop &&
        absl::StrContains(record.bytes, '\0')) {
      result.stop = StopReason::kBinary;
      return false;
    }
    size_t at = 0;
    io::Offset line = record.number;
    unsigned consecutive = 0;
    bool direct = false;
    while (at < record.bytes.size()) {
      size_t begin = at;
      if (!direct) {
        const auto candidate = query_.FindCandidate(record.bytes, at);
        if (!candidate) {
          break;
        }
        const auto position = static_cast<size_t>(candidate->offset);
        const auto previous = position == 0
                                  ? io::Bytes::npos
                                  : record.bytes.rfind('\n', position - 1);
        begin = previous == io::Bytes::npos ? 0 : previous + 1;
        if (NeedsPosition()) {
          line += io::CountByte(record.bytes.substr(at, begin - at), '\n');
        }
        consecutive = begin == at ? consecutive + 1 : 0;
        // Dense candidate records switch to one exact pass over the remainder.
        direct = consecutive >= 8;
      }
      const size_t delimiter = record.bytes.find('\n', begin);
      const size_t end =
          delimiter == io::Bytes::npos ? record.bytes.size() : delimiter;
      ABSL_ASSIGN_OR_RETURN(
          bool next,
          MatchRecord({record.bytes.substr(begin, end - begin),
                       record.offset + begin, line,
                       delimiter != io::Bytes::npos || record.terminated}));
      if (!next) {
        return false;
      }
      at = end + (delimiter != io::Bytes::npos ? 1U : 0U);
      ++line;
    }
    result.bytes_processed =
        record.offset + record.bytes.size() + (record.terminated ? 1U : 0U);
    return true;
  }

  absl::StatusOr<bool> MatchRecord(const io::Record& record) {
    if (record.bytes.size() > options_.max_record_bytes &&
        !(Streamable() && options_.context_bytes == 0)) {
      return absl::ResourceExhaustedError("Record exceeds search memory limit");
    }
    if (options_.binary == BinaryMode::kStop &&
        absl::StrContains(record.bytes, '\0')) {
      result.stop = StopReason::kBinary;
      return false;
    }
    size_t start = 0, counted = 0;
    io::Offset line = record.number, line_start = record.offset;
    const bool batch = Batch();
    const bool detailed = options_.mode == ResultMode::kMatches;
    while (start <= record.bytes.size()) {
      if ((result.matches & 255U) == 0) {
        ABSL_RETURN_IF_ERROR(options_.control.Check());
      }
      ABSL_ASSIGN_OR_RETURN(
          auto found,
          query_.Find(record.bytes, start, detailed && options_.captures));
      if (!found) {
        break;
      }
      ++result.matches;
      if (context_ && !record_matched_) {
        ABSL_ASSIGN_OR_RETURN(bool next, ObserveMatch(record));
        if (!next) {
          return false;
        }
      }
      const auto begin = static_cast<size_t>(found->range.offset);
      const size_t end = begin + static_cast<size_t>(found->range.length);
      result.bytes_processed = record.offset + end;
      if (visit_ && (detailed || options_.mode == ResultMode::kSources)) {
        if (batch) {
          const auto prefix = record.bytes.substr(counted, begin - counted);
          if (options_.line_numbers) {
            line += io::CountByte(prefix, '\n');
          }
          const auto last = prefix.rfind('\n');
          if (last != io::Bytes::npos) {
            line_start = record.offset + counted + last + 1;
          }
          counted = begin;
        }
        Event event{identity_,
                    std::move(*found),
                    options_.line_numbers ? std::optional<io::Offset>(line)
                                          : std::nullopt,
                    line_start,
                    {},
                    0};
        event.match.range.offset += record.offset;
        for (auto& capture : event.match.captures) {
          if (capture) {
            capture->offset += record.offset;
          }
        }
        if (options_.context_bytes != 0) {
          const size_t left = options_.context_bytes / 2;
          const size_t snippet_start = begin > left ? begin - left : 0;
          event.context =
              record.bytes.substr(snippet_start, options_.context_bytes);
          event.context_offset = record.offset + snippet_start;
        }
        ABSL_ASSIGN_OR_RETURN(bool next, visit_(event));
        ++result.emitted;
        if (!next) {
          result.stop = StopReason::kVisitor;
          return false;
        }
      }
      if (options_.mode == ResultMode::kExists ||
          options_.mode == ResultMode::kSources ||
          result.matches >= options_.max_matches) {
        result.stop = StopReason::kResultLimit;
        return false;
      }
      if (end > begin) {
        start = end;
      } else {
        if (end == record.bytes.size()) {
          break;
        }
        start = end + 1;
        if (query_.encoding() == Encoding::kUtf8) {
          while (start < record.bytes.size() &&
                 utf8::IsContinuation(record.bytes[start])) {
            ++start;
          }
        }
      }
    }
    result.bytes_processed =
        record.offset + record.bytes.size() + (record.terminated ? 1U : 0U);
    return true;
  }

  [[nodiscard]] bool Streamable() const {
    const auto* literal = query_.stream_literal();
    return !context_ && literal != nullptr && !literal->pattern().empty() &&
           !absl::StrContains(literal->pattern(), '\n') &&
           options_.context_bytes == 0 && !options_.captures &&
           !options_.multiline;
  }

  ScanResult Stream(io::Source& source, internal::ScanScratch& scratch) {
    const auto& literal = *query_.stream_literal();
    Literal::State state;
    auto buffer = scratch.records.input.Prepare(options_.buffer_bytes);
    auto& tail = scratch.tail;
    tail.clear();
    const bool need_position = NeedsPosition();
    io::Offset base = 0, line = 1, line_start = 0, previous_end = 0;
    bool use_kmp = literal.pattern().size() > 4096;
    size_t counted = 0;
    io::Bytes chunk;
    auto emit = [&](Range range) -> absl::StatusOr<bool> {
      if (range.offset < previous_end) {
        return true;
      }
      const size_t local =
          range.offset > base ? static_cast<size_t>(range.offset - base) : 0;
      if (need_position) {
        const auto prefix = chunk.substr(counted, local - counted);
        if (options_.line_numbers) {
          line += io::CountByte(prefix, '\n');
        }
        const auto newline = prefix.rfind('\n');
        if (newline != io::Bytes::npos) {
          line_start = base + counted + newline + 1;
        }
      }
      counted = local;
      previous_end = range.offset + range.length;
      ++result.matches;
      result.bytes_processed = previous_end;
      if (visit_ && (options_.mode == ResultMode::kMatches ||
                     options_.mode == ResultMode::kSources)) {
        Event event{identity_,
                    {range, {}},
                    options_.line_numbers ? std::optional<io::Offset>(line)
                                          : std::nullopt,
                    line_start,
                    {},
                    0};
        ABSL_ASSIGN_OR_RETURN(bool next, visit_(event));
        ++result.emitted;
        if (!next) {
          result.stop = StopReason::kVisitor;
          return false;
        }
      }
      if (options_.mode == ResultMode::kExists ||
          options_.mode == ResultMode::kSources ||
          result.matches >= options_.max_matches) {
        result.stop = StopReason::kResultLimit;
        return false;
      }
      return true;
    };
    while (true) {
      auto status = options_.control.Check();
      if (!status.ok()) {
        Fail(status);
        break;
      }
      const auto budget = options_.max_bytes - result.bytes_read;
      if (budget == 0) {
        result.stop = StopReason::kByteBudget;
        break;
      }
      const size_t want =
          static_cast<size_t>(std::min<io::Offset>(budget, buffer.size()));
      auto read = source.Read({buffer.data(), want});
      if (!read.ok()) {
        Fail(read.status());
        break;
      }
      if (*read > want) {
        Fail(absl::DataLossError("Provider overread"));
        break;
      }
      result.bytes_read += *read;
      if (*read == 0) {
        break;
      }
      chunk = {buffer.data(), *read};
      counted = 0;
      if (options_.binary == BinaryMode::kStop &&
          absl::StrContains(chunk, '\0')) {
        result.stop = StopReason::kBinary;
        break;
      }
      bool next = true;
      if (!use_kmp && literal.pattern().size() > 256 &&
          chunk.size() < literal.pattern().size()) {
        // Short producers use prefix state instead of repeatedly moving a tail.
        state.offset = base - tail.size();
        const auto seeded = literal.Feed(
            state, tail, [](Range) -> absl::StatusOr<bool> { return true; });
        if (!seeded.ok()) {
          Fail(seeded.status());
          break;
        }
        use_kmp = true;
      }
      if (use_kmp) {
        auto fed = literal.Feed(state, chunk, emit);
        if (!fed.ok()) {
          Fail(fed.status());
          break;
        }
        next = *fed;
      } else {
        if (!tail.empty()) {
          // Literals need length-1 bytes on each side of a read boundary.
          auto& bridge = scratch.bridge;
          bridge.assign(tail);
          bridge.append(chunk.substr(0, literal.pattern().size() - 1));
          size_t start =
              previous_end > base - tail.size()
                  ? static_cast<size_t>(previous_end - (base - tail.size()))
                  : 0;
          auto found = literal.Find(bridge, start);
          if (found && found->offset < tail.size() &&
              found->offset + found->length > tail.size()) {
            found->offset += base - tail.size();
            auto accepted = emit(*found);
            if (!accepted.ok()) {
              Fail(accepted.status());
              break;
            }
            next = *accepted;
          }
        }
        size_t start =
            previous_end > base ? static_cast<size_t>(previous_end - base) : 0;
        while (next && start < chunk.size()) {
          const auto found = literal.Find(chunk, start);
          if (!found) {
            break;
          }
          const Range range{base + found->offset, found->length};
          auto accepted = emit(range);
          if (!accepted.ok()) {
            Fail(accepted.status());
            next = false;
            break;
          }
          next = *accepted;
          start = static_cast<size_t>(found->offset + found->length);
        }
        if (literal.pattern().size() > 1) {
          const size_t keep = literal.pattern().size() - 1;
          if (chunk.size() >= keep) {
            tail = std::string(chunk.substr(chunk.size() - keep));
          } else {
            tail.append(chunk);
            if (tail.size() > keep) {
              tail.erase(0, tail.size() - keep);
            }
          }
        }
      }
      if (!next) {
        break;
      }
      if (need_position) {
        if (options_.line_numbers) {
          line += io::CountByte(chunk.substr(counted), '\n');
        }
        const auto newline = chunk.rfind('\n');
        if (newline != io::Bytes::npos) {
          line_start = base + newline + 1;
        }
      }
      base += chunk.size();
      result.bytes_processed = base;
    }
    return result;
  }

  absl::StatusOr<bool> EmitLine(const io::Record& record, bool matched) {
    if (last_line_ && record.number <= *last_line_) {
      return true;
    }
    const bool group = !last_line_ || record.number - *last_line_ > 1;
    auto next = context_({identity_, record, matched, group});
    if (!next.ok()) {
      return next.status();
    }
    last_line_ = record.number;
    ++result.context_lines_emitted;
    if (!*next) {
      result.stop = StopReason::kVisitor;
    }
    return *next;
  }

  absl::StatusOr<bool> ObserveMatch(const io::Record& record) {
    record_matched_ = true;
    for (size_t index = 0; index < before_count_; ++index) {
      const StoredLine& previous =
          before_[(before_head_ + index) % before_.size()];
      ABSL_ASSIGN_OR_RETURN(
          bool next, EmitLine({previous.bytes, previous.offset, previous.number,
                               previous.terminated},
                              false));
      if (!next) {
        return false;
      }
    }
    before_head_ = 0;
    before_count_ = 0;
    retained_ = 0;
    after_ = options_.context.after;
    return EmitLine(record, true);
  }

  absl::StatusOr<bool> ContextRecord(const io::Record& record) {
    record_matched_ = false;
    ABSL_ASSIGN_OR_RETURN(bool next, MatchRecord(record));
    if (!next || record_matched_) {
      return next;
    }
    if (after_ != 0) {
      --after_;
      ABSL_ASSIGN_OR_RETURN(next, EmitLine(record, false));
      if (!next) {
        return false;
      }
    }
    if (options_.context.before != 0) {
      if (before_count_ == options_.context.before) {
        retained_ -= before_[before_head_].bytes.size();
        before_head_ = (before_head_ + 1) % before_.size();
        --before_count_;
      }
      if (retained_ > options_.context.max_retained_bytes ||
          record.bytes.size() >
              options_.context.max_retained_bytes - retained_) {
        return absl::ResourceExhaustedError(
            "Before-context memory limit exceeded");
      }
      retained_ += record.bytes.size();
      if (before_.size() < options_.context.before) {
        const size_t slot = before_head_ + before_count_;
        if (slot < before_.size()) {
          StoredLine& entry = before_[slot];
          entry.bytes.assign(record.bytes.data(), record.bytes.size());
          entry.offset = record.offset;
          entry.number = record.number;
          entry.terminated = record.terminated;
        } else {
          before_.push_back({std::string(record.bytes), record.offset,
                             record.number, record.terminated});
        }
      } else {
        const size_t slot = (before_head_ + before_count_) % before_.size();
        StoredLine& entry = before_[slot];
        entry.bytes.assign(record.bytes.data(), record.bytes.size());
        entry.offset = record.offset;
        entry.number = record.number;
        entry.terminated = record.terminated;
      }
      ++before_count_;
    }
    return true;
  }

 private:
  const Query& query_;
  absl::AnyInvocable<absl::StatusOr<bool>(const Event&) const noexcept> visit_;
  absl::AnyInvocable<absl::StatusOr<bool>(const ContextLine&) const noexcept>
      context_;

  struct StoredLine {
    std::string bytes;
    io::Offset offset;
    io::Offset number;
    bool terminated;
  };

  std::vector<StoredLine> before_;
  size_t before_head_ = 0;
  size_t before_count_ = 0;
  std::optional<io::Offset> last_line_;
  size_t after_ = 0;
  size_t retained_ = 0;
  bool record_matched_ = false;
  const ScanOptions& options_;
  std::string_view identity_;
};
}  // namespace

ScanResult Scan(io::Bytes bytes, const Query& query, Visitor visit,
                const ScanOptions& options, std::string_view identity) {
  Scanner scanner(query, std::move(visit), options, identity);
  if (!scanner.Ready()) {
    return scanner.result;
  }
  if (options.multiline) {
    if (bytes.size() > options.max_bytes) {
      scanner.result.stop = StopReason::kByteBudget;
      return scanner.result;
    }
    auto next = scanner.Record({bytes, 0, 1, false});
    scanner.result.bytes_read = bytes.size();
    if (!next.ok()) {
      scanner.Fail(next.status());
    }
    return scanner.result;
  }
  io::Offset offset = 0, number = 1;
  while (!bytes.empty()) {
    size_t delimiter = bytes.find('\n');
    if (scanner.Batch()) {
      const auto prefix = bytes.substr(0, options.buffer_bytes);
      const size_t last = prefix.rfind('\n');
      if (last != io::Bytes::npos) {
        delimiter = last;
      }
    }
    const size_t n = delimiter == io::Bytes::npos ? bytes.size() : delimiter;
    const size_t extent = n + (delimiter != io::Bytes::npos ? 1U : 0U);
    if (extent > options.max_bytes - offset) {
      scanner.result.stop = StopReason::kByteBudget;
      break;
    }
    scanner.result.bytes_read += extent;
    auto next = scanner.Record(
        {bytes.substr(0, n), offset, number, delimiter != io::Bytes::npos});
    if (!next.ok()) {
      scanner.Fail(next.status());
      break;
    }
    if (!*next) {
      break;
    }
    offset += extent;
    if (scanner.NeedsPosition()) {
      number +=
          1 + (scanner.Batch() ? io::CountByte(bytes.substr(0, n), '\n') : 0);
    }
    bytes.remove_prefix(extent);
  }
  return scanner.result;
}

ScanResult Scan(io::Source& source, const Query& query, Visitor visit,
                const ScanOptions& options, std::string_view identity) {
  internal::ScanScratch scratch;
  return internal::ScanWithScratch(source, query, std::move(visit), options,
                                   identity, scratch);
}

namespace internal {
ScanResult ScanWithScratch(io::Source& source, const Query& query,
                           Visitor visit, const ScanOptions& options,
                           std::string_view identity, ScanScratch& scratch) {
  Scanner scanner(query, std::move(visit), options, identity);
  if (!scanner.Ready()) {
    return scanner.result;
  }
  if (scanner.Streamable()) {
    return scanner.Stream(source, scratch);
  }
  if (options.multiline) {
    auto& bytes = scratch.materialized;
    bytes.clear();
    auto buffer = scratch.records.input.Prepare(options.buffer_bytes);
    while (true) {
      auto status = options.control.Check();
      if (!status.ok()) {
        scanner.Fail(status);
        return scanner.result;
      }
      const size_t remaining = options.max_record_bytes - bytes.size();
      const io::Offset budget = options.max_bytes - scanner.result.bytes_read;
      if (budget == 0) {
        scanner.result.stop = StopReason::kByteBudget;
        return scanner.result;
      }
      // One extra byte distinguishes a full permitted input from overflow.
      const size_t request = static_cast<size_t>(
          std::min<io::Offset>(std::min(buffer.size(), remaining + 1), budget));
      auto n = source.Read(io::MutableBytes(buffer.data(), request));
      if (!n.ok()) {
        scanner.Fail(n.status());
        return scanner.result;
      }
      if (*n > request) {
        scanner.Fail(absl::DataLossError("Provider overread"));
        return scanner.result;
      }
      scanner.result.bytes_read += *n;
      if (*n == 0) {
        break;
      }
      if (*n > remaining) {
        scanner.Fail(absl::ResourceExhaustedError(
            "Multiline input exceeds memory limit"));
        return scanner.result;
      }
      bytes.append(buffer.data(), *n);
    }
    auto next = scanner.Record({bytes, 0, 1, false});
    if (!next.ok()) {
      scanner.Fail(next.status());
    }
    return scanner.result;
  }
  io::RecordOptions records;
  records.input.control = options.control;
  records.input.buffer_bytes = options.buffer_bytes;
  records.input.max_bytes = options.max_bytes;
  records.max_record_bytes = options.max_record_bytes;
  records.batch_records = scanner.Batch();
  auto result = io::internal::ReadRecords(
      source, [&](const io::Record& record) { return scanner.Record(record); },
      records, scratch.records, scanner.NeedsPosition());
  scanner.result.bytes_read = result.bytes_read;
  if (!result.status.ok()) {
    if (result.byte_budget_exhausted) {
      scanner.result.stop = StopReason::kByteBudget;
    } else {
      scanner.Fail(result.status);
    }
  }
  return scanner.result;
}

}  // namespace internal

ScanResult Scan(const io::SegmentedView& bytes, const Query& query,
                Visitor visit, const ScanOptions& options,
                std::string_view identity) {
  io::SegmentSource source(bytes);
  return Scan(source, query, std::move(visit), options, identity);
}
}  // namespace a11::search
