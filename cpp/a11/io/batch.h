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
 * @brief Execute bounded positioned file requests with structured completion.
 *
 * Linux attempts io_uring, Windows uses IOCP, and other configurations use
 * positioned I/O. Auto falls back when a native capability is unavailable. All
 * files, views and control ancestors remain alive through return, including
 * cancellation draining. A supplied BlockingPool parks a fiber on a Thread
 * event; kernel readiness wakes the pump directly. No detached operation
 * survives return.
 */

#ifndef A11_IO_BATCH_H_
#define A11_IO_BATCH_H_
#include <functional>
#include <span>
#include <variant>

#include "a11/concurrency/blocking_pool.h"
#include "a11/io/file.h"

namespace a11::io {
/// Mutable spans are positioned reads; immutable views are positioned writes.
/// Files, buffers and Control's event remain live until ExecuteFileBatch
/// returns.
/// Concurrent mutation of buffers or closing descriptors is forbidden.
struct FileRequest {
  const File* absl_nonnull file;
  Offset offset = 0;
  std::variant<MutableBytes, Bytes> data;
};

struct FileCompletion {
  /// Zero-based index in the original request span, independent of completion
  /// order. Exactly one callback is issued for each submitted request.
  size_t request = 0;
  size_t bytes = 0;
  absl::Status status = {};
};

using FileCompletionVisitor =
    std::function<absl::Status(const FileCompletion&)>;
/// Native reports Unimplemented when unavailable; auto permits runtime
/// capability fallback. Backend selection never changes short-I/O semantics.
enum class BatchBackend { kAuto, kPortable, kNative };

struct BatchOptions {
  Control control = {};
  size_t max_inflight = 64;  ///< Accepted-operation bound, in [1, 4096].
  BatchBackend backend = BatchBackend::kAuto;
  /// Borrowed execution resources, live through completion draining. Completion
  /// callbacks may execute on these workers, serialized within this batch.
  a11::BlockingPool* absl_nullable pool = nullptr;
};

struct BatchResult {
  size_t submitted = 0;
  size_t completed = 0;
  size_t failed = 0;
  Offset bytes = 0;
  std::string_view backend = "portable";
  /// Batch admission/control/callback status. Inspect failed and individual
  /// completions as well: request errors alone can leave this status OK.
  absl::Status status = {};
};

/// Structured native async batch, with portable inline/shared-pool fallback.
/// Each accepted request emits one serialized completion, including errors and
/// cancellation. Short transfers remain short. Cancellation stops admission and
/// drains completions before returning; blocking fallback calls can delay it.
/// Callback failure stops admission and drains already accepted work. Request
/// failures increment failed without abandoning independent requests.
/// Fiber callers supply a pool and park on a Thread event while a bounded
/// worker pumps native completions. Kernel readiness and cancellation wake the
/// pump directly; there is no periodic polling delay. Without a pool, fiber
/// calls return FailedPrecondition. Ordinary threads can use a direct OS wait.
/// Blocking fallback syscalls occupy a pool worker until they return.
BatchResult ExecuteFileBatch(std::span<const FileRequest> requests,
                             FileCompletionVisitor complete = {},
                             const BatchOptions& options = {});
}  // namespace a11::io
#endif  // A11_IO_BATCH_H_
