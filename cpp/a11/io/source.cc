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

#include "a11/io/source.h"

#include <algorithm>
#include <cstring>
#include <vector>

#include <absl/status/status_macros.h>
#include <absl/time/clock.h>

#include "a11/exception_guard.h"
#include "a11/io/internal/record_reader.h"
#include "thread/fiber.h"

namespace a11::io {
absl::Status Control::Check() const {
  if (thread::Cancelled()) {
    return absl::CancelledError("Operation cancelled");
  }
  auto earliest = absl::InfiniteFuture();
  const Control* current = this;
  unsigned depth = 0;
  while (current != nullptr) {
    if (++depth > 64) {
      return absl::InvalidArgumentError("Cyclic or excessive Control parents");
    }
    if (current->cancel != nullptr && current->cancel->HasBeenNotified()) {
      return absl::CancelledError("Operation cancelled");
    }
    earliest = std::min(earliest, current->deadline);
    current = current->parent;
  }
  if (earliest != absl::InfiniteFuture() && absl::Now() >= earliest) {
    return absl::DeadlineExceededError("Operation deadline expired");
  }
  return absl::OkStatus();
}

absl::StatusOr<size_t> MemorySource::ReadAt(Offset offset,
                                            MutableBytes destination) const {
  if (offset >= bytes_.size()) {
    return 0;
  }
  const size_t n =
      std::min(destination.size(), bytes_.size() - static_cast<size_t>(offset));
  if (n != 0) {
    std::memcpy(destination.data(), bytes_.data() + offset, n);
  }
  return n;
}

absl::StatusOr<size_t> MemorySource::Read(MutableBytes destination) {
  ABSL_ASSIGN_OR_RETURN(size_t n, ReadAt(position_, destination));
  position_ += n;
  return n;
}

absl::StatusOr<size_t> SegmentSource::ReadAt(Offset offset,
                                             MutableBytes destination) const {
  if (offset >= view_.size()) {
    return 0;
  }
  size_t copied = 0;
  Cursor cursor(view_);
  ABSL_RETURN_IF_ERROR(cursor.Seek(offset));
  while (!destination.empty() && cursor.position() < view_.size()) {
    const Bytes part = cursor.Peek();
    const size_t n = std::min(destination.size(), part.size());
    std::memcpy(destination.data(), part.data(), n);
    destination = destination.subspan(n);
    ABSL_RETURN_IF_ERROR(cursor.Advance(n));
    copied += n;
  }
  return copied;
}

absl::StatusOr<size_t> SegmentSource::Read(MutableBytes destination) {
  ABSL_ASSIGN_OR_RETURN(size_t n, ReadAt(position_, destination));
  position_ += n;
  return n;
}

absl::StatusOr<size_t> RangeSource::Read(MutableBytes destination) {
  destination = destination.first(
      static_cast<size_t>(std::min<Offset>(destination.size(), remaining_)));
  if (destination.empty()) {
    return 0;
  }
  if (destination.size() > std::numeric_limits<Offset>::max() - position_) {
    return absl::OutOfRangeError("Range offset overflow");
  }
  ABSL_ASSIGN_OR_RETURN(size_t n, source_.ReadAt(position_, destination));
  if (n > destination.size()) {
    return absl::DataLossError("Provider overread");
  }
  position_ += n;
  remaining_ -= n;
  return n;
}

absl::Status WriteAll(Sink& sink, Bytes bytes, const Control& control) {
  while (!bytes.empty()) {
    ABSL_RETURN_IF_ERROR(control.Check());
    ABSL_ASSIGN_OR_RETURN(size_t n, sink.Write(bytes));
    if (n == 0 || n > bytes.size()) {
      return absl::DataLossError("Sink reported invalid write progress");
    }
    bytes.remove_prefix(n);
  }
  return absl::OkStatus();
}

TransferResult Transfer(Source& source, Sink& sink,
                        const TransferOptions& options,
                        std::function<absl::Status(Bytes)> observe) {
  TransferResult result;
  if (options.buffer_bytes == 0 || options.buffer_bytes > 16 * 1024 * 1024) {
    result.status = absl::InvalidArgumentError("Buffer size must be 1..16 MiB");
    return result;
  }
  auto observer =
      exception_guard::WrapNoexcept(std::move(observe), "transfer observer");
  std::vector<char> buffer(options.buffer_bytes);
  while (result.bytes_read < options.max_bytes) {
    result.status = options.control.Check();
    if (!result.status.ok()) {
      break;
    }
    const size_t request = static_cast<size_t>(
        std::min<Offset>(buffer.size(), options.max_bytes - result.bytes_read));
    auto read = source.Read(MutableBytes(buffer.data(), request));
    if (!read.ok()) {
      result.status = read.status();
      break;
    }
    if (*read > request) {
      result.status = absl::DataLossError("Provider overread");
      break;
    }
    if (*read == 0) {
      result.eof = true;
      break;
    }
    result.bytes_read += *read;
    Bytes bytes(buffer.data(), *read);
    if (observer) {
      result.status = observer(bytes);
      if (!result.status.ok()) {
        break;
      }
    }
    while (!bytes.empty()) {
      result.status = options.control.Check();
      if (!result.status.ok()) {
        break;
      }
      auto written = sink.Write(bytes);
      if (!written.ok()) {
        result.status = written.status();
        break;
      }
      if (*written == 0 || *written > bytes.size()) {
        result.status =
            absl::DataLossError("Sink reported invalid write progress");
        break;
      }
      result.bytes_written += *written;
      bytes.remove_prefix(*written);
    }
    if (!result.status.ok()) {
      break;
    }
  }
  return result;
}

RecordResult ForEachRecord(
    Source& source, std::function<absl::StatusOr<bool>(const Record&)> visit,
    const RecordOptions& options) {
  internal::RecordScratch scratch;
  return internal::ReadRecords(source, std::move(visit), options, scratch);
}

namespace internal {
RecordResult ReadRecords(
    Source& source, std::function<absl::StatusOr<bool>(const Record&)> visit,
    const RecordOptions& options, RecordScratch& scratch, bool count_records) {
  RecordResult result;
  if (!visit || options.input.buffer_bytes == 0 ||
      options.input.buffer_bytes > 16 * 1024 * 1024) {
    result.status = absl::InvalidArgumentError("Invalid record reader options");
    return result;
  }
  auto visitor =
      exception_guard::WrapNoexcept(std::move(visit), "record visitor");
  auto buffer = scratch.input.Prepare(options.input.buffer_bytes);
  auto& pending = scratch.pending;
  pending.clear();
  Offset offset = 0;
  auto emit = [&](Bytes bytes, bool terminated) {
    result.status = options.input.control.Check();
    if (!result.status.ok()) {
      return false;
    }
    auto next = visitor({bytes, offset, result.records + 1, terminated});
    result.records += 1 + (options.batch_records && count_records
                               ? CountByte(bytes, options.delimiter)
                               : 0);
    offset += bytes.size() + (terminated ? 1U : 0U);
    if (!next.ok()) {
      result.status = next.status();
      return false;
    }
    return *next;
  };
  while (result.bytes_read < options.input.max_bytes) {
    result.status = options.input.control.Check();
    if (!result.status.ok()) {
      return result;
    }
    const size_t request = static_cast<size_t>(std::min<Offset>(
        buffer.size(), options.input.max_bytes - result.bytes_read));
    auto read = source.Read(MutableBytes(buffer.data(), request));
    if (!read.ok()) {
      result.status = read.status();
      return result;
    }
    if (*read > request) {
      result.status = absl::DataLossError("Provider overread");
      return result;
    }
    if (*read == 0) {
      result.eof = true;
      if (!pending.empty()) {
        emit(pending, false);
      }
      return result;
    }
    result.bytes_read += *read;
    Bytes bytes(buffer.data(), *read);
    while (!bytes.empty()) {
      const size_t found = options.batch_records && pending.empty()
                               ? bytes.rfind(options.delimiter)
                               : bytes.find(options.delimiter);
      const size_t n = found == Bytes::npos ? bytes.size() : found;
      if (n > options.max_record_bytes ||
          pending.size() > options.max_record_bytes - n) {
        result.status =
            absl::ResourceExhaustedError("Record exceeds memory limit");
        return result;
      }
      if (found == Bytes::npos) {
        pending.append(bytes);
        break;
      }
      Bytes record = bytes.substr(0, n);
      if (!pending.empty()) {
        pending.append(record);
        record = pending;
      }
      if (!emit(record, true)) {
        return result;
      }
      pending.clear();
      bytes.remove_prefix(n + 1);
    }
  }
  result.byte_budget_exhausted = true;
  result.status =
      absl::ResourceExhaustedError("Record input byte budget exhausted");
  return result;
}
}  // namespace internal
}  // namespace a11::io
