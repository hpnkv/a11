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

#include "a11/io/internal/batch.h"
#include "a11/io/internal/cancellation_wake.h"
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <algorithm>
#include <memory>
#include <vector>

#include <io.h>
#include <windows.h>

namespace a11::io::internal {
namespace {
absl::Status Error(DWORD error) {
  if (error == ERROR_OPERATION_ABORTED) {
    return absl::CancelledError("File request cancelled");
  }
  if (error == ERROR_ACCESS_DENIED) {
    return absl::PermissionDeniedError("File request denied");
  }
  if (error == ERROR_DISK_FULL || error == ERROR_NOT_ENOUGH_MEMORY) {
    return absl::ResourceExhaustedError("File request resources exhausted");
  }
  return absl::UnknownError("Async file request: Win32 error " +
                            std::to_string(error));
}

struct Port {
  HANDLE value = CreateIoCompletionPort(INVALID_HANDLE_VALUE, nullptr, 0, 1);

  ~Port() {
    if (value != nullptr) {
      CloseHandle(value);
    }
  }
};

struct Slot {
  OVERLAPPED operation{};
  HANDLE handle = INVALID_HANDLE_VALUE;
  const File* original = nullptr;
  size_t request = 0;
  bool active = false;
  bool cancelled = false;

  ~Slot() {
    if (handle != INVALID_HANDLE_VALUE) {
      CloseHandle(handle);
    }
  }
};
}  // namespace

std::optional<BatchResult> NativeBatch(std::span<const FileRequest> requests,
                                       const GuardedCompletion& complete,
                                       const BatchOptions& options) {
  Port port;
  if (port.value == nullptr) {
    return std::nullopt;
  }
  constexpr ULONG_PTR wake_key = ~ULONG_PTR{0};
  CancellationWake cancellation(options.control, [handle = port.value] {
    PostQueuedCompletionStatus(handle, 0, wake_key, nullptr);
  });
  auto slots = std::make_unique<Slot[]>(options.max_inflight);
  BatchResult result;
  result.backend = "iocp";
  size_t next = 0, active = 0;
  auto finish = [&](FileCompletion event) {
    ++result.completed;
    result.bytes += event.bytes;
    if (!event.status.ok()) {
      ++result.failed;
    }
    if (complete) {
      auto status = complete(event);
      if (!status.ok() && result.status.ok()) {
        result.status = std::move(status);
      }
    }
  };
  while (next < requests.size() || active != 0) {
    auto status = options.control.Check();
    if (!status.ok() && result.status.ok()) {
      result.status = std::move(status);
    }
    for (size_t i = 0; result.status.ok() && i < options.max_inflight &&
                       next < requests.size();
         ++i) {
      auto& slot = slots[i];
      if (slot.active) {
        continue;
      }
      const auto& request = requests[next];
      if (std::holds_alternative<Bytes>(request.data) &&
          !request.file->writable()) {
        const size_t id = next++;
        ++result.submitted;
        finish({id, 0, absl::PermissionDeniedError("File is read-only")});
        continue;
      }
      if (slot.original != request.file) {
        if (slot.handle != INVALID_HANDLE_VALUE) {
          CloseHandle(slot.handle);
        }
        const HANDLE original = reinterpret_cast<HANDLE>(
            _get_osfhandle(request.file->descriptor()));
        // A reopened handle has independent completion-port/cursor ownership.
        slot.handle =
            ReOpenFile(original, GENERIC_READ | GENERIC_WRITE,
                       FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                       FILE_FLAG_OVERLAPPED);
        if (slot.handle == INVALID_HANDLE_VALUE) {
          slot.handle =
              ReOpenFile(original, GENERIC_READ,
                         FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                         FILE_FLAG_OVERLAPPED);
        }
        slot.original = request.file;
        if (slot.handle != INVALID_HANDLE_VALUE &&
            CreateIoCompletionPort(slot.handle, port.value, 0, 0) == nullptr) {
          CloseHandle(slot.handle);
          slot.handle = INVALID_HANDLE_VALUE;
        }
      }
      slot.request = next++;
      ++result.submitted;
      if (slot.handle == INVALID_HANDLE_VALUE) {
        if (options.backend == BatchBackend::kNative) {
          finish({slot.request, 0, Error(GetLastError())});
        } else {
          finish(RunRequest(request, slot.request));
        }
        continue;
      }
      slot.operation = {};
      slot.operation.Offset = static_cast<DWORD>(request.offset);
      slot.operation.OffsetHigh = static_cast<DWORD>(request.offset >> 32U);
      slot.cancelled = false;
      slot.active = true;
      ++active;
      DWORD count = 0;
      BOOL ready;
      if (std::holds_alternative<MutableBytes>(request.data)) {
        auto bytes = std::get<MutableBytes>(request.data);
        ready =
            ReadFile(slot.handle, bytes.data(),
                     static_cast<DWORD>(bytes.size()), &count, &slot.operation);
      } else {
        auto bytes = std::get<Bytes>(request.data);
        ready = WriteFile(slot.handle, bytes.data(),
                          static_cast<DWORD>(bytes.size()), &count,
                          &slot.operation);
      }
      if (!ready && GetLastError() != ERROR_IO_PENDING) {
        const DWORD error = GetLastError();
        slot.active = false;
        --active;
        finish({slot.request, 0,
                error == ERROR_HANDLE_EOF ? absl::OkStatus() : Error(error)});
      }
    }
    if (!result.status.ok()) {
      next = requests.size();
      for (size_t i = 0; i < options.max_inflight; ++i) {
        auto& slot = slots[i];
        if (slot.active && !slot.cancelled) {
          // CancelIoEx requests cancellation; the completion owns slot release.
          CancelIoEx(slot.handle, &slot.operation);
          slot.cancelled = true;
        }
      }
    }
    if (active == 0) {
      continue;
    }
    DWORD transferred = 0;
    ULONG_PTR key = 0;
    OVERLAPPED* operation = nullptr;
    const BOOL done = GetQueuedCompletionStatus(port.value, &transferred, &key,
                                                &operation, INFINITE);
    if (operation == nullptr) {
      if (!done && GetLastError() != WAIT_TIMEOUT && result.status.ok()) {
        result.status = Error(GetLastError());
      }
      continue;
    }
    const DWORD error = done ? ERROR_SUCCESS : GetLastError();
    auto* slot = reinterpret_cast<Slot*>(operation);
    slot->active = false;
    --active;
    finish({slot->request, static_cast<size_t>(transferred),
            error == ERROR_SUCCESS || error == ERROR_HANDLE_EOF
                ? absl::OkStatus()
                : Error(error)});
  }
  return result;
}
}  // namespace a11::io::internal
