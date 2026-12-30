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

#include "a11/net/http2.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <deque>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <uvw.hpp>
#include <vector>

#if !defined(_WIN32)
#include <fcntl.h>
#include <unistd.h>
#endif

#include <absl/base/no_destructor.h>
#include <absl/base/thread_annotations.h>
#include <absl/container/flat_hash_map.h>
#include <absl/container/flat_hash_set.h>
#include <absl/log/log.h>
#include <absl/status/status.h>
#include <absl/status/status_macros.h>
#include <absl/status/statusor.h>
#include <absl/strings/ascii.h>
#include <absl/strings/numbers.h>
#include <absl/strings/str_cat.h>
#include <absl/time/clock.h>
#include <absl/time/time.h>
#include <nghttp2/nghttp2.h>
#include <openssl/err.h>
#include <openssl/ssl.h>
#include <openssl/x509_vfy.h>
#include <openssl/x509v3.h>
#include <uv.h>

#include "a11/concurrency/executor.h"
#include "a11/concurrency/future.h"
#include "a11/factory.h"
#include "a11/io/buffer.h"
#include "a11/net/http/url.h"
#include "a11/net/internal/exception_guarded_callbacks.h"
#include "a11/net/internal/http1_connection.h"
#include "a11/net/internal/http3_connection.h"
#include "a11/net/internal/http_alternatives.h"
#include "a11/net/internal/http_connection.h"
#include "a11/net/internal/http_streams.h"
#include "a11/net/internal/http_transport.h"
#include "a11/status.h"
#include "a11/stores/internal/chunk_store_common.h"
#include "absl/strings/match.h"
#include "thread/boost_primitives.h"
#include "thread/executor.h"

namespace a11::net {

using internal::CreateTlsContext;
using internal::HttpTransport;
using internal::IsIpAddress;
using internal::OpenSslErrorMessage;
using internal::ProtocolPolicy;
using internal::RunOnUv;
using internal::RunStatusOnUv;
using internal::SslContext;
using internal::TlsError;
using internal::UvError;
using internal::UvExecutor;

namespace {

/// Whether every byte of @p text is legal in a lowercase HTTP/2 token.
///
/// Field names and the extended-CONNECT `:protocol` share this rule: HTTP/2
/// requires field names to be lowercase on the wire, so an upper-case byte is a
/// protocol error rather than something to normalise.
bool IsLowercaseToken(std::string_view text) {
  return std::all_of(text.begin(), text.end(), [](unsigned char value) {
    return value == '-' || value == '_' || value == '.' ||
           absl::ascii_isdigit(value) || (value >= 'a' && value <= 'z');
  });
}

/** The connection-level HTTP/2 receive window. */
// A connection grants at least this credit and at least one stream's receive
// budget. Body readers enforce their separately configured storage bounds.
constexpr std::int32_t kDefaultConnectionWindowSize = 16 * 1024 * 1024;

/**
 * How much space a response batch reserves on its first DATA frame.
 *
 * One TCP read commonly carries several 16 KiB frames, and a batch is bounded
 * by
 * what a single read delivered, so this is sized to libuv's read buffer.
 * Reserving up front means the batch grows by appending into spare capacity
 * rather than reallocating and copying its way up.
 */
constexpr size_t kResponseBatchReserve = 64 * 1024;
constexpr size_t kMaxPooledStreams = 64;
constexpr size_t kMaxRetainedStreamBufferBytes = 64 * 1024;
constexpr size_t kMaxRetainedStreamHeaders = 64;

void ClearBounded(std::string* absl_nonnull value) {
  value->clear();
  if (value->capacity() > kMaxRetainedStreamBufferBytes) {
    std::string().swap(*value);
  }
}

void ClearBounded(HttpHeaders* absl_nonnull headers) {
  headers->clear();
  if (headers->capacity() > kMaxRetainedStreamHeaders) {
    HttpHeaders().swap(*headers);
  }
}

// The per-stream receive credit is bounded by the receiving body budget.
inline std::int32_t StreamWindowSize(size_t receive_budget) {
  constexpr size_t kFloor = 256 * 1024;
  constexpr size_t kCeiling = 128 * 1024 * 1024;
  return static_cast<std::int32_t>(
      std::clamp(receive_budget, kFloor, kCeiling));
}

absl::Status Nghttp2Error(int code, std::string_view operation) {
  return absl::InternalError(
      absl::StrCat(operation, " failed: ", nghttp2_strerror(code)));
}

std::vector<nghttp2_nv> MakeNv(
    const std::vector<std::pair<std::string, std::string>>& values) {
  std::vector<nghttp2_nv> result;
  result.reserve(values.size());
  for (const auto& [name, value] : values) {
    result.push_back(nghttp2_nv{
        .name = reinterpret_cast<std::uint8_t*>(const_cast<char*>(name.data())),
        .value =
            reinterpret_cast<std::uint8_t*>(const_cast<char*>(value.data())),
        .namelen = name.size(),
        .valuelen = value.size(),
        .flags = NGHTTP2_NV_FLAG_NONE});
  }
  return result;
}

std::vector<std::pair<std::string, std::string>> RequestHeaders(
    std::string_view method, std::string_view scheme,
    std::string_view authority, std::string_view path,
    std::string_view protocol, HttpHeaders headers) {
  std::vector<std::pair<std::string, std::string>> values;
  values.reserve(headers.size() + 4 + (protocol.empty() ? 0 : 1));
  values.emplace_back(":method", method);
  if (!protocol.empty()) {
    values.emplace_back(":protocol", protocol);
  }
  values.emplace_back(":scheme", scheme);
  values.emplace_back(":authority", authority);
  values.emplace_back(":path", path);
  for (auto& header : headers) {
    values.push_back(std::move(header));
  }
  return values;
}

std::vector<std::pair<std::string, std::string>> ResponseHeaders(
    int status, HttpHeaders headers) {
  std::vector<std::pair<std::string, std::string>> values;
  values.reserve(headers.size() + 1);
  values.emplace_back(":status", std::to_string(status));
  for (auto& header : headers) {
    values.push_back(std::move(header));
  }
  return values;
}

absl::Status Http2StreamError(std::uint32_t error_code,
                              std::string_view context) {
  if (error_code == NGHTTP2_NO_ERROR) {
    return absl::OkStatus();
  }
  if (error_code == NGHTTP2_CANCEL) {
    return absl::CancelledError(absl::StrCat(context, " was cancelled"));
  }
  if (error_code == NGHTTP2_REFUSED_STREAM) {
    return absl::UnavailableError(absl::StrCat(context, " was refused"));
  }
  if (error_code == NGHTTP2_ENHANCE_YOUR_CALM) {
    return absl::ResourceExhaustedError(
        absl::StrCat(context, " exceeded peer limits"));
  }
  return absl::UnavailableError(
      absl::StrCat(context, " closed with HTTP/2 error ", error_code));
}

std::uint32_t StatusToHttp2Error(const absl::Status& status) {
  if (absl::IsCancelled(status) || absl::IsDeadlineExceeded(status)) {
    return NGHTTP2_CANCEL;
  }
  if (absl::IsResourceExhausted(status) || absl::IsOutOfRange(status)) {
    return NGHTTP2_ENHANCE_YOUR_CALM;
  }
  return NGHTTP2_INTERNAL_ERROR;
}

size_t DefaultIoThreads() {
  const size_t hw = std::thread::hardware_concurrency();
  if (hw >= 8) {
    return 8;
  }
  return std::clamp<size_t>(hw / 2, 1, 8);
}

size_t EffectiveIoThreads(size_t requested) {
  if (requested == 0) {
    return DefaultIoThreads();
  }
  return std::clamp<size_t>(requested, 1, 64);
}

// Dedicated libuv event loop thread used to spread concurrent HTTP/2
// connections across CPU cores. Spawned lazily so single-connection users pay
// zero thread overhead.
class WorkerUvLoop {
 public:
  static absl::StatusOr<std::shared_ptr<WorkerUvLoop>> Create() {
    std::shared_ptr<WorkerUvLoop> worker(new WorkerUvLoop());
    ABSL_RETURN_IF_ERROR(worker->Start());
    return worker;
  }

  ~WorkerUvLoop() { Stop(); }

  absl::Status Post(std::function<void()> work,
                    const void* order_key = nullptr) {
    if (!work) {
      return absl::InvalidArgumentError("uv work must be callable");
    }
    std::shared_ptr<uvw::async_handle> async;
    {
      thread::MutexLock lock(&mu_);
      if (!accepting_) {
        return absl::FailedPreconditionError(
            "The HTTP/2 worker libuv loop is stopped");
      }
      work_.push_back(Item{.key = order_key, .work = std::move(work)});
      if (!async_pending_.exchange(true, std::memory_order_acq_rel)) {
        async = async_;
      }
    }
    if (async != nullptr) {
      const int result = async->send();
      if (result != 0) {
        async_pending_.store(false, std::memory_order_release);
        return UvError(result, "uv_async_send");
      }
    }
    return absl::OkStatus();
  }

  [[nodiscard]] std::shared_ptr<uvw::loop> loop() const { return loop_; }

  [[nodiscard]] bool IsLoopThread() const {
    return loop_thread_id_ == std::this_thread::get_id();
  }

  void Stop() {
    std::thread thread_to_join;
    {
      thread::MutexLock lock(&mu_);
      if (!started_) {
        stop_requested_ = true;
        accepting_ = false;
        stopped_ = true;
        cv_.SignalAll();
        return;
      }
      if (stop_requested_) {
        if (!IsLoopThread()) {
          while (!stopped_) {
            cv_.Wait(&mu_);
          }
        }
        return;
      }
      stop_requested_ = true;
      accepting_ = false;
      if (async_ != nullptr) {
        (void)async_->send();
      }
      if (IsLoopThread()) {
        if (thread_.joinable()) {
          thread_.detach();
        }
        return;
      }
      thread_to_join = std::move(thread_);
    }
    if (thread_to_join.joinable()) {
      thread_to_join.join();
    }
    {
      thread::MutexLock lock(&mu_);
      stopped_ = true;
      cv_.SignalAll();
    }
  }

 private:
  struct Item {
    const void* key = nullptr;
    std::function<void()> work;
  };

  WorkerUvLoop() = default;

  absl::Status Start() {
    // Ensure SIGPIPE disposition and process-wide uv initialization have run.
    (void)UvExecutor::Instance();
    loop_ = uvw::loop::create();
    if (loop_ == nullptr) {
      return absl::ResourceExhaustedError("Cannot create HTTP/2 worker loop");
    }
    async_ = loop_->uninitialized_resource<uvw::async_handle>();
    const int initialized = async_->init();
    if (initialized != 0) {
      return UvError(initialized, "Initializing HTTP/2 worker uv_async_handle");
    }
    async_->on<uvw::async_event>(
        [this](const uvw::async_event&, uvw::async_handle&) { Drain(); });
    thread_ = std::thread([this]() {
      {
        thread::MutexLock lock(&mu_);
        loop_thread_id_ = std::this_thread::get_id();
        started_ = true;
        cv_.SignalAll();
      }
      loop_->run();
    });
    thread::MutexLock lock(&mu_);
    while (!started_) {
      cv_.Wait(&mu_);
    }
    return absl::OkStatus();
  }

  static void RunBatch(std::deque<Item>* absl_nonnull batch) {
    if (batch->size() <= 1) {
      for (Item& item : *batch) {
        item.work();
      }
      return;
    }
    const void* first_key = batch->front().key;
    bool single_key = true;
    for (const Item& item : *batch) {
      if (item.key != first_key) {
        single_key = false;
        break;
      }
    }
    if (single_key) {
      for (Item& item : *batch) {
        item.work();
      }
      return;
    }
    std::vector<const void*> keys;
    absl::flat_hash_map<const void*, std::deque<std::function<void()>>> lanes;
    for (Item& item : *batch) {
      auto [lane, fresh] = lanes.try_emplace(item.key);
      if (fresh) {
        keys.push_back(item.key);
      }
      lane->second.push_back(std::move(item.work));
    }
    size_t remaining = batch->size();
    while (remaining > 0) {
      for (const void* key : keys) {
        std::deque<std::function<void()>>& lane = lanes.at(key);
        if (lane.empty()) {
          continue;
        }
        std::function<void()> work = std::move(lane.front());
        lane.pop_front();
        --remaining;
        work();
      }
    }
  }

  void Drain() {
    while (true) {
      async_pending_.store(false, std::memory_order_seq_cst);
      std::deque<Item> batch;
      bool should_close = false;
      {
        thread::MutexLock lock(&mu_);
        batch.swap(work_);
        if (batch.empty() && stop_requested_) {
          should_close = true;
        }
      }
      if (batch.empty()) {
        if (should_close && async_ != nullptr && !async_->closing()) {
          async_->close();
        }
        return;
      }
      RunBatch(&batch);
    }
  }

  mutable thread::Mutex mu_;
  thread::CondVar cv_;
  std::atomic<bool> async_pending_{false};
  bool started_ ABSL_GUARDED_BY(mu_) = false;
  bool accepting_ ABSL_GUARDED_BY(mu_) = true;
  bool stop_requested_ ABSL_GUARDED_BY(mu_) = false;
  bool stopped_ ABSL_GUARDED_BY(mu_) = false;
  std::deque<Item> work_ ABSL_GUARDED_BY(mu_);
  std::thread::id loop_thread_id_;
  std::shared_ptr<uvw::loop> loop_;
  std::shared_ptr<uvw::async_handle> async_;
  std::thread thread_;
};

// Lightweight handle targeting either a dedicated WorkerUvLoop or (when null)
// the process-wide UvExecutor::Instance().
struct LoopRef {
  std::shared_ptr<WorkerUvLoop> worker;

  [[nodiscard]] bool IsLoopThread() const {
    return worker != nullptr ? worker->IsLoopThread()
                             : UvExecutor::Instance().IsLoopThread();
  }

  [[nodiscard]] std::shared_ptr<uvw::loop> loop() const {
    return worker != nullptr ? worker->loop() : UvExecutor::Instance().loop();
  }

  absl::Status Post(std::function<void()> work,
                    const void* order_key = nullptr) const {
    return worker != nullptr
               ? worker->Post(std::move(work), order_key)
               : UvExecutor::Instance().Post(std::move(work), order_key);
  }

  template <typename T>
  absl::StatusOr<T> Run(std::function<absl::StatusOr<T>()> operation,
                        const void* order_key = nullptr) const {
    if (IsLoopThread()) {
      return operation();
    }
    auto promise = std::make_shared<a11::Promise<T>>();
    a11::Future<T> future = promise->future();
    ABSL_RETURN_IF_ERROR(Post(
        [promise, operation = std::move(operation)]() mutable {
          (void)promise->SetResult(operation());
        },
        order_key));
    return future.Await();
  }

  absl::Status RunStatus(std::function<absl::Status()> operation,
                         const void* order_key = nullptr) const {
    absl::StatusOr<a11::Unit> result = Run<a11::Unit>(
        [operation =
             std::move(operation)]() mutable -> absl::StatusOr<a11::Unit> {
          ABSL_RETURN_IF_ERROR(operation());
          return a11::Unit{};
        },
        order_key);
    return result.status();
  }
};

// Process-wide lazy pool of client HTTP/2 libuv loops. Slot 0 is the shared
// UvExecutor::Instance(), so single-connection and sequential clients spawn
// zero extra threads, while concurrent multi-connection clients spread evenly
// across independent I/O threads.
class ClientLoopPool {
 public:
  static ClientLoopPool& Instance() {
    static absl::NoDestructor<ClientLoopPool> pool;
    return *pool;
  }

  struct Lease {
    LoopRef loop;
    size_t slot = 0;
    ClientLoopPool* absl_nullable pool = nullptr;

    ~Lease() {
      if (pool != nullptr) {
        pool->Release(slot);
      }
    }
  };

  std::shared_ptr<Lease> Acquire(size_t max_loops) {
    const size_t limit = std::clamp<size_t>(max_loops, 1, kMaxSlots);
    size_t chosen = 0;
    std::shared_ptr<WorkerUvLoop> worker;
    {
      thread::MutexLock lock(&mu_);
      size_t min_active = slots_[0].active;
      for (size_t index = 1; index < limit; ++index) {
        if (slots_[index].active < min_active) {
          min_active = slots_[index].active;
          chosen = index;
        }
      }
      ++slots_[chosen].active;
      if (chosen > 0) {
        worker = slots_[chosen].loop;
      }
    }
    if (chosen > 0 && worker == nullptr) {
      absl::StatusOr<std::shared_ptr<WorkerUvLoop>> created =
          WorkerUvLoop::Create();
      if (created.ok()) {
        std::shared_ptr<WorkerUvLoop> duplicate;
        {
          thread::MutexLock lock(&mu_);
          if (slots_[chosen].loop == nullptr) {
            slots_[chosen].loop = std::move(*created);
          } else {
            duplicate = std::move(*created);
          }
          worker = slots_[chosen].loop;
        }
        if (duplicate != nullptr) {
          duplicate->Stop();
        }
      } else {
        LOG(WARNING) << "Could not start HTTP/2 client worker loop, falling "
                        "back to default loop: "
                     << created.status();
        {
          thread::MutexLock lock(&mu_);
          if (slots_[chosen].active > 0) {
            --slots_[chosen].active;
          }
          ++slots_[0].active;
        }
        chosen = 0;
      }
    }
    auto lease = std::make_shared<Lease>();
    lease->loop = LoopRef{.worker = std::move(worker)};
    lease->slot = chosen;
    lease->pool = this;
    return lease;
  }

 private:
  friend class absl::NoDestructor<ClientLoopPool>;

  static constexpr size_t kMaxSlots = 8;

  struct Slot {
    std::shared_ptr<WorkerUvLoop> loop;
    size_t active = 0;
  };

  ClientLoopPool() = default;

  void Release(size_t slot) {
    thread::MutexLock lock(&mu_);
    if (slot < kMaxSlots && slots_[slot].active > 0) {
      --slots_[slot].active;
    }
  }

  mutable thread::Mutex mu_;
  std::array<Slot, kMaxSlots> slots_ ABSL_GUARDED_BY(mu_);
};

#if !defined(_WIN32)
struct OwnedFd {
  int fd = -1;

  explicit OwnedFd(int value) : fd(value) {}

  ~OwnedFd() { Close(); }

  int Release() { return std::exchange(fd, -1); }

  void Close() {
    if (fd >= 0) {
      (void)::close(fd);
      fd = -1;
    }
  }
};
#endif

}  // namespace

Http2RequestBodyStream::State* absl_nonnull Http2RequestBodyStream::state() {
  return static_cast<State*>(this);
}

const Http2RequestBodyStream::State* absl_nonnull
Http2RequestBodyStream::state() const {
  return static_cast<const State*>(this);
}

a11::Future<std::optional<std::string>> Http2RequestBodyStream::Read() {
  State* self = state();
  std::string chunk;
  bool has_chunk = false;
  std::function<void(size_t)> consumed;
  bool done = false;
  absl::Status status;
  a11::Future<std::optional<std::string>> future;
  {
    thread::MutexLock lock(&self->mu);
    if (self->pending_read.has_value()) {
      return a11::FailedFuture<std::optional<std::string>>(
          absl::FailedPreconditionError(
              "Only one HTTP/2 request-body Read may be outstanding"));
    }
    if (!self->chunks.empty()) {
      chunk = std::move(self->chunks.front());
      self->chunks.pop_front();
      self->buffered_bytes -= chunk.size();
      if (!self->done) {
        consumed = self->consume;
      }
      has_chunk = true;
    } else if (self->done) {
      done = true;
      status = self->status;
    } else {
      self->pending_read.emplace();
      future = self->pending_read->future();
    }
  }
  if (has_chunk) {
    if (consumed) {
      consumed(chunk.size());
    }
    return a11::ReadyFuture(std::optional<std::string>(std::move(chunk)));
  }
  if (done) {
    if (!status.ok()) {
      return a11::FailedFuture<std::optional<std::string>>(status);
    }
    return a11::ReadyFuture(std::optional<std::string>());
  }
  return future;
}

a11::Task Http2RequestBodyStream::Done() const {
  return state()->done_future;
}

absl::Status Http2RequestBodyStream::Cancel(absl::Status status) {
  if (status.ok()) {
    return absl::InvalidArgumentError("Cancellation status must be non-OK");
  }
  State* self = state();
  std::function<absl::Status(absl::Status)> cancel;
  {
    thread::MutexLock lock(&self->mu);
    if (self->done) {
      return absl::OkStatus();
    }
    cancel = self->cancel;
  }
  if (!cancel) {
    return absl::FailedPreconditionError(
        "HTTP/2 request body is not attached to a stream");
  }
  return cancel(std::move(status));
}

HttpStreamId Http2RequestBodyStream::stream_id() const {
  const State* self = state();
  thread::MutexLock lock(&self->mu);
  return self->stream_id;
}

Http2ResponseStream::State* absl_nonnull Http2ResponseStream::state() {
  return static_cast<State*>(this);
}

const Http2ResponseStream::State* absl_nonnull Http2ResponseStream::state()
    const {
  return static_cast<const State*>(this);
}

a11::Future<HttpResponseHead> Http2ResponseStream::Headers() const {
  return state()->headers_future;
}

a11::Future<std::optional<std::string>> Http2ResponseStream::Read() {
  State* self = state();
  std::string chunk;
  bool has_chunk = false;
  std::function<void(size_t)> consumed;
  bool done = false;
  absl::Status status;
  a11::Future<std::optional<std::string>> future;
  std::function<void(bool)> resume;
  {
    thread::MutexLock lock(&self->mu);
    if (self->pending_read.has_value()) {
      return a11::FailedFuture<std::optional<std::string>>(
          absl::FailedPreconditionError(
              "Only one HTTP/2 response Read may be outstanding"));
    }
    if (!self->chunks.empty()) {
      chunk = std::move(self->chunks.front());
      self->chunks.pop_front();
      self->buffered_bytes -= chunk.size();
      if (!self->done) {
        consumed = self->consume;
      }
      has_chunk = true;
      // Resume at the low-water mark rather than as soon as one chunk leaves,
      // so a reader keeping pace does not toggle the socket on every chunk.
      if (self->buffered_bytes <= self->max_buffered_bytes / 2) {
        resume = self->set_read_paused;
      }
    } else if (self->done) {
      done = true;
      status = self->status;
    } else {
      self->pending_read.emplace();
      future = self->pending_read->future();
      // Nothing buffered and someone is waiting: definitely take more.
      resume = self->set_read_paused;
    }
  }
  if (resume) {
    resume(false);
  }
  if (has_chunk) {
    if (consumed) {
      consumed(chunk.size());
    }
    return a11::ReadyFuture(std::optional<std::string>(std::move(chunk)));
  }
  if (done) {
    if (!status.ok()) {
      return a11::FailedFuture<std::optional<std::string>>(status);
    }
    return a11::ReadyFuture(std::optional<std::string>());
  }
  return future;
}

a11::Future<HttpHeaders> Http2ResponseStream::Trailers() const {
  return state()->trailers_future;
}

a11::Future<std::optional<HttpPushedResponse>> Http2ResponseStream::NextPush() {
  State* self = state();
  std::optional<HttpPushedResponse> promised;
  bool done = false;
  absl::Status status;
  a11::Future<std::optional<HttpPushedResponse>> future;
  {
    thread::MutexLock lock(&self->mu);
    if (self->pending_push.has_value()) {
      return a11::FailedFuture<std::optional<HttpPushedResponse>>(
          absl::FailedPreconditionError(
              "Only one HTTP/2 NextPush may be outstanding"));
    }
    if (!self->pushes.empty()) {
      promised = std::move(self->pushes.front());
      self->pushes.pop_front();
    } else if (self->done) {
      // Queue drained and the associated response has ended: no further promise
      // can arrive on it.
      done = true;
      status = self->status;
    } else {
      self->pending_push.emplace();
      future = self->pending_push->future();
    }
  }
  if (promised.has_value()) {
    return a11::ReadyFuture(std::move(promised));
  }
  if (done) {
    if (!status.ok()) {
      return a11::FailedFuture<std::optional<HttpPushedResponse>>(status);
    }
    return a11::ReadyFuture(std::optional<HttpPushedResponse>());
  }
  return future;
}

a11::Task Http2ResponseStream::Done() const {
  return state()->done_future;
}

absl::Status Http2ResponseStream::Cancel(absl::Status status) {
  if (status.ok()) {
    return absl::InvalidArgumentError("Cancellation status must be non-OK");
  }
  State* self = state();
  std::function<absl::Status(absl::Status)> cancel;
  {
    thread::MutexLock lock(&self->mu);
    if (self->done) {
      return absl::OkStatus();
    }
    cancel = self->cancel;
  }
  if (!cancel) {
    return absl::FailedPreconditionError(
        "HTTP/2 response is not attached to a request");
  }
  return cancel(std::move(status));
}

HttpStreamId Http2ResponseStream::stream_id() const {
  const State* self = state();
  thread::MutexLock lock(&self->mu);
  return self->stream_id;
}

void NormalizeHttpHeaders(HttpHeaders* headers) {
  for (auto& [name, value] : *headers) {
    (void)value;
    absl::AsciiStrToLower(&name);
  }
}

std::optional<std::string> GetHttpHeader(const HttpHeaders& headers,
                                         std::string_view name) {
  std::string normalized(name);
  absl::AsciiStrToLower(&normalized);
  const auto iterator = std::find_if(
      headers.begin(), headers.end(),
      [&](const auto& header) { return header.first == normalized; });
  if (iterator == headers.end()) {
    return std::nullopt;
  }
  return iterator->second;
}

void EraseHttpHeader(HttpHeaders* headers, std::string_view name) {
  std::string normalized(name);
  absl::AsciiStrToLower(&normalized);
  std::erase_if(*headers,
                [&](const auto& header) { return header.first == normalized; });
}

void SetHttpHeader(HttpHeaders* headers, std::string name, std::string value) {
  absl::AsciiStrToLower(&name);
  EraseHttpHeader(headers, name);
  headers->emplace_back(std::move(name), std::move(value));
}

absl::Status ValidateHttpHeaders(const HttpHeaders& headers) {
  for (const auto& [name, value] : headers) {
    if (name.empty() || name.front() == ':') {
      return absl::InvalidArgumentError(
          "Application HTTP headers must have non-pseudo field names");
    }
    if (!IsLowercaseToken(name)) {
      return absl::InvalidArgumentError(
          absl::StrCat("Invalid lowercase HTTP/2 field name: ", name));
    }
    if (absl::StrContains(value, '\0') || absl::StrContains(value, '\r') ||
        absl::StrContains(value, '\n')) {
      return absl::InvalidArgumentError(
          absl::StrCat("Invalid HTTP/2 field value for ", name));
    }
  }
  return absl::OkStatus();
}

absl::Status Http2TlsOptions::Validate() const {
  const bool has_certificate = !certificate_pem_file.empty();
  const bool has_key = !key_pem_file.empty();
  if (has_certificate != has_key) {
    return absl::InvalidArgumentError(
        "TLS certificate_pem_file and key_pem_file must be set together");
  }
  if (!enabled && (has_certificate || !ca_certificate_pem_file.empty())) {
    return absl::InvalidArgumentError(
        "TLS certificate paths require tls.enabled=true");
  }
  return absl::OkStatus();
}

absl::Status Http2Options::Validate() const {
  if (max_request_body_size == 0 || max_response_body_size == 0 ||
      max_buffered_request_bytes == 0 || max_buffered_response_bytes == 0 ||
      http3_max_pending_write_bytes == 0) {
    return absl::InvalidArgumentError(
        "HTTP/2 body and buffer limits must be positive");
  }
  if (!enable_h3 && !enable_h2 && !enable_h2c && !enable_http1) {
    return absl::InvalidArgumentError(
        "At least one of enable_h2, enable_h2c, enable_http1 must be set");
  }
  if (tls.enabled && !enable_h3 && !enable_h2 && !enable_http1) {
    return absl::InvalidArgumentError(
        "A TLS endpoint must enable HTTP/2 (h2) or HTTP/1.1; h2c is cleartext");
  }
  if (!tls.enabled && !enable_h2c && !enable_http1) {
    return absl::InvalidArgumentError(
        "A cleartext endpoint must enable h2c or HTTP/1.1");
  }
  if (client_preference == ProtocolPreference::kHttp2 && !enable_h2 &&
      !enable_h2c) {
    return absl::InvalidArgumentError(
        "client_preference=kHttp2 requires enable_h2 or enable_h2c");
  }
  if (client_preference == ProtocolPreference::kHttp11 && !enable_http1) {
    return absl::InvalidArgumentError(
        "client_preference=kHttp11 requires enable_http1");
  }
  if (enable_h3 && !tls.enabled) {
    return absl::InvalidArgumentError("HTTP/3 requires TLS");
  }
  if (http3_connect_timeout <= absl::ZeroDuration()) {
    return absl::InvalidArgumentError(
        "HTTP/3 connect timeout must be positive");
  }
  if (client_preference == ProtocolPreference::kHttp3 && !enable_h3) {
    return absl::InvalidArgumentError("HTTP/3 preference requires enable_h3");
  }
  return tls.Validate();
}

class Http2Connection final : public internal::HttpTransport,
                              public HttpConnection,
                              public a11::Factory<Http2Connection> {
  friend class a11::Factory<Http2Connection>;

 public:
  std::string_view protocol() const override { return "h2"; }

  bool multiplexed() const override { return true; }

  /// Down-casts the shared HttpTransport identity to this concrete type.
  std::shared_ptr<Http2Connection> Self() {
    return std::static_pointer_cast<Http2Connection>(shared_from_this());
  }

  ~Http2Connection() override {
    if (session_ != nullptr) {
      nghttp2_session_del(session_);
    }
    // The base HttpTransport frees the SSL object.
  }

  using HttpTransport::Close;

  absl::Status Close(absl::Status status) override {
    std::shared_ptr<Http2Connection> self = Self();
    return RunStatusOnLoop(
        [self = std::move(self), status = std::move(status)]() {
          self->CloseOnLoop(status);
          return absl::OkStatus();
        });
  }

  absl::StatusOr<std::shared_ptr<Http2ResponseStream>> SubmitRequest(
      std::string method, std::string scheme, std::string authority,
      std::string path, HttpHeaders headers, std::string body) override {
    std::shared_ptr<Http2Connection> self = Self();
    return RunOnLoop<std::shared_ptr<Http2ResponseStream>>(
        [self = std::move(self), method = std::move(method),
         scheme = std::move(scheme), authority = std::move(authority),
         path = std::move(path), headers = std::move(headers),
         body = std::move(body)]() mutable
            -> absl::StatusOr<std::shared_ptr<Http2ResponseStream>> {
          return self->SubmitRequestOnLoop(std::move(method), scheme, authority,
                                           std::move(path), std::move(headers),
                                           std::move(body));
        });
  }

  absl::StatusOr<std::shared_ptr<Http2DuplexStream>> SubmitDuplex(
      std::string protocol, std::string scheme, std::string authority,
      std::string path, HttpHeaders headers) override {
    std::shared_ptr<Http2Connection> self = Self();
    return RunOnLoop<std::shared_ptr<Http2DuplexStream>>(
        [self = std::move(self), protocol = std::move(protocol),
         scheme = std::move(scheme), authority = std::move(authority),
         path = std::move(path), headers = std::move(headers)]() mutable
            -> absl::StatusOr<std::shared_ptr<Http2DuplexStream>> {
          return self->SubmitDuplexOnLoop(std::move(protocol), scheme,
                                          authority, std::move(path),
                                          std::move(headers));
        });
  }

  absl::StatusOr<std::shared_ptr<Http2DuplexStream>> SubmitStreamingRequest(
      std::string method, std::string scheme, std::string authority,
      std::string path, HttpHeaders headers) override {
    std::shared_ptr<Http2Connection> self = Self();
    return RunOnLoop<std::shared_ptr<Http2DuplexStream>>(
        [self = std::move(self), method = std::move(method),
         scheme = std::move(scheme), authority = std::move(authority),
         path = std::move(path), headers = std::move(headers)]() mutable
            -> absl::StatusOr<std::shared_ptr<Http2DuplexStream>> {
          return self->OpenDuplexOnLoop(std::move(method), /*protocol=*/{},
                                        scheme, authority, std::move(path),
                                        std::move(headers));
        });
  }

  absl::Status WriteRequest(HttpStreamId stream_id, std::string data) override {
    return WriteRequestBuffer(stream_id, io::Buffer(std::move(data)));
  }

  absl::Status WriteRequestBuffer(HttpStreamId stream_id, io::Buffer data) {
    std::shared_ptr<Http2Connection> self = Self();
    const size_t bytes = data.size();
    return PostWriteOnLoop(bytes, [self = std::move(self), stream_id,
                                   data = std::move(data)]() mutable {
      return self->WriteRequestOnLoop(stream_id, std::move(data));
    });
  }

  absl::Status FinishRequest(HttpStreamId stream_id) override {
    std::shared_ptr<Http2Connection> self = Self();
    return RunStatusOnLoop([self = std::move(self), stream_id]() {
      return self->FinishRequestOnLoop(stream_id);
    });
  }

  absl::Status SendHeaders(HttpStreamId stream_id, int status,
                           HttpHeaders headers) override {
    std::shared_ptr<Http2Connection> self = Self();
    return RunStatusOnLoop([self = std::move(self), stream_id, status,
                            headers = std::move(headers)]() mutable {
      return self->SendHeadersOnLoop(stream_id, status, std::move(headers));
    });
  }

  absl::Status Write(HttpStreamId stream_id, std::string data) override {
    return WriteBuffer(stream_id, io::Buffer(std::move(data)));
  }

  absl::Status WriteBuffer(HttpStreamId stream_id, io::Buffer data) {
    std::shared_ptr<Http2Connection> self = Self();
    const size_t bytes = data.size();
    return PostWriteOnLoop(bytes, [self = std::move(self), stream_id,
                                   data = std::move(data)]() mutable {
      return self->WriteOnLoop(stream_id, std::move(data));
    });
  }

  absl::Status Finish(HttpStreamId stream_id) override {
    std::shared_ptr<Http2Connection> self = Self();
    return RunStatusOnLoop([self = std::move(self), stream_id]() {
      return self->FinishOnLoop(stream_id);
    });
  }

  absl::Status FinishWithTrailers(HttpStreamId stream_id,
                                  HttpHeaders trailers) override {
    std::shared_ptr<Http2Connection> self = Self();
    return RunStatusOnLoop([self = std::move(self), stream_id,
                            trailers = std::move(trailers)]() mutable {
      return self->FinishOnLoop(stream_id, std::move(trailers));
    });
  }

  absl::Status SendResponse(HttpStreamId stream_id, int status,
                            HttpHeaders headers, std::string body) override {
    std::shared_ptr<Http2Connection> self = Self();
    return RunStatusOnLoop([self = std::move(self), stream_id, status,
                            headers = std::move(headers),
                            body = std::move(body)]() mutable -> absl::Status {
      ABSL_RETURN_IF_ERROR(
          self->SendHeadersOnLoop(stream_id, status, std::move(headers)));
      if (!body.empty()) {
        ABSL_RETURN_IF_ERROR(
            self->WriteOnLoop(stream_id, io::Buffer(std::move(body))));
      }
      return self->FinishOnLoop(stream_id);
    });
  }

  absl::StatusOr<std::shared_ptr<Http2ResponseWriter>> SubmitPushPromise(
      HttpStreamId stream_id, std::string method, std::string path,
      HttpHeaders headers) override {
    std::shared_ptr<Http2Connection> self = Self();
    return RunOnLoop<std::shared_ptr<Http2ResponseWriter>>(
        [self = std::move(self), stream_id, method = std::move(method),
         path = std::move(path), headers = std::move(headers)]() mutable
            -> absl::StatusOr<std::shared_ptr<Http2ResponseWriter>> {
          return self->SubmitPushPromiseOnLoop(stream_id, std::move(method),
                                               std::move(path),
                                               std::move(headers));
        });
  }

  absl::Status AbortResponse(HttpStreamId stream_id,
                             absl::Status status) override {
    if (status.ok()) {
      return absl::InvalidArgumentError("Response abort status must be non-OK");
    }
    std::shared_ptr<Http2Connection> self = Self();
    return RunStatusOnLoop([self = std::move(self), stream_id,
                            status = std::move(status)]() mutable {
      Stream* stream = self->FindStream(stream_id);
      if (stream == nullptr) {
        return absl::OkStatus();
      }
      if (!stream->response_headers_sent) {
        HttpHeaders headers;
        headers.emplace_back("content-type", "text/plain; charset=utf-8");
        return self->SendResponseOnLoop(
            stream_id, StatusCodeToHttp(status.code()), std::move(headers),
            std::string(status.message()));
      }
      const int submitted =
          nghttp2_submit_rst_stream(self->session_, NGHTTP2_FLAG_NONE,
                                    stream->id, StatusToHttp2Error(status));
      if (submitted != 0) {
        return Nghttp2Error(submitted, "nghttp2_submit_rst_stream");
      }
      return self->SendSession();
    });
  }

  absl::Status CancelRequest(std::int32_t stream_id, absl::Status status) {
    if (status.ok()) {
      return absl::InvalidArgumentError("Request cancel status must be non-OK");
    }
    std::shared_ptr<Http2Connection> self = Self();
    return RunStatusOnLoop([self = std::move(self), stream_id,
                            status = std::move(status)]() mutable {
      return self->CancelRequestOnLoop(stream_id, std::move(status));
    });
  }

  absl::StatusOr<bool> ResponseHeadersSent(HttpStreamId stream_id) override {
    std::shared_ptr<Http2Connection> self = Self();
    return RunOnLoop<bool>(
        [self = std::move(self), stream_id]() -> absl::StatusOr<bool> {
          Stream* stream = self->FindStream(stream_id);
          if (stream == nullptr) {
            return false;
          }
          return stream->response_headers_sent;
        });
  }

  absl::StatusOr<bool> ResponseFinished(HttpStreamId stream_id) override {
    std::shared_ptr<Http2Connection> self = Self();
    return RunOnLoop<bool>(
        [self = std::move(self), stream_id]() -> absl::StatusOr<bool> {
          Stream* stream = self->FindStream(stream_id);
          if (stream == nullptr) {
            return true;
          }
          return stream->outbound_finished;
        });
  }

  [[nodiscard]] bool secure() const override { return ssl_context_ != nullptr; }

 private:
  struct Stream {
    std::int32_t id = -1;
    HttpHeaders inbound_headers;
    HttpRequest request;
    /**
     * The origin this exchange is against, kept apart from @c request because
     * DispatchRequest moves that into the handler. A push promise needs them
     * afterwards: it names a request on the same origin, and an empty
     * `:authority` is a protocol error the peer resets the stream over.
     */
    std::string origin_scheme;
    std::string origin_authority;
    bool request_dispatched = false;
    bool request_too_large = false;
    bool duplex = false;
    /// A stream this side never opened, created by a PUSH_PROMISE. Its response
    /// head arrives as a HEADERS block with no request of ours preceding it.
    bool pushed = false;
    bool response_headers_sent = false;
    bool response_headers_received = false;
    bool remote_end = false;
    io::Buffer outbound;
    bool outbound_finished = false;
    /**
     * A trailer section to send once the body reaches its end, and whether one
     * is still owed.
     *
     * Trailers cannot be submitted up front: they follow the last DATA frame,
     * so the data source has to withhold END_STREAM and submit them at the
     * moment it reports EOF. See DataSourceReadCallback.
     */
    HttpHeaders outbound_trailers;
    bool outbound_trailers_pending = false;
    std::shared_ptr<Http2ResponseStream::State> response;
    /**
     * Response DATA received so far in this receive batch, not yet handed to
     * the reader. See FlushResponseData: one buffer per TCP read rather than
     * one per DATA frame.
     */
    std::string pending_response_data;
    /**
     * Streaming request DATA received so far in this receive batch, not yet
     * handed to the reader. See FlushRequestData: one buffer per TCP read
     * rather than one per DATA frame.
     */
    std::string pending_request_data;
    std::shared_ptr<Http2RequestBodyStream::State> request_body;
    std::shared_ptr<Http2ResponseWriter::State> writer;

    void Reset() {
      id = -1;
      ClearBounded(&inbound_headers);
      ClearBounded(&request.method);
      ClearBounded(&request.protocol);
      ClearBounded(&request.scheme);
      ClearBounded(&request.authority);
      ClearBounded(&request.path);
      ClearBounded(&request.headers);
      ClearBounded(&request.body);
      request.body_stream.reset();
      ClearBounded(&origin_scheme);
      ClearBounded(&origin_authority);
      request_dispatched = false;
      request_too_large = false;
      duplex = false;
      pushed = false;
      response_headers_sent = false;
      response_headers_received = false;
      remote_end = false;
      outbound.Clear();
      outbound_finished = false;
      ClearBounded(&outbound_trailers);
      outbound_trailers_pending = false;
      response.reset();
      ClearBounded(&pending_response_data);
      ClearBounded(&pending_request_data);
      request_body.reset();
      writer.reset();
    }
  };

  std::unique_ptr<Stream> AcquireStream() {
    if (!free_streams_.empty()) {
      std::unique_ptr<Stream> stream = std::move(free_streams_.back());
      free_streams_.pop_back();
      return stream;
    }
    return std::make_unique<Stream>();
  }

  void RecycleStream(std::unique_ptr<Stream> stream) {
    if (stream == nullptr || closed_ ||
        free_streams_.size() >= kMaxPooledStreams) {
      return;
    }
    stream->Reset();
    free_streams_.push_back(std::move(stream));
  }

  Http2Connection(
      InitTag<Role::kClient> tag, std::shared_ptr<uvw::tcp_handle> tcp,
      Http2Options options, SslContext tls_context = {},
      std::string tls_server_name = {},
      std::function<void(HttpTransport* absl_nonnull)> on_closed = {},
      LoopRef loop_ref = {})
      : HttpTransport(tag, std::move(tcp), std::move(options),
                      std::move(tls_context), std::move(tls_server_name),
                      std::move(on_closed)),
        loop_ref_(std::move(loop_ref)) {}

  Http2Connection(
      InitTag<Role::kServer> tag, std::shared_ptr<uvw::tcp_handle> tcp,
      Http2RequestHandler handler, Http2Options options,
      SslContext tls_context = {},
      std::function<void(HttpTransport* absl_nonnull)> on_closed = {},
      std::string prebuffered = {}, LoopRef loop_ref = {})
      : HttpTransport(tag, std::move(tcp), std::move(options),
                      std::move(tls_context), std::move(on_closed)),
        loop_ref_(std::move(loop_ref)),
        // The handler is the server owner's, and the fiber that runs it below
        // is A11's, so it is guarded on the way in. See
        // net/internal/exception_guarded_callbacks.h.
        handler_(internal::GuardRequestHandler(std::move(handler))),
        prebuffered_(std::move(prebuffered)) {}

  template <typename T>
  absl::StatusOr<T> RunOnLoop(std::function<absl::StatusOr<T>()> operation) {
    return loop_ref_.Run<T>(std::move(operation), this);
  }

  absl::Status RunStatusOnLoop(std::function<absl::Status()> operation) {
    return loop_ref_.RunStatus(std::move(operation), this);
  }

  absl::Status PostWriteOnLoop(std::size_t bytes,
                               std::function<absl::Status()> write) {
    if (!write) {
      return absl::InvalidArgumentError("write work must be callable");
    }
    if (loop_ref_.IsLoopThread() || !connected_.load() ||
        queued_write_bytes_.load(std::memory_order_relaxed) >=
            internal::kMaxQueuedWriteBytes) {
      return RunStatusOnLoop(std::move(write));
    }
    std::shared_ptr<Http2Connection> self = Self();
    queued_write_bytes_.fetch_add(bytes, std::memory_order_relaxed);
    const absl::Status posted = loop_ref_.Post(
        [self = std::move(self), bytes, write = std::move(write)]() mutable {
          absl::Status status = write();
          self->queued_write_bytes_.fetch_sub(bytes, std::memory_order_relaxed);
          if (!status.ok()) {
            self->CloseOnLoop(std::move(status));
          }
        },
        this);
    if (!posted.ok()) {
      queued_write_bytes_.fetch_sub(bytes, std::memory_order_relaxed);
    }
    return posted;
  }

  void SetReadPausedOnLoop(bool paused) {
    if (read_paused_.exchange(paused) == paused) {
      return;
    }
    std::weak_ptr<Http2Connection> weak = Self();
    const auto apply = [weak, paused] {
      std::shared_ptr<Http2Connection> self = weak.lock();
      if (self == nullptr || self->closed_ || self->tcp_ == nullptr) {
        return;
      }
      if (paused) {
        self->tcp_->stop();
      } else {
        self->tcp_->read();
      }
    };
    if (loop_ref_.IsLoopThread()) {
      apply();
    } else {
      (void)loop_ref_.Post(apply, this);
    }
  }

  // Creates the nghttp2 session and queues the SETTINGS preface, then hands the
  // socket to the shared transport (which drives TLS or the cleartext start).
  absl::Status Initialize(InitTag<Role::kClient> tag) {
    ABSL_RETURN_IF_ERROR(InitializeSession());
    return InitializeTransport(tag);
  }

  absl::Status Initialize(InitTag<Role::kServer> tag) {
    ABSL_RETURN_IF_ERROR(InitializeSession());
    return InitializeTransport(tag, std::move(prebuffered_));
  }

  absl::Status InitializeSession() {
    nghttp2_session_callbacks* callbacks = nullptr;
    int result = nghttp2_session_callbacks_new(&callbacks);
    if (result != 0) {
      return Nghttp2Error(result, "nghttp2_session_callbacks_new");
    }
    nghttp2_session_callbacks_set_send_callback(callbacks, &SendCallback);
    nghttp2_session_callbacks_set_on_begin_headers_callback(
        callbacks, &OnBeginHeadersCallback);
    nghttp2_session_callbacks_set_on_header_callback(callbacks,
                                                     &OnHeaderCallback);
    nghttp2_session_callbacks_set_on_frame_recv_callback(callbacks,
                                                         &OnFrameRecvCallback);
    nghttp2_session_callbacks_set_on_data_chunk_recv_callback(
        callbacks, &OnDataChunkCallback);
    nghttp2_session_callbacks_set_on_stream_close_callback(
        callbacks, &OnStreamCloseCallback);
    result = server() ? nghttp2_session_server_new(&session_, callbacks, this)
                      : nghttp2_session_client_new(&session_, callbacks, this);
    nghttp2_session_callbacks_del(callbacks);
    if (result != 0) {
      return Nghttp2Error(result, server() ? "nghttp2_session_server_new"
                                           : "nghttp2_session_client_new");
    }
    const auto receive_window =
        StreamWindowSize(server() ? options_.max_buffered_request_bytes
                                  : options_.max_buffered_response_bytes);
    std::vector<nghttp2_settings_entry> settings{
        {NGHTTP2_SETTINGS_MAX_CONCURRENT_STREAMS, 256},
        {NGHTTP2_SETTINGS_INITIAL_WINDOW_SIZE,
         static_cast<std::uint32_t>(receive_window)}};
    if (server()) {
      // Extended CONNECT is a server capability. ENABLE_PUSH is
      // absent: a server may only ever send it as 0, so saying so adds nothing.
      settings.push_back({NGHTTP2_SETTINGS_ENABLE_CONNECT_PROTOCOL, 1});
    } else {
      // Whether this side will accept pushed responses. Sent either way --
      // nghttp2 defaults it to 1, and a client that is not reading NextPush()
      // must say 0 or the peer may open streams nothing will ever consume.
      settings.push_back(
          {NGHTTP2_SETTINGS_ENABLE_PUSH, options_.enable_push ? 1u : 0u});
    }
    result = nghttp2_submit_settings(session_, NGHTTP2_FLAG_NONE,
                                     settings.data(), settings.size());
    if (result != 0) {
      return Nghttp2Error(result, "nghttp2_submit_settings");
    }
    // SETTINGS_INITIAL_WINDOW_SIZE above governs *stream* windows only.
    result = nghttp2_session_set_local_window_size(
        session_, NGHTTP2_FLAG_NONE, /*stream_id=*/0,
        std::max(kDefaultConnectionWindowSize, receive_window));
    if (result != 0) {
      return Nghttp2Error(result, "nghttp2_session_set_local_window_size");
    }
    return absl::OkStatus();
  }

  // --- HttpTransport seams. ---

  /**
   * @brief Hand this batch's accumulated response DATA to the reader.
   *
   * nghttp2 delivers one callback per DATA frame -- 16 KiB by default -- so a
   * bulk transfer would otherwise cost an allocation, a promise resolution, a
   * fiber wake-up and a downstream write *per frame*. Everything that arrived
   * in
   * one TCP read is handed over together instead, which costs no latency at
   * all:
   * the bytes were already here, and the reader was going to be woken for them
   * regardless.
   *
   * Must run before the response is finished, or a reader would see end-of-
   * stream ahead of the last data.
   */
  enum class FlushResult { kOk, kStreamFailed, kCallbackFailure };

  void FlushResponseData(Stream* stream, bool reset_on_error = true) {
    if (stream == nullptr || stream->pending_response_data.empty() ||
        stream->response == nullptr) {
      return;
    }
    std::string batch = std::move(stream->pending_response_data);
    stream->pending_response_data.clear();
    const absl::Status pushed = stream->response->Push(std::move(batch));
    if (!pushed.ok()) {
      // The reader is gone or the stream is already over; the data has nowhere
      // to go and the stream should stop.
      stream->response->Finish(pushed);
      if (reset_on_error && session_ != nullptr) {
        (void)nghttp2_submit_rst_stream(session_, NGHTTP2_FLAG_NONE, stream->id,
                                        NGHTTP2_INTERNAL_ERROR);
      }
    }
  }

  /// Finish a response, delivering anything still accumulated first.
  void FinishResponse(Stream* stream, const absl::Status& status,
                      bool reset_on_error = true) {
    if (stream == nullptr || stream->response == nullptr) {
      return;
    }
    FlushResponseData(stream, reset_on_error);
    stream->response->Finish(status);
  }

  /**
   * @brief Hand this batch's accumulated streaming request DATA to the reader.
   *
   * Mirrors FlushResponseData on the server side so all 16 KiB DATA frames in
   * one TCP read reach the request-body reader as a single buffer, lock
   * acquisition, and fiber wake.
   */
  FlushResult FlushRequestData(Stream* stream, bool reset_on_error = true) {
    if (stream == nullptr || stream->pending_request_data.empty() ||
        stream->request_body == nullptr) {
      return FlushResult::kOk;
    }
    std::string batch = std::move(stream->pending_request_data);
    stream->pending_request_data.clear();
    const absl::Status pushed = stream->request_body->Push(std::move(batch));
    if (!pushed.ok()) {
      stream->request_body->Finish(pushed);
      if (reset_on_error && session_ != nullptr) {
        const int reset = nghttp2_submit_rst_stream(
            session_, NGHTTP2_FLAG_NONE, stream->id, NGHTTP2_ENHANCE_YOUR_CALM);
        if (reset != 0 && reset != NGHTTP2_ERR_STREAM_CLOSED) {
          return FlushResult::kCallbackFailure;
        }
      }
      return FlushResult::kStreamFailed;
    }
    return FlushResult::kOk;
  }

  /// Finish a streaming request body, delivering anything accumulated first.
  void FinishRequestBody(Stream* stream, const absl::Status& status,
                         bool reset_on_error = true) {
    if (stream == nullptr || stream->request_body == nullptr) {
      return;
    }
    (void)FlushRequestData(stream, reset_on_error);
    stream->request_body->Finish(status);
  }

  void FlushAllResponseData() {
    for (auto& [stream_id, stream] : streams_) {
      (void)stream_id;
      FlushResponseData(stream.get());
    }
  }

  void FlushAllRequestData() {
    for (auto& [stream_id, stream] : streams_) {
      (void)stream_id;
      (void)FlushRequestData(stream.get());
    }
  }

  absl::Status OnInboundPlaintext(const char* absl_nonnull data,
                                  size_t size) override {
    const ssize_t consumed = nghttp2_session_mem_recv(
        session_, reinterpret_cast<const std::uint8_t*>(data), size);
    if (consumed < 0) {
      return Nghttp2Error(static_cast<int>(consumed),
                          "nghttp2_session_mem_recv");
    }
    if (static_cast<size_t>(consumed) != size) {
      return absl::DataLossError(
          "nghttp2 did not consume the complete TCP frame");
    }
    // The batch boundary: everything this read carried is delivered as one
    // buffer per stream.
    if (server()) {
      FlushAllRequestData();
    } else {
      FlushAllResponseData();
    }
    return SendSession();
  }

  absl::Status SendProtocolPreamble() override { return SendSession(); }

  void OnClose(const absl::Status& status) override {
    for (auto& [stream_id, stream] : streams_) {
      (void)stream_id;
      if (stream->response != nullptr) {
        stream->response->Finish(status);
      }
      if (stream->request_body != nullptr) {
        stream->request_body->Finish(status);
      }
      if (stream->writer != nullptr) {
        stream->writer->Finish(status);
      }
    }
    streams_.clear();
    free_streams_.clear();
    if (session_ != nullptr) {
      nghttp2_session_del(session_);
      session_ = nullptr;
    }
  }

  absl::Status CancelRequestOnLoop(std::int32_t stream_id,
                                   absl::Status status) {
    Stream* stream = FindStream(stream_id);
    if (stream == nullptr) {
      return absl::OkStatus();
    }
    if (stream->response != nullptr) {
      stream->response->Finish(status);
    }
    const int submitted = nghttp2_submit_rst_stream(
        session_, NGHTTP2_FLAG_NONE, stream->id, StatusToHttp2Error(status));
    if (submitted != 0 && submitted != NGHTTP2_ERR_STREAM_CLOSED) {
      return Nghttp2Error(submitted, "nghttp2_submit_rst_stream");
    }
    return SendSession();
  }

  void ScheduleStreamDeadline(
      std::int32_t stream_id,
      const std::shared_ptr<Http2ResponseStream>& response,
      std::string_view message) {
    if (options_.deadline == absl::InfiniteFuture()) {
      return;
    }
    std::weak_ptr<Http2Connection> weak = Self();
    auto timer = std::make_shared<thread::Timer>(thread::ScheduleAt(
        options_.deadline,
        [weak, stream_id, message = std::string(message)]() mutable {
          if (const std::shared_ptr<Http2Connection> self = weak.lock()) {
            const HttpTransport* order_key = self.get();
            (void)self->loop_ref_.Post(
                [self, stream_id, message = std::move(message)]() mutable {
                  (void)self->CancelRequestOnLoop(
                      stream_id, absl::DeadlineExceededError(message));
                },
                order_key);
          }
        }));
    response->Done().OnReady([timer](const auto&) { timer->Cancel(); });
  }

  Stream* FindStream(HttpStreamId stream_id) {
    if (stream_id < 0 || stream_id > std::numeric_limits<std::int32_t>::max()) {
      return nullptr;
    }
    const auto id = static_cast<std::int32_t>(stream_id);
    const auto iterator = streams_.find(id);
    return iterator == streams_.end() ? nullptr : iterator->second.get();
  }

  absl::StatusOr<std::shared_ptr<Http2ResponseStream>> SubmitRequestOnLoop(
      std::string method, std::string_view scheme, std::string_view authority,
      std::string_view path, HttpHeaders headers, std::string body) {
    if (server()) {
      return absl::FailedPreconditionError(
          "A server HTTP/2 connection cannot submit requests");
    }
    if (closed_ || !connected_.load()) {
      return absl::UnavailableError("HTTP/2 connection is not connected");
    }
    if (method.empty() || scheme.empty() || authority.empty() || path.empty() ||
        path.front() != '/') {
      return absl::InvalidArgumentError(
          "HTTP/2 method, scheme, authority, and absolute path are required");
    }
    const std::string_view expected_scheme = secure() ? "https" : "http";
    if (scheme != expected_scheme) {
      return absl::InvalidArgumentError(absl::StrCat(
          "This HTTP/2 connection requires scheme '", expected_scheme, "'"));
    }
    absl::AsciiStrToUpper(&method);
    NormalizeHttpHeaders(&headers);
    ABSL_RETURN_IF_ERROR(ValidateHttpHeaders(headers));
    if (body.size() > options_.max_request_body_size) {
      return absl::OutOfRangeError(
          "HTTP/2 request body exceeds max_request_body_size");
    }

    auto stream = AcquireStream();
    stream->response = std::make_shared<Http2ResponseStream::State>(
        options_.max_buffered_response_bytes);
    if (!body.empty()) {
      stream->outbound.Append(std::move(body));
    }
    stream->outbound_finished = true;
    auto values =
        RequestHeaders(method, scheme, authority, path, {}, std::move(headers));
    auto fields = MakeNv(values);
    nghttp2_data_provider provider{};
    nghttp2_data_provider* provider_pointer = nullptr;
    if (!stream->outbound.empty()) {
      provider.source.ptr = stream.get();
      provider.read_callback = &DataSourceReadCallback;
      provider_pointer = &provider;
    }
    const std::int32_t stream_id =
        nghttp2_submit_request(session_, nullptr, fields.data(), fields.size(),
                               provider_pointer, stream.get());
    if (stream_id < 0) {
      return Nghttp2Error(stream_id, "nghttp2_submit_request");
    }
    stream->id = stream_id;
    std::weak_ptr<Http2Connection> weak = Self();
    {
      thread::MutexLock lock(&stream->response->mu);
      stream->response->stream_id = stream_id;
      stream->response->cancel =
          [weak, stream_id](absl::Status status) -> absl::Status {
        const std::shared_ptr<Http2Connection> self = weak.lock();
        if (self == nullptr) {
          return absl::OkStatus();
        }
        return self->CancelRequest(stream_id, std::move(status));
      };
      // Backpressure: a full response buffer stops the socket read, which
      // closes the TCP window back to the peer. See
      // Http2ResponseStream::State::set_read_paused.
      stream->response->set_read_paused = [weak](bool paused) {
        if (const std::shared_ptr<Http2Connection> self = weak.lock()) {
          self->SetReadPausedOnLoop(paused);
        }
      };
    }

    std::shared_ptr<Http2ResponseStream> response = stream->response;
    streams_.emplace(stream_id, std::move(stream));
    absl::Status sent = SendSession();
    if (!sent.ok()) {
      streams_.erase(stream_id);
      return sent;
    }
    ScheduleStreamDeadline(stream_id, response,
                           "HTTP/2 request exceeded its deadline");
    return response;
  }

  absl::StatusOr<std::shared_ptr<Http2DuplexStream>> SubmitDuplexOnLoop(
      std::string_view protocol, std::string_view scheme,
      std::string_view authority, std::string_view path, HttpHeaders headers) {
    if (protocol.empty()) {
      return absl::InvalidArgumentError(
          "HTTP/2 extended CONNECT requires a protocol");
    }
    if (!IsLowercaseToken(protocol)) {
      return absl::InvalidArgumentError(
          "HTTP/2 extended CONNECT protocol must be a lowercase token");
    }
    return OpenDuplexOnLoop("CONNECT", protocol, scheme, authority, path,
                            std::move(headers));
  }

  /**
   * Opens a stream whose request side stays writable after its headers.
   *
   * Two callers want this and they differ only in their pseudo-headers: an
   * extended CONNECT (`CONNECT` plus `:protocol`), and an ordinary method
   * sending a body it does not have in hand yet. The mechanism is the same
   * either way -- HEADERS without END_STREAM, and a data provider that defers
   * until Write() feeds it -- so it is written once.
   */
  absl::StatusOr<std::shared_ptr<Http2DuplexStream>> OpenDuplexOnLoop(
      std::string method, std::string_view protocol, std::string_view scheme,
      std::string_view authority, std::string_view path, HttpHeaders headers) {
    if (server()) {
      return absl::FailedPreconditionError(
          "A server HTTP/2 connection cannot submit requests");
    }
    if (closed_ || !connected_.load()) {
      return absl::UnavailableError("HTTP/2 connection is not connected");
    }
    if (method.empty() || scheme.empty() || authority.empty() || path.empty() ||
        path.front() != '/') {
      return absl::InvalidArgumentError(
          "HTTP/2 method, scheme, authority, and absolute path are required");
    }
    const std::string_view expected_scheme = secure() ? "https" : "http";
    if (scheme != expected_scheme) {
      return absl::InvalidArgumentError(absl::StrCat(
          "This HTTP/2 connection requires scheme '", expected_scheme, "'"));
    }
    absl::AsciiStrToUpper(&method);
    NormalizeHttpHeaders(&headers);
    ABSL_RETURN_IF_ERROR(ValidateHttpHeaders(headers));

    auto stream = AcquireStream();
    stream->duplex = true;
    stream->response = std::make_shared<Http2ResponseStream::State>(
        options_.max_buffered_response_bytes);
    auto values = RequestHeaders(method, scheme, authority, path, protocol,
                                 std::move(headers));
    auto fields = MakeNv(values);
    nghttp2_data_provider provider{};
    provider.source.ptr = stream.get();
    provider.read_callback = &DataSourceReadCallback;
    const std::int32_t stream_id =
        nghttp2_submit_request(session_, nullptr, fields.data(), fields.size(),
                               &provider, stream.get());
    if (stream_id < 0) {
      return Nghttp2Error(stream_id, "nghttp2_submit_request");
    }
    stream->id = stream_id;
    std::weak_ptr<Http2Connection> weak = Self();
    {
      thread::MutexLock lock(&stream->response->mu);
      stream->response->stream_id = stream_id;
      stream->response->cancel =
          [weak, stream_id](absl::Status status) -> absl::Status {
        std::shared_ptr<Http2Connection> self = weak.lock();
        if (self == nullptr) {
          return absl::OkStatus();
        }
        return self->CancelRequest(stream_id, std::move(status));
      };
      stream->response->set_read_paused = [weak](bool paused) {
        if (const std::shared_ptr<Http2Connection> self = weak.lock()) {
          self->SetReadPausedOnLoop(paused);
        }
      };
    }

    struct MakeDuplexEnabler final : Http2DuplexStream {
      MakeDuplexEnabler(std::weak_ptr<Http2Connection> connection,
                        std::shared_ptr<Http2ResponseStream> response)
          : Http2DuplexStream(std::move(connection), std::move(response)) {}
    };

    std::shared_ptr<Http2ResponseStream> response = stream->response;
    auto duplex = std::make_shared<MakeDuplexEnabler>(Self(), response);
    streams_.emplace(stream_id, std::move(stream));
    if (absl::Status send_status = SendSession(); !send_status.ok()) {
      streams_.erase(stream_id);
      return send_status;
    }
    ScheduleStreamDeadline(stream_id, response,
                           "HTTP/2 duplex stream exceeded its deadline");
    return duplex;
  }

  absl::Status SendHeadersOnLoop(HttpStreamId stream_id, int status,
                                 HttpHeaders headers) {
    if (!server()) {
      return absl::FailedPreconditionError(
          "A client HTTP/2 connection cannot send response headers");
    }
    if (status < 100 || status > 599) {
      return absl::InvalidArgumentError("HTTP response status is invalid");
    }
    internal::AdvertiseHttpAlternative(
        &headers, options_, static_cast<std::uint16_t>(tcp_->sock().port));
    NormalizeHttpHeaders(&headers);
    ABSL_RETURN_IF_ERROR(ValidateHttpHeaders(headers));
    Stream* stream = FindStream(stream_id);
    if (stream == nullptr) {
      return absl::NotFoundError("HTTP/2 request stream is no longer active");
    }
    if (stream->response_headers_sent) {
      return absl::FailedPreconditionError(
          "HTTP/2 response headers have already been sent");
    }
    auto values = ResponseHeaders(status, std::move(headers));
    auto fields = MakeNv(values);
    nghttp2_data_provider provider{};
    provider.source.ptr = stream;
    provider.read_callback = &DataSourceReadCallback;
    const int submitted = nghttp2_submit_response(
        session_, stream->id, fields.data(), fields.size(), &provider);
    if (submitted != 0) {
      return Nghttp2Error(submitted, "nghttp2_submit_response");
    }
    stream->response_headers_sent = true;
    return SendSession();
  }

  absl::Status WriteOnLoop(HttpStreamId stream_id, io::Buffer data) {
    if (data.empty()) {
      return absl::OkStatus();
    }
    Stream* stream = FindStream(stream_id);
    if (stream == nullptr) {
      return absl::NotFoundError("HTTP/2 request stream is no longer active");
    }
    if (!stream->response_headers_sent) {
      return absl::FailedPreconditionError(
          "SendHeaders must be called before writing an HTTP/2 response");
    }
    if (stream->outbound_finished) {
      return absl::FailedPreconditionError(
          "HTTP/2 response has already finished");
    }
    stream->outbound.Append(std::move(data));
    const int resumed = nghttp2_session_resume_data(session_, stream->id);
    if (resumed != 0 && resumed != NGHTTP2_ERR_INVALID_ARGUMENT) {
      return Nghttp2Error(resumed, "nghttp2_session_resume_data");
    }
    return SendSession();
  }

  absl::Status WriteRequestOnLoop(HttpStreamId stream_id, io::Buffer data) {
    if (data.empty()) {
      return absl::OkStatus();
    }
    if (server()) {
      return absl::FailedPreconditionError(
          "A server HTTP/2 connection cannot write request DATA");
    }
    Stream* stream = FindStream(stream_id);
    if (stream == nullptr) {
      return absl::NotFoundError("HTTP/2 request stream is no longer active");
    }
    if (!stream->duplex) {
      return absl::FailedPreconditionError(
          "HTTP/2 request is not an extended CONNECT stream");
    }
    if (stream->outbound_finished) {
      return absl::FailedPreconditionError(
          "HTTP/2 request body has already finished");
    }
    stream->outbound.Append(std::move(data));
    const int resumed = nghttp2_session_resume_data(session_, stream->id);
    if (resumed != 0 && resumed != NGHTTP2_ERR_INVALID_ARGUMENT) {
      return Nghttp2Error(resumed, "nghttp2_session_resume_data");
    }
    return SendSession();
  }

  /**
   * Sends a PUSH_PROMISE on @p stream_id and prepares the promised stream.
   *
   * The scheme and authority are taken from the request the promise is
   * associated with rather than asked for: a push is only ever for the same
   * origin, and letting a caller name a different one would be a way to lie
   * about it.
   */
  absl::StatusOr<std::shared_ptr<Http2ResponseWriter>> SubmitPushPromiseOnLoop(
      HttpStreamId stream_id, std::string method, std::string path,
      HttpHeaders headers) {
    if (!server()) {
      return absl::FailedPreconditionError(
          "Only a server HTTP/2 connection can push");
    }
    if (closed_ || !connected_.load()) {
      return absl::UnavailableError("HTTP/2 connection is not connected");
    }
    if (method.empty() || path.empty() || path.front() != '/') {
      return absl::InvalidArgumentError(
          "An HTTP/2 push promise needs a method and an absolute path");
    }
    Stream* associated = FindStream(stream_id);
    if (associated == nullptr) {
      return absl::NotFoundError("HTTP/2 request stream is no longer active");
    }
    if (associated->outbound_finished) {
      return absl::FailedPreconditionError(
          "An HTTP/2 push promise must be sent before the response it "
          "accompanies is finished");
    }
    absl::AsciiStrToUpper(&method);
    NormalizeHttpHeaders(&headers);
    ABSL_RETURN_IF_ERROR(ValidateHttpHeaders(headers));

    const std::string scheme = associated->origin_scheme.empty()
                                   ? std::string(secure() ? "https" : "http")
                                   : associated->origin_scheme;
    if (associated->origin_authority.empty()) {
      // A promised request inherits `:authority` from the request being
      // answered.
      return absl::FailedPreconditionError(
          "The request being answered has no authority to push against");
    }
    auto values = RequestHeaders(method, scheme, associated->origin_authority,
                                 path, /*protocol=*/{}, std::move(headers));
    auto fields = MakeNv(values);
    const std::int32_t promised_id =
        nghttp2_submit_push_promise(session_, NGHTTP2_FLAG_NONE, associated->id,
                                    fields.data(), fields.size(), nullptr);
    if (promised_id == NGHTTP2_ERR_PUSH_DISABLED) {
      return absl::FailedPreconditionError(
          "The peer did not enable HTTP/2 server push");
    }
    if (promised_id < 0) {
      return Nghttp2Error(promised_id, "nghttp2_submit_push_promise");
    }

    auto stream = AcquireStream();
    stream->id = promised_id;
    stream->writer =
        std::make_shared<Http2ResponseWriter::State>(Self(), promised_id);
    // The promised request, so a further push from this stream has an origin.
    stream->request.method = method;
    stream->request.scheme = scheme;
    stream->request.authority = associated->origin_authority;
    stream->request.path = path;
    stream->request.headers = std::move(headers);
    stream->origin_scheme = scheme;
    stream->origin_authority = associated->origin_authority;
    stream->remote_end = true;  // A pushed stream has no inbound request body.
    std::shared_ptr<Http2ResponseWriter> writer = stream->writer;
    streams_.emplace(promised_id, std::move(stream));
    if (absl::Status sent = SendSession(); !sent.ok()) {
      streams_.erase(promised_id);
      return sent;
    }
    return writer;
  }

  absl::Status FinishOnLoop(HttpStreamId stream_id, HttpHeaders trailers = {}) {
    Stream* stream = FindStream(stream_id);
    if (stream == nullptr) {
      return absl::OkStatus();
    }
    if (!stream->response_headers_sent) {
      return absl::FailedPreconditionError(
          "SendHeaders must be called before finishing an HTTP/2 response");
    }
    if (stream->outbound_finished) {
      return absl::OkStatus();
    }
    if (!trailers.empty()) {
      NormalizeHttpHeaders(&trailers);
      ABSL_RETURN_IF_ERROR(ValidateHttpHeaders(trailers));
      stream->outbound_trailers = std::move(trailers);
      stream->outbound_trailers_pending = true;
    }
    stream->outbound_finished = true;
    const int resumed = nghttp2_session_resume_data(session_, stream->id);
    if (resumed != 0 && resumed != NGHTTP2_ERR_INVALID_ARGUMENT) {
      return Nghttp2Error(resumed, "nghttp2_session_resume_data");
    }
    return SendSession();
  }

  absl::Status FinishRequestOnLoop(HttpStreamId stream_id) {
    if (server()) {
      return absl::FailedPreconditionError(
          "A server HTTP/2 connection cannot finish request DATA");
    }
    Stream* stream = FindStream(stream_id);
    if (stream == nullptr) {
      return absl::OkStatus();
    }
    if (!stream->duplex) {
      return absl::FailedPreconditionError(
          "HTTP/2 request is not an extended CONNECT stream");
    }
    if (stream->outbound_finished) {
      return absl::OkStatus();
    }
    stream->outbound_finished = true;
    const int resumed = nghttp2_session_resume_data(session_, stream->id);
    if (resumed != 0 && resumed != NGHTTP2_ERR_INVALID_ARGUMENT) {
      return Nghttp2Error(resumed, "nghttp2_session_resume_data");
    }
    return SendSession();
  }

  absl::Status SendResponseOnLoop(HttpStreamId stream_id, int status,
                                  HttpHeaders headers, std::string body) {
    ABSL_RETURN_IF_ERROR(
        SendHeadersOnLoop(stream_id, status, std::move(headers)));
    if (!body.empty()) {
      ABSL_RETURN_IF_ERROR(WriteOnLoop(stream_id, io::Buffer(std::move(body))));
    }
    return FinishOnLoop(stream_id);
  }

  bool IsExtendedConnect(const Stream* stream) const {
    if (stream == nullptr) {
      return false;
    }
    const std::optional<std::string> method =
        GetHttpHeader(stream->inbound_headers, ":method");
    const std::optional<std::string> protocol =
        GetHttpHeader(stream->inbound_headers, ":protocol");
    return method == "CONNECT" && protocol.has_value() && !protocol->empty();
  }

  /**
   * Whether this request's body should reach the handler as it arrives.
   *
   * The predicate sees the head as the handler will: the method and path
   * pseudo-headers pulled out, and the ordinary fields on their own. Runs on
   * the loop thread inside nghttp2's frame callback, so a throwing or blocking
   * predicate is the caller's problem; the option documents that.
   */
  bool WantsStreamedRequestBody(const Stream* stream) const {
    if (stream == nullptr || options_.stream_request_body == nullptr) {
      return false;
    }
    const std::optional<std::string> method =
        GetHttpHeader(stream->inbound_headers, ":method");
    const std::optional<std::string> path =
        GetHttpHeader(stream->inbound_headers, ":path");
    if (!method.has_value() || !path.has_value()) {
      return false;  // A malformed head is rejected by DispatchRequest.
    }
    HttpHeaders fields;
    fields.reserve(stream->inbound_headers.size());
    for (const auto& [name, value] : stream->inbound_headers) {
      if (!name.empty() && name.front() != ':') {
        fields.emplace_back(name, value);
      }
    }
    return options_.stream_request_body(*method, *path, fields);
  }

  absl::Status BeginDuplexRequest(Stream* stream) {
    if (stream == nullptr) {
      return absl::InvalidArgumentError("HTTP/2 stream must not be null");
    }
    if (stream->request_body != nullptr) {
      return absl::OkStatus();
    }
    stream->duplex = true;
    stream->request_body = std::make_shared<Http2RequestBodyStream::State>(
        options_.max_buffered_request_bytes);
    {
      thread::MutexLock lock(&stream->request_body->mu);
      stream->request_body->stream_id = stream->id;
      std::weak_ptr<Http2Connection> weak = Self();
      const std::int32_t stream_id = stream->id;
      stream->request_body->cancel =
          [weak, stream_id](absl::Status status) -> absl::Status {
        std::shared_ptr<Http2Connection> self = weak.lock();
        if (self == nullptr) {
          return absl::OkStatus();
        }
        return self->CancelRequest(stream_id, std::move(status));
      };
    }
    return absl::OkStatus();
  }

  absl::Status SendSession() {
    if (closed_ || session_ == nullptr) {
      return absl::UnavailableError("HTTP/2 connection is closed");
    }
    pending_transport_error_.reset();
    const int result = nghttp2_session_send(session_);
    if (pending_transport_error_.has_value()) {
      return *std::exchange(pending_transport_error_, std::nullopt);
    }
    if (result != 0) {
      return Nghttp2Error(result, "nghttp2_session_send");
    }
    return absl::OkStatus();
  }

  static ssize_t SendCallback(nghttp2_session*, const std::uint8_t* data,
                              size_t length, int, void* user_data) noexcept {
    auto* self = static_cast<Http2Connection*>(user_data);
    if (self == nullptr || self->closed_) {
      return NGHTTP2_ERR_CALLBACK_FAILURE;
    }
    absl::Status status = self->WriteApplicationData(data, length);
    if (!status.ok()) {
      self->pending_transport_error_ = std::move(status);
      return NGHTTP2_ERR_CALLBACK_FAILURE;
    }
    return static_cast<ssize_t>(length);
  }

  /**
   * Sends the trailer section owed on @p stream, if any, as the body ends.
   *
   * nghttp2 wants this at exactly one moment: the read callback reports EOF
   * *without* END_STREAM, and the trailing HEADERS frame closes the stream
   * instead. Doing it anywhere earlier would put the trailers ahead of the DATA
   * they trail; anywhere later and END_STREAM has already gone out.
   */
  static void SubmitPendingTrailers(nghttp2_session* session, Stream* stream,
                                    std::uint32_t* data_flags) {
    if (!stream->outbound_trailers_pending) {
      return;
    }
    stream->outbound_trailers_pending = false;
    std::vector<std::pair<std::string, std::string>> values(
        stream->outbound_trailers.begin(), stream->outbound_trailers.end());
    const std::vector<nghttp2_nv> fields = MakeNv(values);
    if (nghttp2_submit_trailer(session, stream->id, fields.data(),
                               fields.size()) != 0) {
      // The stream still has to end, and END_STREAM is the only way left to do
      // that: falling through without NO_END_STREAM loses the trailers rather
      // than hanging the response.
      return;
    }
    *data_flags |= NGHTTP2_DATA_FLAG_NO_END_STREAM;
  }

  static ssize_t DataSourceReadCallback(nghttp2_session* session, std::int32_t,
                                        std::uint8_t* buffer, size_t length,
                                        std::uint32_t* data_flags,
                                        nghttp2_data_source* source,
                                        void*) noexcept {
    if (source == nullptr || source->ptr == nullptr) {
      return NGHTTP2_ERR_TEMPORAL_CALLBACK_FAILURE;
    }
    auto* stream = static_cast<Stream*>(source->ptr);
    if (stream->outbound.empty()) {
      if (stream->outbound_finished) {
        *data_flags |= NGHTTP2_DATA_FLAG_EOF;
        SubmitPendingTrailers(session, stream, data_flags);
        return 0;
      }
      return NGHTTP2_ERR_DEFERRED;
    }
    size_t copied = 0;
    for (std::string_view chunk : stream->outbound.Chunks()) {
      const size_t take = std::min(length - copied, chunk.size());
      if (take != 0) {
        std::memcpy(buffer + copied, chunk.data(), take);
        copied += take;
      }
      if (copied == length) {
        break;
      }
    }
    stream->outbound.RemovePrefix(copied);
    if (stream->outbound.empty() && stream->outbound_finished) {
      *data_flags |= NGHTTP2_DATA_FLAG_EOF;
      SubmitPendingTrailers(session, stream, data_flags);
    }
    return static_cast<ssize_t>(copied);
  }

  /**
   * The stream a header block belongs to.
   *
   * For a PUSH_PROMISE the two differ: the frame travels on the stream the
   * promise is associated with, while the fields describe the promised stream.
   * Everywhere else they are the same.
   */
  static std::int32_t HeaderTargetStream(const nghttp2_frame* frame) {
    if (frame->hd.type == NGHTTP2_PUSH_PROMISE) {
      return frame->push_promise.promised_stream_id;
    }
    return frame->hd.stream_id;
  }

  static int OnBeginHeadersCallback(nghttp2_session*,
                                    const nghttp2_frame* frame,
                                    void* user_data) noexcept {
    auto* self = static_cast<Http2Connection*>(user_data);
    if (self == nullptr || frame == nullptr) {
      return 0;
    }
    if (frame->hd.type == NGHTTP2_PUSH_PROMISE) {
      return self->BeginPushedStream(frame);
    }
    if (frame->hd.type != NGHTTP2_HEADERS) {
      return 0;
    }
    if (self->server() && frame->headers.cat == NGHTTP2_HCAT_REQUEST) {
      if (self->FindStream(frame->hd.stream_id) == nullptr) {
        auto stream = self->AcquireStream();
        stream->id = frame->hd.stream_id;
        stream->writer = std::make_shared<Http2ResponseWriter::State>(
            self->Self(), frame->hd.stream_id);
        self->streams_.emplace(frame->hd.stream_id, std::move(stream));
      }
    }
    if (Stream* stream = self->FindStream(frame->hd.stream_id);
        stream != nullptr) {
      stream->inbound_headers.clear();
    }
    return 0;
  }

  static int OnHeaderCallback(nghttp2_session*, const nghttp2_frame* frame,
                              const std::uint8_t* name, size_t name_length,
                              const std::uint8_t* value, size_t value_length,
                              std::uint8_t, void* user_data) noexcept {
    auto* self = static_cast<Http2Connection*>(user_data);
    if (self == nullptr || frame == nullptr) {
      return 0;
    }
    Stream* stream = self->FindStream(HeaderTargetStream(frame));
    if (stream == nullptr) {
      return 0;
    }
    std::string normalized_name(reinterpret_cast<const char*>(name),
                                name_length);
    absl::AsciiStrToLower(&normalized_name);
    stream->inbound_headers.emplace_back(
        std::move(normalized_name),
        std::string(reinterpret_cast<const char*>(value), value_length));
    return 0;
  }

  static int OnFrameRecvCallback(nghttp2_session*, const nghttp2_frame* frame,
                                 void* user_data) noexcept {
    auto* self = static_cast<Http2Connection*>(user_data);
    if (self == nullptr || frame == nullptr) {
      return 0;
    }
    Stream* stream = self->FindStream(frame->hd.stream_id);
    if (stream == nullptr) {
      return 0;
    }
    if (frame->hd.type == NGHTTP2_PUSH_PROMISE) {
      // `stream` is the associated response, not the promised one: a promise
      // is delivered to whoever is reading the response it came with.
      self->CompletePushPromise(stream, frame->push_promise.promised_stream_id);
      return 0;
    }
    if (frame->hd.type == NGHTTP2_HEADERS) {
      if (self->server() && frame->headers.cat == NGHTTP2_HCAT_REQUEST) {
        if ((frame->hd.flags & NGHTTP2_FLAG_END_STREAM) != 0) {
          stream->remote_end = true;
          self->DispatchRequest(stream);
        } else if (self->IsExtendedConnect(stream) ||
                   self->WantsStreamedRequestBody(stream)) {
          absl::Status started = self->BeginDuplexRequest(stream);
          if (!started.ok()) {
            self->pending_transport_error_ = std::move(started);
            return NGHTTP2_ERR_CALLBACK_FAILURE;
          }
          self->DispatchRequest(stream);
        }
      } else if (!self->server() &&
                 (frame->headers.cat == NGHTTP2_HCAT_RESPONSE ||
                  frame->headers.cat == NGHTTP2_HCAT_PUSH_RESPONSE ||
                  frame->headers.cat == NGHTTP2_HCAT_HEADERS)) {
        // Which of the two header blocks a response may carry this is comes
        // from the block itself rather than from nghttp2's category:
        if (GetHttpHeader(stream->inbound_headers, ":status").has_value()) {
          self->CompleteResponseHeaders(stream);
        } else {
          self->CollectTrailers(stream);
        }
        if ((frame->hd.flags & NGHTTP2_FLAG_END_STREAM) != 0) {
          stream->remote_end = true;
          self->FinishResponse(stream, absl::OkStatus());
        }
      }
    } else if (frame->hd.type == NGHTTP2_DATA &&
               (frame->hd.flags & NGHTTP2_FLAG_END_STREAM) != 0) {
      stream->remote_end = true;
      if (self->server()) {
        if (stream->request_body != nullptr) {
          self->FinishRequestBody(stream, absl::OkStatus());
        }
        if (!stream->request_dispatched) {
          self->DispatchRequest(stream);
        }
      } else if (stream->response != nullptr) {
        self->FinishResponse(stream, absl::OkStatus());
      }
    }
    return 0;
  }

  static int OnDataChunkCallback(nghttp2_session* session, std::uint8_t,
                                 std::int32_t stream_id,
                                 const std::uint8_t* data, size_t length,
                                 void* user_data) noexcept {
    auto* self = static_cast<Http2Connection*>(user_data);
    if (self == nullptr) {
      return 0;
    }
    Stream* stream = self->FindStream(stream_id);
    if (stream == nullptr) {
      return 0;
    }
    if (length == 0) {
      return 0;
    }
    if (self->server()) {
      if (stream->request_body != nullptr) {
        const size_t budget = self->options_.max_buffered_request_bytes;
        if (!stream->pending_request_data.empty() &&
            (stream->pending_request_data.size() >= budget ||
             length > budget - stream->pending_request_data.size())) {
          const FlushResult flushed = self->FlushRequestData(stream);
          if (flushed == FlushResult::kCallbackFailure) {
            return NGHTTP2_ERR_CALLBACK_FAILURE;
          }
          if (flushed == FlushResult::kStreamFailed) {
            return 0;
          }
        }
        if (stream->pending_request_data.empty()) {
          const size_t reserve_bytes =
              std::max(length, std::min(kResponseBatchReserve, budget));
          stream->pending_request_data.reserve(reserve_bytes);
        }
        stream->pending_request_data.append(reinterpret_cast<const char*>(data),
                                            length);
        return 0;
      }
      if (stream->request.body.size() > self->options_.max_request_body_size ||
          length > self->options_.max_request_body_size -
                       stream->request.body.size()) {
        stream->request_too_large = true;
        const int reset = nghttp2_submit_rst_stream(
            session, NGHTTP2_FLAG_NONE, stream_id, NGHTTP2_ENHANCE_YOUR_CALM);
        return reset == 0 ? 0 : NGHTTP2_ERR_CALLBACK_FAILURE;
      }
      stream->request.body.append(reinterpret_cast<const char*>(data), length);
    } else if (stream->response != nullptr) {
      // Accumulated, not pushed: the batch is delivered once this TCP read is
      // fully parsed. See FlushResponseData.
      if (stream->pending_response_data.empty()) {
        stream->pending_response_data.reserve(kResponseBatchReserve);
      }
      stream->pending_response_data.append(reinterpret_cast<const char*>(data),
                                           length);
    }
    return 0;
  }

  static int OnStreamCloseCallback(nghttp2_session*, std::int32_t stream_id,
                                   std::uint32_t error_code,
                                   void* user_data) noexcept {
    auto* self = static_cast<Http2Connection*>(user_data);
    if (self == nullptr) {
      return 0;
    }
    auto iterator = self->streams_.find(stream_id);
    if (iterator == self->streams_.end()) {
      return 0;
    }
    std::unique_ptr<Stream> owned = std::move(iterator->second);
    self->streams_.erase(iterator);
    Stream& stream = *owned;
    if (stream.response != nullptr) {
      absl::Status status = Http2StreamError(error_code, "HTTP/2 response");
      if (status.ok() && !stream.remote_end) {
        status =
            absl::UnavailableError("HTTP/2 response closed without END_STREAM");
      }
      self->FinishResponse(&stream, status, /*reset_on_error=*/false);
    }
    if (stream.request_body != nullptr) {
      absl::Status status = Http2StreamError(error_code, "HTTP/2 request");
      if (status.ok() && !stream.remote_end) {
        status = absl::UnavailableError(
            "HTTP/2 request body closed without END_STREAM");
      }
      self->FinishRequestBody(&stream, status, /*reset_on_error=*/false);
    }
    if (stream.writer != nullptr) {
      absl::Status status = Http2StreamError(error_code, "HTTP/2 request");
      if (status.ok() && (!stream.remote_end || !stream.outbound_finished)) {
        status = absl::UnavailableError(
            "HTTP/2 request closed before both sides reached END_STREAM");
      }
      stream.writer->Finish(status);
    }
    self->RecycleStream(std::move(owned));
    return 0;
  }

  void CompleteResponseHeaders(Stream* stream) {
    if (stream == nullptr || stream->response == nullptr ||
        stream->response_headers_received) {
      return;
    }
    const std::optional<std::string> status_header =
        GetHttpHeader(stream->inbound_headers, ":status");
    int status = 0;
    if (!status_header.has_value() ||
        !absl::SimpleAtoi(*status_header, &status) || status < 100 ||
        status > 599) {
      stream->response->Finish(
          absl::DataLossError("HTTP/2 response has an invalid :status"));
      return;
    }
    if (status < 200) {
      return;
    }
    HttpResponseHead head{.status = status};
    for (const auto& [name, value] : stream->inbound_headers) {
      if (name.empty() || name.front() != ':') {
        head.headers.emplace_back(name, value);
      }
    }
    stream->response_headers_received = true;
    stream->response->SetHeaders(std::move(head));
  }

  /**
   * Starts tracking a stream the peer opened with a PUSH_PROMISE.
   *
   * The promised stream needs a response state before its header fields arrive,
   * because OnHeaderCallback routes them to it by id. Only a client can be
   * pushed to; a PUSH_PROMISE arriving at a server is a protocol error, which
   * nghttp2 has already rejected by the time this runs.
   */
  int BeginPushedStream(const nghttp2_frame* frame) noexcept {
    if (server()) {
      return 0;
    }
    const std::int32_t promised = frame->push_promise.promised_stream_id;
    if (FindStream(promised) != nullptr) {
      return 0;
    }
    auto stream = AcquireStream();
    stream->id = promised;
    stream->pushed = true;
    stream->outbound_finished = true;  // A pushed stream has no request side.
    stream->response = std::make_shared<Http2ResponseStream::State>(
        options_.max_buffered_response_bytes);
    streams_.emplace(promised, std::move(stream));
    return 0;
  }

  /**
   * Hands a completed PUSH_PROMISE to the reader of the associated response.
   *
   * @param associated The stream the promise arrived on, whose NextPush() the
   *        descriptor is queued for.
   * @param promised_id The stream the pushed response will arrive on.
   */
  void CompletePushPromise(Stream* associated, std::int32_t promised_id) {
    Stream* promised = FindStream(promised_id);
    if (associated == nullptr || associated->response == nullptr ||
        promised == nullptr || promised->response == nullptr) {
      return;
    }

    HttpPushedResponse descriptor;
    descriptor.method =
        GetHttpHeader(promised->inbound_headers, ":method").value_or("GET");
    descriptor.scheme =
        GetHttpHeader(promised->inbound_headers, ":scheme").value_or("");
    descriptor.authority =
        GetHttpHeader(promised->inbound_headers, ":authority").value_or("");
    descriptor.path =
        GetHttpHeader(promised->inbound_headers, ":path").value_or("");
    for (const auto& [name, value] : promised->inbound_headers) {
      if (!name.empty() && name.front() != ':') {
        descriptor.headers.emplace_back(name, value);
      }
    }

    std::weak_ptr<Http2Connection> weak = Self();
    {
      thread::MutexLock lock(&promised->response->mu);
      promised->response->stream_id = promised_id;
      // Cancel() on a pushed response is how a client refuses it: the same
      // RST_STREAM path a cancelled request takes.
      promised->response->cancel =
          [weak, promised_id](absl::Status status) -> absl::Status {
        const std::shared_ptr<Http2Connection> self = weak.lock();
        if (self == nullptr) {
          return absl::OkStatus();
        }
        return self->CancelRequest(promised_id, std::move(status));
      };
      promised->response->set_read_paused = [weak](bool paused) {
        if (const std::shared_ptr<Http2Connection> self = weak.lock()) {
          self->SetReadPausedOnLoop(paused);
        }
      };
    }

    descriptor.response = promised->response;

    // The associated response may already have ended -- a promise racing its
    // own stream's END_STREAM. PushPromised() drops it in that case, so reset
    // the pushed stream rather than leaving it open for nobody.
    bool delivered = false;
    {
      thread::MutexLock lock(&associated->response->mu);
      delivered = !associated->response->done;
    }
    if (!delivered) {
      (void)nghttp2_submit_rst_stream(session_, NGHTTP2_FLAG_NONE, promised_id,
                                      NGHTTP2_CANCEL);
      return;
    }
    associated->response->PushPromised(std::move(descriptor));
  }

  /**
   * Records a trailer section on a client stream.
   *
   * Held rather than published: the fields only mean anything once the body
   * they follow has ended, and the END_STREAM that carries them does that a few
   * lines later. Pseudo-headers are dropped -- a trailer section may not carry
   * them, and a peer that sends one anyway should not have it mistaken for part
   * of the section.
   */
  void CollectTrailers(Stream* stream) {
    if (stream == nullptr || stream->response == nullptr) {
      return;
    }
    HttpHeaders trailers;
    for (const auto& [name, value] : stream->inbound_headers) {
      if (!name.empty() && name.front() != ':') {
        trailers.emplace_back(name, value);
      }
    }
    stream->response->SetTrailers(std::move(trailers));
  }

  void DispatchRequest(Stream* stream) {
    if (stream == nullptr || stream->request_dispatched) {
      return;
    }

    stream->request_dispatched = true;
    if (stream->request_too_large) {
      return;
    }
    const std::optional<std::string> method =
        GetHttpHeader(stream->inbound_headers, ":method");
    const std::optional<std::string> protocol =
        GetHttpHeader(stream->inbound_headers, ":protocol");
    const std::optional<std::string> scheme =
        GetHttpHeader(stream->inbound_headers, ":scheme");
    const std::optional<std::string> authority =
        GetHttpHeader(stream->inbound_headers, ":authority");
    const std::optional<std::string> path =
        GetHttpHeader(stream->inbound_headers, ":path");
    if (!method.has_value() || !scheme.has_value() || !path.has_value()) {
      std::shared_ptr<Http2ResponseWriter> writer = stream->writer;
      a11::Schedule([writer]() {
        (void)writer->SendResponse(400, {{"content-type", "text/plain"}},
                                   "Missing required HTTP/2 pseudo-header");
      });
      return;
    }
    stream->request.method = *method;
    stream->request.protocol = protocol.value_or("");
    stream->request.scheme = *scheme;
    stream->request.authority = authority.value_or("");
    stream->request.path = *path;
    stream->origin_scheme = *scheme;
    stream->origin_authority = authority.value_or("");
    if (stream->request_body != nullptr) {
      stream->request.body_stream = stream->request_body;
    }
    for (const auto& [name, value] : stream->inbound_headers) {
      if (name.empty() || name.front() != ':') {
        stream->request.headers.emplace_back(name, value);
      }
    }
    HttpRequest request = std::move(stream->request);
    std::shared_ptr<Http2ResponseWriter> writer = stream->writer;
    Http2RequestHandler handler = handler_;
    a11::Schedule([handler = std::move(handler), request = std::move(request),
                   writer = std::move(writer)]() mutable {
      const absl::Status status =
          handler(std::move(request), writer).Await().status();
      if (!status.ok()) {
        (void)writer->Abort(status);
      } else if (!writer->headers_sent() && !writer->response_deferred()) {
        (void)writer->SendResponse(204);
      }
    });
  }

  const LoopRef loop_ref_;
  const Http2RequestHandler handler_;
  std::string prebuffered_;
  nghttp2_session* session_ = nullptr;
  absl::flat_hash_map<std::int32_t, std::unique_ptr<Stream>> streams_;
  std::vector<std::unique_ptr<Stream>> free_streams_;
  std::optional<absl::Status> pending_transport_error_;
};

a11::Future<HttpResponseHead> Http2DuplexStream::Headers() const {
  return response_->Headers();
}

a11::Future<std::optional<std::string>> Http2DuplexStream::Read() {
  return response_->Read();
}

absl::Status Http2DuplexStream::Write(std::string data) {
  std::shared_ptr<HttpConnection> connection = connection_.lock();
  if (connection == nullptr) {
    return absl::UnavailableError("HTTP/2 connection is no longer available");
  }
  return connection->WriteRequest(stream_id(), std::move(data));
}

absl::Status Http2DuplexStream::Write(io::Buffer data) {
  std::shared_ptr<HttpConnection> connection = connection_.lock();
  if (connection == nullptr) {
    return absl::UnavailableError("HTTP/2 connection is no longer available");
  }
  if (auto* http2 = dynamic_cast<Http2Connection*>(connection.get());
      http2 != nullptr) {
    return http2->WriteRequestBuffer(stream_id(), std::move(data));
  }
  std::string flattened;
  absl::CopyCordToString(data, &flattened);
  return connection->WriteRequest(stream_id(), std::move(flattened));
}

absl::Status Http2DuplexStream::Finish() {
  std::shared_ptr<HttpConnection> connection = connection_.lock();
  if (connection == nullptr) {
    return absl::UnavailableError("HTTP/2 connection is no longer available");
  }
  return connection->FinishRequest(stream_id());
}

absl::Status Http2DuplexStream::Abort(absl::Status status) {
  return response_->Cancel(std::move(status));
}

a11::Task Http2DuplexStream::Done() const {
  return response_->Done();
}

HttpStreamId Http2DuplexStream::stream_id() const {
  return response_->stream_id();
}

absl::Status Http2ResponseWriter::SendHeaders(int status, HttpHeaders headers) {
  std::shared_ptr<HttpConnection> connection = connection_.lock();
  if (connection == nullptr) {
    return absl::UnavailableError("HTTP/2 connection is no longer available");
  }
  absl::Status result =
      connection->SendHeaders(stream_id_, status, std::move(headers));
  if (result.ok()) {
    state()->headers_sent_flag.store(true, std::memory_order_release);
  }
  return result;
}

absl::Status Http2ResponseWriter::Write(std::string data) {
  std::shared_ptr<HttpConnection> connection = connection_.lock();
  if (connection == nullptr) {
    return absl::UnavailableError("HTTP/2 connection is no longer available");
  }
  return connection->Write(stream_id_, std::move(data));
}

absl::Status Http2ResponseWriter::Write(io::Buffer data) {
  std::shared_ptr<HttpConnection> connection = connection_.lock();
  if (connection == nullptr) {
    return absl::UnavailableError("HTTP/2 connection is no longer available");
  }
  if (auto* http2 = dynamic_cast<Http2Connection*>(connection.get());
      http2 != nullptr) {
    return http2->WriteBuffer(stream_id_, std::move(data));
  }
  std::string flattened;
  absl::CopyCordToString(data, &flattened);
  return connection->Write(stream_id_, std::move(flattened));
}

absl::Status Http2ResponseWriter::Finish() {
  std::shared_ptr<HttpConnection> connection = connection_.lock();
  if (connection == nullptr) {
    return absl::OkStatus();
  }
  absl::Status result = connection->Finish(stream_id_);
  if (result.ok()) {
    state()->finished_flag.store(true, std::memory_order_release);
  }
  return result;
}

absl::StatusOr<std::shared_ptr<Http2ResponseWriter>>
Http2ResponseWriter::PushPromise(std::string method, std::string path,
                                 HttpHeaders headers) {
  std::shared_ptr<HttpConnection> connection = connection_.lock();
  if (connection == nullptr) {
    return absl::UnavailableError("HTTP/2 connection is no longer available");
  }
  return connection->SubmitPushPromise(stream_id_, std::move(method),
                                       std::move(path), std::move(headers));
}

absl::Status Http2ResponseWriter::FinishWithTrailers(HttpHeaders trailers) {
  std::shared_ptr<HttpConnection> connection = connection_.lock();
  if (connection == nullptr) {
    return absl::OkStatus();
  }
  absl::Status result =
      connection->FinishWithTrailers(stream_id_, std::move(trailers));
  if (result.ok()) {
    state()->finished_flag.store(true, std::memory_order_release);
  }
  return result;
}

absl::Status Http2ResponseWriter::SendResponse(int status, HttpHeaders headers,
                                               std::string body) {
  std::shared_ptr<HttpConnection> connection = connection_.lock();
  if (connection == nullptr) {
    return absl::UnavailableError("HTTP/2 connection is no longer available");
  }
  absl::Status result = connection->SendResponse(
      stream_id_, status, std::move(headers), std::move(body));
  if (result.ok()) {
    state()->headers_sent_flag.store(true, std::memory_order_release);
    state()->finished_flag.store(true, std::memory_order_release);
  }
  return result;
}

absl::Status Http2ResponseWriter::SendResponse(int status, HttpHeaders headers,
                                               io::Buffer body) {
  std::shared_ptr<HttpConnection> connection = connection_.lock();
  if (connection == nullptr) {
    return absl::UnavailableError("HTTP/2 connection is no longer available");
  }
  absl::Status result = connection->SendResponseBuffer(
      stream_id_, status, std::move(headers), std::move(body));
  if (result.ok()) {
    state()->headers_sent_flag.store(true, std::memory_order_release);
    state()->finished_flag.store(true, std::memory_order_release);
  }
  return result;
}

absl::Status Http2ResponseWriter::Abort(absl::Status status) {
  std::shared_ptr<HttpConnection> connection = connection_.lock();
  if (connection == nullptr) {
    return absl::OkStatus();
  }
  return connection->AbortResponse(stream_id_, std::move(status));
}

Http2ResponseWriter::State* absl_nonnull Http2ResponseWriter::state() {
  return static_cast<State*>(this);
}

const Http2ResponseWriter::State* absl_nonnull Http2ResponseWriter::state()
    const {
  return static_cast<const State*>(this);
}

a11::Task Http2ResponseWriter::Done() const {
  return state()->done_future;
}

void Http2ResponseWriter::DeferResponse() {
  state()->deferred.store(true, std::memory_order_relaxed);
}

bool Http2ResponseWriter::response_deferred() const {
  return state()->deferred.load(std::memory_order_relaxed);
}

bool Http2ResponseWriter::headers_sent() const {
  if (state()->headers_sent_flag.load(std::memory_order_acquire)) {
    return true;
  }
  std::shared_ptr<HttpConnection> connection = connection_.lock();
  if (connection == nullptr) {
    return false;
  }
  // Only fall back to the loop query if the response was deferred/streamed
  // externally; ordinary SendHeaders/SendResponse calls already set the flag.
  if (state()->deferred.load(std::memory_order_acquire)) {
    absl::StatusOr<bool> result = connection->ResponseHeadersSent(stream_id_);
    return result.ok() && *result;
  }
  return false;
}

bool Http2ResponseWriter::finished() const {
  if (state()->finished_flag.load(std::memory_order_acquire)) {
    return true;
  }
  std::shared_ptr<HttpConnection> connection = connection_.lock();
  if (connection == nullptr) {
    return true;
  }
  if (state()->deferred.load(std::memory_order_acquire)) {
    absl::StatusOr<bool> result = connection->ResponseFinished(stream_id_);
    return !result.ok() || *result;
  }
  return false;
}

struct Http2Server::State final : public Http2Server,
                                  public a11::Factory<Http2Server::State> {
  friend class a11::Factory<Http2Server::State>;

  struct WorkerSlot {
    std::shared_ptr<WorkerUvLoop> loop;
    size_t active_connections = 0;
  };

  struct SlotLease {
    std::weak_ptr<State> server;
    size_t slot = 0;

    ~SlotLease() {
      if (std::shared_ptr<State> owner = server.lock()) {
        owner->ReleaseSlot(slot);
      }
    }
  };

  ~State() { (void)Stop(); }

  std::shared_ptr<State> SharedSelf() {
    return std::static_pointer_cast<State>(shared_from_this());
  }

  [[nodiscard]] bool IsRunning() const {
    thread::MutexLock lock(&mu);
    return running;
  }

  [[nodiscard]] SslContext CurrentTlsContext() const {
    thread::MutexLock lock(&mu);
    return tls_context;
  }

  void ReleaseSlot(size_t slot) {
    thread::MutexLock lock(&mu);
    if (slot < slots.size() && slots[slot].active_connections > 0) {
      --slots[slot].active_connections;
    }
  }

  // Picks the least-loaded I/O loop slot for an accepted HTTP/2 connection,
  // lazily creating a dedicated WorkerUvLoop for slots > 0 on demand.
  // Must be called on UvExecutor::Instance()'s thread.
  std::optional<std::pair<LoopRef, std::shared_ptr<SlotLease>>>
  AcquireHttp2Slot() {
    size_t chosen_slot = 0;
    std::shared_ptr<WorkerUvLoop> existing_worker;
    {
      thread::MutexLock lock(&mu);
      if (!running) {
        return std::nullopt;
      }
      size_t min_active = slots[0].active_connections;
      for (size_t index = 1; index < slots.size(); ++index) {
        if (slots[index].active_connections < min_active) {
          min_active = slots[index].active_connections;
          chosen_slot = index;
        }
      }
      if (chosen_slot == 0) {
        ++slots[0].active_connections;
        auto lease = std::make_shared<SlotLease>();
        lease->server = SharedSelf();
        lease->slot = 0;
        return std::make_pair(LoopRef{}, std::move(lease));
      }
      existing_worker = slots[chosen_slot].loop;
      if (existing_worker != nullptr) {
        ++slots[chosen_slot].active_connections;
        auto lease = std::make_shared<SlotLease>();
        lease->server = SharedSelf();
        lease->slot = chosen_slot;
        return std::make_pair(LoopRef{.worker = std::move(existing_worker)},
                              std::move(lease));
      }
    }
    absl::StatusOr<std::shared_ptr<WorkerUvLoop>> created =
        WorkerUvLoop::Create();
    if (!created.ok()) {
      LOG(WARNING) << "Could not start HTTP/2 worker loop, falling back to "
                      "acceptor loop: "
                   << created.status();
      thread::MutexLock lock(&mu);
      if (!running) {
        return std::nullopt;
      }
      ++slots[0].active_connections;
      auto lease = std::make_shared<SlotLease>();
      lease->server = SharedSelf();
      lease->slot = 0;
      return std::make_pair(LoopRef{}, std::move(lease));
    }
    std::shared_ptr<WorkerUvLoop> orphan;
    {
      thread::MutexLock lock(&mu);
      if (!running) {
        orphan = std::move(*created);
      } else {
        if (slots[chosen_slot].loop == nullptr) {
          slots[chosen_slot].loop = std::move(*created);
        } else {
          orphan = std::move(*created);
        }
        ++slots[chosen_slot].active_connections;
        auto lease = std::make_shared<SlotLease>();
        lease->server = SharedSelf();
        lease->slot = chosen_slot;
        return std::make_pair(LoopRef{.worker = slots[chosen_slot].loop},
                              std::move(lease));
      }
    }
    if (orphan != nullptr) {
      orphan->Stop();
    }
    return std::nullopt;
  }

  mutable thread::Mutex mu;
  thread::CondVar stop_cv;
  const std::string bind_address;
  const std::uint16_t requested_port;
  const Http2RequestHandler handler;
  const Http2Options options;
  SslContext tls_context ABSL_GUARDED_BY(mu);
  std::uint16_t port ABSL_GUARDED_BY(mu) = 0;
  bool running ABSL_GUARDED_BY(mu) = false;
  bool stopping ABSL_GUARDED_BY(mu) = false;
  bool stopped ABSL_GUARDED_BY(mu) = false;
  std::shared_ptr<uvw::tcp_handle> listener ABSL_GUARDED_BY(mu);
  std::shared_ptr<internal::Http3Server> quic ABSL_GUARDED_BY(mu);
  // Slot 0 targets UvExecutor::Instance(); slots 1..N-1 are lazily-spawned
  // WorkerUvLoops for spreading concurrent HTTP/2 connections across cores.
  std::vector<WorkerSlot> slots ABSL_GUARDED_BY(mu);
  // Cleartext sockets currently sniffing the HTTP/2 vs HTTP/1.1 preface.
  absl::flat_hash_map<uvw::tcp_handle*, std::shared_ptr<uvw::tcp_handle>>
      pending_sniffers ABSL_GUARDED_BY(mu);
  // Holds both HTTP/2 and HTTP/1.1 connections via their shared base.
  std::vector<std::shared_ptr<HttpTransport>> connections ABSL_GUARDED_BY(mu);

 private:
  State(std::string address, std::uint16_t listen_port,
        Http2RequestHandler request_handler, Http2Options server_options,
        SslContext context)
      : bind_address(std::move(address)),
        requested_port(listen_port),
        handler(std::move(request_handler)),
        options(std::move(server_options)),
        tls_context(std::move(context)) {
#if defined(_WIN32)
    const size_t io_slots = 1;
#else
    const size_t io_slots = EffectiveIoThreads(options.io_threads);
#endif
    slots.resize(io_slots);
  }

  absl::Status Initialize();
};

Http2Server::State* absl_nonnull Http2Server::state() {
  return static_cast<State*>(this);
}

const Http2Server::State* absl_nonnull Http2Server::state() const {
  return static_cast<const State*>(this);
}

namespace {

// The HTTP/2 client connection preface. A cleartext peer that opens with these
// exact bytes is speaking prior-knowledge h2c; anything else is HTTP/1.1.
constexpr std::string_view kHttp2ClientPreface =
    "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";

enum class PrefaceGuess { kNeedMore, kHttp2, kHttp1 };

PrefaceGuess GuessPreface(std::string_view buffer) {
  const size_t compared = std::min(buffer.size(), kHttp2ClientPreface.size());
  if (buffer.substr(0, compared) != kHttp2ClientPreface.substr(0, compared)) {
    return PrefaceGuess::kHttp1;
  }
  return buffer.size() >= kHttp2ClientPreface.size() ? PrefaceGuess::kHttp2
                                                     : PrefaceGuess::kNeedMore;
}

// Creates a server-side connection of the requested protocol on @p client,
// replaying any bytes already read during cleartext detection.
absl::StatusOr<std::shared_ptr<HttpTransport>> CreateServerConnection(
    bool http1, const std::shared_ptr<uvw::tcp_handle>& client,
    Http2RequestHandler handler, Http2Options options, SslContext tls_context,
    std::function<void(HttpTransport*)> on_closed, std::string prebuffered,
    LoopRef loop_ref = {}) {
  if (http1) {
    return Http1Connection::CreateShared<Http1Connection::Role::kServer>(
        client, std::move(handler), std::move(options), std::move(tls_context),
        std::move(on_closed), std::move(prebuffered));
  }
  ABSL_ASSIGN_OR_RETURN(
      std::shared_ptr<Http2Connection> connection,
      Http2Connection::CreateShared<Http2Connection::Role::kServer>(
          client, std::move(handler), std::move(options),
          std::move(tls_context), std::move(on_closed), std::move(prebuffered),
          std::move(loop_ref)));
  return std::static_pointer_cast<HttpTransport>(connection);
}

// Turns off Nagle, and says so if it cannot.
void SetNoDelay(const std::shared_ptr<uvw::tcp_handle>& tcp,
                absl::string_view which) {
  if (tcp == nullptr) {
    return;
  }
  if (!tcp->no_delay(true)) {
    LOG(WARNING) << "Could not disable Nagle on the " << which
                 << " HTTP socket; small messages may wait for an ack";
  }
}

}  // namespace

absl::Status Http2Server::State::Initialize() {
  std::shared_ptr<State> state = SharedSelf();
  const std::uint16_t listen_port = requested_port;
  return RunStatusOnUv([state = std::move(state),
                        listen_port]() -> absl::Status {
    if (!state->options.enable_h2 && !state->options.enable_http1 &&
        state->options.enable_h3) {
      ABSL_ASSIGN_OR_RETURN(
          auto quic, internal::ListenHttp3(state->bind_address, listen_port,
                                           state->handler, state->options));
      {
        thread::MutexLock lock(&state->mu);
        state->quic = quic;
        state->port = quic->port();
        state->running = true;
      }
      return absl::OkStatus();
    }
    std::shared_ptr<uvw::tcp_handle> listener;
    listener = UvExecutor::Instance().loop()->resource<uvw::tcp_handle>();
    std::weak_ptr<State> weak = state;
    listener->on<uvw::error_event>(
        [weak](const uvw::error_event& event, uvw::tcp_handle&) {
          if (std::shared_ptr<State> server = weak.lock()) {
            {
              thread::MutexLock lock(&server->mu);
              server->running = false;
            }
            LOG(ERROR) << "HTTP/2 listener error: " << event.what();
          }
        });
    listener->on<uvw::listen_event>([weak](const uvw::listen_event&,
                                           uvw::tcp_handle& listening) {
      std::shared_ptr<State> server = weak.lock();
      if (server == nullptr) {
        return;
      }
      std::shared_ptr<uvw::tcp_handle> client;
      client = listening.parent().resource<uvw::tcp_handle>();
      // A11's traffic is request and response: small frames whose sender is
      // waiting for an answer before it has anything else to send.
      SetNoDelay(client, "accepted");
      const int accepted = listening.accept(*client);
      if (accepted != 0) {
        LOG(ERROR) << "Could not accept HTTP/2 connection: "
                   << uv_strerror(accepted);
        client->close();
        return;
      }
      auto make_remove = [weak](std::shared_ptr<State::SlotLease> slot_lease) {
        return [weak, slot_lease = std::move(slot_lease)](
                   HttpTransport* closed_connection) {
          if (std::shared_ptr<State> active = weak.lock()) {
            thread::MutexLock lock(&active->mu);
            std::erase_if(active->connections,
                          [closed_connection](const auto& connection) {
                            return connection.get() == closed_connection;
                          });
          }
        };
      };

      // Registers a freshly-created connection, or closes it if the server
      // has since stopped.
      auto register_connection =
          [weak](absl::StatusOr<std::shared_ptr<HttpTransport>> connection,
                 uvw::tcp_handle* socket) {
            if (!connection.ok()) {
              LOG(ERROR) << "Could not initialize HTTP connection: "
                         << connection.status();
              if (socket != nullptr && !socket->closing()) {
                socket->close();
              }
              return;
            }
            // Decided under the lock, closed outside it.
            bool registered = false;
            if (std::shared_ptr<State> active = weak.lock();
                active != nullptr) {
              thread::MutexLock lock(&active->mu);
              registered = active->running;
              if (registered) {
                active->connections.push_back(std::move(*connection));
              }
            }
            if (!registered) {
              (void)(*connection)->Close();
            }
          };

      // Assigns an accepted HTTP/2 socket to the least-loaded I/O loop slot.
      // Slot 0 runs inline on UvExecutor::Instance(); worker slots duplicate
      // the socket descriptor, close the acceptor-loop handle, and reopen it
      // on the worker's independent libuv loop.
      auto start_http2_connection = [weak, make_remove, register_connection](
                                        const std::shared_ptr<uvw::tcp_handle>&
                                            accepted_client,
                                        std::string prebuffered) {
        std::shared_ptr<State> active = weak.lock();
        if (active == nullptr) {
          if (!accepted_client->closing()) {
            accepted_client->close();
          }
          return;
        }
        auto assigned = active->AcquireHttp2Slot();
        if (!assigned.has_value()) {
          if (!accepted_client->closing()) {
            accepted_client->close();
          }
          return;
        }
        LoopRef loop_ref = std::move(assigned->first);
        std::shared_ptr<State::SlotLease> slot_lease =
            std::move(assigned->second);
        if (loop_ref.worker == nullptr) {
          register_connection(
              CreateServerConnection(
                  /*http1=*/false, accepted_client, active->handler,
                  active->options, active->CurrentTlsContext(),
                  make_remove(std::move(slot_lease)), std::move(prebuffered),
                  loop_ref),
              accepted_client.get());
          return;
        }
#if !defined(_WIN32)
        uv_os_fd_t raw_fd = -1;
        if (uv_fileno(
                reinterpret_cast<const uv_handle_t*>(accepted_client->raw()),
                &raw_fd) != 0 ||
            raw_fd < 0) {
          if (!accepted_client->closing()) {
            accepted_client->close();
          }
          return;
        }
        const int dup_fd = ::fcntl(raw_fd, F_DUPFD_CLOEXEC, 0);
        if (dup_fd < 0) {
          LOG(WARNING) << "Could not duplicate accepted HTTP/2 socket fd "
                          "for worker loop; keeping on acceptor loop";
          register_connection(
              CreateServerConnection(
                  /*http1=*/false, accepted_client, active->handler,
                  active->options, active->CurrentTlsContext(),
                  make_remove(std::move(slot_lease)), std::move(prebuffered),
                  LoopRef{}),
              accepted_client.get());
          return;
        }
        auto owned_fd = std::make_shared<OwnedFd>(dup_fd);
        accepted_client->reset();
        accepted_client->on<uvw::close_event>(
            [weak, owned_fd, loop_ref, slot_lease = std::move(slot_lease),
             make_remove, register_connection,
             prebuffered = std::move(prebuffered)](const uvw::close_event&,
                                                   uvw::tcp_handle&) mutable {
              std::shared_ptr<State> owner = weak.lock();
              if (owner == nullptr || !owner->IsRunning()) {
                owned_fd->Close();
                return;
              }
              absl::Status posted = loop_ref.worker->Post(
                  [weak, owned_fd, loop_ref, slot_lease = std::move(slot_lease),
                   make_remove, register_connection,
                   prebuffered = std::move(prebuffered)]() mutable {
                    std::shared_ptr<State> live = weak.lock();
                    if (live == nullptr || !live->IsRunning()) {
                      owned_fd->Close();
                      return;
                    }
                    std::shared_ptr<uvw::tcp_handle> worker_tcp =
                        loop_ref.worker->loop()->resource<uvw::tcp_handle>();
                    if (worker_tcp == nullptr) {
                      owned_fd->Close();
                      return;
                    }
                    const int fd = owned_fd->Release();
                    if (fd < 0) {
                      worker_tcp->close();
                      return;
                    }
                    const int opened =
                        worker_tcp->open(uvw::os_socket_handle{fd});
                    if (opened != 0) {
                      LOG(ERROR)
                          << "Could not open transferred HTTP/2 socket on "
                             "worker loop: "
                          << uv_strerror(opened);
                      (void)::close(fd);
                      worker_tcp->close();
                      return;
                    }
                    SetNoDelay(worker_tcp, "accepted");
                    register_connection(
                        CreateServerConnection(
                            /*http1=*/false, worker_tcp, live->handler,
                            live->options, live->CurrentTlsContext(),
                            make_remove(std::move(slot_lease)),
                            std::move(prebuffered), loop_ref),
                        worker_tcp.get());
                  });
              if (!posted.ok()) {
                owned_fd->Close();
              }
            });
        accepted_client->close();
#else
        register_connection(
            CreateServerConnection(
                /*http1=*/false, accepted_client, active->handler,
                active->options, active->CurrentTlsContext(),
                make_remove(std::move(slot_lease)), std::move(prebuffered),
                LoopRef{}),
            accepted_client.get());
#endif
      };

      const bool tls = server->options.tls.enabled;
      const bool allow_h2c = server->options.enable_h2c;
      const bool allow_http1 = server->options.enable_http1;

      // Over TLS the ALPN callback advertises h2 when enabled (preferred)
      // and otherwise http/1.1, so the accepted connection's protocol is
      // fixed by config: HTTP/2 if enabled, else HTTP/1.1.
      if (tls) {
        const bool tls_http1 =
            server->options.enable_http1 && !server->options.enable_h2;
        if (tls_http1) {
          register_connection(
              CreateServerConnection(/*http1=*/true, client, server->handler,
                                     server->options,
                                     server->CurrentTlsContext(),
                                     make_remove(/*slot_lease=*/nullptr), {}),
              client.get());
        } else {
          start_http2_connection(client, {});
        }
        return;
      }
      if (allow_h2c && !allow_http1) {
        start_http2_connection(client, {});
        return;
      }
      if (allow_http1 && !allow_h2c) {
        register_connection(
            CreateServerConnection(/*http1=*/true, client, server->handler,
                                   server->options, SslContext{},
                                   make_remove(/*slot_lease=*/nullptr), {}),
            client.get());
        return;
      }

      // Both cleartext protocols enabled: sniff the first bytes.
      {
        thread::MutexLock lock(&server->mu);
        if (!server->running) {
          client->close();
          return;
        }
        server->pending_sniffers.emplace(client.get(), client);
      }
      auto finish_sniffer = [weak](uvw::tcp_handle* absl_nonnull raw) {
        if (std::shared_ptr<State> active = weak.lock()) {
          thread::MutexLock lock(&active->mu);
          active->pending_sniffers.erase(raw);
        }
      };
      auto sniff_buffer = std::make_shared<std::string>();
      client->on<uvw::error_event>(
          [finish_sniffer](const uvw::error_event&, uvw::tcp_handle& handle) {
            finish_sniffer(&handle);
            handle.close();
          });
      client->on<uvw::end_event>(
          [finish_sniffer](const uvw::end_event&, uvw::tcp_handle& handle) {
            finish_sniffer(&handle);
            handle.close();
          });
      client->on<uvw::data_event>(
          [weak, sniff_buffer, finish_sniffer, make_remove, register_connection,
           start_http2_connection](const uvw::data_event& event,
                                   uvw::tcp_handle& handle) {
            std::shared_ptr<State> active = weak.lock();
            if (active == nullptr) {
              handle.close();
              return;
            }
            sniff_buffer->append(event.data.get(), event.length);
            const PrefaceGuess guess = GuessPreface(*sniff_buffer);
            if (guess == PrefaceGuess::kNeedMore) {
              return;  // Keep reading until the preface resolves.
            }
            handle.stop();  // The real connection re-arms reads.
            std::shared_ptr<uvw::tcp_handle> tcp_handle =
                std::static_pointer_cast<uvw::tcp_handle>(
                    handle.shared_from_this());
            finish_sniffer(&handle);
            // Defer construction to the next loop tick: creating the real
            // connection re-registers this handle's callbacks, which would
            // otherwise destroy this lambda while it is still executing.
            const bool http1 = guess == PrefaceGuess::kHttp1;
            std::string prebuffered = std::move(*sniff_buffer);
            (void)UvExecutor::Instance().Post(
                [weak, tcp_handle = std::move(tcp_handle), make_remove,
                 register_connection, start_http2_connection, http1,
                 prebuffered = std::move(prebuffered)]() mutable {
                  std::shared_ptr<State> live = weak.lock();
                  if (live == nullptr || !live->IsRunning()) {
                    if (!tcp_handle->closing()) {
                      tcp_handle->close();
                    }
                    return;
                  }
                  if (http1) {
                    register_connection(
                        CreateServerConnection(
                            /*http1=*/true, tcp_handle, live->handler,
                            live->options, SslContext{},
                            make_remove(/*slot_lease=*/nullptr),
                            std::move(prebuffered)),
                        tcp_handle.get());
                  } else {
                    start_http2_connection(tcp_handle, std::move(prebuffered));
                  }
                });
          });
      client->no_delay(true);
      client->read();
    });
    int result = listener->bind(state->bind_address, listen_port);
    if (result != 0) {
      return UvError(result, "Binding HTTP/2 listener");
    }
    result = listener->listen();
    if (result != 0) {
      return UvError(result, "Listening for HTTP/2");
    }
    const uvw::socket_address address = listener->sock();
    if (address.port > std::numeric_limits<std::uint16_t>::max()) {
      listener->close();
      return absl::InternalError("HTTP/2 listener returned an invalid port");
    }
    {
      thread::MutexLock lock(&state->mu);
      state->listener = listener;
      state->port = static_cast<std::uint16_t>(address.port);
      state->running = true;
    }
    if (state->options.enable_h3) {
      auto quic = internal::ListenHttp3(
          state->bind_address, static_cast<std::uint16_t>(address.port),
          state->handler, state->options);
      if (!quic.ok()) {
        {
          thread::MutexLock lock(&state->mu);
          state->running = false;
          state->listener.reset();
        }
        listener->close();
        return quic.status();
      }
      thread::MutexLock lock(&state->mu);
      state->quic = *quic;
    }
    return absl::OkStatus();
  });
}

absl::StatusOr<std::shared_ptr<Http2Server>> Http2Server::Create(
    std::string bind_address, std::uint16_t port, Http2RequestHandler handler,
    const Http2Options& options) {
  if (bind_address.empty()) {
    return absl::InvalidArgumentError("HTTP/2 bind address must not be empty");
  }
  if (!handler) {
    return absl::InvalidArgumentError(
        "HTTP/2 request handler must be callable");
  }
  ABSL_RETURN_IF_ERROR(options.Validate());
  ABSL_ASSIGN_OR_RETURN(SslContext tls_context,
                        CreateTlsContext(options.tls, true,
                                         ProtocolPolicy::FromOptions(options)));
  ABSL_ASSIGN_OR_RETURN(
      std::shared_ptr<State> server,
      State::CreateShared(std::move(bind_address), port, std::move(handler),
                          options, std::move(tls_context)));
  return std::static_pointer_cast<Http2Server>(std::move(server));
}

absl::Status Http2Server::Stop() {
  std::shared_ptr<internal::Http3Server> quic;
  std::shared_ptr<uvw::tcp_handle> listener;
  absl::flat_hash_map<uvw::tcp_handle*, std::shared_ptr<uvw::tcp_handle>>
      pending_sniffers;
  {
    thread::MutexLock lock(&state()->mu);
    if (state()->stopped) {
      return absl::OkStatus();
    }
    if (state()->stopping) {
      if (!UvExecutor::Instance().IsLoopThread()) {
        while (!state()->stopped) {
          state()->stop_cv.Wait(&state()->mu);
        }
      }
      return absl::OkStatus();
    }
    state()->running = false;
    state()->stopping = true;
    listener = std::move(state()->listener);
    quic = std::move(state()->quic);
    pending_sniffers.swap(state()->pending_sniffers);
  }
  absl::Status listener_status = absl::OkStatus();
  if (listener != nullptr || quic != nullptr || !pending_sniffers.empty()) {
    listener_status =
        RunStatusOnUv([listener = std::move(listener), quic = std::move(quic),
                       pending_sniffers = std::move(pending_sniffers)]() {
          if (listener != nullptr && !listener->closing()) {
            listener->close();
          }
          for (const auto& [raw, sniffer] : pending_sniffers) {
            (void)raw;
            if (sniffer != nullptr && !sniffer->closing()) {
              sniffer->close();
            }
          }
          if (quic != nullptr) {
            quic->Stop();
          }
          return absl::OkStatus();
        });
  }
  std::vector<std::shared_ptr<HttpTransport>> connections;
  std::vector<std::shared_ptr<WorkerUvLoop>> workers;
  {
    thread::MutexLock lock(&state()->mu);
    connections.swap(state()->connections);
    for (State::WorkerSlot& slot : state()->slots) {
      if (slot.loop != nullptr) {
        workers.push_back(std::move(slot.loop));
      }
    }
  }
  for (const auto& connection : connections) {
    if (connection != nullptr) {
      (void)connection->Close(absl::CancelledError("HTTP/2 server stopped"));
    }
  }
  connections.clear();
  for (const std::shared_ptr<WorkerUvLoop>& worker : workers) {
    if (worker != nullptr) {
      worker->Stop();
    }
  }
  {
    thread::MutexLock lock(&state()->mu);
    state()->stopped = true;
    state()->stop_cv.SignalAll();
  }
  return listener_status;
}

absl::Status Http2Server::ReloadTls(std::string cert_file,
                                    std::string key_file) {
  if (!state()->options.tls.enabled) {
    return absl::FailedPreconditionError(
        "Cannot reload TLS certificates on a non-TLS HTTP server");
  }
  if (cert_file.empty() || key_file.empty()) {
    return absl::InvalidArgumentError(
        "TLS certificate and key files must both be specified");
  }
  std::shared_ptr<internal::Http3Server> quic;
  {
    thread::MutexLock lock(&state()->mu);
    if (!state()->running) {
      return absl::FailedPreconditionError("HTTP/2 server is not running");
    }
    quic = state()->quic;
  }

  // Build and validate the replacement TCP/TLS context before touching either
  // TCP/TLS or QUIC/HTTP3 state so invalid or mismatched files never disrupt
  // serving.
  Http2TlsOptions updated_tls = state()->options.tls;
  updated_tls.certificate_pem_file = cert_file;
  updated_tls.key_pem_file = key_file;
  SslContext new_tls_context;
  if (state()->options.enable_h2 || state()->options.enable_http1) {
    ABSL_ASSIGN_OR_RETURN(
        new_tls_context,
        CreateTlsContext(updated_tls, /*server=*/true,
                         ProtocolPolicy::FromOptions(state()->options)));
  }

  if (quic != nullptr) {
    ABSL_RETURN_IF_ERROR(
        quic->ReloadTls(std::move(cert_file), std::move(key_file)));
  }

  SslContext previous_tls_context;
  {
    thread::MutexLock lock(&state()->mu);
    if (!state()->running) {
      return absl::FailedPreconditionError("HTTP/2 server is not running");
    }
    if (new_tls_context != nullptr) {
      previous_tls_context = std::move(state()->tls_context);
      state()->tls_context = std::move(new_tls_context);
    }
  }
  return absl::OkStatus();
}

std::uint16_t Http2Server::port() const {
  thread::MutexLock lock(&state()->mu);
  return state()->port;
}

std::string Http2Server::bind_address() const {
  return state()->bind_address;
}

bool Http2Server::running() const {
  thread::MutexLock lock(&state()->mu);
  return state()->running;
}

bool Http2Server::secure() const {
  return state()->options.tls.enabled;
}

void* absl_nullable Http2Server::GetImpl() const {
  thread::MutexLock lock(&state()->mu);
  return state()->listener.get();
}

namespace {

// Resource fields are accessed only on `loop_ref`'s libuv thread.
// Cancellation posts there.
struct PendingHttpConnection {
  ~PendingHttpConnection() { promise.Abandon(); }

  LoopRef loop_ref;
  std::shared_ptr<ClientLoopPool::Lease> lease;
  a11::SharedPromise<std::shared_ptr<Http2Client>> promise;
  std::shared_ptr<uvw::get_addr_info_req> resolver;
  std::shared_ptr<uvw::tcp_handle> tcp;
  std::shared_ptr<HttpTransport> transport;
  a11::Future<std::shared_ptr<Http2Client>> retry;

  void Fail(const absl::Status& status) {
    if (promise.future().IsReady()) {
      return;
    }
    promise.SetStatus(status).IgnoreError();
    auto resolving = std::move(resolver);
    auto connecting = std::move(tcp);
    auto handshaking = std::move(transport);
    if (resolving != nullptr) {
      (void)resolving->cancel();
    }
    if (handshaking != nullptr) {
      handshaking->Close(status).IgnoreError();
    } else if (connecting != nullptr && !connecting->closing()) {
      connecting->close();
    }
    if (retry.valid()) {
      retry.Cancel().IgnoreError();
    }
    lease.reset();
  }
};

}  // namespace

a11::Future<std::shared_ptr<Http2Client>> Http2Client::Connect(
    std::string host, std::uint16_t port, const Http2Options& options) {
  if (host.empty()) {
    return a11::FailedFuture<std::shared_ptr<Http2Client>>(
        absl::InvalidArgumentError("HTTP/2 host must not be empty"));
  }
  absl::Status validation = options.Validate();
  if (!validation.ok()) {
    return a11::FailedFuture<std::shared_ptr<Http2Client>>(validation);
  }
  if (options.deadline <= absl::Now()) {
    return a11::FailedFuture<std::shared_ptr<Http2Client>>(
        absl::DeadlineExceededError("HTTP/2 connect deadline exceeded"));
  }
  if (options.enable_h3 &&
      (options.client_preference == Http2Options::ProtocolPreference::kAuto ||
       options.client_preference == Http2Options::ProtocolPreference::kHttp3)) {
    return a11::Submit<std::shared_ptr<Http2Client>>(
        [host = std::move(host), port,
         options]() -> absl::StatusOr<std::shared_ptr<Http2Client>> {
          auto connection = internal::ConnectHttp3(host, port, options)
                                .Await(options.deadline);
          if (connection.ok()) {
            return std::shared_ptr<Http2Client>(
                new Http2Client(host, port, options, *connection));
          }
          if (options.client_preference ==
                  Http2Options::ProtocolPreference::kHttp3 ||
              !options.client_allow_downgrade) {
            return connection.status();
          }
          Http2Options fallback = options;
          fallback.enable_h3 = false;
          return Connect(host, port, fallback).Await(options.deadline);
        });
  }
  absl::StatusOr<SslContext> tls_context = CreateTlsContext(
      options.tls, false, ProtocolPolicy::FromOptions(options));
  if (!tls_context.ok()) {
    return a11::FailedFuture<std::shared_ptr<Http2Client>>(
        tls_context.status());
  }
  // Select the client protocol up front so HTTP/2 connections can dial
  // directly on a pooled worker libuv loop, while HTTP/1.1 stays on the
  // default loop.
  using Preference = Http2Options::ProtocolPreference;
  bool use_http1 = false;
  if (options.tls.enabled) {
    use_http1 = options.client_preference == Preference::kHttp11;
  } else if (options.client_preference == Preference::kHttp11) {
    use_http1 = true;
  } else if (options.client_preference == Preference::kHttp2) {
    use_http1 = false;
  } else {  // kAuto: prefer h2c unless only HTTP/1.1 is enabled.
    use_http1 = !options.enable_h2c && options.enable_http1;
  }
  auto pending = std::make_shared<PendingHttpConnection>();
  if (!use_http1) {
    const size_t effective_loops = EffectiveIoThreads(options.io_threads);
    if (effective_loops > 1) {
      pending->lease = ClientLoopPool::Instance().Acquire(effective_loops);
      pending->loop_ref = pending->lease->loop;
    }
  }
  const LoopRef loop_ref = pending->loop_ref;
  a11::SharedPromise<std::shared_ptr<Http2Client>> promise = pending->promise;
  a11::Future<std::shared_ptr<Http2Client>> future = promise.future();
  promise
      .SetCancellationCallback(
          [weak = std::weak_ptr<PendingHttpConnection>(pending), loop_ref] {
            if (auto owner = weak.lock()) {
              loop_ref
                  .Post([owner] {
                    owner->Fail(absl::CancelledError(
                        "HTTP connection attempt cancelled"));
                  })
                  .IgnoreError();
            }
          })
      .IgnoreError();
  absl::Status queued = loop_ref.Post([pending, promise, loop_ref, use_http1,
                                       host = std::move(host), port, options,
                                       tls_context =
                                           std::move(*tls_context)]() mutable {
    if (promise.future().IsReady()) {
      return;
    }
    std::shared_ptr<uvw::get_addr_info_req> resolver;
    resolver = loop_ref.loop()->resource<uvw::get_addr_info_req>();
    if (resolver == nullptr) {
      pending->Fail(
          absl::ResourceExhaustedError("Cannot allocate HTTP resolver"));
      return;
    }
    pending->resolver = resolver;
    resolver->on<uvw::error_event>(
        [pending](const uvw::error_event& event, uvw::get_addr_info_req&) {
          pending->resolver.reset();
          pending->Fail(absl::UnavailableError(
              absl::StrCat("HTTP/2 DNS lookup failed: ", event.what())));
        });
    resolver->on<uvw::addr_info_event>([pending, promise, loop_ref, use_http1,
                                        host, port, options, tls_context](
                                           const uvw::addr_info_event& event,
                                           uvw::get_addr_info_req&) mutable {
      pending->resolver.reset();
      if (promise.future().IsReady()) {
        return;
      }
      const addrinfo* address = event.data.get();
      while (address != nullptr && address->ai_family != AF_INET &&
             address->ai_family != AF_INET6) {
        address = address->ai_next;
      }
      if (address == nullptr || address->ai_addr == nullptr) {
        pending->Fail(absl::UnavailableError(
            "HTTP/2 DNS lookup returned no TCP address"));
        return;
      }
      std::shared_ptr<uvw::tcp_handle> tcp;
      tcp = loop_ref.loop()->resource<uvw::tcp_handle>();
      if (tcp == nullptr) {
        pending->Fail(
            absl::ResourceExhaustedError("Cannot initialize HTTP TCP handle"));
        return;
      }
      pending->tcp = tcp;
      SetNoDelay(tcp, "client");
      tcp->on<uvw::error_event>(
          [pending](const uvw::error_event& error, uvw::tcp_handle&) {
            pending->Fail(absl::UnavailableError(
                absl::StrCat("HTTP/2 connection failed: ", error.what())));
          });
      tcp->on<uvw::connect_event>([weak = std::weak_ptr<PendingHttpConnection>(
                                       pending),
                                   loop_ref, use_http1, host, port, options,
                                   tls_context](const uvw::connect_event&,
                                                uvw::tcp_handle& handle) {
        auto pending = weak.lock();
        if (pending == nullptr) {
          if (!handle.closing()) {
            handle.close();
          }
          return;
        }
        a11::SharedPromise<std::shared_ptr<Http2Client>> promise =
            pending->promise;
        const std::shared_ptr<uvw::tcp_handle> tcp_handle =
            std::static_pointer_cast<uvw::tcp_handle>(
                handle.shared_from_this());
        if (promise.future().IsReady()) {
          if (!handle.closing()) {
            handle.close();
          }
          return;
        }
        absl::StatusOr<std::shared_ptr<HttpTransport>> connection;
        if (use_http1) {
          connection =
              Http1Connection::CreateShared<Http1Connection::Role::kClient>(
                  tcp_handle, options, tls_context, host);
        } else {
          std::function<void(HttpTransport* absl_nonnull)> on_closed;
          if (pending->lease != nullptr) {
            on_closed = [lease = std::move(pending->lease)](
                            HttpTransport* absl_nonnull) {
            };
          }
          connection =
              Http2Connection::CreateShared<Http2Connection::Role::kClient>(
                  tcp_handle, options, tls_context, host, std::move(on_closed),
                  loop_ref);
        }
        if (!connection.ok()) {
          pending->Fail(connection.status());
          return;
        }
        std::shared_ptr<HttpTransport> ready_connection =
            std::move(*connection);
        pending->transport = ready_connection;
        pending->tcp.reset();
        const bool tried_http1 = use_http1;
        ready_connection->Ready().OnReady(
            [pending, promise, loop_ref, host, port, options, tried_http1,
             ready_connection](const absl::StatusOr<a11::Unit>& ready) {
              if (promise.future().IsReady()) {
                ready_connection
                    ->Close(absl::CancelledError("HTTP attempt ended"))
                    .IgnoreError();
                return;
              }
              if (!ready.ok()) {
                ready_connection->Close(ready.status()).IgnoreError();
                // Cleartext try-and-downgrade: if the preferred protocol
                // could not be established (e.g.
                if (!options.tls.enabled && options.client_allow_downgrade &&
                    options.client_preference == Preference::kAuto &&
                    options.enable_h2c && options.enable_http1) {
                  Http2Options retry = options;
                  retry.client_preference =
                      tried_http1 ? Preference::kHttp2 : Preference::kHttp11;
                  retry.client_allow_downgrade = false;
                  pending->transport.reset();
                  pending->retry = Http2Client::Connect(host, port, retry);
                  pending->retry.OnReady(
                      [pending, promise, loop_ref](
                          const absl::StatusOr<std::shared_ptr<Http2Client>>&
                              out) {
                        loop_ref
                            .Post([pending, promise, out] {
                              if (out.ok()) {
                                promise.SetResult(out).IgnoreError();
                              } else {
                                pending->Fail(out.status());
                              }
                            })
                            .IgnoreError();
                      });
                  return;
                }
                pending->Fail(ready.status());
                return;
              }
              struct MakeSharedEnabler final : Http2Client {
                MakeSharedEnabler(std::string host, std::uint16_t port,
                                  const Http2Options& options,
                                  std::shared_ptr<HttpTransport> connection)
                    : Http2Client(std::move(host), port, options,
                                  std::move(connection)) {}
              };
              std::shared_ptr<Http2Client> client =
                  std::make_shared<MakeSharedEnabler>(host, port, options,
                                                      ready_connection);
              pending->transport.reset();
              promise.SetValue(std::move(client)).IgnoreError();
            });
      });
      if (const int connected = tcp->connect(*address->ai_addr);
          connected != 0) {
        pending->Fail(UvError(connected, "Starting HTTP/2 TCP connection"));
      }
    });
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;
    const int resolving =
        resolver->addr_info(host, std::to_string(port), &hints);
    if (resolving != 0) {
      pending->resolver.reset();
      pending->Fail(UvError(resolving, "Starting HTTP/2 DNS lookup"));
    }
  });
  if (!queued.ok()) {
    promise.SetStatus(queued).IgnoreError();
    return future;
  }
  if (options.deadline != absl::InfiniteFuture()) {
    std::weak_ptr<PendingHttpConnection> weak = pending;
    auto timer = std::make_shared<thread::Timer>(
        thread::ScheduleAt(options.deadline, [weak, loop_ref]() {
          if (auto owner = weak.lock()) {
            loop_ref
                .Post([owner] {
                  owner->Fail(absl::DeadlineExceededError(
                      "HTTP/2 connect deadline exceeded"));
                })
                .IgnoreError();
          }
        }));
    future.OnReady([timer](const auto&) { timer->Cancel(); });
  }
  return future;
}

struct Http2Client::Impl {
  Impl(std::string client_host, std::uint16_t client_port,
       Http2Options client_options,
       std::shared_ptr<internal::HttpSession> client_connection,
       std::optional<std::uint16_t> client_alternative_port)
      : host(std::move(client_host)),
        port(client_port),
        options(std::move(client_options)),
        connection(std::move(client_connection)),
        alternative_port(client_alternative_port) {}

  const std::string host;
  const std::uint16_t port;
  const Http2Options options;
  mutable thread::Mutex mu;
  std::shared_ptr<internal::HttpSession> connection ABSL_GUARDED_BY(mu);
  const std::optional<std::uint16_t> alternative_port;
};

Http2Client::Http2Client(std::string host, std::uint16_t port,
                         const Http2Options& options,
                         std::shared_ptr<internal::HttpSession> connection,
                         std::optional<std::uint16_t> alternative_port) {
  static_assert(sizeof(Impl) <= kImplSize,
                "Http2Client::Impl outgrew its inline storage. kImplSize in "
                "http2.h is derived from Impl's member types, so this means a "
                "member was added or changed without updating that expression "
                "-- do that rather than padding the literal slack, which would "
                "hide the same overflow on the other standard library.");
  static_assert(alignof(Impl) <= kImplAlignment);
  std::construct_at(reinterpret_cast<Impl*>(impl_), std::move(host), port,
                    options, std::move(connection), alternative_port);
}

a11::Future<std::shared_ptr<Http2Client>> Http2Client::ConnectUrl(
    std::string url, const Http2Options& options) {
  auto parsed = ParseUrl(url);
  if (!parsed.ok()) {
    return a11::FailedFuture<std::shared_ptr<Http2Client>>(parsed.status());
  }
  Http2Options configured = options;
  configured.tls.enabled = parsed->secure();
  if (options.tls.enabled && !parsed->secure()) {
    return a11::FailedFuture<std::shared_ptr<Http2Client>>(
        absl::InvalidArgumentError("TLS policy requires an https or wss URL"));
  }
  if (!parsed->secure() || !configured.discover_http3 ||
      configured.client_preference != Http2Options::ProtocolPreference::kAuto ||
      configured.enable_h3) {
    return Connect(parsed->host, parsed->port, configured);
  }
  return a11::Submit<std::shared_ptr<Http2Client>>(
      [origin = *parsed,
       configured]() -> absl::StatusOr<std::shared_ptr<Http2Client>> {
        if (auto alternative = internal::FindHttpAlternative(
                origin.host, origin.port, configured)) {
          Http2Options quic = configured;
          quic.enable_h3 = true;
          quic.client_preference = Http2Options::ProtocolPreference::kHttp3;
          auto connected = Connect(origin.host, *alternative, quic)
                               .Await(configured.deadline);
          if (connected.ok()) {
            std::shared_ptr<internal::HttpSession> session;
            {
              thread::MutexLock lock(&(*connected)->state()->mu);
              session = std::move((*connected)->state()->connection);
            }
            return std::shared_ptr<Http2Client>(
                new Http2Client(origin.host, origin.port, configured,
                                std::move(session), *alternative));
          }
          internal::ForgetHttpAlternative(origin.host, origin.port, configured);
          if (!configured.client_allow_downgrade) {
            return connected.status();
          }
        }
        auto tcp = Connect(origin.host, origin.port, configured)
                       .Await(configured.deadline);
        if (tcp.ok() || !configured.client_allow_downgrade ||
            thread::Cancelled() || absl::Now() >= configured.deadline) {
          return tcp;
        }
        Http2Options quic = configured;
        quic.enable_h3 = true;
        quic.client_preference = Http2Options::ProtocolPreference::kHttp3;
        auto alternative =
            Connect(origin.host, origin.port, quic).Await(configured.deadline);
        return alternative.ok() ? alternative : tcp;
      });
}

Http2Client::Impl* Http2Client::state() {
  return std::launder(reinterpret_cast<Impl*>(impl_));
}

const Http2Client::Impl* Http2Client::state() const {
  return std::launder(reinterpret_cast<const Impl*>(impl_));
}

Http2Client::~Http2Client() {
  Close().IgnoreError();
  std::destroy_at(state());
}

absl::StatusOr<std::shared_ptr<Http2ResponseStream>> Http2Client::RequestStream(
    std::string method, std::string path, HttpHeaders headers, std::string body,
    std::string scheme) {
  std::shared_ptr<internal::HttpSession> connection;
  {
    thread::MutexLock lock(&state()->mu);
    connection = state()->connection;
  }
  if (connection == nullptr) {
    return absl::UnavailableError("HTTP client is closed");
  }
  auto* http = dynamic_cast<HttpConnection*>(connection.get());
  if (scheme.empty()) {
    scheme = connection->secure() ? "https" : "http";
  }
  std::string authority = state()->host;
  if (absl::StrContains(authority, ':') &&
      (authority.empty() || authority.front() != '[')) {
    authority = absl::StrCat("[", authority, "]");
  }
  absl::StrAppend(&authority, ":", state()->port);
  internal::SetHttpAlternativeUsed(&headers, state()->host,
                                   state()->alternative_port);
  auto opened = http->SubmitRequest(std::move(method), std::move(scheme),
                                    std::move(authority), std::move(path),
                                    std::move(headers), std::move(body));
  if (opened.ok() && state()->options.discover_http3 &&
      state()->options.client_preference ==
          Http2Options::ProtocolPreference::kAuto &&
      state()->options.tls.enabled) {
    internal::ObserveHttpAlternative(*opened, state()->host, state()->port,
                                     state()->options);
  }
  return opened;
}

absl::StatusOr<std::shared_ptr<Http2DuplexStream>> Http2Client::ExtendedConnect(
    std::string protocol, std::string path, HttpHeaders headers,
    std::string scheme) {
  std::shared_ptr<internal::HttpSession> connection;
  {
    thread::MutexLock lock(&state()->mu);
    connection = state()->connection;
  }
  if (connection == nullptr) {
    return absl::UnavailableError("HTTP client is closed");
  }
  auto* http = dynamic_cast<HttpConnection*>(connection.get());
  if (scheme.empty()) {
    scheme = connection->secure() ? "https" : "http";
  }
  std::string authority = state()->host;
  if (absl::StrContains(authority, ':') &&
      (authority.empty() || authority.front() != '[')) {
    authority = absl::StrCat("[", authority, "]");
  }
  absl::StrAppend(&authority, ":", state()->port);
  internal::SetHttpAlternativeUsed(&headers, state()->host,
                                   state()->alternative_port);
  auto opened = http->SubmitDuplex(std::move(protocol), std::move(scheme),
                                   std::move(authority), std::move(path),
                                   std::move(headers));
  if (opened.ok() && state()->options.discover_http3 &&
      state()->options.client_preference ==
          Http2Options::ProtocolPreference::kAuto &&
      state()->options.tls.enabled) {
    auto response = (*opened)->response();
    internal::ObserveHttpAlternative(response, state()->host, state()->port,
                                     state()->options);
  }
  return opened;
}

absl::StatusOr<std::shared_ptr<Http2DuplexStream>>
Http2Client::RequestStreamingBody(std::string method, std::string path,
                                  HttpHeaders headers, std::string scheme) {
  std::shared_ptr<internal::HttpSession> connection;
  {
    thread::MutexLock lock(&state()->mu);
    connection = state()->connection;
  }
  if (connection == nullptr) {
    return absl::UnavailableError("HTTP client is closed");
  }
  auto* http = dynamic_cast<HttpConnection*>(connection.get());
  if (scheme.empty()) {
    scheme = connection->secure() ? "https" : "http";
  }
  std::string authority = state()->host;
  if (absl::StrContains(authority, ':') &&
      (authority.empty() || authority.front() != '[')) {
    authority = absl::StrCat("[", authority, "]");
  }
  absl::StrAppend(&authority, ":", state()->port);
  internal::SetHttpAlternativeUsed(&headers, state()->host,
                                   state()->alternative_port);
  auto opened = http->SubmitStreamingRequest(
      std::move(method), std::move(scheme), std::move(authority),
      std::move(path), std::move(headers));
  if (opened.ok() && state()->options.discover_http3 &&
      state()->options.client_preference ==
          Http2Options::ProtocolPreference::kAuto &&
      state()->options.tls.enabled) {
    auto response = (*opened)->response();
    internal::ObserveHttpAlternative(response, state()->host, state()->port,
                                     state()->options);
  }
  return opened;
}

a11::Future<HttpResponse> Http2Client::Request(std::string method,
                                               std::string path,
                                               HttpHeaders headers,
                                               std::string body,
                                               std::string scheme) {
  absl::StatusOr<std::shared_ptr<Http2ResponseStream>> stream =
      RequestStream(std::move(method), std::move(path), std::move(headers),
                    std::move(body), std::move(scheme));
  if (!stream.ok()) {
    return a11::FailedFuture<HttpResponse>(stream.status());
  }
  std::shared_ptr<Http2Client> self = shared_from_this();
  return a11::Submit<HttpResponse>(
      [self = std::move(self),
       stream = std::move(*stream)]() mutable -> absl::StatusOr<HttpResponse> {
        const Http2Options& options = self->state()->options;
        ABSL_ASSIGN_OR_RETURN(HttpResponseHead head,
                              stream->Headers().Await(options.deadline));
        HttpResponse response{.head = std::move(head)};
        while (true) {
          ABSL_ASSIGN_OR_RETURN(std::optional<std::string> chunk,
                                stream->Read().Await(options.deadline));
          if (!chunk.has_value()) {
            break;
          }
          if (response.body.size() > options.max_response_body_size ||
              chunk->size() >
                  options.max_response_body_size - response.body.size()) {
            absl::Status status = absl::OutOfRangeError(
                "HTTP/2 response exceeds max_response_body_size");
            (void)stream->Cancel(status);
            return status;
          }
          response.body.append(*chunk);
        }
        ABSL_RETURN_IF_ERROR(stream->Done().Await(options.deadline).status());
        return response;
      });
}

absl::Status Http2Client::Close() {
  std::shared_ptr<internal::HttpSession> connection;
  {
    thread::MutexLock lock(&state()->mu);
    connection = std::move(state()->connection);
  }
  if (connection == nullptr) {
    return absl::OkStatus();
  }
  return connection->Close();
}

std::string Http2Client::protocol() const {
  thread::MutexLock lock(&state()->mu);
  return state()->connection == nullptr
             ? std::string{}
             : std::string(state()->connection->protocol());
}

std::string Http2Client::host() const {
  return state()->host;
}

std::uint16_t Http2Client::port() const {
  return state()->port;
}

bool Http2Client::connected() const {
  std::shared_ptr<internal::HttpSession> connection;
  {
    thread::MutexLock lock(&state()->mu);
    connection = state()->connection;
  }
  return connection != nullptr && connection->connected();
}

bool Http2Client::secure() const {
  return state()->options.tls.enabled;
}

bool Http2Client::multiplexed() const {
  std::shared_ptr<internal::HttpSession> connection;
  {
    thread::MutexLock lock(&state()->mu);
    connection = state()->connection;
  }
  // Which transport was negotiated is the answer; the option was only a
  // preference, and kAuto is resolved by ALPN or by a downgrade.
  return connection != nullptr && connection->multiplexed();
}

void* absl_nullable Http2Client::GetImpl() const {
  std::shared_ptr<internal::HttpSession> connection;
  {
    thread::MutexLock lock(&state()->mu);
    connection = state()->connection;
  }
  return connection != nullptr ? connection->GetImpl() : nullptr;
}

}  // namespace a11::net
