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

#include "a11/io/batch.h"

#include <limits>
#include <memory>
#include <utility>

#include <absl/base/thread_annotations.h>

#include "a11/concurrency/cancellation.h"
#include "a11/concurrency/notification.h"
#include "a11/concurrency/parallel.h"
#include "a11/exception_guard.h"
#include "a11/io/internal/batch.h"
#include "thread/boost_primitives.h"
#include "thread/fiber.h"
#include "thread/selectables.h"

namespace a11::io {
#if !defined(A11_IO_URING) && !defined(_WIN32)
std::optional<BatchResult> internal::NativeBatch(std::span<const FileRequest>,
                                                 const GuardedCompletion&,
                                                 const BatchOptions&) {
  return std::nullopt;
}
#endif
BatchResult ExecuteFileBatch(std::span<const FileRequest> requests,
                             FileCompletionVisitor complete,
                             const BatchOptions& options) {
  BatchResult result;
  if (options.max_inflight == 0 || options.max_inflight > 4096) {
    result.status =
        absl::InvalidArgumentError("Batch concurrency must be 1..4096");
    return result;
  }
  result.status = options.control.Check();
  if (!result.status.ok()) {
    return result;
  }
  if (thread::GetPerThreadFiberPtr() != nullptr && options.pool == nullptr) {
    result.status = absl::FailedPreconditionError(
        "Fiber file batches require a caller-owned BlockingPool");
    return result;
  }
  if (options.pool != nullptr && !options.pool->IsWorker() &&
      thread::GetPerThreadFiberPtr() != nullptr) {
    struct Pump {
      a11::Notification done;
      thread::PermanentEvent cancel;
      BatchResult result;
    };

    auto pump = std::make_shared<Pump>();
    auto delegated = options;
    delegated.control.parent = &options.control;
    delegated.control.cancel = &pump->cancel;
    auto status = options.pool->TryPost(
        [pump, delegated, requests, complete = std::move(complete)] {
          pump->result = ExecuteFileBatch(requests, complete, delegated);
          pump->done.Notify();
        });
    if (!status.ok()) {
      result.status = std::move(status);
      return result;
    }
    if (!pump->done.Wait().ok()) {
      pump->cancel.Notify();
      // Cancellation drains native I/O before borrowed files or spans expire.
      pump->done.Join();
    }
    return pump->result;
  }
  Offset total_requested = 0;
  for (const auto& request : requests) {
    const auto size = internal::RequestSize(request);
    if (size > std::numeric_limits<Offset>::max() - total_requested) {
      result.status = absl::OutOfRangeError("Batch byte count overflow");
      return result;
    }
    total_requested += size;
    if (request.file == nullptr ||
        size > static_cast<size_t>(std::numeric_limits<int>::max()) ||
        request.offset > static_cast<Offset>(INT64_MAX) - size) {
      result.status =
          absl::InvalidArgumentError("Invalid batch request or native offset");
      return result;
    }
  }
  auto guarded =
      exception_guard::WrapNoexcept(std::move(complete), "file completion");
  if (options.backend != BatchBackend::kPortable) {
    auto native = internal::NativeBatch(requests, guarded, options);
    if (native) {
      return *native;
    }
    if (options.backend == BatchBackend::kNative) {
      result.status =
          absl::UnimplementedError("Native async file I/O unavailable");
      return result;
    }
  }

  struct Accumulator {
    thread::Mutex mu;
    BatchResult result ABSL_GUARDED_BY(mu);
  } accumulator;

  const absl::Status parallel_status = a11::ParallelFor(
      options.pool, requests.size(), options.max_inflight,
      a11::CancellationToken::None(), [&](size_t id) -> absl::Status {
        {
          thread::MutexLock lock(&accumulator.mu);
          if (!accumulator.result.status.ok()) {
            return accumulator.result.status;
          }
          absl::Status control_status = options.control.Check();
          if (!control_status.ok()) {
            accumulator.result.status = std::move(control_status);
            return accumulator.result.status;
          }
          ++accumulator.result.submitted;
        }
        const FileCompletion event = internal::RunRequest(requests[id], id);
        {
          thread::MutexLock lock(&accumulator.mu);
          ++accumulator.result.completed;
          accumulator.result.bytes += event.bytes;
          if (!event.status.ok()) {
            ++accumulator.result.failed;
          }
          if (guarded) {
            absl::Status cb_status = guarded(event);
            if (!cb_status.ok()) {
              if (accumulator.result.status.ok()) {
                accumulator.result.status = std::move(cb_status);
              }
              return accumulator.result.status;
            }
          }
          absl::Status control_status = options.control.Check();
          if (!control_status.ok()) {
            if (accumulator.result.status.ok()) {
              accumulator.result.status = std::move(control_status);
            }
            return accumulator.result.status;
          }
        }
        return absl::OkStatus();
      });
  thread::MutexLock lock(&accumulator.mu);
  if (!parallel_status.ok() && accumulator.result.status.ok()) {
    accumulator.result.status = parallel_status;
  }
  return accumulator.result;
}
}  // namespace a11::io
