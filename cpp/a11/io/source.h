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
 * @brief Compose sequential reads, positioned reads, sinks, and bounded pumps.
 *
 * Source, RandomAccess and Sink are independent capabilities. Implement only
 * those the provider supports, return Status for failures, and never throw.
 * Read/Write may complete short. Empty reads mean EOF only for a nonempty
 * request. Pumps retain bounded scratch storage and call observers inline for
 * backpressure. Control borrows its event and parent chain through the
 * complete operation.
 */

#ifndef A11_IO_SOURCE_H_
#define A11_IO_SOURCE_H_

#include <functional>
#include <limits>
#include <span>
#include <string>

#include <absl/base/nullability.h>
#include <absl/status/status.h>
#include <absl/status/statusor.h>
#include <absl/time/time.h>

#include "a11/io/buffer.h"
#include "thread/selectables.h"

namespace a11::io {

/// Borrowed cancellation event; may be notified from any thread. No ownership.
/// Check also observes the current Thread fiber's structured cancellation.
/// Control values and their parent chains remain immutable during an operation;
/// notify the event to request cancellation. Parent chains are bounded to 64.
struct Control {
  const thread::PermanentEvent* absl_nullable cancel = nullptr;
  absl::Time deadline = absl::InfiniteFuture();
  /// Optional borrowed parent. Every event and earliest deadline applies.
  const Control* absl_nullable parent = nullptr;
  /// Returns Cancelled, DeadlineExceeded, or InvalidArgument for an excessive
  /// parent chain. Does not wait or interrupt an operation already in the OS.
  absl::Status Check() const;
};

/// Implementations must not throw. Zero means EOF for a nonempty destination.
/// Incremental providers wait for data, EOF or failure. Calls are serialized by
/// the caller; a read can block its OS thread until the provider returns.
class Source {
 public:
  virtual ~Source() = default;
  /// Writes at most destination.size() bytes. The destination is borrowed only
  /// through return; successful short reads do not imply EOF. A failure may
  /// advance provider state, so retry and revision policy belong to the caller.
  virtual absl::StatusOr<size_t> Read(MutableBytes destination) = 0;
};

/// Independent capability: ReadAt does not alter a sequential position.
/// Concurrent calls require an implementation that explicitly permits them.
class RandomAccess {
 public:
  virtual ~RandomAccess() = default;
  /// Reads from an absolute byte offset, with Source::Read's short-read and
  /// borrowing rules. This capability supplies no snapshot guarantee.
  virtual absl::StatusOr<size_t> ReadAt(Offset offset,
                                        MutableBytes destination) const = 0;
};

/// Implementations must not throw. Short writes are supported; zero progress on
/// nonempty input is an error in WriteAll and Transfer.
class Sink {
 public:
  virtual ~Sink() = default;
  /// Consumes a prefix of bytes synchronously. A failure can follow externally
  /// visible output; generic callers cannot assume an idempotent retry.
  virtual absl::StatusOr<size_t> Write(Bytes bytes) = 0;
};

/// Borrows bytes; no allocation or scheduling. Sequential position is per
/// adapter. Concurrent ReadAt calls require immutable live backing bytes.
class MemorySource final : public Source, public RandomAccess {
 public:
  explicit MemorySource(Bytes bytes) : bytes_(bytes) {}

  absl::StatusOr<size_t> Read(MutableBytes destination) override;
  absl::StatusOr<size_t> ReadAt(Offset offset,
                                MutableBytes destination) const override;

 private:
  Bytes bytes_;
  Offset position_ = 0;
};

/// Borrows the segmented view at its current address and its backing bytes.
/// ReadAt locates once, then copies across segments without coalescing input.
class SegmentSource final : public Source, public RandomAccess {
 public:
  explicit SegmentSource(const SegmentedView& view) : view_(view) {}

  absl::StatusOr<size_t> Read(MutableBytes destination) override;
  absl::StatusOr<size_t> ReadAt(Offset offset,
                                MutableBytes destination) const override;

 private:
  const SegmentedView& view_;
  Offset position_ = 0;
};

/// Borrows a positioned source and reads only the specified logical range.
/// Reaching the range length or underlying EOF ends input. Construction does
/// not validate that the complete range is available in the underlying source.
class RangeSource final : public Source {
 public:
  RangeSource(const RandomAccess& source, Offset offset, Offset length)
      : source_(source), position_(offset), remaining_(length) {}

  absl::StatusOr<size_t> Read(MutableBytes destination) override;

 private:
  const RandomAccess& source_;
  Offset position_;
  Offset remaining_;
};

struct TransferOptions {
  Control control = {};
  /// Scratch bytes, in [1, 16 MiB]. Does not bound source/sink-owned storage.
  size_t buffer_bytes = 64 * 1024;
  /// Maximum admitted bytes. Reaching this bound does not probe for EOF.
  Offset max_bytes = std::numeric_limits<Offset>::max();
};

/// Progress remains available on failure. A byte bound does not imply EOF.
/// bytes_read can exceed bytes_written after observer or sink failure. eof is
/// true only after an actual EOF observation; status OK alone is insufficient.
struct TransferResult {
  Offset bytes_read = 0;
  Offset bytes_written = 0;
  bool eof = false;
  absl::Status status = {};
};

/// Completes short writes; cancellation is checked between writes.
absl::Status WriteAll(Sink& sink, Bytes bytes, const Control& control = {});
/// Bounded synchronous pump. Observer borrows each buffer before it is written.
/// Callbacks provide backpressure and are wrapped at adoption. Observation
/// happens before output: a successful hash/statistics observer can account
/// bytes that a later failed write does not publish. No implicit flush occurs.
TransferResult Transfer(Source& source, Sink& sink,
                        const TransferOptions& options = {},
                        std::function<absl::Status(Bytes)> observe = {});

struct Record {
  /// Borrowed contents excluding the delimiter; CR bytes remain unchanged.
  Bytes bytes;
  /// Zero-based source offset and one-based record number.
  Offset offset = 0;
  Offset number = 1;
  bool terminated = false;  ///< True if a delimiter follows these bytes.
};

struct RecordOptions {
  TransferOptions input = {};
  /// Logical bytes per delivered record or batch, excluding its final
  /// delimiter. ResourceExhausted rejects oversized deliveries without
  /// truncating them. Batches can contain interior delimiters.
  size_t max_record_bytes = 16 * 1024 * 1024;
  /// Groups complete records from one read. The callback receives interior
  /// delimiters; offset and number describe the group's first record.
  bool batch_records = false;
  char delimiter = '\n';
};

struct RecordResult {
  /// A byte limit ends input before EOF; an unfinished record is not emitted.
  bool byte_budget_exhausted = false;
  Offset bytes_read = 0;
  Offset records = 0;
  bool eof = false;
  absl::Status status = {};
};

/// Record bytes exclude delimiter and borrow storage until callback returns. A
/// trailing delimiter creates no synthetic empty record. False stops normally.
/// Retains at most one split record plus one read buffer; never truncates
/// records. Empty input emits nothing; adjacent delimiters emit empty records.
/// Read-ahead may consume bytes beyond the last callback. The source, callback
/// and Control ancestors are borrowed until return; concurrent/reentrant calls
/// on the same source require support from that provider.
RecordResult ForEachRecord(
    Source& source, std::function<absl::StatusOr<bool>(const Record&)> visit,
    const RecordOptions& options = {});

}  // namespace a11::io
#endif  // A11_IO_SOURCE_H_
