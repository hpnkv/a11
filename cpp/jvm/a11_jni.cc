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

#include <jni.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "a11/c_api/a11_c_api.h"

namespace {

JavaVM* g_vm = nullptr;
jclass g_exception_class = nullptr;
jmethodID g_exception_ctor = nullptr;
jclass g_byte_array_class = nullptr;
jclass g_string_class = nullptr;

jobject g_android_tls_verifier = nullptr;
jmethodID g_android_tls_verify_method = nullptr;

jobject g_android_audio_provider = nullptr;
jmethodID g_android_audio_list_method = nullptr;

jobject g_android_web_renderer = nullptr;
jmethodID g_android_web_render_method = nullptr;

// Helper struct keeping Service alive alongside servers created from it in JNI.
struct JniWsServer {
  bool has_service = false;
  a11_service_t service{};
  a11_websocket_wire_server_t server{};
};

struct JniHttpSseServer {
  bool has_service = false;
  a11_service_t service{};
  a11_http_sse_server_t server{};
};

struct JniWebRtcServer {
  bool has_service = false;
  a11_service_t service{};
  a11_webrtc_wire_server_t server{};
};

struct JniTcpServer {
  bool has_service = false;
  a11_service_t service{};
  a11_tcp_wire_server_t server{};
};

struct JniUdpServer {
  bool has_service = false;
  a11_service_t service{};
  a11_udp_wire_server_t server{};
};

void DiscardStatus(a11_status_t st) { a11_status_destroy(&st); }

constexpr jlong kStartReadyOk = 0;
constexpr jlong kStartPending = 2;

constexpr jlong kEventOpComplete = 1;
constexpr jlong kEventHandlerInvoke = 2;
constexpr jlong kEventShutdown = 3;
constexpr jlong kEventCallbackInvoke = 4;
constexpr jlong kEventHandlerDestroy = 5;

constexpr jlong kResultVoid = 0;
constexpr jlong kResultInt64 = 1;
constexpr jlong kResultHandle = 4;
constexpr jlong kResultOptionalHandle = 5;
constexpr jlong kResultStatusValue = 6;
constexpr jlong kResultSemaphorePermit = 7;
constexpr jlong kResultHttp2Client = 8;

// JNI-owned invocation wrapping the C API's action and unit promise handles.
struct JniInvocation {
  std::mutex mu;
  a11_action_t action{};
  a11_promise_unit_t promise{};
  bool has_action = false;
  bool completed = false;

  JniInvocation(a11_action_t* act, a11_promise_unit_t* prom) {
    if (act != nullptr) {
      std::memcpy(&action, act, sizeof(action));
      has_action = true;
    }
    if (prom != nullptr) {
      std::memcpy(&promise, prom, sizeof(promise));
    }
  }

  ~JniInvocation() {
    a11_action_t leftover_action{};
    bool destroy_action = false;
    bool need_cancel = false;
    {
      std::lock_guard<std::mutex> lock(mu);
      if (!completed) {
        completed = true;
        need_cancel = true;
      }
      if (has_action) {
        std::memcpy(&leftover_action, &action, sizeof(action));
        std::memset(&action, 0, sizeof(action));
        has_action = false;
        destroy_action = true;
      }
    }
    if (need_cancel) {
      a11_status_t st =
          a11_status_make(A11_STATUS_CANCELLED, {"invocation dropped", 18});
      a11_status_t err = a11_promise_unit_set_status(&promise, st);
      a11_status_destroy(&st);
      a11_status_destroy(&err);
    }
    a11_promise_unit_destroy(&promise);
    if (destroy_action) {
      a11_action_destroy(&leftover_action);
    }
  }

  JniInvocation(const JniInvocation&) = delete;
  JniInvocation& operator=(const JniInvocation&) = delete;

  a11_status_t Complete(int32_t status_code, a11_string_view_t msg) {
    {
      std::lock_guard<std::mutex> lock(mu);
      if (completed) {
        return A11_STATUS_OK_VALUE;
      }
      completed = true;
    }
    if (status_code == A11_STATUS_OK) {
      return a11_promise_unit_set_ok(&promise);
    }
    a11_status_t st = a11_status_make(status_code, msg);
    a11_status_t err = a11_promise_unit_set_status(&promise, st);
    a11_status_destroy(&st);
    return err;
  }

  a11_action_t* TakeAction() {
    std::lock_guard<std::mutex> lock(mu);
    if (!has_action) {
      return nullptr;
    }
    auto* out = new a11_action_t{};
    std::memcpy(out, &action, sizeof(action));
    std::memset(&action, 0, sizeof(action));
    has_action = false;
    return out;
  }
};

// JNI-owned ABI 2.2 callback call carrying owned native handles and a promise.
struct JniCallbackCall {
  std::mutex mu;
  a11_promise_unit_t promise{};
  a11_session_t session{};
  a11_wire_stream_t stream{};
  a11_wire_message_t* message = nullptr;
  bool has_promise = false;
  bool has_session = false;
  bool has_stream = false;
  bool has_message = false;
  bool completed = false;

  JniCallbackCall(a11_promise_unit_t* prom, a11_session_t* sess,
                  a11_wire_stream_t* strm, bool has_msg,
                  a11_wire_message_t* msg) {
    if (prom != nullptr) {
      std::memcpy(&promise, prom, sizeof(promise));
      has_promise = true;
    }
    if (sess != nullptr) {
      std::memcpy(&session, sess, sizeof(session));
      has_session = true;
    }
    if (strm != nullptr) {
      std::memcpy(&stream, strm, sizeof(stream));
      has_stream = true;
    }
    if (has_msg && msg != nullptr) {
      message = new a11_wire_message_t{};
      std::memcpy(message, msg, sizeof(*message));
      has_message = true;
    }
  }

  ~JniCallbackCall() {
    a11_session_t leftover_session{};
    a11_wire_stream_t leftover_stream{};
    a11_wire_message_t* leftover_message = nullptr;
    bool destroy_session = false;
    bool destroy_stream = false;
    bool need_cancel = false;
    {
      std::lock_guard<std::mutex> lock(mu);
      if (has_promise && !completed) {
        completed = true;
        need_cancel = true;
      }
      if (has_session) {
        std::memcpy(&leftover_session, &session, sizeof(session));
        std::memset(&session, 0, sizeof(session));
        has_session = false;
        destroy_session = true;
      }
      if (has_stream) {
        std::memcpy(&leftover_stream, &stream, sizeof(stream));
        std::memset(&stream, 0, sizeof(stream));
        has_stream = false;
        destroy_stream = true;
      }
      if (has_message && message != nullptr) {
        leftover_message = message;
        message = nullptr;
        has_message = false;
      }
    }
    if (need_cancel) {
      a11_status_t st =
          a11_status_make(A11_STATUS_CANCELLED, {"callback dropped", 16});
      a11_status_t err = a11_promise_unit_set_status(&promise, st);
      a11_status_destroy(&st);
      a11_status_destroy(&err);
    }
    if (has_promise) {
      a11_promise_unit_destroy(&promise);
    }
    if (destroy_session) {
      a11_session_destroy(&leftover_session);
    }
    if (destroy_stream) {
      a11_wire_stream_destroy(&leftover_stream);
    }
    if (leftover_message != nullptr) {
      a11_wire_message_destroy(leftover_message);
      delete leftover_message;
    }
  }

  JniCallbackCall(const JniCallbackCall&) = delete;
  JniCallbackCall& operator=(const JniCallbackCall&) = delete;

  a11_status_t Complete(int32_t status_code, a11_string_view_t msg) {
    {
      std::lock_guard<std::mutex> lock(mu);
      if (!has_promise || completed) {
        return A11_STATUS_OK_VALUE;
      }
      completed = true;
    }
    if (status_code == A11_STATUS_OK) {
      return a11_promise_unit_set_ok(&promise);
    }
    a11_status_t st = a11_status_make(status_code, msg);
    a11_status_t err = a11_promise_unit_set_status(&promise, st);
    a11_status_destroy(&st);
    return err;
  }

  a11_session_t* TakeSession() {
    std::lock_guard<std::mutex> lock(mu);
    if (!has_session) {
      return nullptr;
    }
    auto* out = new a11_session_t{};
    std::memcpy(out, &session, sizeof(session));
    std::memset(&session, 0, sizeof(session));
    has_session = false;
    return out;
  }

  a11_wire_stream_t* TakeStream() {
    std::lock_guard<std::mutex> lock(mu);
    if (!has_stream) {
      return nullptr;
    }
    auto* out = new a11_wire_stream_t{};
    std::memcpy(out, &stream, sizeof(stream));
    std::memset(&stream, 0, sizeof(stream));
    has_stream = false;
    return out;
  }

  a11_wire_message_t* TakeMessage() {
    std::lock_guard<std::mutex> lock(mu);
    if (!has_message || message == nullptr) {
      return nullptr;
    }
    a11_wire_message_t* out = message;
    message = nullptr;
    has_message = false;
    return out;
  }
};

struct JniEvent {
  jlong kind = 0;
  jlong result_kind = 0;
  uint64_t token = 0;
  uint64_t generation = 0;
  a11_status_t error = A11_STATUS_OK_VALUE;
  int64_t scalar_i64 = 0;
  a11_chunk_t* chunk = nullptr;
  a11_status_t status_value = A11_STATUS_OK_VALUE;
  JniInvocation* invocation = nullptr;
  JniCallbackCall* callback_call = nullptr;
  a11_semaphore_permit_t* permit = nullptr;
  a11_http2_client_t* http2_client = nullptr;
  bool present = false;
};

void ReleaseEvent(JniEvent& ev) {
  a11_status_destroy(&ev.error);
  if (ev.invocation != nullptr) {
    delete ev.invocation;
    ev.invocation = nullptr;
  }
  if (ev.callback_call != nullptr) {
    delete ev.callback_call;
    ev.callback_call = nullptr;
  }
  if (ev.chunk != nullptr) {
    a11_chunk_destroy(ev.chunk);
    delete ev.chunk;
    ev.chunk = nullptr;
  }
  if (ev.permit != nullptr) {
    a11_semaphore_permit_destroy(ev.permit);
    delete ev.permit;
    ev.permit = nullptr;
  }
  if (ev.http2_client != nullptr) {
    a11_http2_client_destroy(ev.http2_client);
    delete ev.http2_client;
    ev.http2_client = nullptr;
  }
  a11_status_destroy(&ev.status_value);
}

inline void CpuPause() {
#if defined(__aarch64__) || defined(_M_ARM64)
  __asm__ volatile("isb" ::: "memory");
#elif defined(__x86_64__) || defined(_M_X64) || defined(__i386__)
  __asm__ volatile("pause" ::: "memory");
#endif
}

// Host-side event queue bridging A11 fiber callbacks to Kotlin's pump thread
// without invoking JNI on A11 fiber stacks.
class JniAttachmentQueue {
 public:
  JniAttachmentQueue(size_t max_events, size_t max_invocations)
      : max_events_(max_events), max_invocations_(max_invocations) {
    ring_.resize(256);
  }

  ~JniAttachmentQueue() { Shutdown(); }

  JniAttachmentQueue(const JniAttachmentQueue&) = delete;
  JniAttachmentQueue& operator=(const JniAttachmentQueue&) = delete;

  void PushEvent(JniEvent ev) {
    bool rejected = false;
    bool notify = false;
    {
      std::lock_guard<std::mutex> lock(mu_);
      if (shutdown_ || (max_events_ > 0 && size_ >= max_events_)) {
        rejected = true;
      } else {
        PushRingLocked(ev);
        approx_size_.store(size_, std::memory_order_release);
        notify = (waiting_ > 0);
      }
    }
    if (notify) {
      cv_.notify_one();
    }
    if (rejected) {
      ReleaseEvent(ev);
    }
  }

  bool PushInvocation(uint64_t token, JniInvocation* inv) {
    bool is_shutdown = false;
    bool is_full = false;
    bool notify = false;
    {
      std::lock_guard<std::mutex> lock(mu_);
      if (shutdown_) {
        is_shutdown = true;
      } else if ((max_invocations_ > 0 &&
                  queued_invocations_ >= max_invocations_) ||
                 (max_events_ > 0 && size_ >= max_events_)) {
        is_full = true;
      } else {
        JniEvent ev{};
        ev.kind = kEventHandlerInvoke;
        ev.result_kind = kResultHandle;
        ev.token = token;
        ev.invocation = inv;
        ev.present = true;
        PushRingLocked(ev);
        ++queued_invocations_;
        approx_size_.store(size_, std::memory_order_release);
        notify = (waiting_ > 0);
      }
    }
    if (notify) {
      cv_.notify_one();
    }
    if (!is_shutdown && !is_full) {
      return true;
    }
    if (is_shutdown) {
      a11_status_t err =
          inv->Complete(A11_STATUS_CANCELLED, {"attachment closed", 17});
      a11_status_destroy(&err);
    } else if (is_full) {
      a11_status_t err = inv->Complete(
          A11_STATUS_RESOURCE_EXHAUSTED,
          {"host invocation queue full", 26});
      a11_status_destroy(&err);
    }
    delete inv;
    return false;
  }

  bool PushCallback(uint64_t token, JniCallbackCall* call, bool has_message) {
    bool is_shutdown = false;
    bool is_full = false;
    bool notify = false;
    {
      std::lock_guard<std::mutex> lock(mu_);
      if (shutdown_) {
        is_shutdown = true;
      } else if ((max_invocations_ > 0 &&
                  queued_invocations_ >= max_invocations_) ||
                 (max_events_ > 0 && size_ >= max_events_)) {
        is_full = true;
      } else {
        JniEvent ev{};
        ev.kind = kEventCallbackInvoke;
        ev.result_kind = kResultHandle;
        ev.token = token;
        ev.callback_call = call;
        ev.present = has_message;
        PushRingLocked(ev);
        ++queued_invocations_;
        approx_size_.store(size_, std::memory_order_release);
        notify = (waiting_ > 0);
      }
    }
    if (notify) {
      cv_.notify_one();
    }
    if (!is_shutdown && !is_full) {
      return true;
    }
    if (is_shutdown) {
      a11_status_t err =
          call->Complete(A11_STATUS_CANCELLED, {"attachment closed", 17});
      a11_status_destroy(&err);
    } else if (is_full) {
      a11_status_t err = call->Complete(A11_STATUS_RESOURCE_EXHAUSTED,
                                        {"host callback queue full", 24});
      a11_status_destroy(&err);
    }
    delete call;
    return false;
  }

  void PushHandlerDestroy(uint64_t token) {
    bool notify = false;
    {
      std::lock_guard<std::mutex> lock(mu_);
      if (shutdown_) {
        return;
      }
      JniEvent ev{};
      ev.kind = kEventHandlerDestroy;
      ev.token = token;
      PushRingLocked(ev);
      approx_size_.store(size_, std::memory_order_release);
      notify = (waiting_ > 0);
    }
    if (notify) {
      cv_.notify_one();
    }
  }

  size_t TakeBatch(JniEvent* out, size_t max_count, int64_t timeout_nanos) {
    // Brief adaptive spin after recent activity; idle threads park at once.
    if (timeout_nanos != 0 && last_active_ &&
        approx_size_.load(std::memory_order_acquire) == 0 &&
        !shutdown_atomic_.load(std::memory_order_acquire)) {
      for (int spin = 0; spin < 4000; ++spin) {
        if (approx_size_.load(std::memory_order_acquire) > 0 ||
            shutdown_atomic_.load(std::memory_order_acquire)) {
          break;
        }
        CpuPause();
      }
    }
    std::unique_lock<std::mutex> lock(mu_);
    if (size_ == 0 && !shutdown_) {
      last_active_ = false;
      ++waiting_;
      if (timeout_nanos < 0) {
        cv_.wait(lock, [&] { return shutdown_ || size_ > 0; });
      } else if (timeout_nanos > 0) {
        cv_.wait_for(lock, std::chrono::nanoseconds(timeout_nanos),
                     [&] { return shutdown_ || size_ > 0; });
      }
      --waiting_;
    }
    size_t count = 0;
    const size_t mask = ring_.size() - 1;
    while (count < max_count && size_ > 0) {
      out[count] = ring_[head_];
      head_ = (head_ + 1) & mask;
      --size_;
      if ((out[count].kind == kEventHandlerInvoke ||
           out[count].kind == kEventCallbackInvoke) &&
          queued_invocations_ > 0) {
        --queued_invocations_;
      }
      ++count;
    }
    approx_size_.store(size_, std::memory_order_release);
    if (count > 0) {
      last_active_ = true;
    }
    if (count == 0 && shutdown_ && !shutdown_emitted_ && max_count > 0) {
      shutdown_emitted_ = true;
      JniEvent ev{};
      ev.kind = kEventShutdown;
      out[0] = ev;
      return 1;
    }
    return count;
  }

  void Shutdown() {
    std::vector<JniEvent> leftover;
    {
      std::lock_guard<std::mutex> lock(mu_);
      shutdown_ = true;
      shutdown_atomic_.store(true, std::memory_order_release);
      if (size_ > 0) {
        leftover.reserve(size_);
        const size_t mask = ring_.size() - 1;
        for (size_t i = 0; i < size_; ++i) {
          leftover.push_back(ring_[(head_ + i) & mask]);
        }
        head_ = 0;
        size_ = 0;
      }
      approx_size_.store(0, std::memory_order_release);
      queued_invocations_ = 0;
    }
    cv_.notify_all();
    for (auto& ev : leftover) {
      ReleaseEvent(ev);
    }
  }

 private:
  void PushRingLocked(const JniEvent& ev) {
    if (size_ == ring_.size()) {
      const size_t old_cap = ring_.size();
      const size_t old_mask = old_cap - 1;
      std::vector<JniEvent> next(old_cap * 2);
      for (size_t i = 0; i < size_; ++i) {
        next[i] = ring_[(head_ + i) & old_mask];
      }
      ring_.swap(next);
      head_ = 0;
    }
    const size_t tail = (head_ + size_) & (ring_.size() - 1);
    ring_[tail] = ev;
    ++size_;
  }

  size_t max_events_ = 0;
  size_t max_invocations_ = 0;
  std::mutex mu_;
  std::condition_variable cv_;
  std::vector<JniEvent> ring_;
  size_t head_ = 0;
  size_t size_ = 0;
  size_t waiting_ = 0;
  size_t queued_invocations_ = 0;
  std::atomic<size_t> approx_size_{0};
  std::atomic<bool> shutdown_atomic_{false};
  bool last_active_ = false;
  bool shutdown_ = false;
  bool shutdown_emitted_ = false;
};

struct JniAttachmentHandle {
  std::shared_ptr<JniAttachmentQueue> queue;
};

enum class JniOpKind {
  kUnit,
  kStatus,
  kInt64,
  kOptionalChunk,
  kSemaphorePermit,
  kHttp2Client,
};

struct JniOp {
  JniOpKind kind;
  bool has_future = false;
  std::atomic<bool> observed{false};
  union {
    a11_future_unit_t unit;
    a11_future_status_t status;
    a11_future_int64_t i64;
    a11_future_optional_chunk_t opt_chunk;
    a11_future_semaphore_permit_t sem_permit;
    a11_future_http2_client_t http2_client;
  } u;

  explicit JniOp(JniOpKind k) : kind(k) { std::memset(&u, 0, sizeof(u)); }

  ~JniOp() {
    if (!has_future) {
      return;
    }
    switch (kind) {
      case JniOpKind::kUnit:
        a11_future_unit_destroy(&u.unit);
        break;
      case JniOpKind::kStatus:
        a11_future_status_destroy(&u.status);
        break;
      case JniOpKind::kInt64:
        a11_future_int64_destroy(&u.i64);
        break;
      case JniOpKind::kOptionalChunk:
        a11_future_optional_chunk_destroy(&u.opt_chunk);
        break;
      case JniOpKind::kSemaphorePermit:
        a11_future_semaphore_permit_destroy(&u.sem_permit);
        break;
      case JniOpKind::kHttp2Client:
        a11_future_http2_client_destroy(&u.http2_client);
        break;
    }
    has_future = false;
  }

  JniOp(const JniOp&) = delete;
  JniOp& operator=(const JniOp&) = delete;
};

struct JniOnReadyCtx {
  std::weak_ptr<JniAttachmentQueue> queue;
  uint64_t token = 0;
  uint64_t generation = 0;
};

void OnReadyUnit(void* user_ctx, a11_status_t status) {
  std::unique_ptr<JniOnReadyCtx> ctx(static_cast<JniOnReadyCtx*>(user_ctx));
  auto queue = ctx != nullptr ? ctx->queue.lock() : nullptr;
  if (queue == nullptr) {
    a11_status_destroy(&status);
    return;
  }
  JniEvent ev{};
  ev.kind = kEventOpComplete;
  ev.result_kind = kResultVoid;
  ev.token = ctx->token;
  ev.generation = ctx->generation;
  ev.error = status;
  queue->PushEvent(ev);
}

void OnReadyStatus(void* user_ctx, a11_status_t outer_status,
                   a11_status_t inner_status) {
  std::unique_ptr<JniOnReadyCtx> ctx(static_cast<JniOnReadyCtx*>(user_ctx));
  auto queue = ctx != nullptr ? ctx->queue.lock() : nullptr;
  if (queue == nullptr) {
    a11_status_destroy(&outer_status);
    a11_status_destroy(&inner_status);
    return;
  }
  JniEvent ev{};
  ev.kind = kEventOpComplete;
  ev.result_kind = kResultStatusValue;
  ev.token = ctx->token;
  ev.generation = ctx->generation;
  if (!a11_status_is_ok(outer_status)) {
    a11_status_destroy(&inner_status);
    ev.error = outer_status;
    ev.present = false;
  } else {
    ev.error = A11_STATUS_OK_VALUE;
    ev.status_value = inner_status;
    ev.present = !a11_status_is_ok(inner_status);
  }
  queue->PushEvent(ev);
}

void OnReadyInt64(void* user_ctx, a11_status_t status, int64_t value) {
  std::unique_ptr<JniOnReadyCtx> ctx(static_cast<JniOnReadyCtx*>(user_ctx));
  auto queue = ctx != nullptr ? ctx->queue.lock() : nullptr;
  if (queue == nullptr) {
    a11_status_destroy(&status);
    return;
  }
  JniEvent ev{};
  ev.kind = kEventOpComplete;
  ev.result_kind = kResultInt64;
  ev.token = ctx->token;
  ev.generation = ctx->generation;
  ev.error = status;
  ev.scalar_i64 = value;
  queue->PushEvent(ev);
}

void OnReadyOptionalChunk(void* user_ctx, a11_status_t status, bool has_value,
                          a11_chunk_t* value) {
  std::unique_ptr<JniOnReadyCtx> ctx(static_cast<JniOnReadyCtx*>(user_ctx));
  auto queue = ctx != nullptr ? ctx->queue.lock() : nullptr;
  if (queue == nullptr) {
    a11_status_destroy(&status);
    if (has_value && value != nullptr) {
      a11_chunk_destroy(value);
    }
    return;
  }
  JniEvent ev{};
  ev.kind = kEventOpComplete;
  ev.result_kind = kResultOptionalHandle;
  ev.token = ctx->token;
  ev.generation = ctx->generation;
  ev.error = status;
  if (has_value && value != nullptr) {
    if (a11_status_is_ok(status)) {
      auto* chunk = new a11_chunk_t{};
#if defined(_LIBCPP_VERSION)
      // libc++ std::string and BoxedOptional<ChunkMetadata> carry no internal
      // self-pointers, so bitwise relocation avoids cloning the payload.
      std::memcpy(chunk, value, sizeof(*chunk));
      ev.chunk = chunk;
      ev.present = true;
#else
      a11_status_t clone_err = a11_chunk_clone(value, chunk);
      a11_chunk_destroy(value);
      if (!a11_status_is_ok(clone_err)) {
        delete chunk;
        ev.error = clone_err;
        ev.present = false;
      } else {
        ev.chunk = chunk;
        ev.present = true;
      }
#endif
    } else {
      a11_chunk_destroy(value);
      ev.present = false;
    }
  } else {
    ev.present = false;
  }
  queue->PushEvent(ev);
}

void OnReadySemaphorePermit(void* user_ctx, a11_status_t status,
                            a11_semaphore_permit_t* permit) {
  std::unique_ptr<JniOnReadyCtx> ctx(static_cast<JniOnReadyCtx*>(user_ctx));
  auto queue = ctx != nullptr ? ctx->queue.lock() : nullptr;
  if (queue == nullptr) {
    a11_status_destroy(&status);
    if (permit != nullptr) {
      a11_semaphore_permit_destroy(permit);
    }
    return;
  }
  JniEvent ev{};
  ev.kind = kEventOpComplete;
  ev.result_kind = kResultSemaphorePermit;
  ev.token = ctx->token;
  ev.generation = ctx->generation;
  ev.error = status;
  if (a11_status_is_ok(status) && permit != nullptr) {
    auto* heap_permit = new a11_semaphore_permit_t{};
    std::memcpy(heap_permit, permit, sizeof(*heap_permit));
    ev.permit = heap_permit;
    ev.present = true;
  } else if (permit != nullptr) {
    a11_semaphore_permit_destroy(permit);
  }
  queue->PushEvent(ev);
}

void OnReadyHttp2Client(void* user_ctx, a11_status_t status,
                        a11_http2_client_t* client) {
  std::unique_ptr<JniOnReadyCtx> ctx(static_cast<JniOnReadyCtx*>(user_ctx));
  auto queue = ctx != nullptr ? ctx->queue.lock() : nullptr;
  if (queue == nullptr) {
    a11_status_destroy(&status);
    if (client != nullptr) {
      a11_http2_client_destroy(client);
    }
    return;
  }
  JniEvent ev{};
  ev.kind = kEventOpComplete;
  ev.result_kind = kResultHttp2Client;
  ev.token = ctx->token;
  ev.generation = ctx->generation;
  ev.error = status;
  if (a11_status_is_ok(status) && client != nullptr) {
    auto* heap_client = new a11_http2_client_t{};
    std::memcpy(heap_client, client, sizeof(*heap_client));
    ev.http2_client = heap_client;
    ev.present = true;
  } else if (client != nullptr) {
    a11_http2_client_destroy(client);
  }
  queue->PushEvent(ev);
}

struct JniHostHandlerCtx {
  std::weak_ptr<JniAttachmentQueue> queue;
  uint64_t token = 0;
};

void DestroyHostHandlerCtx(void* raw) {
  auto* ctx = static_cast<JniHostHandlerCtx*>(raw);
  if (ctx == nullptr) {
    return;
  }
  if (ctx->token != 0) {
    auto queue = ctx->queue.lock();
    if (queue != nullptr) {
      queue->PushHandlerDestroy(ctx->token);
    }
  }
  delete ctx;
}

void DispatchHostCallback(void* user_ctx, JniCallbackCall* call,
                          bool has_message) {
  auto* ctx = static_cast<JniHostHandlerCtx*>(user_ctx);
  if (ctx == nullptr) {
    a11_status_t err = call->Complete(A11_STATUS_INTERNAL,
                                      {"missing host callback context", 29});
    a11_status_destroy(&err);
    delete call;
    return;
  }
  auto queue = ctx->queue.lock();
  if (queue == nullptr) {
    a11_status_t err =
        call->Complete(A11_STATUS_CANCELLED, {"attachment closed", 17});
    a11_status_destroy(&err);
    delete call;
    return;
  }
  (void)queue->PushCallback(ctx->token, call, has_message);
}

void OnWireMessageTrampoline(void* user_ctx, bool has_message,
                             a11_wire_message_t* message,
                             a11_promise_unit_t* promise) {
  DispatchHostCallback(
      user_ctx,
      new JniCallbackCall(promise, nullptr, nullptr, has_message, message),
      has_message);
}

void OnDoneTrampoline(void* user_ctx, a11_promise_unit_t* promise) {
  DispatchHostCallback(
      user_ctx, new JniCallbackCall(promise, nullptr, nullptr, false, nullptr),
      false);
}

void OnStreamTrampoline(void* user_ctx, a11_wire_stream_t* stream,
                        a11_promise_unit_t* promise) {
  DispatchHostCallback(
      user_ctx, new JniCallbackCall(promise, nullptr, stream, false, nullptr),
      false);
}

void OnSessionStreamMessageTrampoline(void* user_ctx, a11_session_t* session,
                                      a11_wire_stream_t* stream,
                                      bool has_message,
                                      a11_wire_message_t* message,
                                      a11_promise_unit_t* promise) {
  DispatchHostCallback(
      user_ctx,
      new JniCallbackCall(promise, session, stream, has_message, message),
      has_message);
}

void OnSessionStreamDoneTrampoline(void* user_ctx, a11_session_t* session,
                                   a11_wire_stream_t* stream,
                                   a11_promise_unit_t* promise) {
  DispatchHostCallback(
      user_ctx, new JniCallbackCall(promise, session, stream, false, nullptr),
      false);
}

void OnServiceConnectionTrampoline(void* user_ctx, a11_session_t* session,
                                   a11_wire_stream_t* stream,
                                   a11_promise_unit_t* promise) {
  DispatchHostCallback(
      user_ctx, new JniCallbackCall(promise, session, stream, false, nullptr),
      false);
}

void HostActionHandlerTrampoline(void* user_ctx, a11_action_t* action,
                                 a11_promise_unit_t* promise) {
  auto* ctx = static_cast<JniHostHandlerCtx*>(user_ctx);
  auto* inv = new JniInvocation(action, promise);
  if (ctx == nullptr) {
    a11_status_t err =
        inv->Complete(A11_STATUS_INTERNAL, {"missing host handler context", 28});
    a11_status_destroy(&err);
    delete inv;
    return;
  }
  auto queue = ctx->queue.lock();
  if (queue == nullptr) {
    a11_status_t err =
        inv->Complete(A11_STATUS_CANCELLED, {"attachment closed", 17});
    a11_status_destroy(&err);
    delete inv;
    return;
  }
  (void)queue->PushInvocation(ctx->token, inv);
}

template <typename T>
jlong ToHandle(T* ptr) {
  return static_cast<jlong>(reinterpret_cast<uintptr_t>(ptr));
}

template <typename T>
T* FromHandle(jlong handle) {
  return reinterpret_cast<T*>(static_cast<uintptr_t>(handle));
}

std::string FromJString(JNIEnv* env, jstring str) {
  if (str == nullptr) {
    return {};
  }
  const jsize utf_len = env->GetStringUTFLength(str);
  if (utf_len <= 0) {
    return {};
  }
  const char* chars = env->GetStringUTFChars(str, nullptr);
  if (chars == nullptr) {
    return {};
  }
  std::string out(chars, static_cast<size_t>(utf_len));
  env->ReleaseStringUTFChars(str, chars);
  return out;
}

// Stack-buffered ToJString avoids heap allocation for short strings (<= 255 B).
jstring ToJString(JNIEnv* env, a11_string_view_t view) {
  if (view.data == nullptr || view.size == 0) {
    return env->NewStringUTF("");
  }
  if (view.size < 256) {
    char stack_buf[256];
    std::memcpy(stack_buf, view.data, view.size);
    stack_buf[view.size] = '\0';
    return env->NewStringUTF(stack_buf);
  }
  std::string copy(view.data, view.size);
  return env->NewStringUTF(copy.c_str());
}

jbyteArray ToJByteArray(JNIEnv* env, a11_bytes_view_t view) {
  const jsize len = static_cast<jsize>(view.size);
  jbyteArray arr = env->NewByteArray(len);
  if (arr == nullptr) {
    return nullptr;
  }
  if (len > 0 && view.data != nullptr) {
    env->SetByteArrayRegion(arr, 0, len,
                            reinterpret_cast<const jbyte*>(view.data));
  }
  return arr;
}

// Stack-buffered jbyteArray reader avoids heap allocation for chunks <= 4 KiB.
template <typename Fn>
auto WithJByteArray(JNIEnv* env, jbyteArray arr, Fn&& fn) {
  if (arr == nullptr) {
    return fn(a11_bytes_view_t{nullptr, 0});
  }
  const jsize len = env->GetArrayLength(arr);
  if (len <= 0) {
    return fn(a11_bytes_view_t{nullptr, 0});
  }
  if (len <= 4096) {
    uint8_t stack_buf[4096];
    env->GetByteArrayRegion(arr, 0, len, reinterpret_cast<jbyte*>(stack_buf));
    return fn(a11_bytes_view_t{stack_buf, static_cast<size_t>(len)});
  }
  std::vector<uint8_t> heap_buf(static_cast<size_t>(len));
  env->GetByteArrayRegion(arr, 0, len,
                          reinterpret_cast<jbyte*>(heap_buf.data()));
  return fn(a11_bytes_view_t{heap_buf.data(), heap_buf.size()});
}

a11_string_view_t AsView(const std::string& s) {
  return {s.data(), s.size()};
}

template <typename Fn>
auto WithJStringView(JNIEnv* env, jstring str, Fn&& fn) {
  if (str == nullptr) {
    return fn(a11_string_view_t{nullptr, 0});
  }
  const jsize utf_len = env->GetStringUTFLength(str);
  if (utf_len <= 0) {
    return fn(a11_string_view_t{nullptr, 0});
  }
  if (utf_len < 128) {
    char stack_buf[128];
    env->GetStringUTFRegion(str, 0, env->GetStringLength(str), stack_buf);
    return fn(a11_string_view_t{stack_buf, static_cast<size_t>(utf_len)});
  }
  const std::string heap = FromJString(env, str);
  return fn(AsView(heap));
}

void ThrowStatus(JNIEnv* env, a11_status_t status) {
  if (a11_status_is_ok(status)) {
    return;
  }
  const jint code = a11_status_code(status);
  jstring msg = ToJString(env, a11_status_message(&status));
  a11_status_destroy(&status);
  if (g_exception_class != nullptr && g_exception_ctor != nullptr) {
    jobject ex = env->NewObject(g_exception_class, g_exception_ctor, code, msg);
    if (ex != nullptr) {
      env->Throw(static_cast<jthrowable>(ex));
      env->DeleteLocalRef(ex);
    }
  } else {
    jclass rt = env->FindClass("java/lang/RuntimeException");
    if (rt != nullptr) {
      const std::string text = FromJString(env, msg);
      env->ThrowNew(rt, text.c_str());
      env->DeleteLocalRef(rt);
    }
  }
  if (msg != nullptr) {
    env->DeleteLocalRef(msg);
  }
}

void WriteStartOut(JNIEnv* env, jlongArray out, jlong v0, jlong v1, jlong v2,
                   jlong v3) {
  if (out == nullptr) {
    return;
  }
  jlong vals[4] = {v0, v1, v2, v3};
  env->SetLongArrayRegion(out, 0, 4, vals);
}

template <typename StartFn>
void StartUnitOp(JNIEnv* env, jlongArray out, StartFn&& start_fn) {
  a11_future_unit_t stack_fut{};
  a11_status_t err = start_fn(&stack_fut);
  if (!a11_status_is_ok(err)) {
    ThrowStatus(env, err);
    return;
  }
  a11_status_t ready_st = A11_STATUS_OK_VALUE;
  if (a11_future_unit_try_get(&stack_fut, &ready_st)) {
    a11_future_unit_destroy(&stack_fut);
    if (!a11_status_is_ok(ready_st)) {
      ThrowStatus(env, ready_st);
      return;
    }
    WriteStartOut(env, out, kStartReadyOk, 0, 0, 0);
    return;
  }
  auto* op = new JniOp(JniOpKind::kUnit);
  std::memcpy(&op->u.unit, &stack_fut, sizeof(stack_fut));
  op->has_future = true;
  WriteStartOut(env, out, kStartPending, ToHandle(op), 0, 0);
}

template <typename CopyFn>
jstring CopyStringFromC(JNIEnv* env, CopyFn&& fn) {
  char stack_buf[256];
  size_t need = 0;
  a11_status_t st = fn(stack_buf, sizeof(stack_buf), &need);
  if (a11_status_is_ok(st)) {
    return ToJString(env, {stack_buf, need});
  }
  if (a11_status_code(st) != A11_STATUS_OUT_OF_RANGE) {
    ThrowStatus(env, st);
    return nullptr;
  }
  a11_status_destroy(&st);
  std::string heap(need + 1, '\0');
  st = fn(heap.data(), heap.size(), &need);
  if (!a11_status_is_ok(st)) {
    ThrowStatus(env, st);
    return nullptr;
  }
  return ToJString(env, {heap.data(), need});
}

bool AttachEnv(JNIEnv** out_env, bool* out_attached) {
  *out_env = nullptr;
  *out_attached = false;
  if (g_vm == nullptr) {
    return false;
  }
  const jint res =
      g_vm->GetEnv(reinterpret_cast<void**>(out_env), JNI_VERSION_1_6);
  if (res == JNI_OK) {
    return true;
  }
  if (res == JNI_EDETACHED) {
#if defined(__ANDROID__)
    if (g_vm->AttachCurrentThreadAsDaemon(out_env, nullptr) != JNI_OK) {
      return false;
    }
#else
    if (g_vm->AttachCurrentThreadAsDaemon(reinterpret_cast<void**>(out_env),
                                          nullptr) != JNI_OK) {
      return false;
    }
#endif
    *out_attached = true;
    return true;
  }
  return false;
}

int32_t AndroidTlsVerifyTrampoline(const uint8_t* const* der_certs,
                                   const size_t* der_lens, size_t cert_count,
                                   const char* hostname, size_t hostname_len,
                                   void*) {
  if (g_android_tls_verifier == nullptr ||
      g_android_tls_verify_method == nullptr || g_byte_array_class == nullptr) {
    return -1;
  }
  JNIEnv* env = nullptr;
  bool attached = false;
  if (!AttachEnv(&env, &attached)) {
    return -1;
  }
  int32_t result = -1;
  jobjectArray chain = env->NewObjectArray(static_cast<jsize>(cert_count),
                                           g_byte_array_class, nullptr);
  if (chain != nullptr) {
    bool ok = true;
    for (size_t i = 0; i < cert_count; ++i) {
      jbyteArray cert = ToJByteArray(env, {der_certs[i], der_lens[i]});
      if (cert == nullptr) {
        ok = false;
        break;
      }
      env->SetObjectArrayElement(chain, static_cast<jsize>(i), cert);
      env->DeleteLocalRef(cert);
    }
    jstring jhost = ToJString(env, {hostname, hostname_len});
    if (ok && jhost != nullptr) {
      const jboolean verified = env->CallBooleanMethod(
          g_android_tls_verifier, g_android_tls_verify_method, chain, jhost);
      if (!env->ExceptionCheck() && verified == JNI_TRUE) {
        result = 0;
      }
    }
    if (jhost != nullptr) {
      env->DeleteLocalRef(jhost);
    }
    env->DeleteLocalRef(chain);
  }
  if (env->ExceptionCheck()) {
    env->ExceptionClear();
    result = -1;
  }
  if (attached) {
    g_vm->DetachCurrentThread();
  }
  return result;
}

int32_t AndroidAudioDevicesTrampoline(a11_audio_device_info_t* out_devices,
                                      size_t cap, size_t* out_count, void*) {
  if (g_android_audio_provider == nullptr ||
      g_android_audio_list_method == nullptr) {
    return -1;
  }
  JNIEnv* env = nullptr;
  bool attached = false;
  if (!AttachEnv(&env, &attached)) {
    return -1;
  }
  int32_t rc = -1;
  auto* arr = static_cast<jobjectArray>(env->CallObjectMethod(
      g_android_audio_provider, g_android_audio_list_method));
  if (!env->ExceptionCheck() && arr != nullptr) {
    const jsize n = env->GetArrayLength(arr);
    const size_t take = std::min(cap, static_cast<size_t>(n));
    for (size_t i = 0; i < take; ++i) {
      auto* jstr =
          static_cast<jstring>(env->GetObjectArrayElement(arr, static_cast<jsize>(i)));
      const std::string line = FromJString(env, jstr);
      if (jstr != nullptr) {
        env->DeleteLocalRef(jstr);
      }
      // Encoded as "index|channels|sampleRate|default(0/1)|name"
      std::memset(&out_devices[i], 0, sizeof(out_devices[i]));
      out_devices[i].index = static_cast<int32_t>(i);
      out_devices[i].max_input_channels = 1;
      out_devices[i].default_sample_rate = 48000.0;
      out_devices[i].is_default_input = (i == 0);
      std::strncpy(out_devices[i].host_api, "AAudio",
                   sizeof(out_devices[i].host_api) - 1);
      size_t p1 = line.find('|');
      size_t p2 = p1 != std::string::npos ? line.find('|', p1 + 1) : p1;
      size_t p3 = p2 != std::string::npos ? line.find('|', p2 + 1) : p2;
      size_t p4 = p3 != std::string::npos ? line.find('|', p3 + 1) : p3;
      if (p4 != std::string::npos) {
        out_devices[i].index = static_cast<int32_t>(std::strtol(line.c_str(), nullptr, 10));
        out_devices[i].max_input_channels =
            static_cast<int32_t>(std::strtol(line.c_str() + p1 + 1, nullptr, 10));
        out_devices[i].default_sample_rate =
            std::strtod(line.c_str() + p2 + 1, nullptr);
        out_devices[i].is_default_input = (line[p3 + 1] == '1');
        const std::string name = line.substr(p4 + 1);
        std::strncpy(out_devices[i].name, name.c_str(),
                     sizeof(out_devices[i].name) - 1);
      } else {
        std::strncpy(out_devices[i].name, line.c_str(),
                     sizeof(out_devices[i].name) - 1);
      }
    }
    *out_count = take;
    env->DeleteLocalRef(arr);
    rc = 0;
  }
  if (env->ExceptionCheck()) {
    env->ExceptionClear();
    rc = -1;
  }
  if (attached) {
    g_vm->DetachCurrentThread();
  }
  return rc;
}

int32_t AndroidWebRenderTrampoline(a11_string_view_t url,
                                   a11_string_view_t user_agent,
                                   int32_t max_redirects,
                                   int64_t timeout_millis, bool include_image,
                                   a11_web_render_result_t* out_result, void*) {
  if (g_android_web_renderer == nullptr ||
      g_android_web_render_method == nullptr) {
    return -1;
  }
  JNIEnv* env = nullptr;
  bool attached = false;
  if (!AttachEnv(&env, &attached)) {
    return -1;
  }
  int32_t rc = -1;
  jstring jurl = ToJString(env, url);
  jstring jua = ToJString(env, user_agent);
  auto* arr = static_cast<jobjectArray>(env->CallObjectMethod(
      g_android_web_renderer, g_android_web_render_method, jurl, jua,
      static_cast<jint>(max_redirects), static_cast<jlong>(timeout_millis),
      static_cast<jboolean>(include_image ? JNI_TRUE : JNI_FALSE)));
  if (jurl != nullptr) {
    env->DeleteLocalRef(jurl);
  }
  if (jua != nullptr) {
    env->DeleteLocalRef(jua);
  }
  if (!env->ExceptionCheck() && arr != nullptr && env->GetArrayLength(arr) >= 4) {
    auto read_str = [&](jsize idx) {
      auto* s = static_cast<jstring>(env->GetObjectArrayElement(arr, idx));
      std::string val = FromJString(env, s);
      if (s != nullptr) {
        env->DeleteLocalRef(s);
      }
      return val;
    };
    const std::string status_str = read_str(0);
    const std::string final_url = read_str(1);
    const std::string html = read_str(2);
    const std::string text = read_str(3);
    out_result->status_code =
        static_cast<int32_t>(std::strtol(status_str.c_str(), nullptr, 10));
    (void)a11_owned_string_init(AsView(final_url), &out_result->final_url);
    (void)a11_owned_string_init(AsView(html), &out_result->html);
    (void)a11_owned_string_init(AsView(text), &out_result->text);
    (void)a11_owned_string_init({nullptr, 0}, &out_result->image_png);
    env->DeleteLocalRef(arr);
    rc = 0;
  }
  if (env->ExceptionCheck()) {
    env->ExceptionClear();
    rc = -1;
  }
  if (attached) {
    g_vm->DetachCurrentThread();
  }
  return rc;
}

}  // namespace

extern "C" {

JNIEXPORT jint JNICALL JNI_OnLoad(JavaVM* vm, void*) {
  g_vm = vm;
  JNIEnv* env = nullptr;
  if (vm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6) != JNI_OK) {
    return JNI_ERR;
  }
  jclass local_cls = env->FindClass("a11/A11Exception");
  if (local_cls != nullptr) {
    g_exception_class = static_cast<jclass>(env->NewGlobalRef(local_cls));
    g_exception_ctor = env->GetMethodID(g_exception_class, "<init>",
                                        "(ILjava/lang/String;)V");
    env->DeleteLocalRef(local_cls);
  } else {
    env->ExceptionClear();
  }
  jclass ba_cls = env->FindClass("[B");
  if (ba_cls != nullptr) {
    g_byte_array_class = static_cast<jclass>(env->NewGlobalRef(ba_cls));
    env->DeleteLocalRef(ba_cls);
  }
  jclass str_cls = env->FindClass("java/lang/String");
  if (str_cls != nullptr) {
    g_string_class = static_cast<jclass>(env->NewGlobalRef(str_cls));
    env->DeleteLocalRef(str_cls);
  }
  return JNI_VERSION_1_6;
}

JNIEXPORT void JNICALL JNI_OnUnload(JavaVM* vm, void*) {
  a11_set_android_tls_verifier(nullptr, nullptr);
  a11_set_android_audio_devices_provider(nullptr, nullptr);
  a11_set_platform_web_renderer(nullptr, nullptr);
  JNIEnv* env = nullptr;
  if (vm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6) == JNI_OK) {
    auto drop = [&](jobject& ref) {
      if (ref != nullptr) {
        env->DeleteGlobalRef(ref);
        ref = nullptr;
      }
    };
    drop(reinterpret_cast<jobject&>(g_exception_class));
    drop(reinterpret_cast<jobject&>(g_byte_array_class));
    drop(reinterpret_cast<jobject&>(g_string_class));
    drop(g_android_tls_verifier);
    drop(g_android_audio_provider);
    drop(g_android_web_renderer);
  }
  g_vm = nullptr;
}

/* --- ABI & diagnostics --------------------------------------------------- */

static a11_abi_info_t QueryAbiInfo() {
  a11_abi_info_t info{};
  info.struct_size = sizeof(info);
  a11_status_t st = a11_query_abi_info(&info);
  a11_status_destroy(&st);
  return info;
}

JNIEXPORT jint JNICALL Java_a11_internal_NativeApi_abiMajor(JNIEnv*, jclass) {
  return static_cast<jint>(QueryAbiInfo().abi_major);
}

JNIEXPORT jint JNICALL Java_a11_internal_NativeApi_abiMinor(JNIEnv*, jclass) {
  return static_cast<jint>(QueryAbiInfo().abi_minor);
}

JNIEXPORT jlong JNICALL Java_a11_internal_NativeApi_features(JNIEnv*, jclass) {
  return static_cast<jlong>(QueryAbiInfo().features);
}

JNIEXPORT jlong JNICALL Java_a11_internal_NativeApi_pageSize(JNIEnv*, jclass) {
  return static_cast<jlong>(QueryAbiInfo().page_size);
}

JNIEXPORT jstring JNICALL Java_a11_internal_NativeApi_targetOs(JNIEnv* env,
                                                               jclass) {
  const char* s = QueryAbiInfo().target_os;
  return env->NewStringUTF(s != nullptr ? s : "");
}

JNIEXPORT jstring JNICALL Java_a11_internal_NativeApi_targetArch(JNIEnv* env,
                                                                 jclass) {
  const char* s = QueryAbiInfo().target_arch;
  return env->NewStringUTF(s != nullptr ? s : "");
}

JNIEXPORT jlong JNICALL Java_a11_internal_NativeApi_liveHandleCount(JNIEnv*,
                                                                    jclass) {
  a11_handle_counters_t c{};
  c.struct_size = sizeof(c);
  a11_status_t st = a11_get_handle_counters(&c);
  a11_status_destroy(&st);
  return static_cast<jlong>(c.live_statuses + c.live_buffers + c.live_futures +
                            c.live_promises + c.live_runtime_handles);
}

/* --- Status -------------------------------------------------------------- */

JNIEXPORT jlong JNICALL Java_a11_internal_NativeApi_statusCreate(JNIEnv* env,
                                                                 jclass,
                                                                 jint code,
                                                                 jstring msg) {
  const std::string s = FromJString(env, msg);
  a11_status_t st = a11_status_make(static_cast<int32_t>(code), AsView(s));
  return static_cast<jlong>(st._opaque);
}

JNIEXPORT jint JNICALL Java_a11_internal_NativeApi_statusCode(JNIEnv*, jclass,
                                                              jlong handle) {
  a11_status_t st{static_cast<uintptr_t>(handle)};
  return static_cast<jint>(a11_status_code(st));
}

JNIEXPORT jstring JNICALL Java_a11_internal_NativeApi_statusMessage(
    JNIEnv* env, jclass, jlong handle) {
  a11_status_t st{static_cast<uintptr_t>(handle)};
  return ToJString(env, a11_status_message(&st));
}

JNIEXPORT void JNICALL Java_a11_internal_NativeApi_statusRelease(JNIEnv*,
                                                                 jclass,
                                                                 jlong handle) {
  a11_status_t st{static_cast<uintptr_t>(handle)};
  a11_status_destroy(&st);
}

/* --- Buffer & BufferBuilder ---------------------------------------------- */

JNIEXPORT jlong JNICALL
Java_a11_internal_NativeApi_bufferCreateCopy(JNIEnv* env, jclass,
                                             jbyteArray data) {
  auto* buf = new a11_buffer_t{};
  a11_status_t err = WithJByteArray(env, data, [&](a11_bytes_view_t view) {
    return a11_buffer_init_copy(view, buf);
  });
  if (!a11_status_is_ok(err)) {
    delete buf;
    ThrowStatus(env, err);
    return 0;
  }
  return ToHandle(buf);
}

JNIEXPORT jlong JNICALL Java_a11_internal_NativeApi_bufferSize(JNIEnv*, jclass,
                                                               jlong handle) {
  return static_cast<jlong>(a11_buffer_size(FromHandle<a11_buffer_t>(handle)));
}

JNIEXPORT jbyteArray JNICALL
Java_a11_internal_NativeApi_bufferCopyOut(JNIEnv* env, jclass, jlong handle) {
  const auto* buf = FromHandle<a11_buffer_t>(handle);
  const size_t sz = a11_buffer_size(buf);
  jbyteArray arr = env->NewByteArray(static_cast<jsize>(sz));
  if (arr == nullptr || sz == 0) {
    return arr;
  }
  void* raw = env->GetPrimitiveArrayCritical(arr, nullptr);
  if (raw == nullptr) {
    return nullptr;
  }
  a11_status_t err = a11_buffer_copy_to(buf, 0, static_cast<uint8_t*>(raw), sz);
  env->ReleasePrimitiveArrayCritical(arr, raw,
                                     a11_status_is_ok(err) ? 0 : JNI_ABORT);
  if (!a11_status_is_ok(err)) {
    ThrowStatus(env, err);
    return nullptr;
  }
  return arr;
}

JNIEXPORT jlong JNICALL Java_a11_internal_NativeApi_bufferSlice(
    JNIEnv* env, jclass, jlong handle, jlong offset, jlong length,
    jboolean detach) {
  if (offset < 0 || length < 0) {
    ThrowStatus(env, a11_status_make(A11_STATUS_INVALID_ARGUMENT,
                                     {"negative slice offset or length", 31}));
    return 0;
  }
  auto* slice = new a11_buffer_t{};
  a11_status_t err = a11_buffer_slice(
      FromHandle<a11_buffer_t>(handle), static_cast<size_t>(offset),
      static_cast<size_t>(length), detach == JNI_TRUE, slice);
  if (!a11_status_is_ok(err)) {
    delete slice;
    ThrowStatus(env, err);
    return 0;
  }
  return ToHandle(slice);
}

JNIEXPORT void JNICALL Java_a11_internal_NativeApi_bufferCopyTo(
    JNIEnv* env, jclass, jlong handle, jlong offset, jbyteArray dst,
    jint dst_offset, jint length) {
  if (dst == nullptr || offset < 0 || dst_offset < 0 || length < 0) {
    ThrowStatus(env, a11_status_make(A11_STATUS_INVALID_ARGUMENT,
                                     {"invalid bufferCopyTo arguments", 30}));
    return;
  }
  const jsize dst_len = env->GetArrayLength(dst);
  if (dst_offset > dst_len || length > dst_len - dst_offset) {
    ThrowStatus(env, a11_status_make(A11_STATUS_OUT_OF_RANGE,
                                     {"dst byte array range out of bounds", 34}));
    return;
  }
  if (length == 0) {
    return;
  }
  void* raw = env->GetPrimitiveArrayCritical(dst, nullptr);
  if (raw == nullptr) {
    return;
  }
  a11_status_t err = a11_buffer_copy_to(
      FromHandle<a11_buffer_t>(handle), static_cast<size_t>(offset),
      static_cast<uint8_t*>(raw) + static_cast<size_t>(dst_offset),
      static_cast<size_t>(length));
  env->ReleasePrimitiveArrayCritical(dst, raw,
                                     a11_status_is_ok(err) ? 0 : JNI_ABORT);
  if (!a11_status_is_ok(err)) {
    ThrowStatus(env, err);
  }
}

JNIEXPORT void JNICALL Java_a11_internal_NativeApi_bufferCopyToDirect(
    JNIEnv* env, jclass, jlong handle, jlong offset, jobject dst,
    jint dst_offset, jint length) {
  if (dst == nullptr || offset < 0 || dst_offset < 0 || length < 0) {
    ThrowStatus(env,
                a11_status_make(A11_STATUS_INVALID_ARGUMENT,
                                {"invalid bufferCopyToDirect arguments", 36}));
    return;
  }
  void* addr = env->GetDirectBufferAddress(dst);
  const jlong cap = env->GetDirectBufferCapacity(dst);
  if (addr == nullptr || cap < 0) {
    ThrowStatus(env, a11_status_make(A11_STATUS_INVALID_ARGUMENT,
                                     {"ByteBuffer must be direct", 25}));
    return;
  }
  if (static_cast<jlong>(dst_offset) > cap ||
      static_cast<jlong>(length) > cap - static_cast<jlong>(dst_offset)) {
    ThrowStatus(env,
                a11_status_make(A11_STATUS_OUT_OF_RANGE,
                                {"direct ByteBuffer range out of bounds", 37}));
    return;
  }
  if (length == 0) {
    return;
  }
  ThrowStatus(env,
              a11_buffer_copy_to(
                  FromHandle<a11_buffer_t>(handle), static_cast<size_t>(offset),
                  static_cast<uint8_t*>(addr) + static_cast<size_t>(dst_offset),
                  static_cast<size_t>(length)));
}

JNIEXPORT void JNICALL Java_a11_internal_NativeApi_bufferRelease(JNIEnv*,
                                                                 jclass,
                                                                 jlong handle) {
  auto* buf = FromHandle<a11_buffer_t>(handle);
  if (buf != nullptr) {
    a11_buffer_destroy(buf);
    delete buf;
  }
}

JNIEXPORT jlong JNICALL Java_a11_internal_NativeApi_builderCreate(JNIEnv* env,
                                                                  jclass,
                                                                  jlong hint) {
  auto* b = new a11_buffer_builder_t;
  a11_status_t err =
      a11_buffer_builder_init(hint > 0 ? static_cast<size_t>(hint) : 0, b);
  if (!a11_status_is_ok(err)) {
    delete b;
    ThrowStatus(env, err);
    return 0;
  }
  return ToHandle(b);
}

JNIEXPORT void JNICALL Java_a11_internal_NativeApi_builderAppend(
    JNIEnv* env, jclass, jlong handle, jbyteArray data) {
  if (data == nullptr) {
    return;
  }
  const jsize len = env->GetArrayLength(data);
  if (len <= 0) {
    return;
  }
  void* raw = env->GetPrimitiveArrayCritical(data, nullptr);
  if (raw == nullptr) {
    return;
  }
  a11_status_t err = a11_buffer_builder_append(
      FromHandle<a11_buffer_builder_t>(handle),
      {static_cast<const uint8_t*>(raw), static_cast<size_t>(len)});
  env->ReleasePrimitiveArrayCritical(data, raw, JNI_ABORT);
  if (!a11_status_is_ok(err)) {
    ThrowStatus(env, err);
  }
}

JNIEXPORT void JNICALL Java_a11_internal_NativeApi_builderAppendRange(
    JNIEnv* env, jclass, jlong handle, jbyteArray data, jint offset,
    jint length) {
  if (data == nullptr || offset < 0 || length < 0) {
    ThrowStatus(env,
                a11_status_make(A11_STATUS_INVALID_ARGUMENT,
                                {"invalid builderAppendRange arguments", 36}));
    return;
  }
  const jsize total = env->GetArrayLength(data);
  if (offset > total || length > total - offset) {
    ThrowStatus(env, a11_status_make(A11_STATUS_OUT_OF_RANGE,
                                     {"byte array range out of bounds", 30}));
    return;
  }
  if (length == 0) {
    return;
  }
  void* raw = env->GetPrimitiveArrayCritical(data, nullptr);
  if (raw == nullptr) {
    return;
  }
  a11_status_t err = a11_buffer_builder_append(
      FromHandle<a11_buffer_builder_t>(handle),
      {static_cast<const uint8_t*>(raw) + static_cast<size_t>(offset),
       static_cast<size_t>(length)});
  env->ReleasePrimitiveArrayCritical(data, raw, JNI_ABORT);
  if (!a11_status_is_ok(err)) {
    ThrowStatus(env, err);
  }
}

JNIEXPORT void JNICALL Java_a11_internal_NativeApi_builderAppendDirect(
    JNIEnv* env, jclass, jlong handle, jobject buf, jint offset, jint length) {
  if (buf == nullptr || offset < 0 || length < 0) {
    ThrowStatus(env,
                a11_status_make(A11_STATUS_INVALID_ARGUMENT,
                                {"invalid builderAppendDirect arguments", 37}));
    return;
  }
  void* addr = env->GetDirectBufferAddress(buf);
  const jlong cap = env->GetDirectBufferCapacity(buf);
  if (addr == nullptr || cap < 0) {
    ThrowStatus(env, a11_status_make(A11_STATUS_INVALID_ARGUMENT,
                                     {"ByteBuffer must be direct", 25}));
    return;
  }
  if (static_cast<jlong>(offset) > cap ||
      static_cast<jlong>(length) > cap - static_cast<jlong>(offset)) {
    ThrowStatus(env,
                a11_status_make(A11_STATUS_OUT_OF_RANGE,
                                {"direct ByteBuffer range out of bounds", 37}));
    return;
  }
  if (length == 0) {
    return;
  }
  ThrowStatus(env,
              a11_buffer_builder_append(
                  FromHandle<a11_buffer_builder_t>(handle),
                  {static_cast<const uint8_t*>(addr) + static_cast<size_t>(offset),
                   static_cast<size_t>(length)}));
}

JNIEXPORT void JNICALL Java_a11_internal_NativeApi_builderAppendMany(
    JNIEnv* env, jclass, jlong handle, jbyteArray flat_bytes, jintArray offsets,
    jintArray lengths) {
  if (flat_bytes == nullptr || offsets == nullptr || lengths == nullptr) {
    return;
  }
  const jsize n = env->GetArrayLength(lengths);
  if (n <= 0) {
    return;
  }
  if (env->GetArrayLength(offsets) < n) {
    ThrowStatus(env, a11_status_make(A11_STATUS_INVALID_ARGUMENT,
                                     {"offsets shorter than lengths", 28}));
    return;
  }
  const size_t count = static_cast<size_t>(n);
  jint stack_offs[256];
  jint stack_lens[256];
  std::vector<jint> heap_offs;
  std::vector<jint> heap_lens;
  jint* offs_ptr = stack_offs;
  jint* lens_ptr = stack_lens;
  if (count > 256) {
    heap_offs.resize(count);
    heap_lens.resize(count);
    offs_ptr = heap_offs.data();
    lens_ptr = heap_lens.data();
  }
  env->GetIntArrayRegion(offsets, 0, n, offs_ptr);
  env->GetIntArrayRegion(lengths, 0, n, lens_ptr);
  const jsize total_bytes = env->GetArrayLength(flat_bytes);
  for (size_t i = 0; i < count; ++i) {
    if (offs_ptr[i] < 0 || lens_ptr[i] < 0 || offs_ptr[i] > total_bytes ||
        lens_ptr[i] > total_bytes - offs_ptr[i]) {
      ThrowStatus(env, a11_status_make(A11_STATUS_OUT_OF_RANGE,
                                       {"appendMany slice out of bounds", 30}));
      return;
    }
  }
  void* raw = env->GetPrimitiveArrayCritical(flat_bytes, nullptr);
  if (raw == nullptr) {
    return;
  }
  auto* builder = FromHandle<a11_buffer_builder_t>(handle);
  const auto* base = static_cast<const uint8_t*>(raw);
  a11_status_t err = A11_STATUS_OK_VALUE;
  for (size_t i = 0; i < count; ++i) {
    const size_t len = static_cast<size_t>(lens_ptr[i]);
    if (len > 0) {
      err = a11_buffer_builder_append(
          builder, {base + static_cast<size_t>(offs_ptr[i]), len});
      if (!a11_status_is_ok(err)) {
        break;
      }
    }
  }
  env->ReleasePrimitiveArrayCritical(flat_bytes, raw, JNI_ABORT);
  if (!a11_status_is_ok(err)) {
    ThrowStatus(env, err);
  }
}

JNIEXPORT void JNICALL Java_a11_internal_NativeApi_builderAppendSlabs(
    JNIEnv* env, jclass, jlong handle, jbyteArray slab, jint count) {
  if (slab == nullptr || count <= 0) {
    return;
  }
  const jsize len = env->GetArrayLength(slab);
  if (len <= 0) {
    return;
  }
  void* raw = env->GetPrimitiveArrayCritical(slab, nullptr);
  if (raw == nullptr) {
    return;
  }
  auto* builder = FromHandle<a11_buffer_builder_t>(handle);
  const a11_bytes_view_t view{static_cast<const uint8_t*>(raw),
                              static_cast<size_t>(len)};
  a11_status_t err = A11_STATUS_OK_VALUE;
  for (jint i = 0; i < count; ++i) {
    err = a11_buffer_builder_append(builder, view);
    if (!a11_status_is_ok(err)) {
      break;
    }
  }
  env->ReleasePrimitiveArrayCritical(slab, raw, JNI_ABORT);
  if (!a11_status_is_ok(err)) {
    ThrowStatus(env, err);
  }
}

JNIEXPORT void JNICALL Java_a11_internal_NativeApi_builderAppendDirectSlabs(
    JNIEnv* env, jclass, jlong handle, jobject buf, jint offset, jint length,
    jint count) {
  if (buf == nullptr || offset < 0 || length < 0 || count < 0) {
    ThrowStatus(
        env, a11_status_make(A11_STATUS_INVALID_ARGUMENT,
                             {"invalid builderAppendDirectSlabs arguments",
                              42}));
    return;
  }
  void* addr = env->GetDirectBufferAddress(buf);
  const jlong cap = env->GetDirectBufferCapacity(buf);
  if (addr == nullptr || cap < 0) {
    ThrowStatus(env, a11_status_make(A11_STATUS_INVALID_ARGUMENT,
                                     {"ByteBuffer must be direct", 25}));
    return;
  }
  if (static_cast<jlong>(offset) > cap ||
      static_cast<jlong>(length) > cap - static_cast<jlong>(offset)) {
    ThrowStatus(env,
                a11_status_make(A11_STATUS_OUT_OF_RANGE,
                                {"direct ByteBuffer range out of bounds", 37}));
    return;
  }
  if (length == 0 || count == 0) {
    return;
  }
  auto* builder = FromHandle<a11_buffer_builder_t>(handle);
  const a11_bytes_view_t view{
      static_cast<const uint8_t*>(addr) + static_cast<size_t>(offset),
      static_cast<size_t>(length)};
  for (jint i = 0; i < count; ++i) {
    a11_status_t err = a11_buffer_builder_append(builder, view);
    if (!a11_status_is_ok(err)) {
      ThrowStatus(env, err);
      return;
    }
  }
}

JNIEXPORT jobject JNICALL Java_a11_internal_NativeApi_builderReserveDirect(
    JNIEnv* env, jclass, jlong handle, jint min_bytes, jint max_bytes) {
  if (min_bytes < 0 || max_bytes < 0) {
    ThrowStatus(env, a11_status_make(A11_STATUS_INVALID_ARGUMENT,
                                     {"negative reserve size", 21}));
    return nullptr;
  }
  uint8_t* writable = nullptr;
  size_t cap = 0;
  a11_status_t err = a11_buffer_builder_reserve(
      FromHandle<a11_buffer_builder_t>(handle), static_cast<size_t>(min_bytes),
      static_cast<size_t>(max_bytes), &writable, &cap);
  if (!a11_status_is_ok(err)) {
    ThrowStatus(env, err);
    return nullptr;
  }
  return env->NewDirectByteBuffer(writable, static_cast<jlong>(cap));
}

JNIEXPORT void JNICALL Java_a11_internal_NativeApi_builderAdvance(
    JNIEnv* env, jclass, jlong handle, jint written) {
  if (written < 0) {
    ThrowStatus(env, a11_status_make(A11_STATUS_INVALID_ARGUMENT,
                                     {"negative written size", 21}));
    return;
  }
  ThrowStatus(env, a11_buffer_builder_advance(
                       FromHandle<a11_buffer_builder_t>(handle),
                       static_cast<size_t>(written)));
}

JNIEXPORT void JNICALL Java_a11_internal_NativeApi_builderAppendDirectMany(
    JNIEnv* env, jclass, jlong handle, jobject buf, jintArray offsets,
    jintArray lengths) {
  if (buf == nullptr || offsets == nullptr || lengths == nullptr) {
    return;
  }
  const jsize n = env->GetArrayLength(lengths);
  if (n <= 0) {
    return;
  }
  if (env->GetArrayLength(offsets) < n) {
    ThrowStatus(env, a11_status_make(A11_STATUS_INVALID_ARGUMENT,
                                     {"offsets shorter than lengths", 28}));
    return;
  }
  void* addr = env->GetDirectBufferAddress(buf);
  const jlong cap = env->GetDirectBufferCapacity(buf);
  if (addr == nullptr || cap < 0) {
    ThrowStatus(env, a11_status_make(A11_STATUS_INVALID_ARGUMENT,
                                     {"ByteBuffer must be direct", 25}));
    return;
  }
  const size_t count = static_cast<size_t>(n);
  jint stack_offs[256];
  jint stack_lens[256];
  std::vector<jint> heap_offs;
  std::vector<jint> heap_lens;
  jint* offs_ptr = stack_offs;
  jint* lens_ptr = stack_lens;
  if (count > 256) {
    heap_offs.resize(count);
    heap_lens.resize(count);
    offs_ptr = heap_offs.data();
    lens_ptr = heap_lens.data();
  }
  env->GetIntArrayRegion(offsets, 0, n, offs_ptr);
  env->GetIntArrayRegion(lengths, 0, n, lens_ptr);
  for (size_t i = 0; i < count; ++i) {
    if (offs_ptr[i] < 0 || lens_ptr[i] < 0 ||
        static_cast<jlong>(offs_ptr[i]) > cap ||
        static_cast<jlong>(lens_ptr[i]) >
            cap - static_cast<jlong>(offs_ptr[i])) {
      ThrowStatus(env,
                  a11_status_make(A11_STATUS_OUT_OF_RANGE,
                                  {"appendDirectMany slice out of bounds", 36}));
      return;
    }
  }
  auto* builder = FromHandle<a11_buffer_builder_t>(handle);
  const auto* base = static_cast<const uint8_t*>(addr);
  for (size_t i = 0; i < count; ++i) {
    const size_t len = static_cast<size_t>(lens_ptr[i]);
    if (len > 0) {
      a11_status_t err = a11_buffer_builder_append(
          builder, {base + static_cast<size_t>(offs_ptr[i]), len});
      if (!a11_status_is_ok(err)) {
        ThrowStatus(env, err);
        return;
      }
    }
  }
}

JNIEXPORT void JNICALL Java_a11_internal_NativeApi_builderAppendDirectChunks(
    JNIEnv* env, jclass, jlong handle, jobject buf, jint offset,
    jint chunk_size, jint count) {
  if (buf == nullptr || offset < 0 || chunk_size < 0 || count < 0) {
    ThrowStatus(
        env, a11_status_make(A11_STATUS_INVALID_ARGUMENT,
                             {"invalid builderAppendDirectChunks arguments",
                              43}));
    return;
  }
  void* addr = env->GetDirectBufferAddress(buf);
  const jlong cap = env->GetDirectBufferCapacity(buf);
  if (addr == nullptr || cap < 0) {
    ThrowStatus(env, a11_status_make(A11_STATUS_INVALID_ARGUMENT,
                                     {"ByteBuffer must be direct", 25}));
    return;
  }
  const int64_t total_len =
      static_cast<int64_t>(chunk_size) * static_cast<int64_t>(count);
  if (static_cast<jlong>(offset) > cap ||
      total_len > static_cast<int64_t>(cap - static_cast<jlong>(offset))) {
    ThrowStatus(env,
                a11_status_make(A11_STATUS_OUT_OF_RANGE,
                                {"direct ByteBuffer range out of bounds", 37}));
    return;
  }
  if (chunk_size == 0 || count == 0) {
    return;
  }
  auto* builder = FromHandle<a11_buffer_builder_t>(handle);
  const auto* base =
      static_cast<const uint8_t*>(addr) + static_cast<size_t>(offset);
  const size_t step = static_cast<size_t>(chunk_size);
  for (jint i = 0; i < count; ++i) {
    a11_status_t err = a11_buffer_builder_append(
        builder, {base + static_cast<size_t>(i) * step, step});
    if (!a11_status_is_ok(err)) {
      ThrowStatus(env, err);
      return;
    }
  }
}

JNIEXPORT jlong JNICALL Java_a11_internal_NativeApi_builderFinishSliceCopyTo(
    JNIEnv* env, jclass, jlong handle, jlong slice_offset, jlong slice_length,
    jbyteArray dst, jint dst_offset, jboolean detach) {
  auto* b = FromHandle<a11_buffer_builder_t>(handle);
  if (dst == nullptr || slice_offset < 0 || slice_length < 0 ||
      dst_offset < 0) {
    if (b != nullptr) {
      a11_buffer_builder_destroy(b);
      delete b;
    }
    ThrowStatus(env,
                a11_status_make(A11_STATUS_INVALID_ARGUMENT,
                                {"invalid builderFinishSliceCopyTo arguments",
                                 42}));
    return 0;
  }
  const jsize dst_len = env->GetArrayLength(dst);
  if (dst_offset > dst_len || slice_length > dst_len - dst_offset) {
    if (b != nullptr) {
      a11_buffer_builder_destroy(b);
      delete b;
    }
    ThrowStatus(env, a11_status_make(A11_STATUS_OUT_OF_RANGE,
                                     {"dst byte array range out of bounds", 34}));
    return 0;
  }
  a11_buffer_t buf;
  a11_status_t err = a11_buffer_builder_commit(b, &buf);
  delete b;
  if (!a11_status_is_ok(err)) {
    ThrowStatus(env, err);
    return 0;
  }
  const size_t total = a11_buffer_size(&buf);
  a11_buffer_t slice;
  err = a11_buffer_slice(&buf, static_cast<size_t>(slice_offset),
                         static_cast<size_t>(slice_length), detach == JNI_TRUE,
                         &slice);
  if (!a11_status_is_ok(err)) {
    a11_buffer_destroy(&buf);
    ThrowStatus(env, err);
    return 0;
  }
  if (slice_length > 0) {
    void* raw = env->GetPrimitiveArrayCritical(dst, nullptr);
    if (raw == nullptr) {
      a11_buffer_destroy(&slice);
      a11_buffer_destroy(&buf);
      return 0;
    }
    err = a11_buffer_copy_to(
        &slice, 0,
        static_cast<uint8_t*>(raw) + static_cast<size_t>(dst_offset),
        static_cast<size_t>(slice_length));
    env->ReleasePrimitiveArrayCritical(dst, raw,
                                       a11_status_is_ok(err) ? 0 : JNI_ABORT);
  }
  a11_buffer_destroy(&slice);
  a11_buffer_destroy(&buf);
  if (!a11_status_is_ok(err)) {
    ThrowStatus(env, err);
    return 0;
  }
  return static_cast<jlong>(total);
}

JNIEXPORT jlong JNICALL
Java_a11_internal_NativeApi_builderFinishSliceCopyToDirect(
    JNIEnv* env, jclass, jlong handle, jlong slice_offset, jlong slice_length,
    jobject dst, jint dst_offset, jboolean detach) {
  auto* b = FromHandle<a11_buffer_builder_t>(handle);
  if (dst == nullptr || slice_offset < 0 || slice_length < 0 ||
      dst_offset < 0) {
    if (b != nullptr) {
      a11_buffer_builder_destroy(b);
      delete b;
    }
    ThrowStatus(
        env,
        a11_status_make(A11_STATUS_INVALID_ARGUMENT,
                        {"invalid builderFinishSliceCopyToDirect arguments",
                         48}));
    return 0;
  }
  void* addr = env->GetDirectBufferAddress(dst);
  const jlong cap = env->GetDirectBufferCapacity(dst);
  if (addr == nullptr || cap < 0) {
    if (b != nullptr) {
      a11_buffer_builder_destroy(b);
      delete b;
    }
    ThrowStatus(env, a11_status_make(A11_STATUS_INVALID_ARGUMENT,
                                     {"ByteBuffer must be direct", 25}));
    return 0;
  }
  if (static_cast<jlong>(dst_offset) > cap ||
      slice_length > cap - static_cast<jlong>(dst_offset)) {
    if (b != nullptr) {
      a11_buffer_builder_destroy(b);
      delete b;
    }
    ThrowStatus(env,
                a11_status_make(A11_STATUS_OUT_OF_RANGE,
                                {"direct ByteBuffer range out of bounds", 37}));
    return 0;
  }
  a11_buffer_t buf;
  a11_status_t err = a11_buffer_builder_commit(b, &buf);
  delete b;
  if (!a11_status_is_ok(err)) {
    ThrowStatus(env, err);
    return 0;
  }
  const size_t total = a11_buffer_size(&buf);
  a11_buffer_t slice;
  err = a11_buffer_slice(&buf, static_cast<size_t>(slice_offset),
                         static_cast<size_t>(slice_length), detach == JNI_TRUE,
                         &slice);
  if (!a11_status_is_ok(err)) {
    a11_buffer_destroy(&buf);
    ThrowStatus(env, err);
    return 0;
  }
  if (slice_length > 0) {
    err = a11_buffer_copy_to(
        &slice, 0,
        static_cast<uint8_t*>(addr) + static_cast<size_t>(dst_offset),
        static_cast<size_t>(slice_length));
  }
  a11_buffer_destroy(&slice);
  a11_buffer_destroy(&buf);
  if (!a11_status_is_ok(err)) {
    ThrowStatus(env, err);
    return 0;
  }
  return static_cast<jlong>(total);
}

JNIEXPORT jlong JNICALL Java_a11_internal_NativeApi_builderFinish(JNIEnv* env,
                                                                  jclass,
                                                                  jlong handle) {
  auto* b = FromHandle<a11_buffer_builder_t>(handle);
  auto* buf = new a11_buffer_t{};
  a11_status_t err = a11_buffer_builder_commit(b, buf);
  delete b;
  if (!a11_status_is_ok(err)) {
    delete buf;
    ThrowStatus(env, err);
    return 0;
  }
  return ToHandle(buf);
}

JNIEXPORT void JNICALL
Java_a11_internal_NativeApi_builderRelease(JNIEnv*, jclass, jlong handle) {
  auto* b = FromHandle<a11_buffer_builder_t>(handle);
  if (b != nullptr) {
    a11_buffer_builder_destroy(b);
    delete b;
  }
}

/* --- Attachment, Operations & Cancellation ------------------------------- */

JNIEXPORT jlong JNICALL Java_a11_internal_NativeApi_attachmentCreate(
    JNIEnv*, jclass, jlong max_events, jlong max_invocations) {
  auto* holder = new JniAttachmentHandle{std::make_shared<JniAttachmentQueue>(
      max_events > 0 ? static_cast<size_t>(max_events) : size_t{0},
      max_invocations > 0 ? static_cast<size_t>(max_invocations) : size_t{0})};
  return ToHandle(holder);
}

JNIEXPORT jint JNICALL Java_a11_internal_NativeApi_attachmentTakeBatch(
    JNIEnv* env, jclass, jlong handle, jlongArray out_buf, jint max_events,
    jlong timeout_nanos) {
  auto* holder = FromHandle<JniAttachmentHandle>(handle);
  if (holder == nullptr || holder->queue == nullptr || out_buf == nullptr ||
      max_events <= 0) {
    return 0;
  }
  const size_t cap = std::min<size_t>(static_cast<size_t>(max_events), 64);
  JniEvent events[64];
  const size_t count = holder->queue->TakeBatch(
      events, cap, static_cast<int64_t>(timeout_nanos));
  if (count == 0) {
    return 0;
  }
  jlong packed[64 * 8];
  for (size_t i = 0; i < count; ++i) {
    const JniEvent& ev = events[i];
    const size_t base = i * 8;
    jlong handle_val = 0;
    if (ev.kind == kEventHandlerInvoke) {
      handle_val = ToHandle(ev.invocation);
    } else if (ev.kind == kEventCallbackInvoke) {
      handle_val = ToHandle(ev.callback_call);
    } else if (ev.result_kind == kResultOptionalHandle) {
      handle_val = ev.present ? ToHandle(ev.chunk) : 0;
    } else if (ev.result_kind == kResultStatusValue) {
      handle_val = static_cast<jlong>(ev.status_value._opaque);
    } else if (ev.result_kind == kResultSemaphorePermit) {
      handle_val = ev.present ? ToHandle(ev.permit) : 0;
    } else if (ev.result_kind == kResultHttp2Client) {
      handle_val = ev.present ? ToHandle(ev.http2_client) : 0;
    }
    packed[base + 0] = ev.kind;
    packed[base + 1] = ev.result_kind;
    packed[base + 2] = static_cast<jlong>(ev.token);
    packed[base + 3] = static_cast<jlong>(ev.generation);
    packed[base + 4] = static_cast<jlong>(ev.error._opaque);
    packed[base + 5] = static_cast<jlong>(ev.scalar_i64);
    packed[base + 6] = handle_val;
    packed[base + 7] = ev.present ? 1L : 0L;
  }
  env->SetLongArrayRegion(out_buf, 0, static_cast<jsize>(count * 8), packed);
  return static_cast<jint>(count);
}

JNIEXPORT void JNICALL Java_a11_internal_NativeApi_attachmentShutdown(
    JNIEnv*, jclass, jlong handle) {
  auto* holder = FromHandle<JniAttachmentHandle>(handle);
  if (holder != nullptr && holder->queue != nullptr) {
    holder->queue->Shutdown();
  }
}

JNIEXPORT void JNICALL Java_a11_internal_NativeApi_attachmentRelease(
    JNIEnv*, jclass, jlong handle) {
  auto* holder = FromHandle<JniAttachmentHandle>(handle);
  if (holder != nullptr) {
    if (holder->queue != nullptr) {
      holder->queue->Shutdown();
    }
    delete holder;
  }
}

JNIEXPORT void JNICALL Java_a11_internal_NativeApi_opObserve(
    JNIEnv* env, jclass, jlong op_handle, jlong attachment, jlong token,
    jlong generation) {
  auto* op = FromHandle<JniOp>(op_handle);
  auto* att = FromHandle<JniAttachmentHandle>(attachment);
  if (op == nullptr || att == nullptr || att->queue == nullptr) {
    ThrowStatus(env, a11_status_make(A11_STATUS_INVALID_ARGUMENT,
                                     {"invalid op or attachment", 24}));
    return;
  }
  if (!op->has_future || op->observed.exchange(true, std::memory_order_acq_rel)) {
    return;
  }
  auto* ctx = new JniOnReadyCtx{att->queue, static_cast<uint64_t>(token),
                                static_cast<uint64_t>(generation)};
  switch (op->kind) {
    case JniOpKind::kUnit:
      a11_future_unit_on_ready(&op->u.unit, &OnReadyUnit, ctx);
      break;
    case JniOpKind::kStatus:
      a11_future_status_on_ready(&op->u.status, &OnReadyStatus, ctx);
      break;
    case JniOpKind::kInt64:
      a11_future_int64_on_ready(&op->u.i64, &OnReadyInt64, ctx);
      break;
    case JniOpKind::kOptionalChunk:
      a11_future_optional_chunk_on_ready(&op->u.opt_chunk,
                                         &OnReadyOptionalChunk, ctx);
      break;
    case JniOpKind::kSemaphorePermit:
      a11_future_semaphore_permit_on_ready(&op->u.sem_permit,
                                           &OnReadySemaphorePermit, ctx);
      break;
    case JniOpKind::kHttp2Client:
      a11_future_http2_client_on_ready(&op->u.http2_client,
                                       &OnReadyHttp2Client, ctx);
      break;
  }
}

JNIEXPORT void JNICALL Java_a11_internal_NativeApi_opCancel(JNIEnv* env, jclass,
                                                            jlong op_handle) {
  auto* op = FromHandle<JniOp>(op_handle);
  if (op == nullptr || !op->has_future) {
    return;
  }
  a11_status_t st = A11_STATUS_OK_VALUE;
  switch (op->kind) {
    case JniOpKind::kUnit:
      st = a11_future_unit_cancel(&op->u.unit);
      break;
    case JniOpKind::kStatus:
      st = a11_future_status_cancel(&op->u.status);
      break;
    case JniOpKind::kInt64:
      st = a11_future_int64_cancel(&op->u.i64);
      break;
    case JniOpKind::kOptionalChunk:
      st = a11_future_optional_chunk_cancel(&op->u.opt_chunk);
      break;
    case JniOpKind::kSemaphorePermit:
      st = a11_future_semaphore_permit_cancel(&op->u.sem_permit);
      break;
    case JniOpKind::kHttp2Client:
      st = a11_future_http2_client_cancel(&op->u.http2_client);
      break;
  }
  if (!a11_status_is_ok(st)) {
    const int32_t code = a11_status_code(st);
    if (code == A11_STATUS_UNIMPLEMENTED) {
      a11_status_destroy(&st);
      return;
    }
    ThrowStatus(env, st);
  }
}

JNIEXPORT void JNICALL Java_a11_internal_NativeApi_opRelease(JNIEnv*, jclass,
                                                             jlong op_handle) {
  delete FromHandle<JniOp>(op_handle);
}

JNIEXPORT jlong JNICALL Java_a11_internal_NativeApi_cancelSourceCreate(
    JNIEnv* env, jclass, jlong parent) {
  auto* src = new a11_cancellation_source_t{};
  a11_status_t err =
      parent != 0 ? a11_cancellation_source_init_linked(
                        FromHandle<a11_cancellation_source_t>(parent), src)
                  : a11_cancellation_source_init(src);
  if (!a11_status_is_ok(err)) {
    delete src;
    ThrowStatus(env, err);
    return 0;
  }
  return ToHandle(src);
}

JNIEXPORT void JNICALL Java_a11_internal_NativeApi_cancelSourceCancel(
    JNIEnv* env, jclass, jlong handle, jint code, jstring reason) {
  const std::string r = FromJString(env, reason);
  a11_cancellation_source_request_cancel(
      FromHandle<a11_cancellation_source_t>(handle), static_cast<int32_t>(code),
      AsView(r));
}

JNIEXPORT jboolean JNICALL Java_a11_internal_NativeApi_cancelSourceIsCancelled(
    JNIEnv*, jclass, jlong handle) {
  return a11_cancellation_source_is_cancelled(
             FromHandle<a11_cancellation_source_t>(handle))
             ? JNI_TRUE
             : JNI_FALSE;
}

JNIEXPORT void JNICALL Java_a11_internal_NativeApi_cancelSourceRelease(
    JNIEnv*, jclass, jlong handle) {
  auto* src = FromHandle<a11_cancellation_source_t>(handle);
  if (src != nullptr) {
    a11_cancellation_source_destroy(src);
    delete src;
  }
}

JNIEXPORT void JNICALL Java_a11_internal_NativeApi_sleepOpStart(
    JNIEnv* env, jclass, jlong delay_nanos, jlong cancel_source,
    jlongArray out) {
  StartUnitOp(env, out, [&](a11_future_unit_t* fut) {
    return a11_sleep_for(
        static_cast<int64_t>(delay_nanos),
        cancel_source != 0
            ? FromHandle<a11_cancellation_source_t>(cancel_source)
            : nullptr,
        fut);
  });
}

/* --- Invocation ---------------------------------------------------------- */

JNIEXPORT jstring JNICALL Java_a11_internal_NativeApi_invocationId(
    JNIEnv* env, jclass, jlong handle) {
  auto* inv = FromHandle<JniInvocation>(handle);
  if (inv == nullptr) {
    ThrowStatus(env, a11_status_make(A11_STATUS_INVALID_ARGUMENT,
                                     {"invocation is null", 18}));
    return nullptr;
  }
  std::lock_guard<std::mutex> lock(inv->mu);
  if (!inv->has_action) {
    return env->NewStringUTF("");
  }
  return CopyStringFromC(env, [&](char* dst, size_t cap, size_t* len) {
    return a11_action_get_id_copy(&inv->action, dst, cap, len);
  });
}

JNIEXPORT jlong JNICALL Java_a11_internal_NativeApi_invocationActionHandle(
    JNIEnv* env, jclass, jlong handle) {
  auto* inv = FromHandle<JniInvocation>(handle);
  if (inv == nullptr) {
    ThrowStatus(env, a11_status_make(A11_STATUS_INVALID_ARGUMENT,
                                     {"invocation is null", 18}));
    return 0;
  }
  a11_action_t* act = inv->TakeAction();
  if (act == nullptr) {
    ThrowStatus(env, a11_status_make(A11_STATUS_FAILED_PRECONDITION,
                                     {"invocation action already taken", 31}));
    return 0;
  }
  return ToHandle(act);
}

JNIEXPORT jlong JNICALL Java_a11_internal_NativeApi_invocationCancelSource(
    JNIEnv* env, jclass, jlong) {
  auto* src = new a11_cancellation_source_t{};
  a11_status_t err = a11_cancellation_source_init(src);
  if (!a11_status_is_ok(err)) {
    delete src;
    ThrowStatus(env, err);
    return 0;
  }
  return ToHandle(src);
}

JNIEXPORT void JNICALL Java_a11_internal_NativeApi_invocationComplete(
    JNIEnv* env, jclass, jlong handle, jint status_code, jstring msg) {
  auto* inv = FromHandle<JniInvocation>(handle);
  if (inv == nullptr) {
    return;
  }
  if (status_code == A11_STATUS_OK) {
    ThrowStatus(env, inv->Complete(A11_STATUS_OK, {nullptr, 0}));
    return;
  }
  a11_status_t st = WithJStringView(env, msg, [&](a11_string_view_t m) {
    return inv->Complete(static_cast<int32_t>(status_code), m);
  });
  ThrowStatus(env, st);
}

JNIEXPORT void JNICALL Java_a11_internal_NativeApi_invocationCompleteAndRelease(
    JNIEnv* env, jclass, jlong handle, jint status_code, jstring msg) {
  auto* inv = FromHandle<JniInvocation>(handle);
  if (inv == nullptr) {
    return;
  }
  a11_status_t st = A11_STATUS_OK_VALUE;
  if (status_code == A11_STATUS_OK) {
    st = inv->Complete(A11_STATUS_OK, {nullptr, 0});
  } else {
    st = WithJStringView(env, msg, [&](a11_string_view_t m) {
      return inv->Complete(static_cast<int32_t>(status_code), m);
    });
  }
  delete inv;
  ThrowStatus(env, st);
}

JNIEXPORT void JNICALL Java_a11_internal_NativeApi_invocationRelease(
    JNIEnv*, jclass, jlong handle) {
  delete FromHandle<JniInvocation>(handle);
}

/* --- Chunk & Codecs ------------------------------------------------------ */

JNIEXPORT jlong JNICALL Java_a11_internal_NativeApi_chunkCreate(
    JNIEnv* env, jclass, jbyteArray data, jstring mimetype) {
  const std::string mime = FromJString(env, mimetype);
  auto* c = new a11_chunk_t{};
  a11_status_t err = WithJByteArray(env, data, [&](a11_bytes_view_t view) {
    return a11_chunk_init(view, AsView(mime), nullptr, 0, c);
  });
  if (!a11_status_is_ok(err)) {
    delete c;
    ThrowStatus(env, err);
    return 0;
  }
  return ToHandle(c);
}

JNIEXPORT jbyteArray JNICALL
Java_a11_internal_NativeApi_chunkData(JNIEnv* env, jclass, jlong handle) {
  return ToJByteArray(env, a11_chunk_data(FromHandle<a11_chunk_t>(handle)));
}

JNIEXPORT jstring JNICALL
Java_a11_internal_NativeApi_chunkMimetype(JNIEnv* env, jclass, jlong handle) {
  return ToJString(env, a11_chunk_mimetype(FromHandle<a11_chunk_t>(handle)));
}

JNIEXPORT jbyteArray JNICALL
Java_a11_internal_NativeApi_chunkToMsgpack(JNIEnv* env, jclass, jlong handle) {
  uint8_t stack_buf[4096];
  size_t need = 0;
  a11_status_t err = a11_chunk_to_msgpack_copy(FromHandle<a11_chunk_t>(handle),
                                               stack_buf, sizeof(stack_buf),
                                               &need);
  if (a11_status_is_ok(err)) {
    return ToJByteArray(env, {stack_buf, need});
  }
  if (a11_status_code(err) != A11_STATUS_OUT_OF_RANGE) {
    ThrowStatus(env, err);
    return nullptr;
  }
  a11_status_destroy(&err);
  std::vector<uint8_t> heap(need);
  err = a11_chunk_to_msgpack_copy(FromHandle<a11_chunk_t>(handle), heap.data(),
                                  heap.size(), &need);
  if (!a11_status_is_ok(err)) {
    ThrowStatus(env, err);
    return nullptr;
  }
  return ToJByteArray(env, {heap.data(), need});
}

JNIEXPORT jlong JNICALL
Java_a11_internal_NativeApi_chunkFromMsgpack(JNIEnv* env, jclass,
                                             jbyteArray bytes) {
  auto* c = new a11_chunk_t{};
  a11_status_t err = WithJByteArray(env, bytes, [&](a11_bytes_view_t view) {
    return a11_chunk_from_msgpack(view, c);
  });
  if (!a11_status_is_ok(err)) {
    delete c;
    ThrowStatus(env, err);
    return 0;
  }
  return ToHandle(c);
}

JNIEXPORT jlong JNICALL Java_a11_internal_NativeApi_statusToChunk(JNIEnv* env,
                                                                  jclass,
                                                                  jint code,
                                                                  jstring msg) {
  const std::string m = FromJString(env, msg);
  a11_status_t st = a11_status_make(static_cast<int32_t>(code), AsView(m));
  auto* c = new a11_chunk_t{};
  a11_status_t err = a11_status_to_chunk(st, c);
  a11_status_destroy(&st);
  if (!a11_status_is_ok(err)) {
    delete c;
    ThrowStatus(env, err);
    return 0;
  }
  return ToHandle(c);
}

JNIEXPORT jboolean JNICALL
Java_a11_internal_NativeApi_chunkIsStatus(JNIEnv*, jclass, jlong handle) {
  return a11_chunk_is_status(FromHandle<a11_chunk_t>(handle)) ? JNI_TRUE
                                                              : JNI_FALSE;
}

JNIEXPORT jlong JNICALL
Java_a11_internal_NativeApi_chunkToStatus(JNIEnv* env, jclass, jlong handle) {
  a11_status_t decoded = A11_STATUS_OK_VALUE;
  a11_status_t err =
      a11_chunk_to_status(FromHandle<a11_chunk_t>(handle), &decoded);
  if (!a11_status_is_ok(err)) {
    ThrowStatus(env, err);
    return 0;
  }
  return static_cast<jlong>(decoded._opaque);
}

JNIEXPORT void JNICALL Java_a11_internal_NativeApi_chunkRelease(JNIEnv*, jclass,
                                                                jlong handle) {
  auto* c = FromHandle<a11_chunk_t>(handle);
  if (c != nullptr) {
    a11_chunk_destroy(c);
    delete c;
  }
}

/* --- Stores, NodeMap & AsyncNode ----------------------------------------- */

JNIEXPORT jlong JNICALL Java_a11_internal_NativeApi_sqliteStoreFactoryCreate(
    JNIEnv* env, jclass, jstring db_path) {
  const std::string path = FromJString(env, db_path);
  auto* factory = new a11_sqlite_chunk_store_factory_t{};
  a11_status_t err = a11_sqlite_chunk_store_factory_init(AsView(path), factory);
  if (!a11_status_is_ok(err)) {
    delete factory;
    ThrowStatus(env, err);
    return 0;
  }
  return ToHandle(factory);
}

JNIEXPORT void JNICALL Java_a11_internal_NativeApi_sqliteStoreFactoryRelease(
    JNIEnv*, jclass, jlong factory) {
  auto* f = FromHandle<a11_sqlite_chunk_store_factory_t>(factory);
  if (f != nullptr) {
    a11_sqlite_chunk_store_factory_destroy(f);
    delete f;
  }
}

JNIEXPORT jlong JNICALL Java_a11_internal_NativeApi_redisClientConnectUrl(
    JNIEnv* env, jclass, jstring url) {
  const std::string u = FromJString(env, url);
  auto* client = new a11_redis_client_t{};
  a11_status_t err = a11_redis_client_connect_url(AsView(u), client);
  if (!a11_status_is_ok(err)) {
    delete client;
    ThrowStatus(env, err);
    return 0;
  }
  return ToHandle(client);
}

JNIEXPORT void JNICALL Java_a11_internal_NativeApi_redisClientClose(
    JNIEnv* env, jclass, jlong client) {
  ThrowStatus(env,
              a11_redis_client_close(FromHandle<a11_redis_client_t>(client)));
}

JNIEXPORT void JNICALL Java_a11_internal_NativeApi_redisClientRelease(
    JNIEnv*, jclass, jlong client) {
  auto* c = FromHandle<a11_redis_client_t>(client);
  if (c != nullptr) {
    a11_redis_client_destroy(c);
    delete c;
  }
}

JNIEXPORT jlong JNICALL
Java_a11_internal_NativeApi_nodeMapCreateLocal(JNIEnv* env, jclass) {
  auto* nm = new a11_node_map_t{};
  a11_status_t err = a11_node_map_init(nm);
  if (!a11_status_is_ok(err)) {
    delete nm;
    ThrowStatus(env, err);
    return 0;
  }
  return ToHandle(nm);
}

JNIEXPORT jlong JNICALL
Java_a11_internal_NativeApi_nodeMapCreateWithSqliteFactory(JNIEnv* env, jclass,
                                                           jlong factory) {
  auto* nm = new a11_node_map_t{};
  a11_status_t err = a11_node_map_init_with_sqlite_factory(
      FromHandle<a11_sqlite_chunk_store_factory_t>(factory), nm);
  if (!a11_status_is_ok(err)) {
    delete nm;
    ThrowStatus(env, err);
    return 0;
  }
  return ToHandle(nm);
}

JNIEXPORT jlong JNICALL
Java_a11_internal_NativeApi_nodeMapCreateWithRedisClient(JNIEnv* env, jclass,
                                                         jlong client,
                                                         jstring key_prefix) {
  const std::string prefix = FromJString(env, key_prefix);
  auto* nm = new a11_node_map_t{};
  a11_status_t err = a11_node_map_init_with_redis_client(
      FromHandle<a11_redis_client_t>(client), AsView(prefix), nm);
  if (!a11_status_is_ok(err)) {
    delete nm;
    ThrowStatus(env, err);
    return 0;
  }
  return ToHandle(nm);
}

JNIEXPORT jlong JNICALL Java_a11_internal_NativeApi_nodeMapGet(JNIEnv* env,
                                                               jclass,
                                                               jlong map,
                                                               jstring id) {
  auto* node = new a11_async_node_t{};
  a11_status_t err = WithJStringView(env, id, [&](a11_string_view_t s) {
    return a11_node_map_get(FromHandle<a11_node_map_t>(map), s, node);
  });
  if (!a11_status_is_ok(err)) {
    delete node;
    ThrowStatus(env, err);
    return 0;
  }
  return ToHandle(node);
}

JNIEXPORT jlong JNICALL Java_a11_internal_NativeApi_nodeMapGetIfExists(
    JNIEnv* env, jclass, jlong map, jstring id) {
  const std::string s = FromJString(env, id);
  auto* node = new a11_async_node_t{};
  bool found = false;
  a11_status_t err = a11_node_map_get_if_exists(FromHandle<a11_node_map_t>(map),
                                                AsView(s), &found, node);
  if (!a11_status_is_ok(err) || !found) {
    delete node;
    ThrowStatus(env, err);
    return 0;
  }
  return ToHandle(node);
}

JNIEXPORT jboolean JNICALL Java_a11_internal_NativeApi_nodeMapContains(
    JNIEnv* env, jclass, jlong map, jstring id) {
  const std::string s = FromJString(env, id);
  return a11_node_map_contains(FromHandle<a11_node_map_t>(map), AsView(s))
             ? JNI_TRUE
             : JNI_FALSE;
}

JNIEXPORT jlong JNICALL Java_a11_internal_NativeApi_nodeMapSize(JNIEnv*, jclass,
                                                                jlong map) {
  return static_cast<jlong>(a11_node_map_size(FromHandle<a11_node_map_t>(map)));
}

JNIEXPORT void JNICALL Java_a11_internal_NativeApi_nodeMapRelease(JNIEnv*,
                                                                  jclass,
                                                                  jlong map) {
  auto* nm = FromHandle<a11_node_map_t>(map);
  if (nm != nullptr) {
    a11_node_map_destroy(nm);
    delete nm;
  }
}

JNIEXPORT jstring JNICALL Java_a11_internal_NativeApi_nodeId(JNIEnv* env,
                                                             jclass,
                                                             jlong node) {
  return CopyStringFromC(env, [&](char* dst, size_t cap, size_t* len) {
    return a11_async_node_get_id_copy(FromHandle<a11_async_node_t>(node), dst,
                                      cap, len);
  });
}

JNIEXPORT void JNICALL Java_a11_internal_NativeApi_nodePutChunkStart(
    JNIEnv* env, jclass, jlong node, jlong chunk, jboolean final_chunk,
    jlongArray out) {
  StartUnitOp(env, out, [&](a11_future_unit_t* fut) {
    return a11_async_node_put_chunk(FromHandle<a11_async_node_t>(node),
                                    FromHandle<a11_chunk_t>(chunk),
                                    final_chunk == JNI_TRUE, fut);
  });
}

JNIEXPORT void JNICALL Java_a11_internal_NativeApi_nodePutChunkMoveStart(
    JNIEnv* env, jclass, jlong node, jlong chunk, jboolean final_chunk,
    jlongArray out) {
  auto* c = FromHandle<a11_chunk_t>(chunk);
  StartUnitOp(env, out, [&](a11_future_unit_t* fut) {
    a11_status_t err = a11_async_node_put_chunk_move(
        FromHandle<a11_async_node_t>(node), c, final_chunk == JNI_TRUE, fut);
    if (c != nullptr) {
      a11_chunk_destroy(c);
      delete c;
    }
    return err;
  });
}

JNIEXPORT void JNICALL Java_a11_internal_NativeApi_nodePutChunksMoveStart(
    JNIEnv* env, jclass, jlong node, jlongArray chunk_handles, jint start_index,
    jint count, jboolean final_chunk, jlongArray out) {
  if (chunk_handles == nullptr || count <= 0 || start_index < 0) {
    WriteStartOut(env, out, kStartReadyOk, 0, 0, 0);
    return;
  }
  const jsize total = env->GetArrayLength(chunk_handles);
  if (start_index >= total) {
    WriteStartOut(env, out, kStartReadyOk, 0, 0, 0);
    return;
  }
  const size_t n = std::min<size_t>(static_cast<size_t>(count),
                                    static_cast<size_t>(total - start_index));
  jlong stack_handles[64];
  std::vector<jlong> heap_handles;
  jlong* handles = stack_handles;
  if (n > 64) {
    heap_handles.resize(n);
    handles = heap_handles.data();
  }
  env->GetLongArrayRegion(chunk_handles, start_index, static_cast<jsize>(n),
                          handles);

  auto* nptr = FromHandle<a11_async_node_t>(node);
  auto destroy_rest = [&](size_t from) {
    for (size_t k = from; k < n; ++k) {
      auto* rem = FromHandle<a11_chunk_t>(handles[k]);
      if (rem != nullptr) {
        a11_chunk_destroy(rem);
        delete rem;
      }
    }
  };

  size_t submitted = 0;
  for (size_t i = 0; i < n; ++i) {
    auto* c = FromHandle<a11_chunk_t>(handles[i]);
    const bool is_final = (final_chunk == JNI_TRUE && i + 1 == n);
    a11_future_unit_t stack_fut{};
    a11_status_t err =
        a11_async_node_put_chunk_move(nptr, c, is_final, &stack_fut);
    if (c != nullptr) {
      a11_chunk_destroy(c);
      delete c;
    }
    ++submitted;
    if (!a11_status_is_ok(err)) {
      destroy_rest(i + 1);
      ThrowStatus(env, err);
      return;
    }
    a11_status_t ready_st = A11_STATUS_OK_VALUE;
    if (a11_future_unit_try_get(&stack_fut, &ready_st)) {
      a11_future_unit_destroy(&stack_fut);
      if (!a11_status_is_ok(ready_st)) {
        destroy_rest(i + 1);
        ThrowStatus(env, ready_st);
        return;
      }
      continue;
    }
    auto* op = new JniOp(JniOpKind::kUnit);
    std::memcpy(&op->u.unit, &stack_fut, sizeof(stack_fut));
    op->has_future = true;
    WriteStartOut(env, out, kStartPending, ToHandle(op),
                  static_cast<jlong>(submitted), 0);
    return;
  }
  WriteStartOut(env, out, kStartReadyOk, 0, static_cast<jlong>(submitted), 0);
}

JNIEXPORT void JNICALL Java_a11_internal_NativeApi_nodePutBytesStart(
    JNIEnv* env, jclass, jlong node, jbyteArray data, jstring mimetype,
    jboolean final_chunk, jlongArray out) {
  StartUnitOp(env, out, [&](a11_future_unit_t* fut) {
    return WithJStringView(env, mimetype, [&](a11_string_view_t mime) {
      return WithJByteArray(env, data, [&](a11_bytes_view_t view) {
        return a11_async_node_put_bytes(FromHandle<a11_async_node_t>(node),
                                        view, mime, final_chunk == JNI_TRUE,
                                        fut);
      });
    });
  });
}

JNIEXPORT void JNICALL Java_a11_internal_NativeApi_nodeFinalizeStart(
    JNIEnv* env, jclass, jlong node, jboolean wait, jboolean close_writer,
    jlongArray out) {
  StartUnitOp(env, out, [&](a11_future_unit_t* fut) {
    return a11_async_node_finalize(FromHandle<a11_async_node_t>(node),
                                   wait == JNI_TRUE, close_writer == JNI_TRUE,
                                   fut);
  });
}

static a11_status_t RelocateChunkToHeap(a11_chunk_t* src,
                                        a11_chunk_t** out_heap) {
  auto* heap_chunk = new a11_chunk_t{};
#if defined(_LIBCPP_VERSION)
  std::memcpy(heap_chunk, src, sizeof(*heap_chunk));
  *out_heap = heap_chunk;
  return A11_STATUS_OK_VALUE;
#else
  a11_status_t err = a11_chunk_clone(src, heap_chunk);
  a11_chunk_destroy(src);
  if (!a11_status_is_ok(err)) {
    delete heap_chunk;
    *out_heap = nullptr;
    return err;
  }
  *out_heap = heap_chunk;
  return A11_STATUS_OK_VALUE;
#endif
}

JNIEXPORT void JNICALL Java_a11_internal_NativeApi_nodeNextChunkStart(
    JNIEnv* env, jclass, jlong node, jlong timeout_nanos, jlongArray out) {
  a11_future_optional_chunk_t stack_fut{};
  a11_status_t err = a11_async_node_next_chunk(
      FromHandle<a11_async_node_t>(node), static_cast<int64_t>(timeout_nanos),
      &stack_fut);
  if (!a11_status_is_ok(err)) {
    ThrowStatus(env, err);
    return;
  }
  a11_status_t ready_st = A11_STATUS_OK_VALUE;
  bool has_value = false;
  a11_chunk_t stack_chunk{};
  if (a11_future_optional_chunk_try_take(&stack_fut, &ready_st, &has_value,
                                         &stack_chunk)) {
    a11_future_optional_chunk_destroy(&stack_fut);
    if (!a11_status_is_ok(ready_st)) {
      if (has_value) {
        a11_chunk_destroy(&stack_chunk);
      }
      ThrowStatus(env, ready_st);
      return;
    }
    jlong chunk_handle = 0;
    if (has_value) {
      a11_chunk_t* heap_chunk = nullptr;
      err = RelocateChunkToHeap(&stack_chunk, &heap_chunk);
      if (!a11_status_is_ok(err)) {
        ThrowStatus(env, err);
        return;
      }
      chunk_handle = ToHandle(heap_chunk);
    }
    WriteStartOut(env, out, kStartReadyOk, 0, chunk_handle, has_value ? 1 : 0);
    return;
  }
  auto* op = new JniOp(JniOpKind::kOptionalChunk);
  std::memcpy(&op->u.opt_chunk, &stack_fut, sizeof(stack_fut));
  op->has_future = true;
  WriteStartOut(env, out, kStartPending, ToHandle(op), 0, 0);
}

JNIEXPORT void JNICALL Java_a11_internal_NativeApi_nodePollPendingChunk(
    JNIEnv* env, jclass, jlong pending_op, jlongArray out) {
  auto* op = FromHandle<JniOp>(pending_op);
  if (op == nullptr || !op->has_future) {
    WriteStartOut(env, out, kStartReadyOk, 0, 0, 0);
    return;
  }
  a11_status_t ready_st = A11_STATUS_OK_VALUE;
  bool has_value = false;
  a11_chunk_t stack_chunk{};
  if (a11_future_optional_chunk_try_take(&op->u.opt_chunk, &ready_st,
                                         &has_value, &stack_chunk)) {
    delete op;
    if (!a11_status_is_ok(ready_st)) {
      if (has_value) {
        a11_chunk_destroy(&stack_chunk);
      }
      ThrowStatus(env, ready_st);
      return;
    }
    jlong chunk_handle = 0;
    if (has_value) {
      a11_chunk_t* heap_chunk = nullptr;
      a11_status_t err = RelocateChunkToHeap(&stack_chunk, &heap_chunk);
      if (!a11_status_is_ok(err)) {
        ThrowStatus(env, err);
        return;
      }
      chunk_handle = ToHandle(heap_chunk);
    }
    WriteStartOut(env, out, kStartReadyOk, 0, chunk_handle, has_value ? 1 : 0);
    return;
  }
  WriteStartOut(env, out, kStartPending, pending_op, 0, 0);
}

JNIEXPORT void JNICALL Java_a11_internal_NativeApi_nodeTakeChunksStart(
    JNIEnv* env, jclass, jlong node, jlong pending_op, jint max_chunks,
    jlong timeout_nanos, jlongArray out_handles, jlongArray out_meta) {
  if (max_chunks <= 0 || out_handles == nullptr) {
    WriteStartOut(env, out_meta, kStartReadyOk, pending_op, 0, 0);
    return;
  }
  const jsize out_cap = env->GetArrayLength(out_handles);
  if (out_cap <= 0) {
    WriteStartOut(env, out_meta, kStartReadyOk, pending_op, 0, 0);
    return;
  }
  const size_t cap = std::min<size_t>(static_cast<size_t>(max_chunks),
                                      static_cast<size_t>(out_cap));
  a11_chunk_t stack_raw[64];
  std::vector<a11_chunk_t> heap_raw;
  a11_chunk_t* raw = stack_raw;
  if (cap > 64) {
    heap_raw.resize(cap);
    raw = heap_raw.data();
  }
  auto* nptr = FromHandle<a11_async_node_t>(node);
  size_t count = 0;
  bool eof = false;
  jlong next_pending_op = 0;

  if (pending_op != 0) {
    auto* op = FromHandle<JniOp>(pending_op);
    a11_status_t ready_st = A11_STATUS_OK_VALUE;
    bool has_value = false;
    if (a11_future_optional_chunk_try_take(&op->u.opt_chunk, &ready_st,
                                           &has_value, &raw[0])) {
      delete op;
      if (!a11_status_is_ok(ready_st)) {
        if (has_value) {
          a11_chunk_destroy(&raw[0]);
        }
        ThrowStatus(env, ready_st);
        return;
      }
      if (!has_value) {
        WriteStartOut(env, out_meta, kStartReadyOk, 0, 0, 1);
        return;
      }
      count = 1;
    } else {
      WriteStartOut(env, out_meta, kStartPending, pending_op, 0, 0);
      return;
    }
  }

  while (count < cap) {
    a11_future_optional_chunk_t stack_fut{};
    a11_status_t err = a11_async_node_next_chunk(
        nptr, static_cast<int64_t>(timeout_nanos), &stack_fut);
    if (!a11_status_is_ok(err)) {
      if (count > 0) {
        a11_chunk_destroy_batch(raw, count);
      }
      ThrowStatus(env, err);
      return;
    }
    a11_status_t ready_st = A11_STATUS_OK_VALUE;
    bool has_value = false;
    if (a11_future_optional_chunk_try_take(&stack_fut, &ready_st, &has_value,
                                           &raw[count])) {
      a11_future_optional_chunk_destroy(&stack_fut);
      if (!a11_status_is_ok(ready_st)) {
        if (has_value) {
          a11_chunk_destroy(&raw[count]);
        }
        if (count > 0) {
          a11_chunk_destroy_batch(raw, count);
        }
        ThrowStatus(env, ready_st);
        return;
      }
      if (!has_value) {
        eof = true;
        break;
      }
      ++count;
      continue;
    }
    auto* op = new JniOp(JniOpKind::kOptionalChunk);
    std::memcpy(&op->u.opt_chunk, &stack_fut, sizeof(stack_fut));
    op->has_future = true;
    next_pending_op = ToHandle(op);
    break;
  }

  if (count == 0) {
    if (next_pending_op != 0) {
      WriteStartOut(env, out_meta, kStartPending, next_pending_op, 0, 0);
    } else {
      WriteStartOut(env, out_meta, kStartReadyOk, 0, 0, 1);
    }
    return;
  }

  jlong stack_handles[64];
  std::vector<jlong> heap_handles;
  jlong* handles = stack_handles;
  if (count > 64) {
    heap_handles.resize(count);
    handles = heap_handles.data();
  }
  for (size_t i = 0; i < count; ++i) {
    a11_chunk_t* heap_chunk = nullptr;
    a11_status_t err = RelocateChunkToHeap(&raw[i], &heap_chunk);
    if (!a11_status_is_ok(err)) {
      for (size_t j = 0; j < i; ++j) {
        auto* prev = FromHandle<a11_chunk_t>(handles[j]);
        a11_chunk_destroy(prev);
        delete prev;
      }
      if (i + 1 < count) {
        a11_chunk_destroy_batch(&raw[i + 1], count - (i + 1));
      }
      if (next_pending_op != 0) {
        delete FromHandle<JniOp>(next_pending_op);
      }
      ThrowStatus(env, err);
      return;
    }
    handles[i] = ToHandle(heap_chunk);
  }
  env->SetLongArrayRegion(out_handles, 0, static_cast<jsize>(count), handles);
  WriteStartOut(env, out_meta, kStartReadyOk, next_pending_op,
                static_cast<jlong>(count), eof ? 1 : 0);
}

JNIEXPORT jint JNICALL Java_a11_internal_NativeApi_nodeFinishPendingChunks(
    JNIEnv* env, jclass, jlong node, jlong first_chunk_handle, jint max_chunks,
    jlong timeout_nanos, jlongArray out_handles, jlongArray out_meta) {
  if (first_chunk_handle == 0 || out_handles == nullptr || max_chunks <= 0) {
    WriteStartOut(env, out_meta, 0, 0, 0, 0);
    return 0;
  }
  const jsize out_cap = env->GetArrayLength(out_handles);
  if (out_cap <= 0) {
    auto* c = FromHandle<a11_chunk_t>(first_chunk_handle);
    a11_chunk_destroy(c);
    delete c;
    WriteStartOut(env, out_meta, 0, 0, 0, 0);
    return 0;
  }
  const size_t cap = std::min<size_t>(static_cast<size_t>(max_chunks),
                                      static_cast<size_t>(out_cap));
  jlong stack_handles[64];
  std::vector<jlong> heap_handles;
  jlong* handles = stack_handles;
  if (cap > 64) {
    heap_handles.resize(cap);
    handles = heap_handles.data();
  }
  handles[0] = first_chunk_handle;
  size_t total = 1;
  jlong next_pending_op = 0;
  auto* nptr = FromHandle<a11_async_node_t>(node);
  while (total < cap) {
    a11_future_optional_chunk_t stack_fut{};
    a11_status_t err = a11_async_node_next_chunk(
        nptr, static_cast<int64_t>(timeout_nanos), &stack_fut);
    if (!a11_status_is_ok(err)) {
      for (size_t j = 0; j < total; ++j) {
        auto* prev = FromHandle<a11_chunk_t>(handles[j]);
        a11_chunk_destroy(prev);
        delete prev;
      }
      ThrowStatus(env, err);
      return 0;
    }
    a11_status_t ready_st = A11_STATUS_OK_VALUE;
    bool has_value = false;
    a11_chunk_t stack_chunk{};
    if (a11_future_optional_chunk_try_take(&stack_fut, &ready_st, &has_value,
                                           &stack_chunk)) {
      a11_future_optional_chunk_destroy(&stack_fut);
      if (!a11_status_is_ok(ready_st)) {
        if (has_value) {
          a11_chunk_destroy(&stack_chunk);
        }
        for (size_t j = 0; j < total; ++j) {
          auto* prev = FromHandle<a11_chunk_t>(handles[j]);
          a11_chunk_destroy(prev);
          delete prev;
        }
        ThrowStatus(env, ready_st);
        return 0;
      }
      if (!has_value) {
        break;
      }
      a11_chunk_t* heap_chunk = nullptr;
      err = RelocateChunkToHeap(&stack_chunk, &heap_chunk);
      if (!a11_status_is_ok(err)) {
        for (size_t j = 0; j < total; ++j) {
          auto* prev = FromHandle<a11_chunk_t>(handles[j]);
          a11_chunk_destroy(prev);
          delete prev;
        }
        ThrowStatus(env, err);
        return 0;
      }
      handles[total++] = ToHandle(heap_chunk);
      continue;
    }
    auto* op = new JniOp(JniOpKind::kOptionalChunk);
    std::memcpy(&op->u.opt_chunk, &stack_fut, sizeof(stack_fut));
    op->has_future = true;
    next_pending_op = ToHandle(op);
    break;
  }
  env->SetLongArrayRegion(out_handles, 0, static_cast<jsize>(total), handles);
  WriteStartOut(env, out_meta, static_cast<jlong>(total), next_pending_op, 0,
                0);
  return static_cast<jint>(total);
}

static bool CopyChunksIntoDst(JNIEnv* env, const a11_chunk_t* first_opt,
                              const a11_chunk_t* extra, size_t extra_count,
                              jbyteArray dst_bytes, jintArray dst_lengths,
                              jint* out_count) {
  const size_t total_items = (first_opt != nullptr ? 1 : 0) + extra_count;
  jint stack_lens[64];
  a11_bytes_view_t stack_views[64];
  std::vector<jint> heap_lens;
  std::vector<a11_bytes_view_t> heap_views;
  jint* lens = stack_lens;
  a11_bytes_view_t* views = stack_views;
  if (total_items > 64) {
    heap_lens.resize(total_items);
    heap_views.resize(total_items);
    lens = heap_lens.data();
    views = heap_views.data();
  }
  size_t total_bytes = 0;
  size_t idx = 0;
  if (first_opt != nullptr) {
    const a11_bytes_view_t v = a11_chunk_data(first_opt);
    views[idx] = v;
    lens[idx++] = static_cast<jint>(v.size);
    total_bytes += v.size;
  }
  for (size_t i = 0; i < extra_count; ++i) {
    const a11_bytes_view_t v = a11_chunk_data(&extra[i]);
    views[idx] = v;
    lens[idx++] = static_cast<jint>(v.size);
    total_bytes += v.size;
  }
  const size_t dst_cap = static_cast<size_t>(env->GetArrayLength(dst_bytes));
  if (total_bytes > dst_cap) {
    return false;
  }
  env->SetIntArrayRegion(dst_lengths, 0, static_cast<jsize>(total_items), lens);
  if (total_bytes > 0) {
    void* dst = env->GetPrimitiveArrayCritical(dst_bytes, nullptr);
    if (dst != nullptr) {
      size_t off = 0;
      for (size_t i = 0; i < total_items; ++i) {
        if (views[i].size > 0 && views[i].data != nullptr) {
          std::memcpy(static_cast<uint8_t*>(dst) + off, views[i].data,
                      views[i].size);
          off += views[i].size;
        }
      }
      env->ReleasePrimitiveArrayCritical(dst_bytes, dst, 0);
    }
  }
  *out_count = static_cast<jint>(total_items);
  return true;
}

JNIEXPORT void JNICALL Java_a11_internal_NativeApi_nodeTakeBytesIntoStart(
    JNIEnv* env, jclass, jlong node, jlong pending_op, jint max_chunks,
    jlong timeout_nanos, jbyteArray dst_bytes, jintArray dst_lengths,
    jlongArray out_meta) {
  if (max_chunks <= 0 || dst_bytes == nullptr || dst_lengths == nullptr) {
    WriteStartOut(env, out_meta, kStartReadyOk, pending_op, 0, 0);
    return;
  }
  const jsize max_len_slots = env->GetArrayLength(dst_lengths);
  if (max_len_slots <= 0) {
    WriteStartOut(env, out_meta, kStartReadyOk, pending_op, 0, 0);
    return;
  }
  const size_t cap = std::min<size_t>(static_cast<size_t>(max_chunks),
                                      static_cast<size_t>(max_len_slots));
  a11_chunk_t stack_raw[64];
  std::vector<a11_chunk_t> heap_raw;
  a11_chunk_t* raw = stack_raw;
  if (cap > 64) {
    heap_raw.resize(cap);
    raw = heap_raw.data();
  }
  auto* nptr = FromHandle<a11_async_node_t>(node);
  size_t count = 0;
  bool eof = false;
  jlong next_pending_op = 0;

  if (pending_op != 0) {
    auto* op = FromHandle<JniOp>(pending_op);
    a11_status_t ready_st = A11_STATUS_OK_VALUE;
    bool has_value = false;
    if (a11_future_optional_chunk_try_take(&op->u.opt_chunk, &ready_st,
                                           &has_value, &raw[0])) {
      delete op;
      if (!a11_status_is_ok(ready_st)) {
        if (has_value) {
          a11_chunk_destroy(&raw[0]);
        }
        ThrowStatus(env, ready_st);
        return;
      }
      if (!has_value) {
        WriteStartOut(env, out_meta, kStartReadyOk, 0, -1, 1);
        return;
      }
      count = 1;
    } else {
      WriteStartOut(env, out_meta, kStartPending, pending_op, 0, 0);
      return;
    }
  }

  while (count < cap) {
    a11_future_optional_chunk_t stack_fut{};
    a11_status_t err = a11_async_node_next_chunk(
        nptr, static_cast<int64_t>(timeout_nanos), &stack_fut);
    if (!a11_status_is_ok(err)) {
      if (count > 0) {
        a11_chunk_destroy_batch(raw, count);
      }
      ThrowStatus(env, err);
      return;
    }
    a11_status_t ready_st = A11_STATUS_OK_VALUE;
    bool has_value = false;
    if (a11_future_optional_chunk_try_take(&stack_fut, &ready_st, &has_value,
                                           &raw[count])) {
      a11_future_optional_chunk_destroy(&stack_fut);
      if (!a11_status_is_ok(ready_st)) {
        if (has_value) {
          a11_chunk_destroy(&raw[count]);
        }
        if (count > 0) {
          a11_chunk_destroy_batch(raw, count);
        }
        ThrowStatus(env, ready_st);
        return;
      }
      if (!has_value) {
        eof = true;
        break;
      }
      ++count;
      continue;
    }
    auto* op = new JniOp(JniOpKind::kOptionalChunk);
    std::memcpy(&op->u.opt_chunk, &stack_fut, sizeof(stack_fut));
    op->has_future = true;
    next_pending_op = ToHandle(op);
    break;
  }

  if (count == 0) {
    if (next_pending_op != 0) {
      WriteStartOut(env, out_meta, kStartPending, next_pending_op, 0, 0);
    } else {
      WriteStartOut(env, out_meta, kStartReadyOk, 0, -1, 1);
    }
    return;
  }

  jint copied = 0;
  const bool ok =
      CopyChunksIntoDst(env, nullptr, raw, count, dst_bytes, dst_lengths,
                        &copied);
  a11_chunk_destroy_batch(raw, count);
  if (!ok) {
    if (next_pending_op != 0) {
      delete FromHandle<JniOp>(next_pending_op);
    }
    ThrowStatus(env, a11_status_make(A11_STATUS_OUT_OF_RANGE,
                                     {"dstBytes buffer too small", 25}));
    return;
  }
  WriteStartOut(env, out_meta, kStartReadyOk, next_pending_op,
                static_cast<jlong>(copied), eof ? 1 : 0);
}

JNIEXPORT jint JNICALL Java_a11_internal_NativeApi_nodeFinishPendingBytesInto(
    JNIEnv* env, jclass, jlong node, jlong chunk_handle, jint max_chunks,
    jlong timeout_nanos, jbyteArray dst_bytes, jintArray dst_lengths,
    jlongArray out_meta) {
  auto* first = FromHandle<a11_chunk_t>(chunk_handle);
  if (first == nullptr) {
    WriteStartOut(env, out_meta, -1, 0, 0, 0);
    return -1;
  }
  if (max_chunks <= 0 || dst_bytes == nullptr || dst_lengths == nullptr) {
    a11_chunk_destroy(first);
    delete first;
    WriteStartOut(env, out_meta, 0, 0, 0, 0);
    return 0;
  }
  const jsize max_len_slots = env->GetArrayLength(dst_lengths);
  if (max_len_slots <= 0) {
    a11_chunk_destroy(first);
    delete first;
    WriteStartOut(env, out_meta, 0, 0, 0, 0);
    return 0;
  }
  const size_t cap = std::min<size_t>(static_cast<size_t>(max_chunks),
                                      static_cast<size_t>(max_len_slots));
  a11_chunk_t stack_raw[64];
  std::vector<a11_chunk_t> heap_raw;
  a11_chunk_t* raw = stack_raw;
  size_t extra = 0;
  jlong next_pending_op = 0;
  if (cap > 1) {
    const size_t extra_cap = cap - 1;
    if (extra_cap > 64) {
      heap_raw.resize(extra_cap);
      raw = heap_raw.data();
    }
    auto* nptr = FromHandle<a11_async_node_t>(node);
    while (extra < extra_cap) {
      a11_future_optional_chunk_t stack_fut{};
      a11_status_t err = a11_async_node_next_chunk(
          nptr, static_cast<int64_t>(timeout_nanos), &stack_fut);
      if (!a11_status_is_ok(err)) {
        a11_chunk_destroy(first);
        delete first;
        if (extra > 0) {
          a11_chunk_destroy_batch(raw, extra);
        }
        ThrowStatus(env, err);
        return 0;
      }
      a11_status_t ready_st = A11_STATUS_OK_VALUE;
      bool has_value = false;
      if (a11_future_optional_chunk_try_take(&stack_fut, &ready_st, &has_value,
                                             &raw[extra])) {
        a11_future_optional_chunk_destroy(&stack_fut);
        if (!a11_status_is_ok(ready_st)) {
          if (has_value) {
            a11_chunk_destroy(&raw[extra]);
          }
          a11_chunk_destroy(first);
          delete first;
          if (extra > 0) {
            a11_chunk_destroy_batch(raw, extra);
          }
          ThrowStatus(env, ready_st);
          return 0;
        }
        if (!has_value) {
          break;
        }
        ++extra;
        continue;
      }
      auto* op = new JniOp(JniOpKind::kOptionalChunk);
      std::memcpy(&op->u.opt_chunk, &stack_fut, sizeof(stack_fut));
      op->has_future = true;
      next_pending_op = ToHandle(op);
      break;
    }
  }
  jint copied = 0;
  const bool ok =
      CopyChunksIntoDst(env, first, raw, extra, dst_bytes, dst_lengths,
                        &copied);
  a11_chunk_destroy(first);
  delete first;
  if (extra > 0) {
    a11_chunk_destroy_batch(raw, extra);
  }
  if (!ok) {
    if (next_pending_op != 0) {
      delete FromHandle<JniOp>(next_pending_op);
    }
    ThrowStatus(env, a11_status_make(A11_STATUS_OUT_OF_RANGE,
                                     {"dstBytes buffer too small", 25}));
    return 0;
  }
  WriteStartOut(env, out_meta, static_cast<jlong>(copied), next_pending_op, 0,
                0);
  return copied;
}

JNIEXPORT void JNICALL Java_a11_internal_NativeApi_nodePutBytesBatchStart(
    JNIEnv* env, jclass, jlong node, jobjectArray payloads, jint start_index,
    jstring mimetype, jboolean final_chunk, jlongArray out) {
  if (payloads == nullptr) {
    WriteStartOut(env, out, kStartReadyOk, 0, 0, 0);
    return;
  }
  const jsize total = env->GetArrayLength(payloads);
  if (start_index < 0 || start_index >= total) {
    WriteStartOut(env, out, kStartReadyOk, 0, 0, 0);
    return;
  }
  const std::string mime = FromJString(env, mimetype);
  const size_t count = static_cast<size_t>(total - start_index);
  std::vector<size_t> lengths(count, 0);
  size_t total_bytes = 0;
  for (size_t i = 0; i < count; ++i) {
    auto* elem = static_cast<jbyteArray>(env->GetObjectArrayElement(
        payloads, start_index + static_cast<jsize>(i)));
    if (elem != nullptr) {
      const jsize len = env->GetArrayLength(elem);
      if (len > 0) {
        lengths[i] = static_cast<size_t>(len);
        total_bytes += lengths[i];
      }
      env->DeleteLocalRef(elem);
    }
  }
  std::vector<uint8_t> flat(total_bytes);
  std::vector<a11_put_bytes_item_t> items(count);
  size_t offset = 0;
  for (size_t i = 0; i < count; ++i) {
    auto* elem = static_cast<jbyteArray>(env->GetObjectArrayElement(
        payloads, start_index + static_cast<jsize>(i)));
    const size_t len = lengths[i];
    if (elem != nullptr) {
      if (len > 0) {
        env->GetByteArrayRegion(
            elem, 0, static_cast<jsize>(len),
            reinterpret_cast<jbyte*>(flat.data() + offset));
      }
      env->DeleteLocalRef(elem);
    }
    items[i] = {};
    items[i].data = {len > 0 ? flat.data() + offset : nullptr, len};
    items[i].mimetype = AsView(mime);
    items[i].final_chunk = (final_chunk == JNI_TRUE && i + 1 == count);
    offset += len;
  }
  auto* op = new JniOp(JniOpKind::kUnit);
  size_t submitted = 0;
  bool has_pending = false;
  a11_status_t err = a11_async_node_put_bytes_batch(
      FromHandle<a11_async_node_t>(node), items.data(), items.size(),
      &submitted, &has_pending, &op->u.unit);
  if (!a11_status_is_ok(err)) {
    delete op;
    ThrowStatus(env, err);
    return;
  }
  if (has_pending) {
    op->has_future = true;
    WriteStartOut(env, out, kStartPending, ToHandle(op),
                  static_cast<jlong>(submitted), 0);
    return;
  }
  delete op;
  WriteStartOut(env, out, kStartReadyOk, 0, static_cast<jlong>(submitted), 0);
}

JNIEXPORT void JNICALL Java_a11_internal_NativeApi_nodePutBytesBatchFlatStart(
    JNIEnv* env, jclass, jlong node, jbyteArray flat_bytes, jintArray lengths,
    jint start_index, jint start_byte_offset, jstring mimetype,
    jboolean final_chunk, jlongArray out) {
  if (lengths == nullptr) {
    WriteStartOut(env, out, kStartReadyOk, 0, 0, 0);
    return;
  }
  const jsize total_items = env->GetArrayLength(lengths);
  if (start_index < 0 || start_index >= total_items || start_byte_offset < 0) {
    WriteStartOut(env, out, kStartReadyOk, 0, 0, 0);
    return;
  }
  const size_t count = static_cast<size_t>(total_items - start_index);

  jint stack_lens[256];
  std::vector<jint> heap_lens;
  jint* lens_ptr = stack_lens;
  if (count > 256) {
    heap_lens.resize(count);
    lens_ptr = heap_lens.data();
  }
  env->GetIntArrayRegion(lengths, start_index, static_cast<jsize>(count),
                         lens_ptr);

  size_t slice_bytes = 0;
  for (size_t i = 0; i < count; ++i) {
    if (lens_ptr[i] < 0) {
      ThrowStatus(env, a11_status_make(A11_STATUS_INVALID_ARGUMENT,
                                       {"negative batch item length", 26}));
      return;
    }
    slice_bytes += static_cast<size_t>(lens_ptr[i]);
  }
  const jsize total_flat =
      flat_bytes != nullptr ? env->GetArrayLength(flat_bytes) : 0;
  if (slice_bytes > 0 &&
      (flat_bytes == nullptr || start_byte_offset > total_flat ||
       slice_bytes > static_cast<size_t>(total_flat - start_byte_offset))) {
    ThrowStatus(env, a11_status_make(A11_STATUS_OUT_OF_RANGE,
                                     {"flat batch byte slice out of bounds",
                                      35}));
    return;
  }

  a11_put_bytes_item_t stack_items[256];
  std::vector<a11_put_bytes_item_t> heap_items;
  a11_put_bytes_item_t* items_ptr = stack_items;
  if (count > 256) {
    heap_items.resize(count);
    items_ptr = heap_items.data();
  }

  a11_future_unit_t stack_fut{};
  size_t submitted = 0;
  bool has_pending = false;
  a11_status_t err = WithJStringView(env, mimetype, [&](a11_string_view_t mime) {
    void* raw = nullptr;
    const uint8_t* data_ptr = nullptr;
    if (slice_bytes > 0) {
      raw = env->GetPrimitiveArrayCritical(flat_bytes, nullptr);
      if (raw == nullptr) {
        return a11_status_make(A11_STATUS_RESOURCE_EXHAUSTED,
                               {"failed to pin flatBytes", 23});
      }
      data_ptr = static_cast<const uint8_t*>(raw) +
                 static_cast<size_t>(start_byte_offset);
    }
    size_t off = 0;
    for (size_t i = 0; i < count; ++i) {
      const size_t len = static_cast<size_t>(lens_ptr[i]);
      items_ptr[i] = {};
      items_ptr[i].data = {len > 0 ? data_ptr + off : nullptr, len};
      items_ptr[i].mimetype = mime;
      items_ptr[i].final_chunk = (final_chunk == JNI_TRUE && i + 1 == count);
      off += len;
    }
    a11_status_t st = a11_async_node_put_bytes_batch(
        FromHandle<a11_async_node_t>(node), items_ptr, count, &submitted,
        &has_pending, &stack_fut);
    if (raw != nullptr) {
      env->ReleasePrimitiveArrayCritical(flat_bytes, raw, JNI_ABORT);
    }
    return st;
  });
  if (!a11_status_is_ok(err)) {
    ThrowStatus(env, err);
    return;
  }
  size_t bytes_submitted = 0;
  for (size_t i = 0; i < submitted; ++i) {
    bytes_submitted += static_cast<size_t>(lens_ptr[i]);
  }
  if (has_pending) {
    auto* op = new JniOp(JniOpKind::kUnit);
    std::memcpy(&op->u.unit, &stack_fut, sizeof(stack_fut));
    op->has_future = true;
    WriteStartOut(env, out, kStartPending, ToHandle(op),
                  static_cast<jlong>(submitted),
                  static_cast<jlong>(bytes_submitted));
    return;
  }
  WriteStartOut(env, out, kStartReadyOk, 0, static_cast<jlong>(submitted),
                static_cast<jlong>(bytes_submitted));
}

JNIEXPORT jlongArray JNICALL Java_a11_internal_NativeApi_nodeTryTakeChunks(
    JNIEnv* env, jclass, jlong node, jint max_chunks) {
  if (max_chunks <= 0) {
    return env->NewLongArray(0);
  }
  const size_t cap = static_cast<size_t>(max_chunks);
  a11_chunk_t stack_raw[64];
  std::vector<a11_chunk_t> heap_raw;
  a11_chunk_t* raw = stack_raw;
  if (cap > 64) {
    heap_raw.resize(cap);
    raw = heap_raw.data();
  }
  size_t count = 0;
  bool eof = false;
  a11_status_t err = a11_async_node_try_take_chunks(
      FromHandle<a11_async_node_t>(node), raw, cap, 0, &count, &eof, nullptr,
      nullptr);
  if (!a11_status_is_ok(err)) {
    ThrowStatus(env, err);
    return nullptr;
  }
  if (count == 0) {
    return env->NewLongArray(0);
  }
  jlong stack_handles[64];
  std::vector<jlong> heap_handles;
  jlong* handles = stack_handles;
  if (count > 64) {
    heap_handles.resize(count);
    handles = heap_handles.data();
  }
#if defined(_LIBCPP_VERSION)
  for (size_t i = 0; i < count; ++i) {
    auto* heap_chunk = new a11_chunk_t{};
    std::memcpy(heap_chunk, &raw[i], sizeof(*heap_chunk));
    handles[i] = ToHandle(heap_chunk);
  }
#else
  for (size_t i = 0; i < count; ++i) {
    auto* heap_chunk = new a11_chunk_t{};
    a11_status_t cerr = a11_chunk_clone(&raw[i], heap_chunk);
    if (!a11_status_is_ok(cerr)) {
      delete heap_chunk;
      for (size_t j = 0; j < i; ++j) {
        auto* prev = FromHandle<a11_chunk_t>(handles[j]);
        a11_chunk_destroy(prev);
        delete prev;
      }
      a11_chunk_destroy_batch(raw, count);
      ThrowStatus(env, cerr);
      return nullptr;
    }
    handles[i] = ToHandle(heap_chunk);
  }
  a11_chunk_destroy_batch(raw, count);
#endif
  jlongArray out = env->NewLongArray(static_cast<jsize>(count));
  if (out == nullptr) {
    for (size_t i = 0; i < count; ++i) {
      auto* c = FromHandle<a11_chunk_t>(handles[i]);
      a11_chunk_destroy(c);
      delete c;
    }
    return nullptr;
  }
  env->SetLongArrayRegion(out, 0, static_cast<jsize>(count), handles);
  return out;
}

JNIEXPORT jbyteArray JNICALL Java_a11_internal_NativeApi_nodeTryTakeBytes(
    JNIEnv* env, jclass, jlong node, jint max_chunks, jobjectArray out_lengths) {
  if (max_chunks <= 0) {
    return nullptr;
  }
  const size_t cap = static_cast<size_t>(max_chunks);
  a11_chunk_t stack_raw[64];
  std::vector<a11_chunk_t> heap_raw;
  a11_chunk_t* raw = stack_raw;
  if (cap > 64) {
    heap_raw.resize(cap);
    raw = heap_raw.data();
  }
  size_t count = 0;
  bool eof = false;
  a11_status_t err = a11_async_node_try_take_chunks(
      FromHandle<a11_async_node_t>(node), raw, cap, 0, &count, &eof, nullptr,
      nullptr);
  if (!a11_status_is_ok(err)) {
    ThrowStatus(env, err);
    return nullptr;
  }
  if (count == 0) {
    return nullptr;
  }
  jint stack_lens[64];
  std::vector<jint> heap_lens;
  jint* lens = stack_lens;
  if (count > 64) {
    heap_lens.resize(count);
    lens = heap_lens.data();
  }
  size_t total_bytes = 0;
  for (size_t i = 0; i < count; ++i) {
    const a11_bytes_view_t v = a11_chunk_data(&raw[i]);
    lens[i] = static_cast<jint>(v.size);
    total_bytes += v.size;
  }
  jintArray jlens = env->NewIntArray(static_cast<jsize>(count));
  if (jlens == nullptr) {
    a11_chunk_destroy_batch(raw, count);
    return nullptr;
  }
  env->SetIntArrayRegion(jlens, 0, static_cast<jsize>(count), lens);
  jbyteArray jdata = env->NewByteArray(static_cast<jsize>(total_bytes));
  if (jdata == nullptr) {
    env->DeleteLocalRef(jlens);
    a11_chunk_destroy_batch(raw, count);
    return nullptr;
  }
  if (total_bytes > 0) {
    void* dst = env->GetPrimitiveArrayCritical(jdata, nullptr);
    if (dst != nullptr) {
      size_t off = 0;
      for (size_t i = 0; i < count; ++i) {
        const a11_bytes_view_t v = a11_chunk_data(&raw[i]);
        if (v.size > 0 && v.data != nullptr) {
          std::memcpy(static_cast<uint8_t*>(dst) + off, v.data, v.size);
          off += v.size;
        }
      }
      env->ReleasePrimitiveArrayCritical(jdata, dst, 0);
    }
  }
  a11_chunk_destroy_batch(raw, count);
  if (out_lengths != nullptr && env->GetArrayLength(out_lengths) > 0) {
    env->SetObjectArrayElement(out_lengths, 0, jlens);
  }
  env->DeleteLocalRef(jlens);
  return jdata;
}

JNIEXPORT jint JNICALL Java_a11_internal_NativeApi_nodeTryTakeBytesInto(
    JNIEnv* env, jclass, jlong node, jint max_chunks, jbyteArray dst_bytes,
    jintArray dst_lengths) {
  if (max_chunks <= 0 || dst_bytes == nullptr || dst_lengths == nullptr) {
    return 0;
  }
  const jsize max_len_slots = env->GetArrayLength(dst_lengths);
  if (max_len_slots <= 0) {
    return 0;
  }
  const size_t cap = std::min<size_t>(static_cast<size_t>(max_chunks),
                                      static_cast<size_t>(max_len_slots));
  a11_chunk_t stack_raw[64];
  std::vector<a11_chunk_t> heap_raw;
  a11_chunk_t* raw = stack_raw;
  if (cap > 64) {
    heap_raw.resize(cap);
    raw = heap_raw.data();
  }
  size_t count = 0;
  bool eof = false;
  a11_status_t err = a11_async_node_try_take_chunks(
      FromHandle<a11_async_node_t>(node), raw, cap, 0, &count, &eof, nullptr,
      nullptr);
  if (!a11_status_is_ok(err)) {
    ThrowStatus(env, err);
    return 0;
  }
  if (count == 0) {
    return 0;
  }
  jint copied = 0;
  const bool ok =
      CopyChunksIntoDst(env, nullptr, raw, count, dst_bytes, dst_lengths,
                        &copied);
  a11_chunk_destroy_batch(raw, count);
  if (!ok) {
    ThrowStatus(env, a11_status_make(A11_STATUS_OUT_OF_RANGE,
                                     {"dstBytes buffer too small", 25}));
    return 0;
  }
  return copied;
}

JNIEXPORT void JNICALL Java_a11_internal_NativeApi_nodeDrainStart(
    JNIEnv* env, jclass, jlong node, jlongArray out) {
  StartUnitOp(env, out, [&](a11_future_unit_t* fut) {
    return a11_async_node_wait_for_buffer_to_drain(
        FromHandle<a11_async_node_t>(node), fut);
  });
}

JNIEXPORT void JNICALL
Java_a11_internal_NativeApi_nodeCancelReader(JNIEnv*, jclass, jlong node) {
  a11_async_node_cancel_reader(FromHandle<a11_async_node_t>(node));
}

JNIEXPORT void JNICALL Java_a11_internal_NativeApi_nodeAbort(
    JNIEnv* env, jclass, jlong node, jint code, jstring msg) {
  const std::string m = FromJString(env, msg);
  a11_status_t st = a11_status_make(static_cast<int32_t>(code), AsView(m));
  a11_async_node_abort_with_status(FromHandle<a11_async_node_t>(node), st);
  a11_status_destroy(&st);
}

JNIEXPORT void JNICALL Java_a11_internal_NativeApi_nodeClose(JNIEnv*, jclass,
                                                             jlong node) {
  a11_async_node_close(FromHandle<a11_async_node_t>(node));
}

JNIEXPORT void JNICALL Java_a11_internal_NativeApi_nodeRelease(JNIEnv*, jclass,
                                                               jlong node) {
  auto* n = FromHandle<a11_async_node_t>(node);
  if (n != nullptr) {
    a11_async_node_destroy(n);
    delete n;
  }
}

/* --- ActionSchema, ActionRegistry & Action ------------------------------- */

JNIEXPORT jlong JNICALL Java_a11_internal_NativeApi_schemaCreate(
    JNIEnv* env, jclass, jstring name, jstring desc) {
  const std::string n = FromJString(env, name);
  const std::string d = FromJString(env, desc);
  auto* s = new a11_action_schema_t{};
  a11_status_t err = a11_action_schema_init(AsView(n), AsView(d), s);
  if (!a11_status_is_ok(err)) {
    delete s;
    ThrowStatus(env, err);
    return 0;
  }
  return ToHandle(s);
}

JNIEXPORT void JNICALL Java_a11_internal_NativeApi_schemaAddInput(
    JNIEnv* env, jclass, jlong schema, jstring name, jstring type,
    jboolean required, jboolean unary) {
  const std::string n = FromJString(env, name);
  const std::string t = FromJString(env, type);
  ThrowStatus(env, a11_action_schema_add_input(
                       FromHandle<a11_action_schema_t>(schema), AsView(n),
                       AsView(t), required == JNI_TRUE, unary == JNI_TRUE));
}

JNIEXPORT void JNICALL Java_a11_internal_NativeApi_schemaAddOutput(
    JNIEnv* env, jclass, jlong schema, jstring name, jstring type,
    jboolean required, jboolean unary) {
  const std::string n = FromJString(env, name);
  const std::string t = FromJString(env, type);
  ThrowStatus(env, a11_action_schema_add_output(
                       FromHandle<a11_action_schema_t>(schema), AsView(n),
                       AsView(t), required == JNI_TRUE, unary == JNI_TRUE));
}

JNIEXPORT void JNICALL
Java_a11_internal_NativeApi_schemaRelease(JNIEnv*, jclass, jlong schema) {
  auto* s = FromHandle<a11_action_schema_t>(schema);
  if (s != nullptr) {
    a11_action_schema_destroy(s);
    delete s;
  }
}

JNIEXPORT jlong JNICALL
Java_a11_internal_NativeApi_registryCreate(JNIEnv* env, jclass) {
  auto* r = new a11_action_registry_t{};
  a11_status_t err = a11_action_registry_init(r);
  if (!a11_status_is_ok(err)) {
    delete r;
    ThrowStatus(env, err);
    return 0;
  }
  return ToHandle(r);
}

JNIEXPORT void JNICALL Java_a11_internal_NativeApi_registryRegisterHost(
    JNIEnv* env, jclass, jlong reg, jlong schema, jlong att, jlong token) {
  auto* holder = FromHandle<JniAttachmentHandle>(att);
  if (holder == nullptr || holder->queue == nullptr) {
    ThrowStatus(env, a11_status_make(A11_STATUS_INVALID_ARGUMENT,
                                     {"attachment is null", 18}));
    return;
  }
  auto* ctx = new JniHostHandlerCtx{holder->queue, static_cast<uint64_t>(token)};
  ThrowStatus(env, a11_action_registry_register_handler(
                       FromHandle<a11_action_registry_t>(reg),
                       FromHandle<a11_action_schema_t>(schema),
                       &HostActionHandlerTrampoline, ctx,
                       &DestroyHostHandlerCtx));
}

JNIEXPORT void JNICALL Java_a11_internal_NativeApi_registryRegisterFlowStdlib(
    JNIEnv* env, jclass, jlong reg, jstring root_dir, jboolean writable) {
  const std::string r = FromJString(env, root_dir);
  ThrowStatus(env, a11_register_flow_actions(
                       FromHandle<a11_action_registry_t>(reg), AsView(r),
                       writable == JNI_TRUE));
}

JNIEXPORT void JNICALL Java_a11_internal_NativeApi_registryUnregister(
    JNIEnv* env, jclass, jlong reg, jstring name) {
  const std::string n = FromJString(env, name);
  ThrowStatus(env, a11_action_registry_unregister(
                       FromHandle<a11_action_registry_t>(reg), AsView(n)));
}

JNIEXPORT jboolean JNICALL Java_a11_internal_NativeApi_registryIsRegistered(
    JNIEnv* env, jclass, jlong reg, jstring name) {
  const std::string n = FromJString(env, name);
  return a11_action_registry_is_registered(
             FromHandle<a11_action_registry_t>(reg), AsView(n))
             ? JNI_TRUE
             : JNI_FALSE;
}

JNIEXPORT jlong JNICALL Java_a11_internal_NativeApi_registryMakeAction(
    JNIEnv* env, jclass, jlong reg, jstring action_name, jstring action_id,
    jlong node_map, jlong stream, jlong session) {
  auto* act = new a11_action_t{};
  a11_status_t err = WithJStringView(env, action_name, [&](a11_string_view_t n) {
    return WithJStringView(env, action_id, [&](a11_string_view_t id) {
      return a11_action_registry_make_action(
          FromHandle<a11_action_registry_t>(reg), n, id,
          FromHandle<a11_node_map_t>(node_map),
          FromHandle<a11_wire_stream_t>(stream),
          FromHandle<a11_session_t>(session), act);
    });
  });
  if (!a11_status_is_ok(err)) {
    delete act;
    ThrowStatus(env, err);
    return 0;
  }
  return ToHandle(act);
}

JNIEXPORT void JNICALL
Java_a11_internal_NativeApi_registryRelease(JNIEnv*, jclass, jlong reg) {
  auto* r = FromHandle<a11_action_registry_t>(reg);
  if (r != nullptr) {
    a11_action_registry_destroy(r);
    delete r;
  }
}

JNIEXPORT jstring JNICALL Java_a11_internal_NativeApi_actionId(JNIEnv* env,
                                                               jclass,
                                                               jlong action) {
  return CopyStringFromC(env, [&](char* dst, size_t cap, size_t* len) {
    return a11_action_get_id_copy(FromHandle<a11_action_t>(action), dst, cap,
                                  len);
  });
}

JNIEXPORT jstring JNICALL Java_a11_internal_NativeApi_actionName(JNIEnv* env,
                                                                 jclass,
                                                                 jlong action) {
  return CopyStringFromC(env, [&](char* dst, size_t cap, size_t* len) {
    return a11_action_get_name_copy(FromHandle<a11_action_t>(action), dst, cap,
                                    len);
  });
}

JNIEXPORT jlong JNICALL Java_a11_internal_NativeApi_actionGetInput(
    JNIEnv* env, jclass, jlong action, jstring port) {
  auto* node = new a11_async_node_t{};
  a11_status_t err = WithJStringView(env, port, [&](a11_string_view_t p) {
    return a11_action_get_input(FromHandle<a11_action_t>(action), p, node);
  });
  if (!a11_status_is_ok(err)) {
    delete node;
    ThrowStatus(env, err);
    return 0;
  }
  return ToHandle(node);
}

JNIEXPORT jlong JNICALL Java_a11_internal_NativeApi_actionGetOutput(
    JNIEnv* env, jclass, jlong action, jstring port) {
  auto* node = new a11_async_node_t{};
  a11_status_t err = WithJStringView(env, port, [&](a11_string_view_t p) {
    return a11_action_get_output(FromHandle<a11_action_t>(action), p, node);
  });
  if (!a11_status_is_ok(err)) {
    delete node;
    ThrowStatus(env, err);
    return 0;
  }
  return ToHandle(node);
}

JNIEXPORT void JNICALL Java_a11_internal_NativeApi_actionRunStart(
    JNIEnv* env, jclass, jlong action, jlongArray out) {
  a11_status_t err = a11_action_run(FromHandle<a11_action_t>(action));
  if (!a11_status_is_ok(err)) {
    ThrowStatus(env, err);
    return;
  }
  WriteStartOut(env, out, kStartReadyOk, 0, 0, 0);
}

JNIEXPORT void JNICALL Java_a11_internal_NativeApi_actionCallStart(
    JNIEnv* env, jclass, jlong action, jlongArray out) {
  StartUnitOp(env, out, [&](a11_future_unit_t* fut) {
    return a11_action_call(FromHandle<a11_action_t>(action), fut);
  });
}

JNIEXPORT void JNICALL Java_a11_internal_NativeApi_actionWaitDispatchStart(
    JNIEnv* env, jclass, jlong action, jlongArray out) {
  auto* op = new JniOp(JniOpKind::kStatus);
  a11_status_t err = a11_action_wait_for_dispatch(
      FromHandle<a11_action_t>(action), &op->u.status);
  if (!a11_status_is_ok(err)) {
    delete op;
    ThrowStatus(env, err);
    return;
  }
  op->has_future = true;
  a11_status_t outer_st = A11_STATUS_OK_VALUE;
  a11_status_t inner_st = A11_STATUS_OK_VALUE;
  if (a11_future_status_try_get(&op->u.status, &outer_st, &inner_st)) {
    delete op;
    if (!a11_status_is_ok(outer_st)) {
      a11_status_destroy(&inner_st);
      ThrowStatus(env, outer_st);
      return;
    }
    WriteStartOut(env, out, kStartReadyOk, 0,
                  static_cast<jlong>(inner_st._opaque),
                  !a11_status_is_ok(inner_st) ? 1 : 0);
    return;
  }
  WriteStartOut(env, out, kStartPending, ToHandle(op), 0, 0);
}

JNIEXPORT void JNICALL Java_a11_internal_NativeApi_actionWaitStart(
    JNIEnv* env, jclass, jlong action, jlongArray out) {
  StartUnitOp(env, out, [&](a11_future_unit_t* fut) {
    return a11_action_wait(FromHandle<a11_action_t>(action), fut);
  });
}

JNIEXPORT void JNICALL Java_a11_internal_NativeApi_actionWaitCleanupStart(
    JNIEnv* env, jclass, jlong action, jlongArray out) {
  StartUnitOp(env, out, [&](a11_future_unit_t* fut) {
    return a11_action_wait_for_cleanup(FromHandle<a11_action_t>(action), fut);
  });
}

JNIEXPORT void JNICALL Java_a11_internal_NativeApi_actionCancel(JNIEnv* env,
                                                                jclass,
                                                                jlong action) {
  ThrowStatus(env, a11_action_cancel(FromHandle<a11_action_t>(action)));
}

JNIEXPORT void JNICALL
Java_a11_internal_NativeApi_actionRelease(JNIEnv*, jclass, jlong action) {
  auto* a = FromHandle<a11_action_t>(action);
  if (a != nullptr) {
    a11_action_destroy(a);
    delete a;
  }
}

/* --- WireStream, Session & WebSocketServer ------------------------------- */

JNIEXPORT jlongArray JNICALL
Java_a11_internal_NativeApi_wireStreamCreateInProcessPair(JNIEnv* env, jclass) {
  auto* first = new a11_wire_stream_t{};
  auto* second = new a11_wire_stream_t{};
  a11_status_t err = a11_in_process_wire_stream_create_pair(first, second);
  if (!a11_status_is_ok(err)) {
    delete first;
    delete second;
    ThrowStatus(env, err);
    return nullptr;
  }
  jlongArray arr = env->NewLongArray(2);
  jlong vals[2] = {ToHandle(first), ToHandle(second)};
  env->SetLongArrayRegion(arr, 0, 2, vals);
  return arr;
}

JNIEXPORT jlong JNICALL Java_a11_internal_NativeApi_wireStreamCreateWebsocket(
    JNIEnv* env, jclass, jstring url, jstring ca_pem, jboolean verify_peer) {
  const std::string u = FromJString(env, url);
  const std::string ca = FromJString(env, ca_pem);
  auto* s = new a11_wire_stream_t{};
  a11_status_t err = a11_websocket_wire_stream_create_client(
      AsView(u), AsView(ca), verify_peer == JNI_TRUE, s);
  if (!a11_status_is_ok(err)) {
    delete s;
    ThrowStatus(env, err);
    return 0;
  }
  return ToHandle(s);
}

JNIEXPORT jlong JNICALL Java_a11_internal_NativeApi_wireStreamCreateTcp(
    JNIEnv* env, jclass, jstring host, jint port, jboolean compact) {
  const std::string h = FromJString(env, host);
  auto* s = new a11_wire_stream_t{};
  a11_status_t err = a11_tcp_wire_stream_create_client(
      AsView(h), static_cast<uint16_t>(port), compact == JNI_TRUE, s);
  if (!a11_status_is_ok(err)) {
    delete s;
    ThrowStatus(env, err);
    return 0;
  }
  return ToHandle(s);
}

JNIEXPORT jlong JNICALL Java_a11_internal_NativeApi_wireStreamCreateUdp(
    JNIEnv* env, jclass, jstring host, jint port, jboolean reliable,
    jboolean compact) {
  const std::string h = FromJString(env, host);
  auto* s = new a11_wire_stream_t{};
  a11_status_t err = a11_udp_wire_stream_create_client(
      AsView(h), static_cast<uint16_t>(port), reliable == JNI_TRUE,
      compact == JNI_TRUE, s);
  if (!a11_status_is_ok(err)) {
    delete s;
    ThrowStatus(env, err);
    return 0;
  }
  return ToHandle(s);
}

JNIEXPORT jlong JNICALL Java_a11_internal_NativeApi_wireStreamWrapCompressing(
    JNIEnv* env, jclass, jlong inner, jint algorithm, jboolean streaming) {
  auto* s = new a11_wire_stream_t{};
  a11_status_t err = a11_compressing_wire_stream_create(
      FromHandle<a11_wire_stream_t>(inner), static_cast<int32_t>(algorithm),
      streaming == JNI_TRUE, s);
  if (!a11_status_is_ok(err)) {
    delete s;
    ThrowStatus(env, err);
    return 0;
  }
  return ToHandle(s);
}

JNIEXPORT jstring JNICALL Java_a11_internal_NativeApi_wireStreamId(
    JNIEnv* env, jclass, jlong stream) {
  return CopyStringFromC(env, [&](char* dst, size_t cap, size_t* len) {
    return a11_wire_stream_get_id_copy(FromHandle<a11_wire_stream_t>(stream),
                                       dst, cap, len);
  });
}

JNIEXPORT void JNICALL Java_a11_internal_NativeApi_wireStreamHalfClose(
    JNIEnv* env, jclass, jlong stream) {
  ThrowStatus(env,
              a11_wire_stream_half_close(FromHandle<a11_wire_stream_t>(stream)));
}

JNIEXPORT void JNICALL Java_a11_internal_NativeApi_wireStreamAbort(
    JNIEnv* env, jclass, jlong stream, jint code, jstring msg) {
  const std::string m = FromJString(env, msg);
  a11_status_t st = a11_status_make(static_cast<int32_t>(code), AsView(m));
  a11_status_t err =
      a11_wire_stream_abort(FromHandle<a11_wire_stream_t>(stream), st);
  a11_status_destroy(&st);
  ThrowStatus(env, err);
}

JNIEXPORT void JNICALL
Java_a11_internal_NativeApi_wireStreamRelease(JNIEnv*, jclass, jlong stream) {
  auto* s = FromHandle<a11_wire_stream_t>(stream);
  if (s != nullptr) {
    a11_wire_stream_destroy(s);
    delete s;
  }
}

JNIEXPORT jlong JNICALL Java_a11_internal_NativeApi_sessionCreate(
    JNIEnv* env, jclass, jlong node_map, jlong registry,
    jobjectArray header_keys, jobjectArray header_values) {
  std::vector<std::string> keys;
  std::vector<std::vector<uint8_t>> vals;
  std::vector<a11_kv_bytes_t> hdrs;
  if (header_keys != nullptr && header_values != nullptr) {
    const jsize n = std::min(env->GetArrayLength(header_keys),
                             env->GetArrayLength(header_values));
    keys.reserve(static_cast<size_t>(n));
    vals.reserve(static_cast<size_t>(n));
    hdrs.reserve(static_cast<size_t>(n));
    for (jsize i = 0; i < n; ++i) {
      auto* jk =
          static_cast<jstring>(env->GetObjectArrayElement(header_keys, i));
      auto* jv =
          static_cast<jbyteArray>(env->GetObjectArrayElement(header_values, i));
      keys.push_back(FromJString(env, jk));
      std::vector<uint8_t> buf;
      if (jv != nullptr) {
        const jsize len = env->GetArrayLength(jv);
        if (len > 0) {
          buf.resize(static_cast<size_t>(len));
          env->GetByteArrayRegion(jv, 0, len,
                                  reinterpret_cast<jbyte*>(buf.data()));
        }
        env->DeleteLocalRef(jv);
      }
      vals.push_back(std::move(buf));
      if (jk != nullptr) {
        env->DeleteLocalRef(jk);
      }
    }
    for (size_t i = 0; i < keys.size(); ++i) {
      hdrs.push_back({AsView(keys[i]),
                      {vals[i].empty() ? nullptr : vals[i].data(),
                       vals[i].size()}});
    }
  }
  auto* sess = new a11_session_t{};
  a11_status_t err = a11_session_init(
      FromHandle<a11_node_map_t>(node_map),
      FromHandle<a11_action_registry_t>(registry),
      hdrs.empty() ? nullptr : hdrs.data(), hdrs.size(), sess);
  if (!a11_status_is_ok(err)) {
    delete sess;
    ThrowStatus(env, err);
    return 0;
  }
  return ToHandle(sess);
}

JNIEXPORT void JNICALL Java_a11_internal_NativeApi_sessionAddStreamStart(
    JNIEnv* env, jclass, jlong session, jlong stream, jboolean accept_mode,
    jlongArray out) {
  StartUnitOp(env, out, [&](a11_future_unit_t* fut) {
    return a11_session_add_stream(FromHandle<a11_session_t>(session),
                                  FromHandle<a11_wire_stream_t>(stream),
                                  accept_mode == JNI_TRUE, fut);
  });
}

JNIEXPORT void JNICALL Java_a11_internal_NativeApi_sessionCloseStart(
    JNIEnv* env, jclass, jlong session, jlongArray out) {
  auto* s = FromHandle<a11_session_t>(session);
  a11_status_t err = a11_session_half_close(s);
  if (!a11_status_is_ok(err)) {
    ThrowStatus(env, err);
    return;
  }
  StartUnitOp(env, out,
              [&](a11_future_unit_t* fut) { return a11_session_done(s, fut); });
}

JNIEXPORT void JNICALL
Java_a11_internal_NativeApi_sessionRelease(JNIEnv*, jclass, jlong session) {
  auto* s = FromHandle<a11_session_t>(session);
  if (s != nullptr) {
    a11_session_destroy(s);
    delete s;
  }
}

JNIEXPORT jlongArray JNICALL Java_a11_internal_NativeApi_wsServerStart(
    JNIEnv* env, jclass, jstring host, jint port, jlong registry,
    jlong node_map, jstring cert_pem, jstring key_pem) {
  const std::string h = FromJString(env, host);
  const std::string cert = FromJString(env, cert_pem);
  const std::string key = FromJString(env, key_pem);
  auto* holder = new JniWsServer{};
  a11_status_t err =
      a11_service_init(FromHandle<a11_action_registry_t>(registry),
                       FromHandle<a11_node_map_t>(node_map), true,
                       &holder->service);
  if (!a11_status_is_ok(err)) {
    delete holder;
    ThrowStatus(env, err);
    return nullptr;
  }
  holder->has_service = true;
  uint16_t bound_port = 0;
  err = a11_websocket_wire_server_create(
      &holder->service, AsView(h), static_cast<uint16_t>(port), AsView(cert),
      AsView(key), &holder->server, &bound_port);
  if (!a11_status_is_ok(err)) {
    a11_service_destroy(&holder->service);
    delete holder;
    ThrowStatus(env, err);
    return nullptr;
  }
  jlongArray arr = env->NewLongArray(2);
  jlong vals[2] = {ToHandle(holder), static_cast<jlong>(bound_port)};
  env->SetLongArrayRegion(arr, 0, 2, vals);
  return arr;
}

JNIEXPORT void JNICALL
Java_a11_internal_NativeApi_wsServerStop(JNIEnv* env, jclass, jlong server) {
  auto* holder = FromHandle<JniWsServer>(server);
  if (holder == nullptr) {
    return;
  }
  if (holder->has_service) {
    DiscardStatus(a11_service_stop_accepting(&holder->service));
    a11_status_t cancel =
        a11_status_make(A11_STATUS_CANCELLED, {"server stopped", 14});
    DiscardStatus(a11_service_abort(&holder->service, cancel));
    a11_status_destroy(&cancel);
  }
  ThrowStatus(env, a11_websocket_wire_server_stop(&holder->server));
}

JNIEXPORT void JNICALL
Java_a11_internal_NativeApi_wsServerRelease(JNIEnv*, jclass, jlong server) {
  auto* holder = FromHandle<JniWsServer>(server);
  if (holder != nullptr) {
    a11_websocket_wire_server_destroy(&holder->server);
    if (holder->has_service) {
      a11_service_destroy(&holder->service);
    }
    delete holder;
  }
}

/* --- Flow ---------------------------------------------------------------- */

JNIEXPORT jstring JNICALL Java_a11_internal_NativeApi_flowServiceRequest(
    JNIEnv* env, jclass, jstring request_json) {
  const std::string req = FromJString(env, request_json);
  return CopyStringFromC(env, [&](char* dst, size_t cap, size_t* len) {
    return a11_flow_service_handle_copy(AsView(req), dst, cap, len);
  });
}

JNIEXPORT void JNICALL Java_a11_internal_NativeApi_flowRunStart(
    JNIEnv* env, jclass, jstring source_text, jstring source_name,
    jlong registry, jstring root_dir, jboolean writable, jlong dispatch_stream,
    jlong session, jlong timeout_nanos, jlongArray out) {
  const std::string src = FromJString(env, source_text);
  const std::string name = FromJString(env, source_name);
  const std::string root = FromJString(env, root_dir);
  auto* op = new JniOp(JniOpKind::kInt64);
  a11_status_t err = a11_flow_interpreter_run(
      AsView(src), AsView(name), FromHandle<a11_action_registry_t>(registry),
      AsView(root), writable == JNI_TRUE,
      FromHandle<a11_wire_stream_t>(dispatch_stream),
      FromHandle<a11_session_t>(session), static_cast<int64_t>(timeout_nanos),
      &op->u.i64);
  if (!a11_status_is_ok(err)) {
    delete op;
    ThrowStatus(env, err);
    return;
  }
  op->has_future = true;
  a11_status_t ready_st = A11_STATUS_OK_VALUE;
  int64_t exit_code = 0;
  if (a11_future_int64_try_get(&op->u.i64, &ready_st, &exit_code)) {
    delete op;
    if (!a11_status_is_ok(ready_st)) {
      ThrowStatus(env, ready_st);
      return;
    }
    WriteStartOut(env, out, kStartReadyOk, 0, static_cast<jlong>(exit_code), 0);
    return;
  }
  WriteStartOut(env, out, kStartPending, ToHandle(op), 0, 0);
}

/* --- Extended SDK & Transport JNI entry points --------------------------- */

JNIEXPORT void JNICALL Java_a11_internal_NativeApi_obsConfigure(
    JNIEnv* env, jclass, jstring service_name, jint exporter, jstring endpoint,
    jboolean simple_processor) {
  const std::string svc = FromJString(env, service_name);
  const std::string ep = FromJString(env, endpoint);
  ThrowStatus(env, a11_obs_configure(AsView(svc), static_cast<int32_t>(exporter),
                                     AsView(ep), nullptr, 0,
                                     simple_processor == JNI_TRUE));
}

JNIEXPORT jboolean JNICALL Java_a11_internal_NativeApi_obsIsConfigured(JNIEnv*,
                                                                       jclass) {
  return a11_obs_is_configured() ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT jlong JNICALL
Java_a11_internal_NativeApi_obsRecordedSpanCount(JNIEnv*, jclass) {
  return static_cast<jlong>(a11_obs_recorded_span_count());
}

JNIEXPORT void JNICALL Java_a11_internal_NativeApi_obsShutdown(JNIEnv*,
                                                               jclass) {
  a11_obs_shutdown();
}

JNIEXPORT void JNICALL Java_a11_internal_NativeApi_registryRegisterAudioActions(
    JNIEnv* env, jclass, jlong reg) {
  ThrowStatus(env,
              a11_register_audio_actions(FromHandle<a11_action_registry_t>(reg)));
}

JNIEXPORT void JNICALL Java_a11_internal_NativeApi_registryRegisterSearchActions(
    JNIEnv* env, jclass, jlong reg, jstring root_dir) {
  const std::string r = FromJString(env, root_dir);
  ThrowStatus(env, a11_register_search_actions(
                       FromHandle<a11_action_registry_t>(reg), AsView(r)));
}

JNIEXPORT jobjectArray JNICALL
Java_a11_internal_NativeApi_audioListInputDevices(JNIEnv* env, jclass) {
  a11_audio_device_info_t devs[32];
  size_t count = 0;
  a11_status_t err = a11_audio_list_input_devices(devs, 32, &count);
  if (!a11_status_is_ok(err)) {
    ThrowStatus(env, err);
    return nullptr;
  }
  const size_t n = std::min<size_t>(count, 32);
  jobjectArray out = env->NewObjectArray(static_cast<jsize>(n), g_string_class,
                                         nullptr);
  for (size_t i = 0; i < n; ++i) {
    jstring name = env->NewStringUTF(devs[i].name);
    env->SetObjectArrayElement(out, static_cast<jsize>(i), name);
    env->DeleteLocalRef(name);
  }
  return out;
}

JNIEXPORT jlong JNICALL
Java_a11_internal_NativeApi_signallingServiceCreate(JNIEnv* env, jclass) {
  auto* s = new a11_signalling_service_t{};
  a11_status_t err = a11_signalling_service_init(s);
  if (!a11_status_is_ok(err)) {
    delete s;
    ThrowStatus(env, err);
    return 0;
  }
  return ToHandle(s);
}

JNIEXPORT void JNICALL Java_a11_internal_NativeApi_signallingServiceRelease(
    JNIEnv*, jclass, jlong handle) {
  auto* s = FromHandle<a11_signalling_service_t>(handle);
  if (s != nullptr) {
    a11_signalling_service_destroy(s);
    delete s;
  }
}

JNIEXPORT jlong JNICALL Java_a11_internal_NativeApi_webrtcServerStart(
    JNIEnv* env, jclass, jstring identity, jlong signalling, jlong registry,
    jlong node_map) {
  const std::string id = FromJString(env, identity);
  auto* holder = new JniWebRtcServer{};
  a11_status_t err =
      a11_service_init(FromHandle<a11_action_registry_t>(registry),
                       FromHandle<a11_node_map_t>(node_map), true,
                       &holder->service);
  if (!a11_status_is_ok(err)) {
    delete holder;
    ThrowStatus(env, err);
    return 0;
  }
  holder->has_service = true;
  err = a11_webrtc_wire_server_create(
      AsView(id), FromHandle<a11_signalling_service_t>(signalling),
      &holder->service, &holder->server);
  if (!a11_status_is_ok(err)) {
    a11_service_destroy(&holder->service);
    delete holder;
    ThrowStatus(env, err);
    return 0;
  }
  return ToHandle(holder);
}

JNIEXPORT void JNICALL Java_a11_internal_NativeApi_webrtcServerStop(
    JNIEnv* env, jclass, jlong server) {
  auto* holder = FromHandle<JniWebRtcServer>(server);
  if (holder == nullptr) {
    return;
  }
  if (holder->has_service) {
    DiscardStatus(a11_service_stop_accepting(&holder->service));
  }
  ThrowStatus(env, a11_webrtc_wire_server_stop(&holder->server));
}

JNIEXPORT void JNICALL
Java_a11_internal_NativeApi_webrtcServerRelease(JNIEnv*, jclass, jlong server) {
  auto* holder = FromHandle<JniWebRtcServer>(server);
  if (holder != nullptr) {
    a11_webrtc_wire_server_destroy(&holder->server);
    if (holder->has_service) {
      a11_service_destroy(&holder->service);
    }
    delete holder;
  }
}

JNIEXPORT jlong JNICALL Java_a11_internal_NativeApi_wireStreamCreateWebRtcLocal(
    JNIEnv* env, jclass, jstring identity, jstring peer_identity,
    jlong signalling) {
  const std::string id = FromJString(env, identity);
  const std::string peer = FromJString(env, peer_identity);
  auto* s = new a11_wire_stream_t{};
  a11_status_t err = a11_webrtc_wire_stream_create_client(
      AsView(id), AsView(peer),
      FromHandle<a11_signalling_service_t>(signalling), s);
  if (!a11_status_is_ok(err)) {
    delete s;
    ThrowStatus(env, err);
    return 0;
  }
  return ToHandle(s);
}

JNIEXPORT jlongArray JNICALL Java_a11_internal_NativeApi_httpSseServerStart(
    JNIEnv* env, jclass, jstring host, jint port, jlong registry,
    jlong node_map) {
  const std::string h = FromJString(env, host);
  auto* holder = new JniHttpSseServer{};
  a11_status_t err =
      a11_service_init(FromHandle<a11_action_registry_t>(registry),
                       FromHandle<a11_node_map_t>(node_map), true,
                       &holder->service);
  if (!a11_status_is_ok(err)) {
    delete holder;
    ThrowStatus(env, err);
    return nullptr;
  }
  holder->has_service = true;
  uint16_t bound = 0;
  err = a11_http_sse_server_create(&holder->service, AsView(h),
                                   static_cast<uint16_t>(port), {nullptr, 0},
                                   {nullptr, 0}, &holder->server, &bound);
  if (!a11_status_is_ok(err)) {
    a11_service_destroy(&holder->service);
    delete holder;
    ThrowStatus(env, err);
    return nullptr;
  }
  jlongArray arr = env->NewLongArray(2);
  jlong vals[2] = {ToHandle(holder), static_cast<jlong>(bound)};
  env->SetLongArrayRegion(arr, 0, 2, vals);
  return arr;
}

JNIEXPORT void JNICALL
Java_a11_internal_NativeApi_httpSseServerStop(JNIEnv* env, jclass, jlong srv) {
  auto* holder = FromHandle<JniHttpSseServer>(srv);
  if (holder == nullptr) {
    return;
  }
  if (holder->has_service) {
    DiscardStatus(a11_service_stop_accepting(&holder->service));
  }
  ThrowStatus(env, a11_http_sse_server_stop(&holder->server));
}

JNIEXPORT void JNICALL
Java_a11_internal_NativeApi_httpSseServerRelease(JNIEnv*, jclass, jlong srv) {
  auto* holder = FromHandle<JniHttpSseServer>(srv);
  if (holder != nullptr) {
    a11_http_sse_server_destroy(&holder->server);
    if (holder->has_service) {
      a11_service_destroy(&holder->service);
    }
    delete holder;
  }
}

JNIEXPORT jlong JNICALL Java_a11_internal_NativeApi_wireStreamCreateHttpSse(
    JNIEnv* env, jclass, jstring url, jstring ca_pem, jboolean verify_peer,
    jboolean streamed) {
  const std::string u = FromJString(env, url);
  const std::string ca = FromJString(env, ca_pem);
  auto* s = new a11_wire_stream_t{};
  a11_status_t err = a11_http_sse_client_wire_stream_create(
      AsView(u), AsView(ca), verify_peer == JNI_TRUE, streamed == JNI_TRUE, s);
  if (!a11_status_is_ok(err)) {
    delete s;
    ThrowStatus(env, err);
    return 0;
  }
  return ToHandle(s);
}

JNIEXPORT jobjectArray JNICALL Java_a11_internal_NativeApi_renderWebPage(
    JNIEnv* env, jclass, jstring url, jstring user_agent, jint max_redirects,
    jlong timeout_ms, jboolean include_image) {
  const std::string u = FromJString(env, url);
  const std::string ua = FromJString(env, user_agent);
  a11_web_render_result_t res{};
  a11_status_t err = a11_render_web_page(
      AsView(u), AsView(ua), static_cast<int32_t>(max_redirects),
      static_cast<int64_t>(timeout_ms), include_image == JNI_TRUE, &res);
  if (!a11_status_is_ok(err)) {
    ThrowStatus(env, err);
    return nullptr;
  }
  jobjectArray out = env->NewObjectArray(4, g_string_class, nullptr);
  const std::string code_str = std::to_string(res.status_code);
  jstring s0 = env->NewStringUTF(code_str.c_str());
  jstring s1 = ToJString(env, a11_owned_string_view(&res.final_url));
  jstring s2 = ToJString(env, a11_owned_string_view(&res.html));
  jstring s3 = ToJString(env, a11_owned_string_view(&res.text));
  env->SetObjectArrayElement(out, 0, s0);
  env->SetObjectArrayElement(out, 1, s1);
  env->SetObjectArrayElement(out, 2, s2);
  env->SetObjectArrayElement(out, 3, s3);
  env->DeleteLocalRef(s0);
  env->DeleteLocalRef(s1);
  env->DeleteLocalRef(s2);
  env->DeleteLocalRef(s3);
  a11_web_render_result_destroy(&res);
  return out;
}

/* --- Android host platform hooks ----------------------------------------- */

JNIEXPORT void JNICALL Java_a11_internal_NativeApi_setAndroidTlsVerifier(
    JNIEnv* env, jclass, jobject verifier) {
  if (g_android_tls_verifier != nullptr) {
    env->DeleteGlobalRef(g_android_tls_verifier);
    g_android_tls_verifier = nullptr;
    g_android_tls_verify_method = nullptr;
  }
  if (verifier == nullptr) {
    a11_set_android_tls_verifier(nullptr, nullptr);
    return;
  }
  jclass cls = env->GetObjectClass(verifier);
  jmethodID mid = env->GetMethodID(cls, "verify", "([[BLjava/lang/String;)Z");
  env->DeleteLocalRef(cls);
  if (mid == nullptr) {
    env->ExceptionClear();
    return;
  }
  g_android_tls_verifier = env->NewGlobalRef(verifier);
  g_android_tls_verify_method = mid;
  a11_set_android_tls_verifier(&AndroidTlsVerifyTrampoline, nullptr);
}

JNIEXPORT void JNICALL Java_a11_internal_NativeApi_setAndroidAudioDevicesProvider(
    JNIEnv* env, jclass, jobject provider) {
  if (g_android_audio_provider != nullptr) {
    env->DeleteGlobalRef(g_android_audio_provider);
    g_android_audio_provider = nullptr;
    g_android_audio_list_method = nullptr;
  }
  if (provider == nullptr) {
    a11_set_android_audio_devices_provider(nullptr, nullptr);
    return;
  }
  jclass cls = env->GetObjectClass(provider);
  jmethodID mid =
      env->GetMethodID(cls, "listInputDevices", "()[Ljava/lang/String;");
  env->DeleteLocalRef(cls);
  if (mid == nullptr) {
    env->ExceptionClear();
    return;
  }
  g_android_audio_provider = env->NewGlobalRef(provider);
  g_android_audio_list_method = mid;
  a11_set_android_audio_devices_provider(&AndroidAudioDevicesTrampoline, nullptr);
}

JNIEXPORT void JNICALL Java_a11_internal_NativeApi_setAndroidWebRenderer(
    JNIEnv* env, jclass, jobject renderer) {
  if (g_android_web_renderer != nullptr) {
    env->DeleteGlobalRef(g_android_web_renderer);
    g_android_web_renderer = nullptr;
    g_android_web_render_method = nullptr;
  }
  if (renderer == nullptr) {
    a11_set_platform_web_renderer(nullptr, nullptr);
    return;
  }
  jclass cls = env->GetObjectClass(renderer);
  jmethodID mid = env->GetMethodID(
      cls, "render",
      "(Ljava/lang/String;Ljava/lang/String;IJZ)[Ljava/lang/String;");
  env->DeleteLocalRef(cls);
  if (mid == nullptr) {
    env->ExceptionClear();
    return;
  }
  g_android_web_renderer = env->NewGlobalRef(renderer);
  g_android_web_render_method = mid;
  a11_set_platform_web_renderer(&AndroidWebRenderTrampoline, nullptr);
}

/* --- ABI 2.1 Concurrency: Runtime, BlockingPool, Strand, TaskGroup, ------ *
 * --- Semaphore, Notification --------------------------------------------- */

JNIEXPORT jboolean JNICALL Java_a11_internal_NativeApi_runtimeOnFiber(JNIEnv*,
                                                                      jclass) {
  return a11_on_fiber() ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT jlong JNICALL Java_a11_internal_NativeApi_blockingPoolCreate(
    JNIEnv* env, jclass, jlong workers, jlong queue_capacity) {
  auto* pool = new a11_blocking_pool_t{};
  a11_status_t err = a11_blocking_pool_init(
      workers > 0 ? static_cast<size_t>(workers) : size_t{1},
      queue_capacity > 0 ? static_cast<size_t>(queue_capacity) : size_t{64},
      pool);
  if (!a11_status_is_ok(err)) {
    delete pool;
    ThrowStatus(env, err);
    return 0;
  }
  return ToHandle(pool);
}

JNIEXPORT jlong JNICALL
Java_a11_internal_NativeApi_blockingPoolConcurrency(JNIEnv*, jclass,
                                                    jlong pool) {
  return static_cast<jlong>(
      a11_blocking_pool_concurrency(FromHandle<a11_blocking_pool_t>(pool)));
}

JNIEXPORT void JNICALL
Java_a11_internal_NativeApi_blockingPoolWaitIdle(JNIEnv*, jclass, jlong pool) {
  a11_blocking_pool_wait_idle(FromHandle<a11_blocking_pool_t>(pool));
}

JNIEXPORT void JNICALL
Java_a11_internal_NativeApi_blockingPoolRelease(JNIEnv*, jclass, jlong pool) {
  auto* p = FromHandle<a11_blocking_pool_t>(pool);
  if (p != nullptr) {
    a11_blocking_pool_destroy(p);
    delete p;
  }
}

JNIEXPORT jlong JNICALL Java_a11_internal_NativeApi_strandCreate(
    JNIEnv* env, jclass, jlong max_batch_per_turn) {
  auto* s = new a11_strand_t{};
  a11_status_t err = a11_strand_init(
      max_batch_per_turn > 0 ? static_cast<size_t>(max_batch_per_turn)
                             : size_t{64},
      s);
  if (!a11_status_is_ok(err)) {
    delete s;
    ThrowStatus(env, err);
    return 0;
  }
  return ToHandle(s);
}

JNIEXPORT void JNICALL Java_a11_internal_NativeApi_strandDrainStart(
    JNIEnv* env, jclass, jlong strand, jlongArray out) {
  StartUnitOp(env, out, [&](a11_future_unit_t* fut) {
    return a11_strand_drain_async(FromHandle<a11_strand_t>(strand), fut);
  });
}

JNIEXPORT void JNICALL Java_a11_internal_NativeApi_strandClose(
    JNIEnv* env, jclass, jlong strand, jint code, jstring msg) {
  const std::string m = FromJString(env, msg);
  a11_status_t st = a11_status_make(static_cast<int32_t>(code), AsView(m));
  a11_strand_close(FromHandle<a11_strand_t>(strand), st);
  a11_status_destroy(&st);
}

JNIEXPORT jboolean JNICALL
Java_a11_internal_NativeApi_strandIsClosed(JNIEnv*, jclass, jlong strand) {
  return a11_strand_is_closed(FromHandle<a11_strand_t>(strand)) ? JNI_TRUE
                                                                : JNI_FALSE;
}

JNIEXPORT void JNICALL Java_a11_internal_NativeApi_strandRelease(JNIEnv*,
                                                                 jclass,
                                                                 jlong strand) {
  auto* s = FromHandle<a11_strand_t>(strand);
  if (s != nullptr) {
    a11_strand_destroy(s);
    delete s;
  }
}

JNIEXPORT jlong JNICALL Java_a11_internal_NativeApi_taskGroupCreate(
    JNIEnv* env, jclass, jint policy) {
  auto* g = new a11_task_group_t{};
  a11_status_t err = a11_task_group_init(static_cast<int32_t>(policy), g);
  if (!a11_status_is_ok(err)) {
    delete g;
    ThrowStatus(env, err);
    return 0;
  }
  return ToHandle(g);
}

JNIEXPORT void JNICALL Java_a11_internal_NativeApi_taskGroupSeal(JNIEnv*,
                                                                 jclass,
                                                                 jlong group) {
  a11_task_group_seal(FromHandle<a11_task_group_t>(group));
}

JNIEXPORT void JNICALL
Java_a11_internal_NativeApi_taskGroupCancelAll(JNIEnv*, jclass, jlong group) {
  a11_task_group_cancel_all(FromHandle<a11_task_group_t>(group));
}

JNIEXPORT void JNICALL Java_a11_internal_NativeApi_taskGroupDrainStart(
    JNIEnv* env, jclass, jlong group, jlongArray out) {
  StartUnitOp(env, out, [&](a11_future_unit_t* fut) {
    return a11_task_group_drain_async(FromHandle<a11_task_group_t>(group), fut);
  });
}

JNIEXPORT jlong JNICALL
Java_a11_internal_NativeApi_taskGroupActiveCount(JNIEnv*, jclass, jlong group) {
  return static_cast<jlong>(
      a11_task_group_active_count(FromHandle<a11_task_group_t>(group)));
}

JNIEXPORT void JNICALL
Java_a11_internal_NativeApi_taskGroupRelease(JNIEnv*, jclass, jlong group) {
  auto* g = FromHandle<a11_task_group_t>(group);
  if (g != nullptr) {
    a11_task_group_destroy(g);
    delete g;
  }
}

JNIEXPORT jlong JNICALL Java_a11_internal_NativeApi_semaphoreCreate(
    JNIEnv* env, jclass, jlong capacity) {
  if (capacity < 0) {
    ThrowStatus(env, a11_status_make(A11_STATUS_INVALID_ARGUMENT,
                                     {"capacity must be non-negative", 29}));
    return 0;
  }
  auto* sem = new a11_semaphore_t{};
  a11_status_t err = a11_semaphore_init(static_cast<size_t>(capacity), sem);
  if (!a11_status_is_ok(err)) {
    delete sem;
    ThrowStatus(env, err);
    return 0;
  }
  return ToHandle(sem);
}

JNIEXPORT jlong JNICALL Java_a11_internal_NativeApi_semaphoreCapacity(
    JNIEnv*, jclass, jlong semaphore) {
  return static_cast<jlong>(
      a11_semaphore_capacity(FromHandle<a11_semaphore_t>(semaphore)));
}

JNIEXPORT jlong JNICALL Java_a11_internal_NativeApi_semaphoreAvailable(
    JNIEnv*, jclass, jlong semaphore) {
  return static_cast<jlong>(
      a11_semaphore_available(FromHandle<a11_semaphore_t>(semaphore)));
}

JNIEXPORT jlong JNICALL Java_a11_internal_NativeApi_semaphoreTryAcquire(
    JNIEnv*, jclass, jlong semaphore, jlong count) {
  if (count < 0) {
    return 0;
  }
  auto* permit = new a11_semaphore_permit_t{};
  if (!a11_semaphore_try_acquire(FromHandle<a11_semaphore_t>(semaphore),
                                 static_cast<size_t>(count), permit)) {
    delete permit;
    return 0;
  }
  return ToHandle(permit);
}

JNIEXPORT void JNICALL Java_a11_internal_NativeApi_semaphoreAcquireStart(
    JNIEnv* env, jclass, jlong semaphore, jlong count, jlongArray out) {
  if (count < 0) {
    ThrowStatus(env, a11_status_make(A11_STATUS_INVALID_ARGUMENT,
                                     {"count must be non-negative", 26}));
    return;
  }
  auto* op = new JniOp(JniOpKind::kSemaphorePermit);
  a11_status_t err = a11_semaphore_acquire_async(
      FromHandle<a11_semaphore_t>(semaphore), static_cast<size_t>(count),
      &op->u.sem_permit);
  if (!a11_status_is_ok(err)) {
    delete op;
    ThrowStatus(env, err);
    return;
  }
  op->has_future = true;
  a11_status_t ready_st = A11_STATUS_OK_VALUE;
  auto* permit = new a11_semaphore_permit_t{};
  if (a11_future_semaphore_permit_try_take(&op->u.sem_permit, &ready_st,
                                           permit)) {
    delete op;
    if (!a11_status_is_ok(ready_st)) {
      delete permit;
      ThrowStatus(env, ready_st);
      return;
    }
    WriteStartOut(env, out, kStartReadyOk, 0, ToHandle(permit), 1);
    return;
  }
  delete permit;
  WriteStartOut(env, out, kStartPending, ToHandle(op), 0, 0);
}

JNIEXPORT void JNICALL Java_a11_internal_NativeApi_semaphoreRelease(
    JNIEnv*, jclass, jlong semaphore) {
  auto* s = FromHandle<a11_semaphore_t>(semaphore);
  if (s != nullptr) {
    a11_semaphore_destroy(s);
    delete s;
  }
}

JNIEXPORT jboolean JNICALL Java_a11_internal_NativeApi_semaphorePermitHeld(
    JNIEnv*, jclass, jlong permit) {
  return a11_semaphore_permit_held(FromHandle<a11_semaphore_permit_t>(permit))
             ? JNI_TRUE
             : JNI_FALSE;
}

JNIEXPORT jlong JNICALL Java_a11_internal_NativeApi_semaphorePermitCount(
    JNIEnv*, jclass, jlong permit) {
  return static_cast<jlong>(
      a11_semaphore_permit_count(FromHandle<a11_semaphore_permit_t>(permit)));
}

JNIEXPORT void JNICALL
Java_a11_internal_NativeApi_semaphorePermitReleasePermit(JNIEnv*, jclass,
                                                         jlong permit) {
  a11_semaphore_permit_release(FromHandle<a11_semaphore_permit_t>(permit));
}

JNIEXPORT void JNICALL Java_a11_internal_NativeApi_semaphorePermitRelease(
    JNIEnv*, jclass, jlong permit) {
  auto* p = FromHandle<a11_semaphore_permit_t>(permit);
  if (p != nullptr) {
    a11_semaphore_permit_destroy(p);
    delete p;
  }
}

JNIEXPORT jlong JNICALL
Java_a11_internal_NativeApi_notificationCreate(JNIEnv* env, jclass) {
  auto* n = new a11_notification_t{};
  a11_status_t err = a11_notification_init(n);
  if (!a11_status_is_ok(err)) {
    delete n;
    ThrowStatus(env, err);
    return 0;
  }
  return ToHandle(n);
}

JNIEXPORT jboolean JNICALL Java_a11_internal_NativeApi_notificationNotify(
    JNIEnv*, jclass, jlong notification) {
  return a11_notification_notify(FromHandle<a11_notification_t>(notification))
             ? JNI_TRUE
             : JNI_FALSE;
}

JNIEXPORT jboolean JNICALL
Java_a11_internal_NativeApi_notificationHasBeenNotified(JNIEnv*, jclass,
                                                        jlong notification) {
  return a11_notification_has_been_notified(
             FromHandle<a11_notification_t>(notification))
             ? JNI_TRUE
             : JNI_FALSE;
}

JNIEXPORT void JNICALL Java_a11_internal_NativeApi_notificationWaitStart(
    JNIEnv* env, jclass, jlong notification, jlong deadline_nanos,
    jlong cancel_source, jlongArray out) {
  const a11_time_t deadline =
      deadline_nanos < 0 ? a11_time_infinite_future()
                         : a11_time_from_unix_nanos(
                               static_cast<int64_t>(deadline_nanos));
  StartUnitOp(env, out, [&](a11_future_unit_t* fut) {
    return a11_notification_wait(
        FromHandle<a11_notification_t>(notification), deadline,
        cancel_source != 0
            ? FromHandle<a11_cancellation_source_t>(cancel_source)
            : nullptr,
        fut);
  });
}

JNIEXPORT void JNICALL Java_a11_internal_NativeApi_notificationRelease(
    JNIEnv*, jclass, jlong notification) {
  auto* n = FromHandle<a11_notification_t>(notification);
  if (n != nullptr) {
    a11_notification_destroy(n);
    delete n;
  }
}

/* --- ABI 2.1 WireMessage ------------------------------------------------- */

JNIEXPORT jlong JNICALL
Java_a11_internal_NativeApi_wireMessageCreateEmpty(JNIEnv* env, jclass) {
  auto* msg = new a11_wire_message_t{};
  a11_status_t err = a11_wire_message_init_empty(msg);
  if (!a11_status_is_ok(err)) {
    delete msg;
    ThrowStatus(env, err);
    return 0;
  }
  return ToHandle(msg);
}

JNIEXPORT jlong JNICALL Java_a11_internal_NativeApi_wireMessageFromMsgpack(
    JNIEnv* env, jclass, jbyteArray bytes) {
  auto* msg = new a11_wire_message_t{};
  a11_status_t err = WithJByteArray(env, bytes, [&](a11_bytes_view_t view) {
    return a11_wire_message_from_msgpack(view, msg);
  });
  if (!a11_status_is_ok(err)) {
    delete msg;
    ThrowStatus(env, err);
    return 0;
  }
  return ToHandle(msg);
}

JNIEXPORT jbyteArray JNICALL Java_a11_internal_NativeApi_wireMessageToMsgpack(
    JNIEnv* env, jclass, jlong message) {
  a11_buffer_t buf{};
  a11_status_t err = a11_wire_message_to_msgpack(
      FromHandle<a11_wire_message_t>(message), &buf);
  if (!a11_status_is_ok(err)) {
    ThrowStatus(env, err);
    return nullptr;
  }
  const size_t sz = a11_buffer_size(&buf);
  jbyteArray arr = env->NewByteArray(static_cast<jsize>(sz));
  if (arr != nullptr && sz > 0) {
    if (sz <= 4096) {
      uint8_t stack_buf[4096];
      err = a11_buffer_copy_to(&buf, 0, stack_buf, sz);
      if (!a11_status_is_ok(err)) {
        a11_buffer_destroy(&buf);
        ThrowStatus(env, err);
        return nullptr;
      }
      env->SetByteArrayRegion(arr, 0, static_cast<jsize>(sz),
                              reinterpret_cast<const jbyte*>(stack_buf));
    } else {
      std::vector<uint8_t> tmp(sz);
      err = a11_buffer_copy_to(&buf, 0, tmp.data(), sz);
      if (!a11_status_is_ok(err)) {
        a11_buffer_destroy(&buf);
        ThrowStatus(env, err);
        return nullptr;
      }
      env->SetByteArrayRegion(arr, 0, static_cast<jsize>(sz),
                              reinterpret_cast<const jbyte*>(tmp.data()));
    }
  }
  a11_buffer_destroy(&buf);
  return arr;
}

JNIEXPORT void JNICALL Java_a11_internal_NativeApi_wireMessageSetHeader(
    JNIEnv* env, jclass, jlong message, jstring key, jbyteArray value) {
  const std::string k = FromJString(env, key);
  a11_status_t err = WithJByteArray(env, value, [&](a11_bytes_view_t view) {
    return a11_wire_message_set_header(
        FromHandle<a11_wire_message_t>(message), AsView(k), view);
  });
  ThrowStatus(env, err);
}

JNIEXPORT jlong JNICALL Java_a11_internal_NativeApi_wireMessageHeaderCount(
    JNIEnv*, jclass, jlong message) {
  return static_cast<jlong>(
      a11_wire_message_header_count(FromHandle<a11_wire_message_t>(message)));
}

JNIEXPORT jlong JNICALL Java_a11_internal_NativeApi_wireMessageFragmentCount(
    JNIEnv*, jclass, jlong message) {
  return static_cast<jlong>(a11_wire_message_fragment_count(
      FromHandle<a11_wire_message_t>(message)));
}

JNIEXPORT jlong JNICALL Java_a11_internal_NativeApi_wireMessageActionCount(
    JNIEnv*, jclass, jlong message) {
  return static_cast<jlong>(
      a11_wire_message_action_count(FromHandle<a11_wire_message_t>(message)));
}

JNIEXPORT void JNICALL Java_a11_internal_NativeApi_wireMessageRelease(
    JNIEnv*, jclass, jlong message) {
  auto* msg = FromHandle<a11_wire_message_t>(message);
  if (msg != nullptr) {
    a11_wire_message_destroy(msg);
    delete msg;
  }
}

/* --- ABI 2.1 Service, TCP/UDP Servers, Http2Client, HTTP Actions --------- */

JNIEXPORT jlong JNICALL Java_a11_internal_NativeApi_serviceCreate(
    JNIEnv* env, jclass, jlong registry, jlong node_map,
    jboolean auto_half_close) {
  auto* svc = new a11_service_t{};
  a11_status_t err = a11_service_init(
      FromHandle<a11_action_registry_t>(registry),
      FromHandle<a11_node_map_t>(node_map), auto_half_close == JNI_TRUE, svc);
  if (!a11_status_is_ok(err)) {
    delete svc;
    ThrowStatus(env, err);
    return 0;
  }
  return ToHandle(svc);
}

JNIEXPORT void JNICALL Java_a11_internal_NativeApi_serviceServeStart(
    JNIEnv* env, jclass, jlong service, jlong stream, jboolean accept_mode,
    jlongArray out) {
  StartUnitOp(env, out, [&](a11_future_unit_t* fut) {
    return a11_service_serve(FromHandle<a11_service_t>(service),
                             FromHandle<a11_wire_stream_t>(stream),
                             accept_mode == JNI_TRUE, fut);
  });
}

JNIEXPORT jstring JNICALL Java_a11_internal_NativeApi_serviceDescribe(
    JNIEnv* env, jclass, jlong service, jstring action_name, jstring query) {
  const std::string name = FromJString(env, action_name);
  const std::string q = FromJString(env, query);
  return CopyStringFromC(env, [&](char* dst, size_t cap, size_t* len) {
    return a11_service_describe_copy(FromHandle<a11_service_t>(service),
                                     AsView(name), AsView(q), dst, cap, len);
  });
}

JNIEXPORT jlong JNICALL Java_a11_internal_NativeApi_serviceSessionCount(
    JNIEnv*, jclass, jlong service) {
  return static_cast<jlong>(
      a11_service_session_count(FromHandle<a11_service_t>(service)));
}

JNIEXPORT void JNICALL Java_a11_internal_NativeApi_serviceStopAccepting(
    JNIEnv* env, jclass, jlong service) {
  ThrowStatus(env,
              a11_service_stop_accepting(FromHandle<a11_service_t>(service)));
}

JNIEXPORT void JNICALL Java_a11_internal_NativeApi_serviceAbort(
    JNIEnv* env, jclass, jlong service, jint code, jstring msg) {
  const std::string m = FromJString(env, msg);
  a11_status_t st = a11_status_make(static_cast<int32_t>(code), AsView(m));
  a11_status_t err = a11_service_abort(FromHandle<a11_service_t>(service), st);
  a11_status_destroy(&st);
  ThrowStatus(env, err);
}

JNIEXPORT void JNICALL Java_a11_internal_NativeApi_serviceRelease(
    JNIEnv*, jclass, jlong service) {
  auto* svc = FromHandle<a11_service_t>(service);
  if (svc != nullptr) {
    a11_service_destroy(svc);
    delete svc;
  }
}

JNIEXPORT jlongArray JNICALL Java_a11_internal_NativeApi_tcpServerStart(
    JNIEnv* env, jclass, jstring host, jint port, jlong registry,
    jlong node_map, jboolean compact_envelopes) {
  const std::string h = FromJString(env, host);
  auto* holder = new JniTcpServer{};
  a11_status_t err =
      a11_service_init(FromHandle<a11_action_registry_t>(registry),
                       FromHandle<a11_node_map_t>(node_map), true,
                       &holder->service);
  if (!a11_status_is_ok(err)) {
    delete holder;
    ThrowStatus(env, err);
    return nullptr;
  }
  holder->has_service = true;
  uint16_t bound_port = 0;
  err = a11_tcp_wire_server_create(
      &holder->service, AsView(h), static_cast<uint16_t>(port),
      compact_envelopes == JNI_TRUE, &holder->server, &bound_port);
  if (!a11_status_is_ok(err)) {
    a11_service_destroy(&holder->service);
    delete holder;
    ThrowStatus(env, err);
    return nullptr;
  }
  jlongArray arr = env->NewLongArray(2);
  jlong vals[2] = {ToHandle(holder), static_cast<jlong>(bound_port)};
  env->SetLongArrayRegion(arr, 0, 2, vals);
  return arr;
}

JNIEXPORT void JNICALL
Java_a11_internal_NativeApi_tcpServerStop(JNIEnv* env, jclass, jlong server) {
  auto* holder = FromHandle<JniTcpServer>(server);
  if (holder == nullptr) {
    return;
  }
  if (holder->has_service) {
    DiscardStatus(a11_service_stop_accepting(&holder->service));
    a11_status_t cancel =
        a11_status_make(A11_STATUS_CANCELLED, {"server stopped", 14});
    DiscardStatus(a11_service_abort(&holder->service, cancel));
    a11_status_destroy(&cancel);
  }
  ThrowStatus(env, a11_tcp_wire_server_stop(&holder->server));
}

JNIEXPORT void JNICALL
Java_a11_internal_NativeApi_tcpServerRelease(JNIEnv*, jclass, jlong server) {
  auto* holder = FromHandle<JniTcpServer>(server);
  if (holder != nullptr) {
    a11_tcp_wire_server_destroy(&holder->server);
    if (holder->has_service) {
      a11_service_destroy(&holder->service);
    }
    delete holder;
  }
}

JNIEXPORT jlongArray JNICALL Java_a11_internal_NativeApi_udpServerStart(
    JNIEnv* env, jclass, jstring host, jint port, jlong registry,
    jlong node_map, jboolean reliable, jboolean compact_envelopes) {
  const std::string h = FromJString(env, host);
  auto* holder = new JniUdpServer{};
  a11_status_t err =
      a11_service_init(FromHandle<a11_action_registry_t>(registry),
                       FromHandle<a11_node_map_t>(node_map), true,
                       &holder->service);
  if (!a11_status_is_ok(err)) {
    delete holder;
    ThrowStatus(env, err);
    return nullptr;
  }
  holder->has_service = true;
  uint16_t bound_port = 0;
  err = a11_udp_wire_server_create(
      &holder->service, AsView(h), static_cast<uint16_t>(port),
      reliable == JNI_TRUE, compact_envelopes == JNI_TRUE, &holder->server,
      &bound_port);
  if (!a11_status_is_ok(err)) {
    a11_service_destroy(&holder->service);
    delete holder;
    ThrowStatus(env, err);
    return nullptr;
  }
  jlongArray arr = env->NewLongArray(2);
  jlong vals[2] = {ToHandle(holder), static_cast<jlong>(bound_port)};
  env->SetLongArrayRegion(arr, 0, 2, vals);
  return arr;
}

JNIEXPORT void JNICALL
Java_a11_internal_NativeApi_udpServerStop(JNIEnv* env, jclass, jlong server) {
  auto* holder = FromHandle<JniUdpServer>(server);
  if (holder == nullptr) {
    return;
  }
  if (holder->has_service) {
    DiscardStatus(a11_service_stop_accepting(&holder->service));
    a11_status_t cancel =
        a11_status_make(A11_STATUS_CANCELLED, {"server stopped", 14});
    DiscardStatus(a11_service_abort(&holder->service, cancel));
    a11_status_destroy(&cancel);
  }
  ThrowStatus(env, a11_udp_wire_server_stop(&holder->server));
}

JNIEXPORT void JNICALL
Java_a11_internal_NativeApi_udpServerRelease(JNIEnv*, jclass, jlong server) {
  auto* holder = FromHandle<JniUdpServer>(server);
  if (holder != nullptr) {
    a11_udp_wire_server_destroy(&holder->server);
    if (holder->has_service) {
      a11_service_destroy(&holder->service);
    }
    delete holder;
  }
}

JNIEXPORT void JNICALL Java_a11_internal_NativeApi_http2ClientConnectStart(
    JNIEnv* env, jclass, jstring url, jint protocol_preference,
    jstring ca_pem_file, jboolean verify_peer, jlongArray out) {
  const std::string u = FromJString(env, url);
  const std::string ca = FromJString(env, ca_pem_file);
  auto* op = new JniOp(JniOpKind::kHttp2Client);
  a11_status_t err = a11_http2_client_connect_url(
      AsView(u), static_cast<int32_t>(protocol_preference), AsView(ca),
      verify_peer == JNI_TRUE, &op->u.http2_client);
  if (!a11_status_is_ok(err)) {
    delete op;
    ThrowStatus(env, err);
    return;
  }
  op->has_future = true;
  if (a11_future_http2_client_is_ready(&op->u.http2_client)) {
    auto* client = new a11_http2_client_t{};
    a11_status_t ready_st = a11_future_http2_client_await(
        &op->u.http2_client, a11_time_infinite_future(), client);
    delete op;
    if (!a11_status_is_ok(ready_st)) {
      delete client;
      ThrowStatus(env, ready_st);
      return;
    }
    WriteStartOut(env, out, kStartReadyOk, 0, ToHandle(client), 1);
    return;
  }
  WriteStartOut(env, out, kStartPending, ToHandle(op), 0, 0);
}

JNIEXPORT jstring JNICALL Java_a11_internal_NativeApi_http2ClientProtocol(
    JNIEnv* env, jclass, jlong client) {
  return CopyStringFromC(env, [&](char* dst, size_t cap, size_t* len) {
    return a11_http2_client_protocol_copy(
        FromHandle<a11_http2_client_t>(client), dst, cap, len);
  });
}

JNIEXPORT jbyteArray JNICALL Java_a11_internal_NativeApi_http2ClientRequest(
    JNIEnv* env, jclass, jlong client, jstring method, jstring path,
    jobjectArray header_keys, jobjectArray header_values, jbyteArray body,
    jlong timeout_nanos, jintArray out_status, jobjectArray out_protocol) {
  const std::string m = FromJString(env, method);
  const std::string p = FromJString(env, path);
  std::vector<std::string> keys;
  std::vector<std::string> vals;
  std::vector<a11_kv_string_t> kvs;
  if (header_keys != nullptr && header_values != nullptr) {
    const jsize n = std::min(env->GetArrayLength(header_keys),
                             env->GetArrayLength(header_values));
    keys.reserve(static_cast<size_t>(n));
    vals.reserve(static_cast<size_t>(n));
    kvs.reserve(static_cast<size_t>(n));
    for (jsize i = 0; i < n; ++i) {
      auto* jk = static_cast<jstring>(env->GetObjectArrayElement(header_keys, i));
      auto* jv =
          static_cast<jstring>(env->GetObjectArrayElement(header_values, i));
      keys.push_back(FromJString(env, jk));
      vals.push_back(FromJString(env, jv));
      if (jk != nullptr) env->DeleteLocalRef(jk);
      if (jv != nullptr) env->DeleteLocalRef(jv);
    }
    for (size_t i = 0; i < keys.size(); ++i) {
      kvs.push_back({AsView(keys[i]), AsView(vals[i])});
    }
  }
  a11_http_response_t resp{};
  a11_status_t err = WithJByteArray(env, body, [&](a11_bytes_view_t view) {
    return a11_http2_client_request(
        FromHandle<a11_http2_client_t>(client), AsView(m), AsView(p),
        kvs.empty() ? nullptr : kvs.data(), kvs.size(), view,
        static_cast<int64_t>(timeout_nanos), &resp);
  });
  if (!a11_status_is_ok(err)) {
    a11_http_response_destroy(&resp);
    ThrowStatus(env, err);
    return nullptr;
  }
  if (out_status != nullptr && env->GetArrayLength(out_status) > 0) {
    jint code = static_cast<jint>(resp.status_code);
    env->SetIntArrayRegion(out_status, 0, 1, &code);
  }
  if (out_protocol != nullptr && env->GetArrayLength(out_protocol) > 0) {
    jstring proto = ToJString(env, a11_owned_string_view(&resp.protocol));
    env->SetObjectArrayElement(out_protocol, 0, proto);
    if (proto != nullptr) env->DeleteLocalRef(proto);
  }
  const size_t sz = a11_buffer_size(&resp.body);
  jbyteArray out_body = env->NewByteArray(static_cast<jsize>(sz));
  if (out_body != nullptr && sz > 0) {
    if (sz <= 4096) {
      uint8_t stack_buf[4096];
      err = a11_buffer_copy_to(&resp.body, 0, stack_buf, sz);
      if (!a11_status_is_ok(err)) {
        a11_http_response_destroy(&resp);
        ThrowStatus(env, err);
        return nullptr;
      }
      env->SetByteArrayRegion(out_body, 0, static_cast<jsize>(sz),
                              reinterpret_cast<const jbyte*>(stack_buf));
    } else {
      std::vector<uint8_t> tmp(sz);
      err = a11_buffer_copy_to(&resp.body, 0, tmp.data(), sz);
      if (!a11_status_is_ok(err)) {
        a11_http_response_destroy(&resp);
        ThrowStatus(env, err);
        return nullptr;
      }
      env->SetByteArrayRegion(out_body, 0, static_cast<jsize>(sz),
                              reinterpret_cast<const jbyte*>(tmp.data()));
    }
  }
  a11_http_response_destroy(&resp);
  return out_body;
}

JNIEXPORT void JNICALL Java_a11_internal_NativeApi_http2ClientClose(
    JNIEnv* env, jclass, jlong client) {
  ThrowStatus(env,
              a11_http2_client_close(FromHandle<a11_http2_client_t>(client)));
}

JNIEXPORT void JNICALL Java_a11_internal_NativeApi_http2ClientRelease(
    JNIEnv*, jclass, jlong client) {
  auto* c = FromHandle<a11_http2_client_t>(client);
  if (c != nullptr) {
    a11_http2_client_destroy(c);
    delete c;
  }
}

JNIEXPORT void JNICALL Java_a11_internal_NativeApi_registryRegisterHttpActions(
    JNIEnv* env, jclass, jlong reg) {
  ThrowStatus(
      env, a11_register_http_actions(FromHandle<a11_action_registry_t>(reg)));
}

/* --- ABI 2.1 Observability Spans ----------------------------------------- */

JNIEXPORT void JNICALL
Java_a11_internal_NativeApi_obsClearRecordedSpans(JNIEnv*, jclass) {
  a11_obs_clear_recorded_spans();
}

JNIEXPORT jlong JNICALL Java_a11_internal_NativeApi_obsSpanStartRoot(
    JNIEnv* env, jclass, jstring name, jint kind,
    jstring preassigned_trace_id) {
  const std::string n = FromJString(env, name);
  const std::string tid = FromJString(env, preassigned_trace_id);
  auto* span = new a11_obs_span_t{};
  a11_status_t err = a11_obs_start_root_span(
      AsView(n), static_cast<int32_t>(kind), AsView(tid), span);
  if (!a11_status_is_ok(err)) {
    delete span;
    ThrowStatus(env, err);
    return 0;
  }
  return ToHandle(span);
}

JNIEXPORT jlong JNICALL Java_a11_internal_NativeApi_obsSpanStartChild(
    JNIEnv* env, jclass, jstring name, jint kind, jlong parent) {
  const std::string n = FromJString(env, name);
  auto* span = new a11_obs_span_t{};
  a11_status_t err = a11_obs_start_child_span(
      AsView(n), static_cast<int32_t>(kind),
      FromHandle<a11_obs_span_t>(parent), span);
  if (!a11_status_is_ok(err)) {
    delete span;
    ThrowStatus(env, err);
    return 0;
  }
  return ToHandle(span);
}

JNIEXPORT jboolean JNICALL Java_a11_internal_NativeApi_obsSpanIsRecording(
    JNIEnv*, jclass, jlong span) {
  return a11_obs_span_is_recording(FromHandle<a11_obs_span_t>(span))
             ? JNI_TRUE
             : JNI_FALSE;
}

JNIEXPORT jstring JNICALL Java_a11_internal_NativeApi_obsSpanTraceId(
    JNIEnv* env, jclass, jlong span) {
  return CopyStringFromC(env, [&](char* dst, size_t cap, size_t* len) {
    return a11_obs_span_trace_id_copy(FromHandle<a11_obs_span_t>(span), dst,
                                      cap, len);
  });
}

JNIEXPORT jstring JNICALL Java_a11_internal_NativeApi_obsSpanSpanId(
    JNIEnv* env, jclass, jlong span) {
  return CopyStringFromC(env, [&](char* dst, size_t cap, size_t* len) {
    return a11_obs_span_span_id_copy(FromHandle<a11_obs_span_t>(span), dst, cap,
                                     len);
  });
}

JNIEXPORT void JNICALL Java_a11_internal_NativeApi_obsSpanSetStringAttribute(
    JNIEnv* env, jclass, jlong span, jstring key, jstring value) {
  const std::string k = FromJString(env, key);
  const std::string v = FromJString(env, value);
  a11_obs_span_set_string_attribute(FromHandle<a11_obs_span_t>(span), AsView(k),
                                    AsView(v));
}

JNIEXPORT void JNICALL Java_a11_internal_NativeApi_obsSpanSetIntAttribute(
    JNIEnv* env, jclass, jlong span, jstring key, jlong value) {
  const std::string k = FromJString(env, key);
  a11_obs_span_set_int_attribute(FromHandle<a11_obs_span_t>(span), AsView(k),
                                 static_cast<int64_t>(value));
}

JNIEXPORT void JNICALL Java_a11_internal_NativeApi_obsSpanAddEvent(
    JNIEnv* env, jclass, jlong span, jstring name) {
  const std::string n = FromJString(env, name);
  a11_obs_span_add_event(FromHandle<a11_obs_span_t>(span), AsView(n));
}

JNIEXPORT void JNICALL Java_a11_internal_NativeApi_obsSpanSetStatus(
    JNIEnv* env, jclass, jlong span, jint code, jstring msg) {
  const std::string m = FromJString(env, msg);
  a11_status_t st = a11_status_make(static_cast<int32_t>(code), AsView(m));
  a11_obs_span_set_status(FromHandle<a11_obs_span_t>(span), st);
  a11_status_destroy(&st);
}

JNIEXPORT void JNICALL Java_a11_internal_NativeApi_obsSpanEnd(JNIEnv*, jclass,
                                                              jlong span) {
  a11_obs_span_end(FromHandle<a11_obs_span_t>(span));
}

JNIEXPORT void JNICALL Java_a11_internal_NativeApi_obsSpanRelease(JNIEnv*,
                                                                  jclass,
                                                                  jlong span) {
  auto* s = FromHandle<a11_obs_span_t>(span);
  if (s != nullptr) {
    a11_obs_span_destroy(s);
    delete s;
  }
}

/* --- ABI 2.2 Programmable Callbacks & WireStream/Session/Service --------- */

JNIEXPORT jlong JNICALL Java_a11_internal_NativeApi_callbackTakeSession(
    JNIEnv* env, jclass, jlong handle) {
  auto* call = FromHandle<JniCallbackCall>(handle);
  if (call == nullptr) {
    ThrowStatus(env, a11_status_make(A11_STATUS_INVALID_ARGUMENT,
                                     {"callback call is null", 21}));
    return 0;
  }
  return ToHandle(call->TakeSession());
}

JNIEXPORT jlong JNICALL Java_a11_internal_NativeApi_callbackTakeStream(
    JNIEnv* env, jclass, jlong handle) {
  auto* call = FromHandle<JniCallbackCall>(handle);
  if (call == nullptr) {
    ThrowStatus(env, a11_status_make(A11_STATUS_INVALID_ARGUMENT,
                                     {"callback call is null", 21}));
    return 0;
  }
  return ToHandle(call->TakeStream());
}

JNIEXPORT jlong JNICALL Java_a11_internal_NativeApi_callbackTakeMessage(
    JNIEnv* env, jclass, jlong handle) {
  auto* call = FromHandle<JniCallbackCall>(handle);
  if (call == nullptr) {
    ThrowStatus(env, a11_status_make(A11_STATUS_INVALID_ARGUMENT,
                                     {"callback call is null", 21}));
    return 0;
  }
  return ToHandle(call->TakeMessage());
}

JNIEXPORT void JNICALL Java_a11_internal_NativeApi_callbackComplete(
    JNIEnv* env, jclass, jlong handle, jint status_code, jstring msg) {
  auto* call = FromHandle<JniCallbackCall>(handle);
  if (call == nullptr) {
    return;
  }
  const std::string m = FromJString(env, msg);
  ThrowStatus(env, call->Complete(static_cast<int32_t>(status_code), AsView(m)));
}

JNIEXPORT void JNICALL
Java_a11_internal_NativeApi_callbackRelease(JNIEnv*, jclass, jlong handle) {
  delete FromHandle<JniCallbackCall>(handle);
}

JNIEXPORT void JNICALL Java_a11_internal_NativeApi_wireMessageAddNodeFragment(
    JNIEnv* env, jclass, jlong message, jstring node_id, jlong chunk, jint seq,
    jboolean continued) {
  const std::string id = FromJString(env, node_id);
  ThrowStatus(env, a11_wire_message_add_node_fragment(
                       FromHandle<a11_wire_message_t>(message), AsView(id),
                       FromHandle<a11_chunk_t>(chunk), static_cast<int32_t>(seq),
                       continued == JNI_TRUE));
}

JNIEXPORT void JNICALL Java_a11_internal_NativeApi_wireStreamSend(
    JNIEnv* env, jclass, jlong stream, jlong message) {
  ThrowStatus(env, a11_wire_stream_send(FromHandle<a11_wire_stream_t>(stream),
                                        FromHandle<a11_wire_message_t>(message)));
}

JNIEXPORT void JNICALL Java_a11_internal_NativeApi_wireStreamStartStart(
    JNIEnv* env, jclass, jlong stream, jlong att, jlong on_msg_token,
    jlong on_done_token, jlongArray out) {
  auto* holder = FromHandle<JniAttachmentHandle>(att);
  if ((on_msg_token != 0 || on_done_token != 0) &&
      (holder == nullptr || holder->queue == nullptr)) {
    ThrowStatus(env, a11_status_make(A11_STATUS_INVALID_ARGUMENT,
                                     {"attachment is null", 18}));
    return;
  }
  auto* msg_ctx =
      on_msg_token != 0
          ? new JniHostHandlerCtx{holder->queue,
                                  static_cast<uint64_t>(on_msg_token)}
          : nullptr;
  auto* done_ctx =
      on_done_token != 0
          ? new JniHostHandlerCtx{holder->queue,
                                  static_cast<uint64_t>(on_done_token)}
          : nullptr;
  StartUnitOp(env, out, [&](a11_future_unit_t* fut) {
    return a11_wire_stream_start(
        FromHandle<a11_wire_stream_t>(stream),
        msg_ctx != nullptr ? &OnWireMessageTrampoline : nullptr, msg_ctx,
        msg_ctx != nullptr ? &DestroyHostHandlerCtx : nullptr,
        done_ctx != nullptr ? &OnDoneTrampoline : nullptr, done_ctx,
        done_ctx != nullptr ? &DestroyHostHandlerCtx : nullptr, fut);
  });
}

JNIEXPORT void JNICALL Java_a11_internal_NativeApi_wireStreamAcceptStart(
    JNIEnv* env, jclass, jlong stream, jlong att, jlong on_msg_token,
    jlong on_done_token, jlongArray out) {
  auto* holder = FromHandle<JniAttachmentHandle>(att);
  if ((on_msg_token != 0 || on_done_token != 0) &&
      (holder == nullptr || holder->queue == nullptr)) {
    ThrowStatus(env, a11_status_make(A11_STATUS_INVALID_ARGUMENT,
                                     {"attachment is null", 18}));
    return;
  }
  auto* msg_ctx =
      on_msg_token != 0
          ? new JniHostHandlerCtx{holder->queue,
                                  static_cast<uint64_t>(on_msg_token)}
          : nullptr;
  auto* done_ctx =
      on_done_token != 0
          ? new JniHostHandlerCtx{holder->queue,
                                  static_cast<uint64_t>(on_done_token)}
          : nullptr;
  StartUnitOp(env, out, [&](a11_future_unit_t* fut) {
    return a11_wire_stream_accept(
        FromHandle<a11_wire_stream_t>(stream),
        msg_ctx != nullptr ? &OnWireMessageTrampoline : nullptr, msg_ctx,
        msg_ctx != nullptr ? &DestroyHostHandlerCtx : nullptr,
        done_ctx != nullptr ? &OnDoneTrampoline : nullptr, done_ctx,
        done_ctx != nullptr ? &DestroyHostHandlerCtx : nullptr, fut);
  });
}

JNIEXPORT void JNICALL Java_a11_internal_NativeApi_wireStreamDrainOutgoingStart(
    JNIEnv* env, jclass, jlong stream, jlongArray out) {
  StartUnitOp(env, out, [&](a11_future_unit_t* fut) {
    return a11_wire_stream_drain_outgoing(FromHandle<a11_wire_stream_t>(stream),
                                          fut);
  });
}

JNIEXPORT jlongArray JNICALL
Java_a11_internal_NativeApi_wsServerStartWithHandler(
    JNIEnv* env, jclass, jstring host, jint port, jstring cert_pem,
    jstring key_pem, jlong att, jlong on_stream_token) {
  auto* att_holder = FromHandle<JniAttachmentHandle>(att);
  if (att_holder == nullptr || att_holder->queue == nullptr ||
      on_stream_token == 0) {
    ThrowStatus(env, a11_status_make(A11_STATUS_INVALID_ARGUMENT,
                                     {"invalid on_stream handler", 25}));
    return nullptr;
  }
  const std::string h = FromJString(env, host);
  const std::string cert = FromJString(env, cert_pem);
  const std::string key = FromJString(env, key_pem);
  auto* ctx = new JniHostHandlerCtx{att_holder->queue,
                                    static_cast<uint64_t>(on_stream_token)};
  auto* holder = new JniWsServer{};
  uint16_t bound_port = 0;
  a11_status_t err = a11_websocket_wire_server_create_with_handler(
      AsView(h), static_cast<uint16_t>(port), AsView(cert), AsView(key),
      &OnStreamTrampoline, ctx, &DestroyHostHandlerCtx, &holder->server,
      &bound_port);
  if (!a11_status_is_ok(err)) {
    delete holder;
    ThrowStatus(env, err);
    return nullptr;
  }
  jlongArray arr = env->NewLongArray(2);
  jlong vals[2] = {ToHandle(holder), static_cast<jlong>(bound_port)};
  env->SetLongArrayRegion(arr, 0, 2, vals);
  return arr;
}

JNIEXPORT jlongArray JNICALL
Java_a11_internal_NativeApi_httpSseServerStartWithHandler(
    JNIEnv* env, jclass, jstring host, jint port, jstring cert_pem,
    jstring key_pem, jlong att, jlong on_stream_token) {
  auto* att_holder = FromHandle<JniAttachmentHandle>(att);
  if (att_holder == nullptr || att_holder->queue == nullptr ||
      on_stream_token == 0) {
    ThrowStatus(env, a11_status_make(A11_STATUS_INVALID_ARGUMENT,
                                     {"invalid on_stream handler", 25}));
    return nullptr;
  }
  const std::string h = FromJString(env, host);
  const std::string cert = FromJString(env, cert_pem);
  const std::string key = FromJString(env, key_pem);
  auto* ctx = new JniHostHandlerCtx{att_holder->queue,
                                    static_cast<uint64_t>(on_stream_token)};
  auto* holder = new JniHttpSseServer{};
  uint16_t bound_port = 0;
  a11_status_t err = a11_http_sse_server_create_with_handler(
      AsView(h), static_cast<uint16_t>(port), AsView(cert), AsView(key),
      &OnStreamTrampoline, ctx, &DestroyHostHandlerCtx, &holder->server,
      &bound_port);
  if (!a11_status_is_ok(err)) {
    delete holder;
    ThrowStatus(env, err);
    return nullptr;
  }
  jlongArray arr = env->NewLongArray(2);
  jlong vals[2] = {ToHandle(holder), static_cast<jlong>(bound_port)};
  env->SetLongArrayRegion(arr, 0, 2, vals);
  return arr;
}

JNIEXPORT jlongArray JNICALL
Java_a11_internal_NativeApi_tcpServerStartWithHandler(
    JNIEnv* env, jclass, jstring host, jint port, jboolean compact_envelopes,
    jlong att, jlong on_stream_token) {
  auto* att_holder = FromHandle<JniAttachmentHandle>(att);
  if (att_holder == nullptr || att_holder->queue == nullptr ||
      on_stream_token == 0) {
    ThrowStatus(env, a11_status_make(A11_STATUS_INVALID_ARGUMENT,
                                     {"invalid on_stream handler", 25}));
    return nullptr;
  }
  const std::string h = FromJString(env, host);
  auto* ctx = new JniHostHandlerCtx{att_holder->queue,
                                    static_cast<uint64_t>(on_stream_token)};
  auto* holder = new JniTcpServer{};
  uint16_t bound_port = 0;
  a11_status_t err = a11_tcp_wire_server_create_with_handler(
      AsView(h), static_cast<uint16_t>(port), compact_envelopes == JNI_TRUE,
      &OnStreamTrampoline, ctx, &DestroyHostHandlerCtx, &holder->server,
      &bound_port);
  if (!a11_status_is_ok(err)) {
    delete holder;
    ThrowStatus(env, err);
    return nullptr;
  }
  jlongArray arr = env->NewLongArray(2);
  jlong vals[2] = {ToHandle(holder), static_cast<jlong>(bound_port)};
  env->SetLongArrayRegion(arr, 0, 2, vals);
  return arr;
}

JNIEXPORT jlongArray JNICALL
Java_a11_internal_NativeApi_udpServerStartWithHandler(
    JNIEnv* env, jclass, jstring host, jint port, jboolean reliable,
    jboolean compact_envelopes, jlong att, jlong on_stream_token) {
  auto* att_holder = FromHandle<JniAttachmentHandle>(att);
  if (att_holder == nullptr || att_holder->queue == nullptr ||
      on_stream_token == 0) {
    ThrowStatus(env, a11_status_make(A11_STATUS_INVALID_ARGUMENT,
                                     {"invalid on_stream handler", 25}));
    return nullptr;
  }
  const std::string h = FromJString(env, host);
  auto* ctx = new JniHostHandlerCtx{att_holder->queue,
                                    static_cast<uint64_t>(on_stream_token)};
  auto* holder = new JniUdpServer{};
  uint16_t bound_port = 0;
  a11_status_t err = a11_udp_wire_server_create_with_handler(
      AsView(h), static_cast<uint16_t>(port), reliable == JNI_TRUE,
      compact_envelopes == JNI_TRUE, &OnStreamTrampoline, ctx,
      &DestroyHostHandlerCtx, &holder->server, &bound_port);
  if (!a11_status_is_ok(err)) {
    delete holder;
    ThrowStatus(env, err);
    return nullptr;
  }
  jlongArray arr = env->NewLongArray(2);
  jlong vals[2] = {ToHandle(holder), static_cast<jlong>(bound_port)};
  env->SetLongArrayRegion(arr, 0, 2, vals);
  return arr;
}

JNIEXPORT jlong JNICALL
Java_a11_internal_NativeApi_webrtcServerStartWithHandler(
    JNIEnv* env, jclass, jstring identity, jlong signalling, jlong att,
    jlong on_stream_token) {
  auto* att_holder = FromHandle<JniAttachmentHandle>(att);
  if (att_holder == nullptr || att_holder->queue == nullptr ||
      on_stream_token == 0) {
    ThrowStatus(env, a11_status_make(A11_STATUS_INVALID_ARGUMENT,
                                     {"invalid on_stream handler", 25}));
    return 0;
  }
  const std::string id = FromJString(env, identity);
  auto* ctx = new JniHostHandlerCtx{att_holder->queue,
                                    static_cast<uint64_t>(on_stream_token)};
  auto* holder = new JniWebRtcServer{};
  a11_status_t err = a11_webrtc_wire_server_create_with_handler(
      AsView(id), FromHandle<a11_signalling_service_t>(signalling),
      &OnStreamTrampoline, ctx, &DestroyHostHandlerCtx, &holder->server);
  if (!a11_status_is_ok(err)) {
    delete holder;
    ThrowStatus(env, err);
    return 0;
  }
  return ToHandle(holder);
}

JNIEXPORT jlong JNICALL Java_a11_internal_NativeApi_sessionCreateWithCallbacks(
    JNIEnv* env, jclass, jlong node_map, jlong registry,
    jobjectArray header_keys, jobjectArray header_values, jlong att,
    jlong on_msg_token, jlong on_done_token) {
  auto* att_holder = FromHandle<JniAttachmentHandle>(att);
  if ((on_msg_token != 0 || on_done_token != 0) &&
      (att_holder == nullptr || att_holder->queue == nullptr)) {
    ThrowStatus(env, a11_status_make(A11_STATUS_INVALID_ARGUMENT,
                                     {"attachment is null", 18}));
    return 0;
  }
  std::vector<std::string> keys;
  std::vector<std::vector<uint8_t>> vals;
  std::vector<a11_kv_bytes_t> hdrs;
  if (header_keys != nullptr && header_values != nullptr) {
    const jsize n = std::min(env->GetArrayLength(header_keys),
                             env->GetArrayLength(header_values));
    keys.reserve(static_cast<size_t>(n));
    vals.reserve(static_cast<size_t>(n));
    hdrs.reserve(static_cast<size_t>(n));
    for (jsize i = 0; i < n; ++i) {
      auto* jk =
          static_cast<jstring>(env->GetObjectArrayElement(header_keys, i));
      auto* jv =
          static_cast<jbyteArray>(env->GetObjectArrayElement(header_values, i));
      keys.push_back(FromJString(env, jk));
      std::vector<uint8_t> buf;
      if (jv != nullptr) {
        const jsize len = env->GetArrayLength(jv);
        if (len > 0) {
          buf.resize(static_cast<size_t>(len));
          env->GetByteArrayRegion(jv, 0, len,
                                  reinterpret_cast<jbyte*>(buf.data()));
        }
        env->DeleteLocalRef(jv);
      }
      vals.push_back(std::move(buf));
      if (jk != nullptr) {
        env->DeleteLocalRef(jk);
      }
    }
    for (size_t i = 0; i < keys.size(); ++i) {
      hdrs.push_back({AsView(keys[i]),
                      {vals[i].empty() ? nullptr : vals[i].data(),
                       vals[i].size()}});
    }
  }
  auto* msg_ctx =
      on_msg_token != 0
          ? new JniHostHandlerCtx{att_holder->queue,
                                  static_cast<uint64_t>(on_msg_token)}
          : nullptr;
  auto* done_ctx =
      on_done_token != 0
          ? new JniHostHandlerCtx{att_holder->queue,
                                  static_cast<uint64_t>(on_done_token)}
          : nullptr;
  auto* sess = new a11_session_t{};
  a11_status_t err = a11_session_init_with_callbacks(
      FromHandle<a11_node_map_t>(node_map),
      FromHandle<a11_action_registry_t>(registry),
      hdrs.empty() ? nullptr : hdrs.data(), hdrs.size(),
      msg_ctx != nullptr ? &OnSessionStreamMessageTrampoline : nullptr, msg_ctx,
      msg_ctx != nullptr ? &DestroyHostHandlerCtx : nullptr,
      done_ctx != nullptr ? &OnSessionStreamDoneTrampoline : nullptr, done_ctx,
      done_ctx != nullptr ? &DestroyHostHandlerCtx : nullptr, sess);
  if (!a11_status_is_ok(err)) {
    delete sess;
    ThrowStatus(env, err);
    return 0;
  }
  return ToHandle(sess);
}

JNIEXPORT void JNICALL
Java_a11_internal_NativeApi_sessionDispatchWireMessageStart(
    JNIEnv* env, jclass, jlong session, jlong message, jlong stream,
    jlongArray out) {
  StartUnitOp(env, out, [&](a11_future_unit_t* fut) {
    return a11_session_dispatch_wire_message(
        FromHandle<a11_session_t>(session),
        FromHandle<a11_wire_message_t>(message),
        FromHandle<a11_wire_stream_t>(stream), fut);
  });
}

JNIEXPORT jstring JNICALL Java_a11_internal_NativeApi_sessionId(JNIEnv* env,
                                                                jclass,
                                                                jlong session) {
  return CopyStringFromC(env, [&](char* dst, size_t cap, size_t* len) {
    return a11_session_get_id_copy(FromHandle<a11_session_t>(session), dst, cap,
                                   len);
  });
}

JNIEXPORT void JNICALL
Java_a11_internal_NativeApi_sessionHalfClose(JNIEnv* env, jclass,
                                             jlong session) {
  ThrowStatus(env, a11_session_half_close(FromHandle<a11_session_t>(session)));
}

JNIEXPORT jlong JNICALL Java_a11_internal_NativeApi_serviceCreateWithCallbacks(
    JNIEnv* env, jclass, jlong registry, jlong node_map,
    jboolean auto_half_close, jlong att, jlong on_conn_token,
    jlong on_msg_token, jlong on_done_token) {
  auto* att_holder = FromHandle<JniAttachmentHandle>(att);
  if ((on_conn_token != 0 || on_msg_token != 0 || on_done_token != 0) &&
      (att_holder == nullptr || att_holder->queue == nullptr)) {
    ThrowStatus(env, a11_status_make(A11_STATUS_INVALID_ARGUMENT,
                                     {"attachment is null", 18}));
    return 0;
  }
  auto* conn_ctx =
      on_conn_token != 0
          ? new JniHostHandlerCtx{att_holder->queue,
                                  static_cast<uint64_t>(on_conn_token)}
          : nullptr;
  auto* msg_ctx =
      on_msg_token != 0
          ? new JniHostHandlerCtx{att_holder->queue,
                                  static_cast<uint64_t>(on_msg_token)}
          : nullptr;
  auto* done_ctx =
      on_done_token != 0
          ? new JniHostHandlerCtx{att_holder->queue,
                                  static_cast<uint64_t>(on_done_token)}
          : nullptr;
  auto* svc = new a11_service_t{};
  a11_status_t err = a11_service_init_with_callbacks(
      FromHandle<a11_action_registry_t>(registry),
      FromHandle<a11_node_map_t>(node_map), auto_half_close == JNI_TRUE,
      conn_ctx != nullptr ? &OnServiceConnectionTrampoline : nullptr, conn_ctx,
      conn_ctx != nullptr ? &DestroyHostHandlerCtx : nullptr,
      msg_ctx != nullptr ? &OnSessionStreamMessageTrampoline : nullptr, msg_ctx,
      msg_ctx != nullptr ? &DestroyHostHandlerCtx : nullptr,
      done_ctx != nullptr ? &OnSessionStreamDoneTrampoline : nullptr, done_ctx,
      done_ctx != nullptr ? &DestroyHostHandlerCtx : nullptr, svc);
  if (!a11_status_is_ok(err)) {
    delete svc;
    ThrowStatus(env, err);
    return 0;
  }
  return ToHandle(svc);
}

}  // extern "C"
