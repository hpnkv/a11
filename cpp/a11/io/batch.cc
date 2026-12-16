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

#include <algorithm>
#include <limits>

#include <absl/base/thread_annotations.h>

#include "a11/exception_guard.h"
#include "a11/io/internal/batch.h"
#include "thread/fiber.h"
#include "thread/select.h"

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
      thread::PermanentEvent done;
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
    const int selected =
        thread::Select({pump->done.OnEvent(), thread::OnCancel()});
    if (selected == 1) {
      pump->cancel.Notify();
      // Cancellation drains native I/O before borrowed files or spans expire.
      thread::Select({pump->done.OnEvent()});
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

  struct Shared {
    thread::Mutex mu;
    thread::CondVar cv;
    size_t next ABSL_GUARDED_BY(mu) = 0;
    size_t running ABSL_GUARDED_BY(mu) = 0;
    bool stopped ABSL_GUARDED_BY(mu) = false;
    BatchResult result ABSL_GUARDED_BY(mu);
  } shared;

  auto work = [&] {
    while (true) {
      size_t id = 0;
      {
        thread::MutexLock lock(&shared.mu);
        auto status = options.control.Check();
        if (!status.ok() && shared.result.status.ok()) {
          shared.result.status = std::move(status);
        }
        if (!shared.result.status.ok() || shared.stopped ||
            shared.next == requests.size()) {
          break;
        }
        id = shared.next++;
        ++shared.result.submitted;
      }
      auto event = internal::RunRequest(requests[id], id);
      {
        thread::MutexLock lock(&shared.mu);
        ++shared.result.completed;
        shared.result.bytes += event.bytes;
        if (!event.status.ok()) {
          ++shared.result.failed;
        }
        if (guarded) {
          auto status = guarded(event);
          if (!status.ok()) {
            shared.stopped = true;
            if (shared.result.status.ok()) {
              shared.result.status = std::move(status);
            }
          }
        }
      }
    }
  };
  if (options.pool == nullptr || options.pool->IsWorker() ||
      options.max_inflight == 1) {
    work();
  } else {
    const auto workers = std::min(
        {options.max_inflight, options.pool->concurrency(), requests.size()});
    for (size_t i = 1; i < workers; ++i) {
      {
        thread::MutexLock lock(&shared.mu);
        ++shared.running;
      }
      auto status = options.pool->TryPost([&] {
        work();
        thread::MutexLock lock(&shared.mu);
        --shared.running;
        shared.cv.SignalAll();
      });
      if (!status.ok()) {
        thread::MutexLock lock(&shared.mu);
        --shared.running;
      }
    }
    work();
    thread::MutexLock lock(&shared.mu);
    while (shared.running) {
      auto status = options.control.Check();
      if (!status.ok() && shared.result.status.ok()) {
        shared.result.status = std::move(status);
      }
      shared.cv.WaitWithTimeout(&shared.mu, absl::Milliseconds(10));
    }
  }
  thread::MutexLock lock(&shared.mu);
  return shared.result;
}
}  // namespace a11::io
