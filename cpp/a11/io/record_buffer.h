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
 * @brief Frame pushed byte chunks without rescanning or copying whole records.
 *
 * RecordBuffer borrows complete records from each input chunk and owns only a
 * record split across chunks. Feed and Flush invoke callbacks synchronously;
 * callback views expire on return. Delimiters are excluded. A trailing
 * delimiter produces no synthetic record at Flush. Calls serialize; no
 * scheduler is used.
 */
#ifndef A11_IO_RECORD_BUFFER_H_
#define A11_IO_RECORD_BUFFER_H_
#include <limits>
#include <string>
#include <string_view>

#include "a11/exception_guard.h"

namespace a11::io {
/// Single-writer pushed record framing. Failed calls require Reset before
/// reuse. A logical byte limit rejects oversized records before delivery.
/// Retained string capacity can exceed logical length; retained_capacity and
/// Reset(true) expose and release that allocation independently.
class RecordBuffer {
 public:
  explicit RecordBuffer(
      size_t max_record_bytes = std::numeric_limits<size_t>::max(),
      char delimiter = '\n')
      : limit_(max_record_bytes), delimiter_(delimiter) {}

  /// Emits each complete record through Status emit(string_view). The callable
  /// runs inline and is not retained. Only a split record is copied.
  template <class Emit>
  absl::Status Feed(std::string_view bytes, Emit&& emit) {
    if (failed_) {
      return absl::FailedPreconditionError("Reset failed record framing");
    }
    while (!bytes.empty()) {
      const auto end = bytes.find(delimiter_);
      const auto count = end == std::string_view::npos ? bytes.size() : end;
      if (count > limit_ || pending_.size() > limit_ - count) {
        failed_ = true;
        return absl::ResourceExhaustedError("Record exceeds memory limit");
      }
      if (end == std::string_view::npos) {
        pending_.append(bytes);
        return {};
      }
      auto record = bytes.substr(0, count);
      // Whole records borrow input; only a carried prefix requires assembly.
      if (!pending_.empty()) {
        pending_.append(record);
        record = pending_;
      }
      absl::Status delivered;
      auto boundary = exception_guard::Attempt(
          [&] { delivered = emit(record); }, "record buffer visitor");
      if (!boundary.ok() || !delivered.ok()) {
        failed_ = true;
        return boundary.ok() ? delivered : boundary;
      }
      pending_.clear();
      bytes.remove_prefix(count + 1);
    }
    return {};
  }

  /// Emits a nonempty final unterminated record. Does not manufacture an EOF
  /// policy for the producer. Flush may be followed by more Feed calls.
  template <class Emit>
  absl::Status Flush(Emit&& emit) {
    if (failed_) {
      return absl::FailedPreconditionError("Reset failed record framing");
    }
    if (pending_.empty()) {
      return {};
    }
    absl::Status delivered;
    auto boundary = exception_guard::Attempt(
        [&] { delivered = emit(std::string_view(pending_)); },
        "record buffer visitor");
    failed_ = !boundary.ok() || !delivered.ok();
    if (!failed_) {
      pending_.clear();
    }
    return boundary.ok() ? delivered : boundary;
  }

  /// Drops pending bytes; release_storage also releases allocation capacity.
  void Reset(bool release_storage = false) {
    if (release_storage) {
      std::string{}.swap(pending_);
    } else {
      pending_.clear();
    }
    failed_ = false;
  }

  size_t pending_bytes() const { return pending_.size(); }

  /// Retained string capacity, including its implementation's inline storage.
  size_t retained_capacity() const { return pending_.capacity(); }

 private:
  size_t limit_;
  char delimiter_;
  std::string pending_;
  bool failed_ = false;
};
}  // namespace a11::io
#endif  // A11_IO_RECORD_BUFFER_H_
