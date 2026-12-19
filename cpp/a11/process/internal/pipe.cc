// Copyright 2026 The A11 Authors
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#include "a11/process/internal/pipe.h"

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <memory>
#include <utility>

#include <absl/status/status.h>
#include <absl/status/status_macros.h>
#include <uv.h>

#if defined(_WIN32)
#include <io.h>
#else
#include <unistd.h>
#endif

#include "a11/io/read_buffer.h"
#include "a11/uv/loop.h"

namespace a11::process::internal {
namespace {
constexpr size_t kChunkBytes = 64 * 1024;
}

struct Pipe::State {
  explicit State(int descriptor) : unadopted(descriptor) {}

  ~State() {
    if (unadopted >= 0) {
#if defined(_WIN32)
      ::_close(unadopted);
#else
      ::close(unadopted);
#endif
    }
  }

  int unadopted = -1;
  uv_pipe_t pipe{};
  uv_tty_t terminal{};
  uv_stream_t* absl_nullable stream = nullptr;
  bool initialized = false;
  bool closing = false;
  bool readable = false;
  bool eof = false;
  size_t read_limit = kChunkBytes;
  // Only the UV thread accesses this storage; close completion releases it.
  io::ReadBuffer read_buffer;
  std::shared_ptr<Promise<std::string>> reader;
  Promise<Unit> closed;
  // Accessed only on the A11 UV thread. The handle retains the state until its
  // close callback; callbacks complete promises after clearing operation slots.
  std::shared_ptr<State> keep_alive;

  struct Write {
    uv_write_t request{};
    std::string bytes;
    std::shared_ptr<Promise<Unit>> completion;
    std::shared_ptr<State> state;
  };

  std::atomic<bool> writing{false};
  std::atomic<bool> reading{false};

  void CloseOnUv() {
    if (closing) {
      return;
    }
    closing = true;
    if (reader) {
      uv_read_stop(stream);
      auto pending = std::move(reader);
      reading.store(false, std::memory_order_release);
      pending->SetStatus(absl::CancelledError("Process pipe closed"))
          .IgnoreError();
    }
    if (!initialized) {
      closed.SetValue(Unit{}).IgnoreError();
      return;
    }
    uv_close(reinterpret_cast<uv_handle_t*>(stream), [](uv_handle_t* handle) {
      auto* state = static_cast<State*>(handle->data);
      auto retained = std::move(state->keep_alive);
      state->read_buffer.Release();
      state->closed.SetValue(Unit{}).IgnoreError();
    });
  }
};

Pipe::Pipe(std::shared_ptr<State> state) : state_(std::move(state)) {}

Pipe::~Pipe() {
  Close();
}

absl::StatusOr<std::unique_ptr<Pipe>> Pipe::Adopt(int descriptor,
                                                  bool readable) {
  auto state = std::make_shared<State>(descriptor);
  auto owner = std::unique_ptr<Pipe>(new Pipe(state));
  const auto ready = uv::RunStatusOnUv(
      [state, descriptor, readable] {
        auto* loop = uv::UvExecutor::Instance().loop()->raw();
        const bool terminal = uv_guess_handle(descriptor) == UV_TTY;
        const int initialized = terminal
                                    ? uv_tty_init(loop, &state->terminal,
                                                  descriptor, readable ? 1 : 0)
                                    : uv_pipe_init(loop, &state->pipe, 0);
        if (initialized < 0) {
          return uv::UvError(initialized, "Initialize process pipe");
        }
        state->initialized = true;
        state->readable = readable;
        state->stream = terminal
                            ? reinterpret_cast<uv_stream_t*>(&state->terminal)
                            : reinterpret_cast<uv_stream_t*>(&state->pipe);
        state->stream->data = state.get();
        state->keep_alive = state;
        const int opened =
            terminal ? 0 : uv_pipe_open(&state->pipe, descriptor);
        if (opened < 0) {
          return uv::UvError(opened, "Adopt process pipe");
        }
        state->unadopted = -1;  // Ownership transferred to uv_pipe_open.
        return absl::OkStatus();
      },
      state.get());
  ABSL_RETURN_IF_ERROR(ready);
  return owner;
}

Future<std::string> Pipe::Read(size_t max_bytes) {
  if (max_bytes == 0 || max_bytes > kChunkBytes) {
    return FailedFuture<std::string>(
        absl::InvalidArgumentError("Pipe reads require 1 to 65536 bytes"));
  }
  if (state_->reading.exchange(true, std::memory_order_acq_rel)) {
    return FailedFuture<std::string>(
        absl::FailedPreconditionError("Process read already pending"));
  }
  auto promise = std::make_shared<Promise<std::string>>();
  auto result = promise->future();
  auto state = state_;
  const auto posted = uv::UvExecutor::Instance().Post(
      [state, promise, max_bytes]() mutable {
        if (state->closing || !state->readable) {
          state->reading.store(false, std::memory_order_release);
          promise
              ->SetStatus(
                  absl::FailedPreconditionError("Process pipe is not readable"))
              .IgnoreError();
          return;
        }
        if (state->eof) {
          state->reading.store(false, std::memory_order_release);
          promise->SetValue("").IgnoreError();
          return;
        }
        state->reader = promise;
        state->read_limit = max_bytes;
        const int started = uv_read_start(
            state->stream,
            [](uv_handle_t* handle, size_t suggested, uv_buf_t* buffer) {
              auto* current = static_cast<State*>(handle->data);
              auto bytes = current->read_buffer.Prepare(
                  std::min(suggested, current->read_limit));
              *buffer = uv_buf_init(bytes.data(),
                                    static_cast<unsigned int>(bytes.size()));
            },
            [](uv_stream_t* stream, ssize_t bytes, const uv_buf_t* buffer) {
              if (bytes == 0) {
                return;
              }
              auto* current = static_cast<State*>(stream->data);
              uv_read_stop(stream);
              auto reader = std::move(current->reader);
              current->reading.store(false, std::memory_order_release);
              if (!reader) {
                return;
              }
              if (bytes == UV_EOF) {
                current->read_buffer.Release();
                current->eof = true;
                reader->SetValue("").IgnoreError();
              } else if (bytes < 0) {
                reader
                    ->SetStatus(uv::UvError(static_cast<int>(bytes),
                                            "Read process pipe"))
                    .IgnoreError();
              } else {
                const auto committed =
                    current->read_buffer.Commit(static_cast<size_t>(bytes));
                if (!committed.ok()) {
                  reader->SetStatus(committed).IgnoreError();
                  return;
                }
                reader
                    ->SetValue(
                        std::string(buffer->base, static_cast<size_t>(bytes)))
                    .IgnoreError();
              }
            });
        if (started < 0) {
          state->reader.reset();
          state->reading.store(false, std::memory_order_release);
          promise->SetStatus(uv::UvError(started, "Start process read"))
              .IgnoreError();
        }
      },
      state.get());
  if (!posted.ok()) {
    state->reading.store(false, std::memory_order_release);
    promise->SetStatus(posted).IgnoreError();
  }
  return result;
}

Task Pipe::Write(std::string bytes) {
  if (bytes.size() > kChunkBytes) {
    return CompletedFuture<Unit>(
        absl::ResourceExhaustedError("Process writes are limited to 64 KiB"));
  }
  if (state_->writing.exchange(true, std::memory_order_acq_rel)) {
    return FailedTask(
        absl::FailedPreconditionError("Process write already pending"));
  }
  auto promise = std::make_shared<Promise<Unit>>();
  auto result = promise->future();
  auto state = state_;
  const auto posted = uv::UvExecutor::Instance().Post(
      [state, promise, bytes = std::move(bytes)]() mutable {
        if (state->closing || state->readable) {
          state->writing.store(false, std::memory_order_release);
          promise
              ->SetStatus(
                  absl::FailedPreconditionError("Process pipe is not writable"))
              .IgnoreError();
          return;
        }
        if (bytes.empty()) {
          state->writing.store(false, std::memory_order_release);
          promise->SetValue(Unit{}).IgnoreError();
          return;
        }
        auto pending = std::make_unique<State::Write>();
        pending->state = state;
        pending->completion = promise;
        pending->bytes = std::move(bytes);
        pending->request.data = pending.get();
        auto buffer =
            uv_buf_init(pending->bytes.data(),
                        static_cast<unsigned int>(pending->bytes.size()));
        const int written = uv_write(
            &pending->request, state->stream, &buffer, 1,
            [](uv_write_t* request, int status) {
              const std::unique_ptr<State::Write> write(
                  static_cast<State::Write*>(request->data));
              write->state->writing.store(false, std::memory_order_release);
              if (status < 0) {
                write->completion
                    ->SetStatus(uv::UvError(status, "Write process pipe"))
                    .IgnoreError();
              } else {
                write->completion->SetValue(Unit{}).IgnoreError();
              }
            });
        if (written < 0) {
          state->writing.store(false, std::memory_order_release);
          promise->SetStatus(uv::UvError(written, "Start process write"))
              .IgnoreError();
        } else {
          auto* retained = pending.release();
          (void)retained;  // The UV completion callback owns and deletes it.
        }
      },
      state.get());
  if (!posted.ok()) {
    state->writing.store(false, std::memory_order_release);
    promise->SetStatus(posted).IgnoreError();
  }
  return result;
}

Task Pipe::Close() {
  auto state = state_;
  const auto posted = uv::UvExecutor::Instance().Post(
      [state] { state->CloseOnUv(); }, state.get());
  if (!posted.ok()) {
    return CompletedFuture<Unit>(posted);
  }
  return state->closed.future();
}
}  // namespace a11::process::internal
