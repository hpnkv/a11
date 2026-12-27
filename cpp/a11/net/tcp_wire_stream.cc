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

#include "a11/net/tcp_wire_stream.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <deque>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#if !defined(_WIN32)
#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include <absl/base/no_destructor.h>
#include <absl/base/nullability.h>
#include <absl/base/thread_annotations.h>
#include <absl/log/log.h>
#include <absl/status/status.h>
#include <absl/status/status_macros.h>
#include <absl/status/statusor.h>
#include <absl/strings/str_cat.h>
#include <absl/time/clock.h>
#include <absl/time/time.h>
#include <uv.h>

#include "a11/concurrency/executor.h"
#include "a11/concurrency/future.h"
#include "a11/data/msgpack.h"
#include "a11/data/types.h"
#include "a11/factory.h"
#include "a11/io/bytes.h"
#include "a11/io/read_buffer.h"
#include "a11/net/internal/exception_guarded_callbacks.h"
#include "a11/net/wire_compact.h"
#include "a11/net/wire_stream.h"
#include "a11/obs/span.h"
#include "a11/obs/tracer.h"
#include "a11/uuid.h"
#include "thread/boost_primitives.h"
#include "thread/internal/spinlock.h"

namespace a11::net {
namespace {

constexpr size_t kFrameHeaderBytes = sizeof(std::uint32_t);
constexpr size_t kReadBufferChunkBytes = 64 * 1024;
constexpr size_t kMergeCeilingBytes = 64 * 1024;
constexpr size_t kMaxAutoIoThreads = 8;
constexpr size_t kMaxExplicitIoThreads = 64;

enum class TcpRole { kClient, kServer };
enum class TcpEnd { kNone, kHalfClose, kAbort };

absl::Status UvStatus(int code, std::string_view operation) {
  return absl::UnavailableError(
      absl::StrCat(operation, " failed: ", uv_strerror(code)));
}

void IgnoreSigPipeIfDefaulted() {
#if !defined(_WIN32)
  struct sigaction current{};
  if (sigaction(SIGPIPE, nullptr, &current) != 0) {
    return;
  }
  if (current.sa_handler != SIG_DFL) {
    return;
  }
  struct sigaction ignore{};
  ignore.sa_handler = SIG_IGN;
  sigemptyset(&ignore.sa_mask);
  (void)sigaction(SIGPIPE, &ignore, nullptr);
#endif
}

size_t ResolveAutoIoThreads() {
  const unsigned int hw = std::thread::hardware_concurrency();
  if (hw >= kMaxAutoIoThreads) {
    return kMaxAutoIoThreads;
  }
  return std::clamp<size_t>(static_cast<size_t>(hw / 2U), 1, kMaxAutoIoThreads);
}

void ConfigureTcpSocket(uv_tcp_t* absl_nonnull handle,
                        const TcpWireOptions& options) {
  if (options.tcp_no_delay) {
    (void)uv_tcp_nodelay(handle, 1);
  }
  if (options.socket_receive_buffer_size > 0) {
    int size = static_cast<int>(
        std::min<size_t>(options.socket_receive_buffer_size,
                         static_cast<size_t>(std::numeric_limits<int>::max())));
    (void)uv_recv_buffer_size(reinterpret_cast<uv_handle_t*>(handle), &size);
  }
}

void DeleteTempTcp(uv_handle_t* absl_nonnull handle) {
  delete reinterpret_cast<uv_tcp_t*>(handle);
}

// One dedicated libuv event loop and thread. Used both by TcpWireServer's
// owned loop pool (joined cleanly in Stop()) and by the process-wide client
// loop pool.
class TcpIoLoop {
 public:
  static absl::StatusOr<std::shared_ptr<TcpIoLoop>> Create() {
    IgnoreSigPipeIfDefaulted();
    auto loop = std::shared_ptr<TcpIoLoop>(new TcpIoLoop());
    const int init_rc = uv_loop_init(&loop->loop_);
    if (init_rc != 0) {
      return UvStatus(init_rc, "uv_loop_init");
    }
    loop->async_.data = loop.get();
    const int async_rc =
        uv_async_init(&loop->loop_, &loop->async_, &TcpIoLoop::OnAsync);
    if (async_rc != 0) {
      (void)uv_loop_close(&loop->loop_);
      return UvStatus(async_rc, "uv_async_init");
    }
    {
      thread::internal::SpinLockGuard lock(&loop->queue_mu_);
      loop->running_ = true;
    }
    loop->thread_ = std::thread([raw = loop.get()]() { raw->RunLoop(); });
    {
      thread::MutexLock lock(&loop->mu_);
      while (!loop->started_) {
        loop->cv_.Wait(&loop->mu_);
      }
    }
    return loop;
  }

  ~TcpIoLoop() { StopAndJoin(); }

  TcpIoLoop(const TcpIoLoop&) = delete;
  TcpIoLoop& operator=(const TcpIoLoop&) = delete;

  absl::Status Post(std::function<void()> work) {
    if (!work) {
      return absl::InvalidArgumentError("TCP loop work must be callable");
    }
    {
      thread::internal::SpinLockGuard lock(&queue_mu_);
      if (!running_ || stop_requested_) {
        return absl::FailedPreconditionError("TCP I/O loop is stopped");
      }
      queue_.push_back(std::move(work));
    }
    if (!async_pending_.exchange(true, std::memory_order_acq_rel)) {
      const int rc = uv_async_send(&async_);
      if (rc != 0) {
        async_pending_.store(false, std::memory_order_release);
        return UvStatus(rc, "uv_async_send");
      }
    }
    return absl::OkStatus();
  }

  absl::Status RunSync(std::function<absl::Status()> work) {
    if (IsLoopThread()) {
      return work();
    }
    auto promise = std::make_shared<a11::Promise<a11::Unit>>();
    a11::Task future = promise->future();
    ABSL_RETURN_IF_ERROR(Post([promise, work = std::move(work)]() mutable {
      (void)a11::ResolveTask(promise.get(), work());
    }));
    return future.Await().status();
  }

  void StopAndJoin() {
    bool should_signal = false;
    {
      thread::internal::SpinLockGuard lock(&queue_mu_);
      if (!stop_requested_ && running_) {
        stop_requested_ = true;
        should_signal = true;
      }
    }
    if (should_signal) {
      (void)uv_async_send(&async_);
    }
    if (thread_.joinable() && !IsLoopThread()) {
      thread_.join();
    }
  }

  [[nodiscard]] uv_loop_t* absl_nonnull raw_loop() { return &loop_; }

  [[nodiscard]] bool IsLoopThread() const {
    thread::MutexLock lock(&mu_);
    return thread_id_.has_value() && *thread_id_ == std::this_thread::get_id();
  }

 private:
  TcpIoLoop() = default;

  void RunLoop() {
    {
      thread::MutexLock lock(&mu_);
      thread_id_ = std::this_thread::get_id();
      started_ = true;
      cv_.SignalAll();
    }
    (void)uv_run(&loop_, UV_RUN_DEFAULT);
    {
      thread::internal::SpinLockGuard lock(&queue_mu_);
      running_ = false;
      queue_.clear();
    }
    (void)uv_loop_close(&loop_);
  }

  static void OnAsync(uv_async_t* absl_nonnull handle) {
    auto* self = static_cast<TcpIoLoop*>(handle->data);
    if (self != nullptr) {
      self->DrainQueue();
    }
  }

  void DrainQueue() {
    for (;;) {
      async_pending_.store(false, std::memory_order_seq_cst);
      std::deque<std::function<void()>> batch;
      bool should_close_async = false;
      {
        thread::internal::SpinLockGuard lock(&queue_mu_);
        batch.swap(queue_);
        if (batch.empty()) {
          if (stop_requested_ && !async_closing_) {
            async_closing_ = true;
            should_close_async = true;
          }
        }
      }
      if (!batch.empty()) {
        for (std::function<void()>& item : batch) {
          item();
        }
        continue;
      }
      if (should_close_async) {
        uv_close(reinterpret_cast<uv_handle_t*>(&async_), nullptr);
      }
      break;
    }
  }

  uv_loop_t loop_{};
  uv_async_t async_{};
  std::thread thread_;
  mutable thread::Mutex mu_;
  thread::CondVar cv_;
  mutable thread::internal::SpinLock queue_mu_;
  std::deque<std::function<void()>> queue_ ABSL_GUARDED_BY(queue_mu_);
  std::optional<std::thread::id> thread_id_ ABSL_GUARDED_BY(mu_);
  std::atomic<bool> async_pending_{false};
  bool started_ ABSL_GUARDED_BY(mu_) = false;
  bool running_ ABSL_GUARDED_BY(queue_mu_) = false;
  bool stop_requested_ ABSL_GUARDED_BY(queue_mu_) = false;
  bool async_closing_ = false;  // Loop-thread only.
};

// Lazy round-robin process-wide I/O loop pool for client TcpWireStreams.
class ClientLoopPool {
 public:
  static ClientLoopPool& Instance() {
    static absl::NoDestructor<ClientLoopPool> pool;
    return *pool;
  }

  absl::StatusOr<std::shared_ptr<TcpIoLoop>> Acquire() {
    const size_t slot =
        next_.fetch_add(1, std::memory_order_relaxed) % max_loops_;
    thread::MutexLock lock(&mu_);
    if (loops_[slot] == nullptr) {
      ABSL_ASSIGN_OR_RETURN(loops_[slot], TcpIoLoop::Create());
    }
    return loops_[slot];
  }

 private:
  friend class absl::NoDestructor<ClientLoopPool>;

  ClientLoopPool() : max_loops_(ResolveAutoIoThreads()), loops_(max_loops_) {}

  const size_t max_loops_;
  std::atomic<size_t> next_{0};
  mutable thread::Mutex mu_;
  std::vector<std::shared_ptr<TcpIoLoop>> loops_ ABSL_GUARDED_BY(mu_);
};

}  // namespace

struct TcpWireStream::State : public std::enable_shared_from_this<State> {
  struct Outbound {
    data::WireMessage message;
    TcpEnd end = TcpEnd::kNone;
  };

  struct TcpHandleBox {
    uv_tcp_t handle{};
    std::shared_ptr<State> state;
  };

  struct WriteReq {
    uv_write_t req{};
    std::shared_ptr<State> state;
    std::string buffer;
    size_t offset = 0;
    size_t remaining = 0;
  };

  struct ShutdownReq {
    uv_shutdown_t req{};
    TcpHandleBox* absl_nonnull box;
  };

  struct ConnectReq {
    uv_connect_t req{};
    std::shared_ptr<State> state;
  };

  struct AddrInfoReq {
    uv_getaddrinfo_t req{};
    std::shared_ptr<State> state;
    std::uint16_t port = 0;
  };

  State(std::shared_ptr<TcpIoLoop> value_loop, std::string value_id,
        TcpRole value_role, std::string value_host, std::uint16_t value_port,
        WireStreamOptions value_options, TcpWireOptions value_tcp_options)
      : io_loop(std::move(value_loop)),
        id(std::move(value_id)),
        role(value_role),
        host(std::move(value_host)),
        port(value_port),
        options(value_options),
        tcp_options(value_tcp_options),
        deadline(value_options.deadline),
        startup_future(startup_promise.future()),
        drain_future(drain_promise.future()) {}

  ~State() {
    startup_promise.Abandon();
    drain_promise.Abandon();
    outbound_cv.SignalAll();
    incoming_cv.SignalAll();
    timing_cv.SignalAll();
    flush_cv.SignalAll();
  }

  // Loop-thread helpers.
  static void OnTcpClosed(uv_handle_t* absl_nonnull handle);
  static void OnShutdownComplete(uv_shutdown_t* absl_nonnull raw_req,
                                 int status);
  static void OnAlloc(uv_handle_t* absl_nonnull handle, size_t suggested_size,
                      uv_buf_t* absl_nonnull buf);
  static void OnRead(uv_stream_t* absl_nonnull stream, ssize_t nread,
                     const uv_buf_t* absl_nonnull buf);
  static void OnWriteComplete(uv_write_t* absl_nonnull raw_req, int status);
  static void OnConnectComplete(uv_connect_t* absl_nonnull raw_req, int status);
  static void OnAddrInfo(uv_getaddrinfo_t* absl_nonnull raw_req, int status,
                         struct addrinfo* absl_nullable res);

  void BeginClientConnectOnLoop();
  void ConnectToSockaddrOnLoop(const struct sockaddr* absl_nonnull addr);
  void BeginAcceptedOnLoop();
  void StartReadingOnLoop();
  void WriteBytesOnLoop(std::string bytes);
  void FlushWritesOnLoop();
  absl::Status EnqueueWriteBytes(std::string bytes);
  void BeginSendBatch();
  void EndSendBatch();
  void OnTcpBytesOnLoop(std::string_view data);
  void OnTcpClosedOnLoop(bool eof, absl::Status error);
  void CloseSocketOnLoop(bool graceful);
  void AccountWriteDrained(size_t drained_bytes);
  void ScheduleFinishOffLoop(absl::Status error);

  // Fiber / protocol helpers.
  static void Notify(const std::shared_ptr<State>& state);
  static void Sender(const std::shared_ptr<State>& state);
  static void DeliverClaimed(const std::shared_ptr<State>& state,
                             data::WireMessage message);
  static void Receiver(const std::shared_ptr<State>& state);
  static void WatchTiming(const std::shared_ptr<State>& state);
  static void MarkActivity(const std::shared_ptr<State>& state);
  static absl::StatusOr<std::string> EncodeFramed(
      const std::shared_ptr<State>& state, const data::WireMessage& message);
  static void ForceAbort(const std::shared_ptr<State>& state,
                         absl::Status status, bool can_communicate = true);
  static void MaybeFinish(const std::shared_ptr<State>& state);
  static void Finish(const std::shared_ptr<State>& state,
                     std::optional<absl::Status> terminal_error = std::nullopt);

  mutable thread::Mutex mu;
  thread::CondVar outbound_cv;
  thread::CondVar incoming_cv;
  thread::CondVar timing_cv;
  thread::CondVar flush_cv;

  const std::shared_ptr<TcpIoLoop> io_loop;
  const std::string id;
  const TcpRole role;
  const std::string host;
  const std::uint16_t port;
  const WireStreamOptions options;
  const TcpWireOptions tcp_options;

  // Serialized by `sending == true` across DeliverClaimed and Sender.
  CompactWireEncoder compact_encoder;
  // Owned exclusively by the single Receiver fiber.
  CompactWireDecoder compact_decoder;

  // Loop-thread-only state (never touched outside io_loop thread).
  TcpHandleBox* absl_nullable tcp_box = nullptr;
  bool socket_closed = false;
  bool preface_sent = false;
  bool peer_preface_done = false;
  std::array<char, 5> peer_preface{};
  size_t peer_preface_read = 0;
  std::array<char, kFrameHeaderBytes> frame_len_buf{};
  size_t frame_len_read = 0;
  std::uint32_t expected_frame_len = 0;
  bool reading_payload = false;
  std::string partial_frame;
  io::ReadBuffer read_scratch;

  // Batched outbound byte buffer drained on io_loop in a single write syscall.
  mutable thread::internal::SpinLock write_mu;
  std::string staged_write_bytes ABSL_GUARDED_BY(write_mu);
  bool write_flush_scheduled ABSL_GUARDED_BY(write_mu) = false;

  // Shared state protected by `mu`.
  absl::Time deadline ABSL_GUARDED_BY(mu);
  absl::Time last_activity ABSL_GUARDED_BY(mu) = absl::Now();
  OnMessage on_message ABSL_GUARDED_BY(mu);
  OnDone on_done ABSL_GUARDED_BY(mu);
  bool started ABSL_GUARDED_BY(mu) = false;
  bool open ABSL_GUARDED_BY(mu) = false;
  bool sending ABSL_GUARDED_BY(mu) = false;
  bool write_in_flight ABSL_GUARDED_BY(mu) = false;
  size_t send_batch_depth ABSL_GUARDED_BY(mu) = 0;
  bool finished ABSL_GUARDED_BY(mu) = false;
  bool done_called ABSL_GUARDED_BY(mu) = false;
  std::atomic<size_t> outbound_waiters{0};
  std::atomic<size_t> flush_waiters{0};
  std::atomic<size_t> tcp_queued_bytes{0};
  std::atomic<bool> recv_closed{false};
  TcpEnd local_end ABSL_GUARDED_BY(mu) = TcpEnd::kNone;
  TcpEnd local_end_sent ABSL_GUARDED_BY(mu) = TcpEnd::kNone;
  bool remote_half_closed ABSL_GUARDED_BY(mu) = false;
  bool remote_aborted ABSL_GUARDED_BY(mu) = false;
  absl::Status status ABSL_GUARDED_BY(mu);
  std::optional<data::ByteMap> trailers ABSL_GUARDED_BY(mu);
  std::deque<Outbound> outgoing ABSL_GUARDED_BY(mu);

  // Inbound receive queue decoupled from TX `mu` so OnRead/Receiver never
  // contend with SendValidated/FlushWritesOnLoop. Lock order: mu -> incoming_mu.
  mutable thread::Mutex incoming_mu;
  bool peer_compact_envelopes ABSL_GUARDED_BY(incoming_mu) = true;
  bool read_paused ABSL_GUARDED_BY(incoming_mu) = false;
  bool remote_tcp_eof ABSL_GUARDED_BY(incoming_mu) = false;
  bool incoming_finished ABSL_GUARDED_BY(incoming_mu) = false;
  std::deque<std::string> incoming ABSL_GUARDED_BY(incoming_mu);
  size_t incoming_bytes ABSL_GUARDED_BY(incoming_mu) = 0;
  const a11::SharedPromise<a11::Unit> startup_promise;
  const a11::Task startup_future;
  const a11::SharedPromise<a11::Unit> drain_promise;
  const a11::Task drain_future;
  obs::Span span ABSL_GUARDED_BY(mu);
};

// --- Options validation ---

absl::Status TcpWireOptions::Validate() const {
  if (write_high_water_bytes == 0) {
    return absl::InvalidArgumentError(
        "write_high_water_bytes must be positive");
  }
  if (write_low_water_bytes > write_high_water_bytes) {
    return absl::InvalidArgumentError(
        "write_low_water_bytes must not exceed write_high_water_bytes");
  }
  return absl::OkStatus();
}

absl::Status TcpServerOptions::Validate() const {
  if (bind_address.empty()) {
    return absl::InvalidArgumentError("TCP bind_address must not be empty");
  }
  if (io_threads > kMaxExplicitIoThreads) {
    return absl::InvalidArgumentError("TCP io_threads must not exceed 64");
  }
  if (listen_backlog <= 0) {
    return absl::InvalidArgumentError("TCP listen_backlog must be positive");
  }
  ABSL_RETURN_IF_ERROR(stream_options.Validate());
  return tcp_options.Validate();
}

// --- TcpWireStream::State loop-thread methods ---

void TcpWireStream::State::OnTcpClosed(uv_handle_t* absl_nonnull handle) {
  auto* box = static_cast<TcpHandleBox*>(handle->data);
  delete box;
}

void TcpWireStream::State::OnShutdownComplete(
    uv_shutdown_t* absl_nonnull raw_req, int /*status*/) {
  auto* sreq = static_cast<ShutdownReq*>(raw_req->data);
  TcpHandleBox* box = sreq->box;
  delete sreq;
  if (!uv_is_closing(reinterpret_cast<uv_handle_t*>(&box->handle))) {
    uv_close(reinterpret_cast<uv_handle_t*>(&box->handle), &OnTcpClosed);
  }
}

void TcpWireStream::State::CloseSocketOnLoop(bool graceful) {
  if (socket_closed) {
    return;
  }
  socket_closed = true;
  read_scratch.Release();
  std::string{}.swap(partial_frame);
  TcpHandleBox* box = tcp_box;
  tcp_box = nullptr;
  if (box == nullptr) {
    return;
  }
  (void)uv_read_stop(reinterpret_cast<uv_stream_t*>(&box->handle));
  if (graceful &&
      !uv_is_closing(reinterpret_cast<uv_handle_t*>(&box->handle))) {
    auto* sreq = new ShutdownReq{.req = {}, .box = box};
    sreq->req.data = sreq;
    const int rc =
        uv_shutdown(&sreq->req, reinterpret_cast<uv_stream_t*>(&box->handle),
                    &OnShutdownComplete);
    if (rc == 0) {
      return;
    }
    delete sreq;
  }
  if (!uv_is_closing(reinterpret_cast<uv_handle_t*>(&box->handle))) {
    uv_close(reinterpret_cast<uv_handle_t*>(&box->handle), &OnTcpClosed);
  }
}

void TcpWireStream::State::ScheduleFinishOffLoop(absl::Status error) {
  std::shared_ptr<State> self = shared_from_this();
  a11::Schedule([state = std::move(self), error = std::move(error)]() mutable {
    Finish(state, std::move(error));
  });
}

void TcpWireStream::State::AccountWriteDrained(size_t drained_bytes) {
  size_t before = tcp_queued_bytes.load(std::memory_order_relaxed);
  size_t after = 0;
  for (;;) {
    after = drained_bytes >= before ? 0 : before - drained_bytes;
    if (tcp_queued_bytes.compare_exchange_weak(before, after,
                                               std::memory_order_acq_rel,
                                               std::memory_order_relaxed)) {
      break;
    }
  }
  const bool want_outbound =
      outbound_waiters.load(std::memory_order_acquire) > 0 &&
      ((before > tcp_options.write_low_water_bytes &&
        after <= tcp_options.write_low_water_bytes) ||
       after == 0);
  const bool want_flush =
      flush_waiters.load(std::memory_order_acquire) > 0 && after == 0;
  if (!want_outbound && !want_flush) {
    return;
  }
  {
    // Take mu briefly so waiters testing tcp_queued_bytes under mu cannot miss
    // the signal.
    thread::MutexLock lock(&mu);
  }
  if (want_outbound) {
    outbound_cv.SignalAll();
  }
  if (want_flush) {
    flush_cv.SignalAll();
  }
}

absl::Status TcpWireStream::State::EnqueueWriteBytes(std::string bytes) {
  if (bytes.empty()) {
    return absl::OkStatus();
  }
  const size_t frame_bytes = bytes.size();
  bool need_post = false;
  {
    thread::internal::SpinLockGuard lock(&write_mu);
    if (staged_write_bytes.empty()) {
      staged_write_bytes = std::move(bytes);
    } else {
      staged_write_bytes.append(bytes);
    }
    if (!write_flush_scheduled) {
      write_flush_scheduled = true;
      need_post = true;
    }
  }
  if (!need_post) {
    return absl::OkStatus();
  }
  const absl::Status posted = io_loop->Post(
      [self = shared_from_this()]() { self->FlushWritesOnLoop(); });
  if (!posted.ok()) {
    size_t dropped_bytes = 0;
    {
      thread::internal::SpinLockGuard lock(&write_mu);
      dropped_bytes = staged_write_bytes.size();
      staged_write_bytes.clear();
      write_flush_scheduled = false;
    }
    AccountWriteDrained(dropped_bytes > 0 ? dropped_bytes : frame_bytes);
    return posted;
  }
  return absl::OkStatus();
}

void TcpWireStream::State::BeginSendBatch() {
  thread::MutexLock lock(&mu);
  ++send_batch_depth;
}

void TcpWireStream::State::EndSendBatch() {
  std::optional<data::WireMessage> claimed_first;
  bool wake_sender = false;
  {
    thread::MutexLock lock(&mu);
    if (send_batch_depth > 0) {
      --send_batch_depth;
    }
    if (send_batch_depth == 0 && !finished && !sending && !write_in_flight &&
        !outgoing.empty()) {
      if (started && open && outgoing.front().end == TcpEnd::kNone &&
          tcp_queued_bytes.load(std::memory_order_acquire) <
              tcp_options.write_high_water_bytes) {
        sending = true;
        write_in_flight = true;
        claimed_first = std::move(outgoing.front().message);
        outgoing.pop_front();
      } else {
        wake_sender = true;
      }
    }
  }
  if (claimed_first.has_value()) {
    DeliverClaimed(shared_from_this(), std::move(*claimed_first));
  } else if (wake_sender) {
    outbound_cv.SignalAll();
  }
}

void TcpWireStream::State::FlushWritesOnLoop() {
  const std::shared_ptr<State> self = shared_from_this();
  absl::InlinedVector<Outbound, 32> to_merge;
  for (;;) {
    std::string batch;
    {
      thread::internal::SpinLockGuard lock(&write_mu);
      if (!staged_write_bytes.empty()) {
        batch.swap(staged_write_bytes);
      }
    }
    if (!batch.empty()) {
      WriteBytesOnLoop(std::move(batch));
      continue;
    }

    std::optional<data::WireMessage> next_msg;
    to_merge.clear();
    bool wake_sender = false;
    bool wake_flush = false;
    bool retry_staged = false;
    {
      thread::MutexLock lock(&mu);
      {
        thread::internal::SpinLockGuard wlock(&write_mu);
        if (!staged_write_bytes.empty()) {
          retry_staged = true;
        }
      }
      if (!retry_staged && !finished && started && open && !sending &&
          send_batch_depth == 0 && !outgoing.empty() &&
          outgoing.front().end == TcpEnd::kNone &&
          tcp_queued_bytes.load(std::memory_order_acquire) <
              tcp_options.write_high_water_bytes) {
        sending = true;
        next_msg.emplace(std::move(outgoing.front().message));
        outgoing.pop_front();
        size_t approx = next_msg->ApproxBytes();
        while (approx < kMergeCeilingBytes && !outgoing.empty()) {
          const Outbound& peek = outgoing.front();
          if (peek.end != TcpEnd::kNone ||
              peek.message.headers != next_msg->headers) {
            break;
          }
          const size_t addition = peek.message.ApproxBytes();
          if (approx + addition > kMergeCeilingBytes) {
            break;
          }
          approx += addition;
          to_merge.push_back(std::move(outgoing.front()));
          outgoing.pop_front();
        }
      } else {
        thread::internal::SpinLockGuard wlock(&write_mu);
        if (!staged_write_bytes.empty()) {
          retry_staged = true;
        } else {
          write_flush_scheduled = false;
          if (!sending) {
            write_in_flight = false;
          }
          wake_sender =
              !finished && !sending && !write_in_flight && !outgoing.empty() &&
              (send_batch_depth == 0 || outgoing.front().end != TcpEnd::kNone);
          wake_flush = flush_waiters.load(std::memory_order_acquire) > 0 &&
                       !sending && !write_in_flight && outgoing.empty() &&
                       tcp_queued_bytes.load(std::memory_order_acquire) == 0;
        }
      }
    }
    if (retry_staged) {
      continue;
    }
    if (next_msg.has_value()) {
      if (!to_merge.empty()) {
        size_t extra_frags = 0;
        size_t extra_actions = 0;
        for (const Outbound& m : to_merge) {
          extra_frags += m.message.node_fragments.size();
          extra_actions += m.message.actions.size();
        }
        if (extra_frags > 0) {
          next_msg->node_fragments.reserve(next_msg->node_fragments.size() +
                                           extra_frags);
        }
        if (extra_actions > 0) {
          next_msg->actions.reserve(next_msg->actions.size() + extra_actions);
        }
        for (Outbound& m : to_merge) {
          auto& fragments = next_msg->node_fragments;
          fragments.insert(
              fragments.end(),
              std::make_move_iterator(m.message.node_fragments.begin()),
              std::make_move_iterator(m.message.node_fragments.end()));
          auto& actions = next_msg->actions;
          actions.insert(actions.end(),
                         std::make_move_iterator(m.message.actions.begin()),
                         std::make_move_iterator(m.message.actions.end()));
        }
        to_merge.clear();
      }
      absl::StatusOr<std::string> framed = EncodeFramed(self, *next_msg);
      const size_t frame_bytes = framed.ok() ? framed->size() : 0;
      if (framed.ok()) {
        tcp_queued_bytes.fetch_add(frame_bytes, std::memory_order_acq_rel);
        MarkActivity(self);
        WriteBytesOnLoop(std::move(*framed));
      }
      {
        thread::MutexLock lock(&mu);
        sending = false;
        if (!framed.ok()) {
          write_in_flight = false;
        }
      }
      if (!framed.ok()) {
        {
          thread::internal::SpinLockGuard wlock(&write_mu);
          write_flush_scheduled = false;
        }
        ScheduleFinishOffLoop(framed.status());
        return;
      }
      continue;
    }
    if (wake_sender) {
      outbound_cv.SignalAll();
    }
    if (wake_flush) {
      flush_cv.SignalAll();
    }
    return;
  }
}

void TcpWireStream::State::OnWriteComplete(uv_write_t* absl_nonnull raw_req,
                                           int status) {
  auto* req = static_cast<WriteReq*>(raw_req->data);
  std::shared_ptr<State> state = std::move(req->state);
  const size_t remaining = req->remaining;
  delete req;
  state->AccountWriteDrained(remaining);
  if (status != 0 && status != UV_ECANCELED) {
    state->CloseSocketOnLoop(/*graceful=*/false);
    state->ScheduleFinishOffLoop(UvStatus(status, "TCP write"));
  }
}

void TcpWireStream::State::WriteBytesOnLoop(std::string bytes) {
  const size_t total = bytes.size();
  if (total == 0) {
    return;
  }
  if (socket_closed || tcp_box == nullptr) {
    AccountWriteDrained(total);
    return;
  }
  auto* stream = reinterpret_cast<uv_stream_t*>(&tcp_box->handle);
  size_t offset = 0;
  if (uv_stream_get_write_queue_size(stream) == 0) {
    while (offset < total) {
      const size_t chunk = std::min<size_t>(
          total - offset,
          static_cast<size_t>(std::numeric_limits<unsigned int>::max()));
      uv_buf_t buf =
          uv_buf_init(bytes.data() + offset, static_cast<unsigned int>(chunk));
      const int rc = uv_try_write(stream, &buf, 1);
      if (rc > 0) {
        offset += static_cast<size_t>(rc);
        continue;
      }
      if (rc == UV_EAGAIN || rc == UV_ENOSYS || rc == 0) {
        break;
      }
      AccountWriteDrained(total);
      CloseSocketOnLoop(/*graceful=*/false);
      ScheduleFinishOffLoop(UvStatus(rc, "TCP try_write"));
      return;
    }
  }
  if (offset > 0) {
    AccountWriteDrained(offset);
  }
  if (offset == total) {
    return;
  }
  auto* req = new WriteReq{.req = {},
                           .state = shared_from_this(),
                           .buffer = std::move(bytes),
                           .offset = offset,
                           .remaining = total - offset};
  req->req.data = req;
  const size_t first_chunk = std::min<size_t>(
      req->remaining,
      static_cast<size_t>(std::numeric_limits<unsigned int>::max()));
  uv_buf_t buf = uv_buf_init(req->buffer.data() + req->offset,
                             static_cast<unsigned int>(first_chunk));
  const int rc = uv_write(&req->req, stream, &buf, 1, &OnWriteComplete);
  if (rc != 0) {
    const size_t rem = req->remaining;
    delete req;
    AccountWriteDrained(rem);
    CloseSocketOnLoop(/*graceful=*/false);
    ScheduleFinishOffLoop(UvStatus(rc, "TCP write"));
  }
}

void TcpWireStream::State::OnAlloc(uv_handle_t* absl_nonnull handle,
                                   size_t suggested_size,
                                   uv_buf_t* absl_nonnull buf) {
  auto* box = static_cast<TcpHandleBox*>(handle->data);
  if (box == nullptr || box->state == nullptr) {
    buf->base = nullptr;
    buf->len = 0;
    return;
  }
  const size_t want = std::min<size_t>(std::max<size_t>(suggested_size, 4096),
                                       kReadBufferChunkBytes);
  const std::span<char> span = box->state->read_scratch.Prepare(want);
  buf->base = span.data();
  buf->len = static_cast<decltype(buf->len)>(span.size());
}

void TcpWireStream::State::OnRead(uv_stream_t* absl_nonnull stream,
                                  ssize_t nread,
                                  const uv_buf_t* absl_nonnull /*buf*/) {
  auto* box = static_cast<TcpHandleBox*>(stream->data);
  if (box == nullptr || box->state == nullptr) {
    return;
  }
  std::shared_ptr<State> state = box->state;
  if (nread > 0) {
    if (!state->read_scratch.Commit(static_cast<size_t>(nread)).ok()) {
      state->CloseSocketOnLoop(/*graceful=*/false);
      state->ScheduleFinishOffLoop(
          absl::InternalError("TCP read exceeded prepared buffer"));
      return;
    }
    state->OnTcpBytesOnLoop(state->read_scratch.bytes());
    return;
  }
  if (nread == 0) {
    return;
  }
  if (nread == UV_EOF) {
    state->OnTcpClosedOnLoop(/*eof=*/true, absl::OkStatus());
  } else {
    state->OnTcpClosedOnLoop(/*eof=*/false,
                             UvStatus(static_cast<int>(nread), "TCP read"));
  }
}

void TcpWireStream::State::StartReadingOnLoop() {
  if (socket_closed || tcp_box == nullptr) {
    return;
  }
  const int rc = uv_read_start(reinterpret_cast<uv_stream_t*>(&tcp_box->handle),
                               &OnAlloc, &OnRead);
  if (rc != 0) {
    CloseSocketOnLoop(/*graceful=*/false);
    ScheduleFinishOffLoop(UvStatus(rc, "uv_read_start"));
  }
}

void TcpWireStream::State::OnTcpBytesOnLoop(std::string_view data) {
  if (socket_closed) {
    return;
  }
  if (!peer_preface_done) {
    const size_t need = peer_preface.size() - peer_preface_read;
    const size_t take = std::min(need, data.size());
    std::memcpy(peer_preface.data() + peer_preface_read, data.data(), take);
    peer_preface_read += take;
    data.remove_prefix(take);
    if (peer_preface_read < peer_preface.size()) {
      return;
    }
    const std::string_view preface(peer_preface.data(), peer_preface.size());
    if (preface.substr(0, 4) != "A11T") {
      CloseSocketOnLoop(/*graceful=*/false);
      ScheduleFinishOffLoop(
          absl::InvalidArgumentError("Invalid A11 TCP handshake magic"));
      return;
    }
    const auto mode = static_cast<std::uint8_t>(preface[4]);
    if (mode != 0x00 && mode != 0x01) {
      CloseSocketOnLoop(/*graceful=*/false);
      ScheduleFinishOffLoop(absl::InvalidArgumentError(
          absl::StrCat("Unsupported A11 TCP wire mode: ", mode)));
      return;
    }
    peer_preface_done = true;
    {
      thread::MutexLock lock(&incoming_mu);
      peer_compact_envelopes = (mode == 0x01);
    }
  }

  std::vector<std::string> completed;
  while (!data.empty()) {
    if (!reading_payload) {
      if (frame_len_read == 0 && data.size() >= kFrameHeaderBytes) {
        const std::uint32_t frame_len =
            io::LoadBigEndian<std::uint32_t>(data.substr(0, kFrameHeaderBytes));
        data.remove_prefix(kFrameHeaderBytes);
        if (frame_len > options.max_single_message_size) {
          CloseSocketOnLoop(/*graceful=*/false);
          ScheduleFinishOffLoop(absl::OutOfRangeError(
              "Incoming TCP WireMessage exceeds max_single_message_size"));
          return;
        }
        if (data.size() >= frame_len) {
          completed.emplace_back(data.data(), frame_len);
          data.remove_prefix(frame_len);
          continue;
        }
        expected_frame_len = frame_len;
        reading_payload = true;
        partial_frame.clear();
        partial_frame.reserve(frame_len);
        partial_frame.append(data.data(), data.size());
        data = {};
      } else {
        const size_t need = kFrameHeaderBytes - frame_len_read;
        const size_t take = std::min(need, data.size());
        std::memcpy(frame_len_buf.data() + frame_len_read, data.data(), take);
        frame_len_read += take;
        data.remove_prefix(take);
        if (frame_len_read == kFrameHeaderBytes) {
          frame_len_read = 0;
          const std::uint32_t frame_len = io::LoadBigEndian<std::uint32_t>(
              std::string_view(frame_len_buf.data(), frame_len_buf.size()));
          if (frame_len > options.max_single_message_size) {
            CloseSocketOnLoop(/*graceful=*/false);
            ScheduleFinishOffLoop(absl::OutOfRangeError(
                "Incoming TCP WireMessage exceeds max_single_message_size"));
            return;
          }
          if (frame_len == 0) {
            completed.emplace_back();
          } else {
            expected_frame_len = frame_len;
            reading_payload = true;
            partial_frame.clear();
            partial_frame.reserve(frame_len);
          }
        }
      }
    } else {
      const size_t need = expected_frame_len - partial_frame.size();
      const size_t take = std::min(need, data.size());
      partial_frame.append(data.data(), take);
      data.remove_prefix(take);
      if (partial_frame.size() == expected_frame_len) {
        std::string frame = std::move(partial_frame);
        partial_frame.clear();
        io::DetachExcessCapacity(partial_frame);
        reading_payload = false;
        expected_frame_len = 0;
        completed.push_back(std::move(frame));
      }
    }
  }

  if (completed.empty()) {
    return;
  }

  bool pause_read = false;
  {
    thread::MutexLock lock(&incoming_mu);
    if (incoming_finished) {
      return;
    }
    for (std::string& frame : completed) {
      incoming_bytes += frame.size();
      incoming.push_back(std::move(frame));
    }
    if (!read_paused &&
        (incoming.size() >= options.max_buffered_incoming_messages ||
         incoming_bytes >= options.max_buffered_incoming_bytes)) {
      read_paused = true;
      pause_read = true;
    }
  }
  if (options.message_timeout != absl::InfiniteDuration()) {
    thread::MutexLock lock(&mu);
    last_activity = absl::Now();
  }
  if (pause_read && tcp_box != nullptr) {
    (void)uv_read_stop(reinterpret_cast<uv_stream_t*>(&tcp_box->handle));
  }
  incoming_cv.SignalAll();
}

void TcpWireStream::State::OnTcpClosedOnLoop(bool eof, absl::Status error) {
  CloseSocketOnLoop(/*graceful=*/false);
  if (eof) {
    {
      thread::MutexLock lock(&incoming_mu);
      remote_tcp_eof = true;
    }
    incoming_cv.SignalAll();
    return;
  }
  ScheduleFinishOffLoop(error.ok() ? absl::UnavailableError("TCP socket closed")
                                   : std::move(error));
}

void TcpWireStream::State::BeginAcceptedOnLoop() {
  if (socket_closed || tcp_box == nullptr) {
    ScheduleFinishOffLoop(absl::UnavailableError("Accepted TCP socket closed"));
    return;
  }
  ConfigureTcpSocket(&tcp_box->handle, tcp_options);
  if (!preface_sent) {
    preface_sent = true;
    std::string preface(tcp_options.compact_envelopes ? kTcpPrefaceCompact
                                                      : kTcpPrefaceMsgpack);
    tcp_queued_bytes.fetch_add(preface.size(), std::memory_order_acq_rel);
    WriteBytesOnLoop(std::move(preface));
  }
  if (socket_closed) {
    return;
  }
  {
    thread::MutexLock lock(&mu);
    open = true;
    last_activity = absl::Now();
  }
  StartReadingOnLoop();
  outbound_cv.SignalAll();
  (void)a11::ResolveTask(&startup_promise, absl::OkStatus());
}

void TcpWireStream::State::OnConnectComplete(uv_connect_t* absl_nonnull raw_req,
                                             int status) {
  auto* creq = static_cast<ConnectReq*>(raw_req->data);
  std::shared_ptr<State> state = std::move(creq->state);
  delete creq;
  if (status != 0) {
    state->CloseSocketOnLoop(/*graceful=*/false);
    if (status != UV_ECANCELED) {
      state->ScheduleFinishOffLoop(UvStatus(status, "TCP connect"));
    }
    return;
  }
  if (state->socket_closed || state->tcp_box == nullptr) {
    return;
  }
  ConfigureTcpSocket(&state->tcp_box->handle, state->tcp_options);
  if (!state->preface_sent) {
    state->preface_sent = true;
    std::string preface(state->tcp_options.compact_envelopes
                            ? kTcpPrefaceCompact
                            : kTcpPrefaceMsgpack);
    state->tcp_queued_bytes.fetch_add(preface.size(),
                                      std::memory_order_acq_rel);
    state->WriteBytesOnLoop(std::move(preface));
  }
  if (state->socket_closed) {
    return;
  }
  {
    thread::MutexLock lock(&state->mu);
    state->open = true;
    state->last_activity = absl::Now();
  }
  state->StartReadingOnLoop();
  state->outbound_cv.SignalAll();
  (void)a11::ResolveTask(&state->startup_promise, absl::OkStatus());
}

void TcpWireStream::State::ConnectToSockaddrOnLoop(
    const struct sockaddr* absl_nonnull addr) {
  if (socket_closed) {
    return;
  }
  auto* box = new TcpHandleBox{.handle = {}, .state = shared_from_this()};
  box->handle.data = box;
  const int init_rc = uv_tcp_init(io_loop->raw_loop(), &box->handle);
  if (init_rc != 0) {
    delete box;
    ScheduleFinishOffLoop(UvStatus(init_rc, "uv_tcp_init"));
    return;
  }
  tcp_box = box;
  auto* creq = new ConnectReq{.req = {}, .state = shared_from_this()};
  creq->req.data = creq;
  const int conn_rc =
      uv_tcp_connect(&creq->req, &box->handle, addr, &OnConnectComplete);
  if (conn_rc != 0) {
    delete creq;
    CloseSocketOnLoop(/*graceful=*/false);
    ScheduleFinishOffLoop(UvStatus(conn_rc, "uv_tcp_connect"));
  }
}

void TcpWireStream::State::OnAddrInfo(uv_getaddrinfo_t* absl_nonnull raw_req,
                                      int status,
                                      struct addrinfo* absl_nullable res) {
  auto* areq = static_cast<AddrInfoReq*>(raw_req->data);
  std::shared_ptr<State> state = std::move(areq->state);
  delete areq;
  if (status != 0 || res == nullptr) {
    if (res != nullptr) {
      uv_freeaddrinfo(res);
    }
    if (status != UV_ECANCELED) {
      state->ScheduleFinishOffLoop(UvStatus(status, "TCP DNS resolution"));
    }
    return;
  }
  sockaddr_storage chosen{};
  const size_t copy_len =
      std::min<size_t>(static_cast<size_t>(res->ai_addrlen), sizeof(chosen));
  std::memcpy(&chosen, res->ai_addr, copy_len);
  uv_freeaddrinfo(res);
  state->ConnectToSockaddrOnLoop(
      reinterpret_cast<const struct sockaddr*>(&chosen));
}

void TcpWireStream::State::BeginClientConnectOnLoop() {
  if (socket_closed) {
    return;
  }
  sockaddr_in addr4{};
  if (uv_ip4_addr(host.c_str(), static_cast<int>(port), &addr4) == 0) {
    ConnectToSockaddrOnLoop(reinterpret_cast<const struct sockaddr*>(&addr4));
    return;
  }
  sockaddr_in6 addr6{};
  if (uv_ip6_addr(host.c_str(), static_cast<int>(port), &addr6) == 0) {
    ConnectToSockaddrOnLoop(reinterpret_cast<const struct sockaddr*>(&addr6));
    return;
  }
  struct addrinfo hints{};
  hints.ai_family = AF_UNSPEC;
  hints.ai_socktype = SOCK_STREAM;
  auto* areq =
      new AddrInfoReq{.req = {}, .state = shared_from_this(), .port = port};
  areq->req.data = areq;
  const std::string port_str = absl::StrCat(port);
  const int rc = uv_getaddrinfo(io_loop->raw_loop(), &areq->req, &OnAddrInfo,
                                host.c_str(), port_str.c_str(), &hints);
  if (rc != 0) {
    delete areq;
    ScheduleFinishOffLoop(UvStatus(rc, "uv_getaddrinfo"));
  }
}

// --- TcpWireStream::State fiber & protocol methods ---

void TcpWireStream::State::Notify(const std::shared_ptr<State>& state) {
  state->outbound_cv.SignalAll();
  state->incoming_cv.SignalAll();
  state->timing_cv.SignalAll();
  state->flush_cv.SignalAll();
}

absl::StatusOr<std::string> TcpWireStream::State::EncodeFramed(
    const std::shared_ptr<State>& state, const data::WireMessage& message) {
  std::string frame(kFrameHeaderBytes, '\0');
  if (state->tcp_options.compact_envelopes) {
    ABSL_RETURN_IF_ERROR(
        state->compact_encoder.EncodeIntoValidated(message, &frame));
  } else {
    A11_CREATE_OR_RETURN(auto writer, data::MsgpackWriter::Create());
    const size_t encoded_size = message.EncodedMsgpackSize();
    if (!writer->Reserve(encoded_size)) {
      return absl::OutOfRangeError("MessagePack record is too large");
    }
    ABSL_RETURN_IF_ERROR(message.ToMsgpackInto(&*writer));
    frame.append(writer->TakeBytes());
  }
  const size_t payload_size = frame.size() - kFrameHeaderBytes;
  if (payload_size >
      std::numeric_limits<std::uint32_t>::max() - kFrameHeaderBytes) {
    return absl::OutOfRangeError("Encoded WireMessage exceeds uint32 length");
  }
  io::StoreBigEndian<std::uint32_t>(
      std::span<char>(frame.data(), kFrameHeaderBytes),
      static_cast<std::uint32_t>(payload_size));
  return frame;
}

void TcpWireStream::State::DeliverClaimed(const std::shared_ptr<State>& state,
                                          data::WireMessage current) {
  absl::Status failure;
  std::string framed_batch;
  auto append_message = [&](const data::WireMessage& msg) -> absl::Status {
    const size_t start = framed_batch.size();
    framed_batch.append(kFrameHeaderBytes, '\0');
    if (state->tcp_options.compact_envelopes) {
      ABSL_RETURN_IF_ERROR(
          state->compact_encoder.EncodeIntoValidated(msg, &framed_batch));
    } else {
      A11_CREATE_OR_RETURN(auto writer, data::MsgpackWriter::Create());
      const size_t encoded_size = msg.EncodedMsgpackSize();
      if (!writer->Reserve(encoded_size)) {
        return absl::OutOfRangeError("MessagePack record is too large");
      }
      ABSL_RETURN_IF_ERROR(msg.ToMsgpackInto(&*writer));
      framed_batch.append(writer->TakeBytes());
    }
    const size_t payload_size = framed_batch.size() - start - kFrameHeaderBytes;
    if (payload_size >
        std::numeric_limits<std::uint32_t>::max() - kFrameHeaderBytes) {
      return absl::OutOfRangeError("Encoded WireMessage exceeds uint32 length");
    }
    io::StoreBigEndian<std::uint32_t>(
        std::span<char>(framed_batch.data() + start, kFrameHeaderBytes),
        static_cast<std::uint32_t>(payload_size));
    return absl::OkStatus();
  };

  auto merge_queued = [&](data::WireMessage* absl_nonnull target) {
    size_t approximate = target->ApproxBytes();
    if (approximate >= kMergeCeilingBytes) {
      return;
    }
    absl::InlinedVector<Outbound, 32> extra;
    {
      thread::MutexLock lock(&state->mu);
      if (state->finished || state->outgoing.empty()) {
        return;
      }
      while (!state->outgoing.empty()) {
        const Outbound& next = state->outgoing.front();
        if (next.end != TcpEnd::kNone ||
            next.message.headers != target->headers) {
          break;
        }
        const size_t addition = next.message.ApproxBytes();
        if (approximate + addition > kMergeCeilingBytes) {
          break;
        }
        approximate += addition;
        extra.push_back(std::move(state->outgoing.front()));
        state->outgoing.pop_front();
      }
    }
    if (extra.empty()) {
      return;
    }
    size_t extra_frags = 0;
    size_t extra_actions = 0;
    for (const Outbound& m : extra) {
      extra_frags += m.message.node_fragments.size();
      extra_actions += m.message.actions.size();
    }
    if (extra_frags > 0) {
      target->node_fragments.reserve(target->node_fragments.size() +
                                     extra_frags);
    }
    if (extra_actions > 0) {
      target->actions.reserve(target->actions.size() + extra_actions);
    }
    for (Outbound& merged : extra) {
      auto& fragments = target->node_fragments;
      fragments.insert(
          fragments.end(),
          std::make_move_iterator(merged.message.node_fragments.begin()),
          std::make_move_iterator(merged.message.node_fragments.end()));
      auto& actions = target->actions;
      actions.insert(actions.end(),
                     std::make_move_iterator(merged.message.actions.begin()),
                     std::make_move_iterator(merged.message.actions.end()));
    }
  };

  for (int pass = 0; pass < 4; ++pass) {
    merge_queued(&current);
    failure = append_message(current);
    if (!failure.ok()) {
      break;
    }
    if (framed_batch.size() >= kMergeCeilingBytes || pass >= 3) {
      break;
    }
    std::optional<data::WireMessage> next_msg;
    {
      thread::MutexLock lock(&state->mu);
      if (!state->finished && !state->outgoing.empty() &&
          state->outgoing.front().end == TcpEnd::kNone &&
          state->tcp_queued_bytes.load(std::memory_order_acquire) +
                  framed_batch.size() <
              state->tcp_options.write_high_water_bytes) {
        next_msg = std::move(state->outgoing.front().message);
        state->outgoing.pop_front();
      }
    }
    if (!next_msg.has_value()) {
      break;
    }
    current = std::move(*next_msg);
  }
  if (failure.ok() && !framed_batch.empty()) {
    state->tcp_queued_bytes.fetch_add(framed_batch.size(),
                                      std::memory_order_acq_rel);
    failure = state->EnqueueWriteBytes(std::move(framed_batch));
    bool wake_outbound = false;
    bool wake_flush = false;
    {
      thread::MutexLock lock(&state->mu);
      state->sending = false;
      if (!failure.ok()) {
        state->write_in_flight = false;
      } else {
        thread::internal::SpinLockGuard wlock(&state->write_mu);
        if (!state->write_flush_scheduled) {
          state->write_in_flight = false;
          wake_outbound = !state->finished && !state->outgoing.empty() &&
                          (state->send_batch_depth == 0 ||
                           state->outgoing.front().end != TcpEnd::kNone);
          wake_flush =
              state->flush_waiters.load(std::memory_order_acquire) > 0 &&
              state->outgoing.empty() &&
              state->tcp_queued_bytes.load(std::memory_order_acquire) == 0;
        }
      }
    }
    if (wake_outbound) {
      state->outbound_cv.SignalAll();
    }
    if (wake_flush) {
      state->flush_cv.SignalAll();
    }
    if (!failure.ok()) {
      a11::Schedule([state, failure = std::move(failure)]() mutable {
        Finish(state, std::move(failure));
      });
      return;
    }
    MarkActivity(state);
    return;
  }

  bool wake_outbound = false;
  bool wake_flush = false;
  {
    thread::MutexLock lock(&state->mu);
    state->sending = false;
    state->write_in_flight = false;
    wake_outbound = !state->outgoing.empty() &&
                    (state->send_batch_depth == 0 ||
                     state->outgoing.front().end != TcpEnd::kNone);
    wake_flush = state->flush_waiters.load(std::memory_order_acquire) > 0 &&
                 state->outgoing.empty() &&
                 state->tcp_queued_bytes.load(std::memory_order_acquire) == 0;
  }
  if (wake_outbound) {
    state->outbound_cv.SignalAll();
  }
  if (wake_flush) {
    state->flush_cv.SignalAll();
  }
  if (!failure.ok()) {
    a11::Schedule([state, failure = std::move(failure)]() mutable {
      Finish(state, std::move(failure));
    });
    return;
  }
  MarkActivity(state);
}

void TcpWireStream::State::Sender(const std::shared_ptr<State>& state) {
  class Claim {
   public:
    explicit Claim(const std::shared_ptr<State>& value_state)
        : state_(value_state) {}

    Claim(const Claim&) = delete;
    Claim& operator=(const Claim&) = delete;

    ~Claim() {
      bool wake_outbound = false;
      bool wake_flush = false;
      {
        thread::MutexLock lock(&state_->mu);
        state_->sending = false;
        wake_outbound = !state_->outgoing.empty();
        wake_flush =
            state_->flush_waiters.load(std::memory_order_acquire) > 0 &&
            state_->tcp_queued_bytes.load(std::memory_order_acquire) == 0;
      }
      if (wake_outbound) {
        state_->outbound_cv.SignalAll();
      }
      if (wake_flush) {
        state_->flush_cv.SignalAll();
      }
    }

   private:
    const std::shared_ptr<State>& state_;
  };

  while (true) {
    Outbound outbound;
    {
      thread::MutexLock lock(&state->mu);
      state->outbound_waiters.fetch_add(1, std::memory_order_acq_rel);
      while (!state->finished &&
             !(state->started && state->open && !state->outgoing.empty() &&
               !state->sending && !state->write_in_flight &&
               (state->send_batch_depth == 0 ||
                state->outgoing.front().end != TcpEnd::kNone))) {
        state->outbound_cv.Wait(&state->mu);
      }
      state->outbound_waiters.fetch_sub(1, std::memory_order_acq_rel);
      if (state->finished) {
        return;
      }
      // Outbound write backpressure: wait for the socket queue to drop to the
      // low watermark before encoding and posting additional non-abort frames.
      if (state->outgoing.front().end != TcpEnd::kAbort &&
          state->tcp_queued_bytes.load(std::memory_order_acquire) >=
              state->tcp_options.write_high_water_bytes) {
        state->outbound_waiters.fetch_add(1, std::memory_order_acq_rel);
        while (!state->finished &&
               state->tcp_queued_bytes.load(std::memory_order_acquire) >
                   state->tcp_options.write_low_water_bytes) {
          state->outbound_cv.Wait(&state->mu);
        }
        state->outbound_waiters.fetch_sub(1, std::memory_order_acq_rel);
        continue;
      }
      outbound = std::move(state->outgoing.front());
      state->outgoing.pop_front();
      state->sending = true;
      if (outbound.end == TcpEnd::kNone &&
          outbound.message.ApproxBytes() < kMergeCeilingBytes) {
        size_t approximate = outbound.message.ApproxBytes();
        while (!state->outgoing.empty()) {
          const Outbound& next = state->outgoing.front();
          if (next.end != TcpEnd::kNone ||
              next.message.headers != outbound.message.headers) {
            break;
          }
          const size_t addition = next.message.ApproxBytes();
          if (approximate + addition > kMergeCeilingBytes) {
            break;
          }
          approximate += addition;
          Outbound merged = std::move(state->outgoing.front());
          state->outgoing.pop_front();
          auto& fragments = outbound.message.node_fragments;
          fragments.insert(
              fragments.end(),
              std::make_move_iterator(merged.message.node_fragments.begin()),
              std::make_move_iterator(merged.message.node_fragments.end()));
          auto& actions = outbound.message.actions;
          actions.insert(
              actions.end(),
              std::make_move_iterator(merged.message.actions.begin()),
              std::make_move_iterator(merged.message.actions.end()));
        }
      }
    }

    const Claim claim(state);
    {
      absl::StatusOr<std::string> framed =
          EncodeFramed(state, outbound.message);
      if (!framed.ok()) {
        Finish(state, framed.status());
        return;
      }
      const size_t frame_bytes = framed->size();
      state->tcp_queued_bytes.fetch_add(frame_bytes, std::memory_order_acq_rel);
      const absl::Status posted = state->EnqueueWriteBytes(std::move(*framed));
      if (!posted.ok()) {
        Finish(state, posted);
        return;
      }
    }
    MarkActivity(state);
    if (outbound.end != TcpEnd::kNone) {
      {
        thread::MutexLock lock(&state->mu);
        state->outbound_waiters.fetch_add(1, std::memory_order_acq_rel);
        while (!state->finished &&
               state->tcp_queued_bytes.load(std::memory_order_acquire) > 0) {
          state->outbound_cv.Wait(&state->mu);
        }
        state->outbound_waiters.fetch_sub(1, std::memory_order_acq_rel);
        if (state->finished) {
          return;
        }
        state->local_end_sent = outbound.end;
      }
      if (outbound.end == TcpEnd::kHalfClose) {
        (void)a11::ResolveTask(&state->drain_promise, absl::OkStatus());
      }
      MaybeFinish(state);
      return;
    }
  }
}

void TcpWireStream::State::Receiver(const std::shared_ptr<State>& state) {
  const size_t low_messages =
      std::max<size_t>(1, state->options.max_buffered_incoming_messages / 2);
  const size_t low_bytes =
      std::max<size_t>(1, state->options.max_buffered_incoming_bytes / 2);
  std::deque<std::string> batch;
  OnMessage callback;
  {
    thread::MutexLock lock(&state->mu);
    callback = state->on_message;
  }

  while (true) {
    bool use_compact = true;
    bool resume_read = false;
    bool eof_without_data = false;
    {
      thread::MutexLock lock(&state->incoming_mu);
      while (state->incoming.empty() && !state->incoming_finished &&
             !state->remote_tcp_eof) {
        state->incoming_cv.Wait(&state->incoming_mu);
      }
      if (state->incoming_finished) {
        return;
      }
      if (state->incoming.empty() && state->remote_tcp_eof) {
        eof_without_data = true;
      } else {
        batch.swap(state->incoming);
        state->incoming_bytes = 0;
        use_compact = state->peer_compact_envelopes;
        if (state->read_paused && state->incoming.size() < low_messages &&
            state->incoming_bytes < low_bytes) {
          state->read_paused = false;
          resume_read = true;
        }
      }
    }
    if (eof_without_data) {
      bool expected_eof = false;
      {
        thread::MutexLock lock(&state->mu);
        if (state->finished) {
          return;
        }
        expected_eof = state->remote_aborted ||
                       state->local_end_sent == TcpEnd::kAbort ||
                       (state->local_end_sent == TcpEnd::kHalfClose &&
                        state->remote_half_closed);
      }
      if (!expected_eof) {
        Finish(state, absl::UnavailableError(
                          "TCP peer closed before A11 termination"));
      } else {
        MaybeFinish(state);
      }
      return;
    }
    if (resume_read) {
      (void)state->io_loop->Post([state]() {
        bool still_unpaused = false;
        {
          thread::MutexLock lock(&state->incoming_mu);
          still_unpaused = !state->incoming_finished && !state->read_paused;
        }
        if (still_unpaused) {
          state->StartReadingOnLoop();
        }
      });
    }

    const bool can_batch_actions = batch.size() > 1;
    bool batching_sends = false;
    size_t processed_in_batch = 0;
    while (!batch.empty()) {
      std::string bytes = std::move(batch.front());
      batch.pop_front();
      absl::StatusOr<data::WireMessage> message =
          use_compact ? state->compact_decoder.Decode(bytes)
                      : data::WireMessage::FromMsgpack(bytes);
      if (!message.ok()) {
        if (batching_sends) {
          state->EndSendBatch();
          batching_sends = false;
        }
        ForceAbort(state, message.status());
        batch.clear();
        break;
      }
      MarkActivity(state);
      if (!data::IsHalfCloseMessage(*message)) {
        if (state->recv_closed.load(std::memory_order_acquire)) {
          if (batching_sends) {
            state->EndSendBatch();
            batching_sends = false;
          }
          ForceAbort(state, absl::FailedPreconditionError(
                                "Peer sent data after a terminal message"));
          batch.clear();
          break;
        }
        if (can_batch_actions && !message->actions.empty()) {
          if (!batching_sends) {
            state->BeginSendBatch();
            batching_sends = true;
            processed_in_batch = 0;
          }
        } else if (batching_sends) {
          state->EndSendBatch();
          batching_sends = false;
          processed_in_batch = 0;
        }
        const absl::Status callback_status =
            callback(std::move(*message)).Await().status();
        if (!callback_status.ok()) {
          if (batching_sends) {
            state->EndSendBatch();
            batching_sends = false;
          }
          ForceAbort(state, callback_status);
          batch.clear();
          break;
        }
        if (batching_sends && ++processed_in_batch >= 32) {
          processed_in_batch = 0;
          state->EndSendBatch();
          batching_sends = false;
        }
        continue;
      }

      if (batching_sends) {
        state->EndSendBatch();
        batching_sends = false;
      }
      absl::StatusOr<data::ByteMap> headers =
          NormalizeWireHeaders(std::move(message->headers));
      if (!headers.ok()) {
        ForceAbort(state, headers.status());
        batch.clear();
        break;
      }
      const auto abort_it = headers->find(kAbortStatusHeader);
      if (abort_it != headers->end()) {
        absl::StatusOr<absl::Status> decoded =
            data::UnpackStatus(abort_it->second);
        absl::Status remote_status = decoded.ok() ? *decoded : decoded.status();
        if (remote_status.ok()) {
          remote_status =
              absl::AbortedError(std::string(remote_status.message()));
        }
        {
          thread::MutexLock lock(&state->mu);
          state->remote_aborted = true;
          state->recv_closed.store(true, std::memory_order_release);
          state->trailers.reset();
          if (state->status.ok()) {
            state->status = remote_status;
          }
        }
        Finish(state);
        return;
      }
      {
        thread::MutexLock lock(&state->mu);
        state->remote_half_closed = true;
        state->recv_closed.store(true, std::memory_order_release);
        state->trailers = std::move(*headers);
      }
      const absl::Status callback_status =
          callback(std::nullopt).Await().status();
      if (!callback_status.ok()) {
        ForceAbort(state, callback_status);
      } else {
        MaybeFinish(state);
      }
      return;
    }
    if (batching_sends) {
      state->EndSendBatch();
    }
  }
}

void TcpWireStream::State::WatchTiming(const std::shared_ptr<State>& state) {
  while (true) {
    absl::Time wake;
    bool deadline_first = false;
    bool connect_timeout_first = false;
    {
      thread::MutexLock lock(&state->mu);
      if (state->finished) {
        return;
      }
      const absl::Time connect_limit =
          state->open ? absl::InfiniteFuture()
                      : state->tcp_options.connect_deadline;
      const absl::Time inactivity =
          state->options.message_timeout == absl::InfiniteDuration()
              ? absl::InfiniteFuture()
              : state->last_activity + state->options.message_timeout;
      wake = std::min({state->deadline, inactivity, connect_limit});
      connect_timeout_first = connect_limit <= state->deadline &&
                              connect_limit <= inactivity &&
                              connect_limit != absl::InfiniteFuture();
      deadline_first = !connect_timeout_first && state->deadline <= inactivity;
      if (wake > absl::Now()) {
        state->timing_cv.WaitWithDeadline(&state->mu, wake);
        continue;
      }
    }
    if (connect_timeout_first) {
      ForceAbort(state,
                 absl::DeadlineExceededError("TCP connect deadline exceeded"),
                 /*can_communicate=*/false);
    } else {
      ForceAbort(
          state,
          deadline_first
              ? absl::DeadlineExceededError("WireStream deadline exceeded")
              : absl::DeadlineExceededError(
                    "Timed out waiting for WireStream activity"),
          /*can_communicate=*/true);
    }
    return;
  }
}

void TcpWireStream::State::MarkActivity(const std::shared_ptr<State>& state) {
  if (state->options.message_timeout == absl::InfiniteDuration()) {
    return;
  }
  thread::MutexLock lock(&state->mu);
  state->last_activity = absl::Now();
}

void TcpWireStream::State::ForceAbort(const std::shared_ptr<State>& state,
                                      absl::Status status,
                                      bool can_communicate) {
  if (status.ok()) {
    status = absl::InternalError("Invalid OK stream abort");
  }
  absl::StatusOr<std::string> packed = data::PackStatus(status);
  bool finish_now = false;
  {
    thread::MutexLock lock(&state->mu);
    if (state->finished ||
        (can_communicate &&
         (state->remote_aborted || state->local_end == TcpEnd::kAbort))) {
      return;
    }
    state->status = status;
    state->trailers.reset();
    state->local_end = TcpEnd::kAbort;
    state->outgoing.clear();
    if (can_communicate && state->open && packed.ok()) {
      data::WireMessage message;
      message.headers.emplace(std::string(kAbortStatusHeader),
                              std::move(*packed));
      if (message.Validate().ok()) {
        state->outgoing.push_back(
            Outbound{.message = std::move(message), .end = TcpEnd::kAbort});
      } else {
        finish_now = true;
      }
    } else {
      finish_now = true;
    }
  }
  Notify(state);
  if (finish_now) {
    Finish(state);
  }
}

void TcpWireStream::State::MaybeFinish(const std::shared_ptr<State>& state) {
  bool finish = false;
  {
    thread::MutexLock lock(&state->mu);
    finish = state->remote_aborted || state->local_end_sent == TcpEnd::kAbort ||
             (state->local_end_sent == TcpEnd::kHalfClose &&
              state->remote_half_closed);
  }
  if (finish) {
    Finish(state);
  }
}

void TcpWireStream::State::Finish(const std::shared_ptr<State>& state,
                                  std::optional<absl::Status> terminal_error) {
  OnDone callback;
  bool graceful_close = true;
  obs::Span span;
  absl::Status span_status;
  {
    thread::MutexLock lock(&state->mu);
    if (state->finished) {
      return;
    }
    state->finished = true;
    state->recv_closed.store(true, std::memory_order_release);
    std::deque<std::string> buffered;
    bool use_compact = true;
    {
      thread::MutexLock in_lock(&state->incoming_mu);
      state->incoming_finished = true;
      use_compact = state->peer_compact_envelopes;
      if (terminal_error.has_value() && state->status.ok()) {
        buffered.swap(state->incoming);
      } else {
        state->incoming.clear();
      }
      state->incoming_bytes = 0;
    }
    if (terminal_error.has_value() && state->status.ok()) {
      std::optional<absl::Status> buffered_abort;
      CompactWireDecoder peek_decoder;
      for (const std::string& raw : buffered) {
        absl::StatusOr<data::WireMessage> msg =
            use_compact ? peek_decoder.Decode(raw)
                        : data::WireMessage::FromMsgpack(raw);
        if (!msg.ok() || !data::IsHalfCloseMessage(*msg)) {
          continue;
        }
        absl::StatusOr<data::ByteMap> headers =
            NormalizeWireHeaders(std::move(msg->headers));
        if (!headers.ok()) {
          continue;
        }
        const auto abort_it = headers->find(kAbortStatusHeader);
        if (abort_it != headers->end()) {
          absl::StatusOr<absl::Status> decoded =
              data::UnpackStatus(abort_it->second);
          absl::Status remote = decoded.ok() ? *decoded : decoded.status();
          if (remote.ok()) {
            remote = absl::AbortedError(std::string(remote.message()));
          }
          buffered_abort = std::move(remote);
          break;
        }
      }
      if (buffered_abort.has_value()) {
        state->remote_aborted = true;
        state->trailers.reset();
        state->status = std::move(*buffered_abort);
      } else {
        state->status = *terminal_error;
      }
    }
    graceful_close =
        !terminal_error.has_value() &&
        (state->status.ok() || state->local_end_sent == TcpEnd::kAbort);
    if (!state->done_called && state->on_done) {
      state->done_called = true;
      callback = state->on_done;
    }
    span = std::move(state->span);
    span_status = state->status;
  }
  if (span.IsRecording()) {
    span.SetStatus(span_status);
    span.End();
  }
  (void)a11::ResolveTask(
      &state->startup_promise,
      terminal_error.value_or(span_status.ok() ? absl::OkStatus()
                                               : span_status));
  (void)a11::ResolveTask(&state->drain_promise,
                         span_status.ok() ? absl::OkStatus() : span_status);
  Notify(state);
  (void)state->io_loop->Post(
      [state, graceful_close]() { state->CloseSocketOnLoop(graceful_close); });
  if (callback) {
    const absl::Status callback_status = callback().Await().status();
    if (!callback_status.ok()) {
      thread::MutexLock lock(&state->mu);
      if (state->status.ok()) {
        state->status = callback_status;
      }
    }
  }
}

// --- TcpWireStream public methods ---

absl::StatusOr<std::shared_ptr<TcpWireStream>> TcpWireStream::CreateClient(
    std::string_view host, std::uint16_t port, WireStreamOptions options,
    TcpWireOptions tcp_options) {
  if (host.empty()) {
    return absl::InvalidArgumentError("TCP host must not be empty");
  }
  if (port == 0) {
    return absl::InvalidArgumentError("TCP client port must be non-zero");
  }
  ABSL_RETURN_IF_ERROR(options.Validate());
  ABSL_RETURN_IF_ERROR(tcp_options.Validate());
  ABSL_ASSIGN_OR_RETURN(std::shared_ptr<TcpIoLoop> loop,
                        ClientLoopPool::Instance().Acquire());
  auto state = std::make_shared<State>(std::move(loop), NewStreamId("tcp-"),
                                       TcpRole::kClient, std::string(host),
                                       port, options, tcp_options);
  return std::shared_ptr<TcpWireStream>(new TcpWireStream(std::move(state)));
}

TcpWireStream::~TcpWireStream() {
  bool need_close = false;
  {
    thread::MutexLock lock(&state_->mu);
    if (!state_->finished) {
      state_->finished = true;
      state_->recv_closed.store(true, std::memory_order_release);
      if (state_->status.ok()) {
        state_->status = absl::CancelledError(
            "TcpWireStream released without an explicit close");
      }
      state_->on_message = {};
      state_->on_done = {};
      {
        thread::MutexLock in_lock(&state_->incoming_mu);
        state_->incoming_finished = true;
        state_->incoming.clear();
        state_->incoming_bytes = 0;
      }
      need_close = true;
    }
  }
  if (need_close) {
    State::Notify(state_);
    (void)state_->io_loop->Post(
        [state = state_]() { state->CloseSocketOnLoop(/*graceful=*/false); });
  }
}

absl::Status TcpWireStream::Send(data::WireMessage message) {
  ABSL_RETURN_IF_ERROR(message.Validate());
  return SendValidated(std::move(message));
}

absl::Status TcpWireStream::SendValidated(data::WireMessage message) {
  bool claimed = false;
  TcpEnd end = TcpEnd::kNone;
  if (data::IsHalfCloseMessage(message)) {
    ABSL_ASSIGN_OR_RETURN(data::ByteMap headers,
                          NormalizeWireHeaders(std::move(message.headers)));
    message.headers = std::move(headers);
    end = message.headers.find(kAbortStatusHeader) != message.headers.end()
              ? TcpEnd::kAbort
              : TcpEnd::kHalfClose;
  }
  bool queued = false;
  bool wake_sender = false;
  bool expired = false;
  {
    thread::MutexLock lock(&state_->mu);
    if (state_->remote_aborted) {
      return absl::FailedPreconditionError("The peer aborted the stream");
    }
    if (state_->local_end != TcpEnd::kNone || state_->finished) {
      return absl::FailedPreconditionError(
          "This endpoint has already terminated");
    }
    if (state_->deadline != absl::InfiniteFuture() &&
        state_->deadline <= absl::Now()) {
      expired = true;
    } else {
      state_->local_end = end;
      if (end == TcpEnd::kAbort) {
        state_->status =
            absl::AbortedError("The stream was aborted by this endpoint");
      }
      if (state_->span.IsRecording()) {
        state_->span.AddEvent(
            "a11.wire.send",
            {{"a11.wire.action_messages", absl::StrCat(message.actions.size())},
             {"a11.wire.node_fragments",
              absl::StrCat(message.node_fragments.size())},
             {"a11.wire.bytes", absl::StrCat(message.ApproxBytes())}});
      }
      if (end == TcpEnd::kNone && state_->send_batch_depth == 0 &&
          state_->outgoing.empty() && !state_->sending &&
          !state_->write_in_flight && state_->started && state_->open &&
          state_->tcp_queued_bytes.load(std::memory_order_acquire) <
              state_->tcp_options.write_high_water_bytes) {
        state_->sending = true;
        state_->write_in_flight = true;
        claimed = true;
      } else {
        state_->outgoing.push_back(
            State::Outbound{.message = std::move(message), .end = end});
        queued = true;
        wake_sender = !state_->sending && !state_->write_in_flight &&
                      (state_->send_batch_depth == 0 || end != TcpEnd::kNone);
      }
    }
  }
  if (claimed) {
    // NOLINTNEXTLINE(bugprone-use-after-move)
    State::DeliverClaimed(state_, std::move(message));
    return absl::OkStatus();
  }
  if (queued) {
    if (wake_sender) {
      state_->outbound_cv.SignalAll();
    }
    return absl::OkStatus();
  }
  if (expired) {
    State::ForceAbort(
        state_, absl::DeadlineExceededError("WireStream deadline exceeded"),
        /*can_communicate=*/false);
    return absl::FailedPreconditionError("WireStream deadline exceeded");
  }
  return absl::OkStatus();
}

a11::Task TcpWireStream::Start(OnMessage on_message, OnDone on_done) {
  return StartEndpoint(/*accept=*/false, std::move(on_message),
                       std::move(on_done));
}

a11::Task TcpWireStream::Accept(OnMessage on_message, OnDone on_done) {
  return StartEndpoint(/*accept=*/true, std::move(on_message),
                       std::move(on_done));
}

a11::Task TcpWireStream::StartEndpoint(bool accept, OnMessage on_message,
                                       OnDone on_done) {
  if (!on_message || !on_done) {
    return a11::FailedTask(
        absl::InvalidArgumentError("on_message and on_done must be callable"));
  }
  bool expired = false;
  {
    thread::MutexLock lock(&state_->mu);
    if (state_->started) {
      return a11::FailedTask(
          absl::FailedPreconditionError("WireStream is already started"));
    }
    if ((accept && state_->role == TcpRole::kClient) ||
        (!accept && state_->role == TcpRole::kServer)) {
      return a11::FailedTask(absl::UnimplementedError(
          accept ? "This TcpWireStream cannot accept"
                 : "This TcpWireStream cannot start as a client"));
    }
    state_->started = true;
    state_->on_message = internal::GuardOnMessage(std::move(on_message));
    state_->on_done = internal::GuardOnDone(std::move(on_done));
    state_->last_activity = absl::Now();
    state_->span = obs::Tracer::StartRootSpan(
        "a11.tcp_wire_stream", obs::SpanKind::kInternal, state_->id);
    if (state_->span.IsRecording()) {
      state_->span.SetAttribute("a11.stream.id", state_->id);
      state_->span.SetAttribute(
          "a11.stream.role",
          state_->role == TcpRole::kClient ? "client" : "server");
    }
    expired =
        state_->deadline <= absl::Now() || state_->local_end == TcpEnd::kAbort;
  }

  a11::Schedule([state = state_]() { State::Sender(state); });
  a11::Schedule([state = state_]() { State::Receiver(state); });
  a11::Schedule([state = state_]() { State::WatchTiming(state); });

  if (expired) {
    State::ForceAbort(
        state_, absl::DeadlineExceededError("WireStream deadline exceeded"),
        /*can_communicate=*/false);
    State::Finish(state_);
    return state_->startup_future;
  }

  const absl::Status posted = state_->io_loop->Post([state = state_, accept]() {
    if (accept) {
      state->BeginAcceptedOnLoop();
    } else {
      state->BeginClientConnectOnLoop();
    }
  });
  if (!posted.ok()) {
    State::Finish(state_, posted);
    return a11::FailedTask(posted);
  }
  return state_->startup_future;
}

absl::Status TcpWireStream::HalfClose(data::ByteMap trailers) {
  {
    thread::MutexLock lock(&state_->mu);
    if (state_->local_end != TcpEnd::kNone || state_->finished) {
      return absl::OkStatus();
    }
  }
  ABSL_ASSIGN_OR_RETURN(data::ByteMap normalized,
                        NormalizeWireHeaders(std::move(trailers)));
  return Send(data::MakeHalfCloseMessage(std::move(normalized)));
}

a11::Task TcpWireStream::DrainOutgoingMessages() {
  thread::MutexLock lock(&state_->mu);
  if (state_->local_end != TcpEnd::kHalfClose) {
    return a11::FailedTask(absl::FailedPreconditionError(
        "DrainOutgoingMessages requires HalfClose first"));
  }
  if (state_->local_end_sent == TcpEnd::kHalfClose) {
    return a11::ReadyTask();
  }
  return state_->drain_future;
}

a11::Task TcpWireStream::FlushOutgoingMessages() {
  return a11::SubmitTask([state = state_]() -> absl::Status {
    thread::MutexLock lock(&state->mu);
    if (!state->started) {
      return absl::FailedPreconditionError("WireStream has not started");
    }
    state->flush_waiters.fetch_add(1, std::memory_order_acq_rel);
    const thread::WaitResult waited =
        state->flush_cv.WaitUntil(&state->mu, [&]() {
          state->mu.AssertHeld();
          return state->finished ||
                 (!state->sending && !state->write_in_flight &&
                  state->outgoing.empty() &&
                  state->tcp_queued_bytes.load(std::memory_order_acquire) == 0);
        });
    state->flush_waiters.fetch_sub(1, std::memory_order_acq_rel);
    if (waited == thread::WaitResult::kCancelled) {
      return absl::CancelledError("WireStream flush waiter cancelled");
    }
    return state->finished ? state->status : absl::OkStatus();
  });
}

absl::Status TcpWireStream::AbortLocal(absl::Status status) {
  if (status.ok()) {
    return absl::InvalidArgumentError("AbortLocal status must be non-OK");
  }
  a11::Schedule([state = state_, status = std::move(status)]() mutable {
    State::ForceAbort(state, std::move(status), /*can_communicate=*/false);
  });
  return absl::OkStatus();
}

absl::Status TcpWireStream::Abort(absl::Status status) {
  if (status.ok()) {
    return absl::InvalidArgumentError("Abort status must be non-OK");
  }
  bool upgrade = false;
  {
    thread::MutexLock lock(&state_->mu);
    if (state_->finished || state_->local_end == TcpEnd::kAbort) {
      return absl::OkStatus();
    }
    upgrade = state_->local_end == TcpEnd::kHalfClose;
  }
  if (upgrade) {
    std::shared_ptr<State> state = state_;
    a11::Schedule([state = std::move(state), status = std::move(status)]() {
      State::ForceAbort(state, status, /*can_communicate=*/false);
    });
    return absl::OkStatus();
  }
  ABSL_ASSIGN_OR_RETURN(std::string packed, data::PackStatus(status));
  data::WireMessage message;
  message.headers.emplace(std::string(kAbortStatusHeader), std::move(packed));
  return Send(std::move(message));
}

absl::Status TcpWireStream::SetDeadline(absl::Time deadline) {
  bool expired = false;
  {
    thread::MutexLock lock(&state_->mu);
    state_->deadline = deadline;
    expired = deadline <= absl::Now() && !state_->finished;
  }
  state_->timing_cv.SignalAll();
  if (expired) {
    State::ForceAbort(
        state_, absl::DeadlineExceededError("WireStream deadline exceeded"),
        /*can_communicate=*/true);
  }
  return absl::OkStatus();
}

absl::Time TcpWireStream::deadline() const {
  thread::MutexLock lock(&state_->mu);
  return state_->deadline;
}

absl::Status TcpWireStream::GetStatus() const {
  bool expired = false;
  {
    thread::MutexLock lock(&state_->mu);
    expired = state_->deadline <= absl::Now() && !state_->finished;
  }
  if (expired) {
    State::ForceAbort(
        state_, absl::DeadlineExceededError("WireStream deadline exceeded"),
        /*can_communicate=*/true);
  }
  thread::MutexLock lock(&state_->mu);
  return state_->status;
}

std::optional<data::ByteMap> TcpWireStream::GetTrailers() const {
  thread::MutexLock lock(&state_->mu);
  return state_->trailers;
}

std::string TcpWireStream::GetId() const {
  return state_->id;
}

void* absl_nullable TcpWireStream::GetImpl() const {
  return nullptr;
}

bool TcpWireStream::compact_envelopes() const {
  return state_->tcp_options.compact_envelopes;
}

void TcpWireStream::BeginSendBatch() {
  state_->BeginSendBatch();
}

void TcpWireStream::EndSendBatch() {
  state_->EndSendBatch();
}

// --- TcpWireServer ---

struct TcpWireServer::State final : public TcpWireServer,
                                    public a11::Factory<TcpWireServer::State> {
  friend class a11::Factory<TcpWireServer::State>;

  struct ListenerBox {
    uv_tcp_t handle{};
    std::weak_ptr<State> server;
  };

  ~State() { (void)Stop(); }

  std::shared_ptr<State> SharedSelf() {
    return std::static_pointer_cast<State>(shared_from_this());
  }

  static void OnListenerClosed(uv_handle_t* absl_nonnull handle) {
    auto* box = static_cast<ListenerBox*>(handle->data);
    delete box;
  }

  absl::StatusOr<std::shared_ptr<TcpIoLoop>> GetOrCreateLoop(size_t index) {
    thread::MutexLock lock(&mu);
    if (!running || index >= loops.size()) {
      return absl::FailedPreconditionError("TCP server is not running");
    }
    if (loops[index] == nullptr) {
      ABSL_ASSIGN_OR_RETURN(loops[index], TcpIoLoop::Create());
      active_loops.fetch_add(1, std::memory_order_relaxed);
    }
    return loops[index];
  }

  void AttachAcceptedBoxOnLoop(
      std::shared_ptr<TcpIoLoop> worker_loop,
      TcpWireStream::State::TcpHandleBox* absl_nonnull box) {
    auto stream_state = std::make_shared<TcpWireStream::State>(
        std::move(worker_loop), NewStreamId("tcp-"), TcpRole::kServer,
        /*value_host=*/"", /*value_port=*/0, options.stream_options,
        options.tcp_options);
    box->state = stream_state;
    stream_state->tcp_box = box;
    {
      thread::MutexLock lock(&mu);
      if (!running) {
        stream_state->CloseSocketOnLoop(/*graceful=*/false);
        return;
      }
      std::erase_if(active_streams,
                    [](const std::weak_ptr<TcpWireStream::State>& entry) {
                      return entry.expired();
                    });
      active_streams.push_back(stream_state);
    }
    auto stream =
        std::shared_ptr<TcpWireStream>(new TcpWireStream(stream_state));
    a11::Schedule([callback = on_stream, stream = std::move(stream)]() mutable {
      (void)callback(std::move(stream)).Await();
    });
  }

  static void OnIncomingConnection(uv_stream_t* absl_nonnull server_stream,
                                   int status) {
    if (status != 0) {
      LOG(WARNING) << "TCP accept status error: " << uv_strerror(status);
      return;
    }
    auto* lbox = static_cast<ListenerBox*>(server_stream->data);
    if (lbox == nullptr) {
      return;
    }
    std::shared_ptr<State> server = lbox->server.lock();
    if (server == nullptr) {
      return;
    }
    std::shared_ptr<TcpIoLoop> loop0;
    {
      thread::MutexLock lock(&server->mu);
      if (!server->running || server->loops.empty() ||
          server->loops[0] == nullptr) {
        return;
      }
      loop0 = server->loops[0];
    }

    const size_t target_index =
        server->next_loop.fetch_add(1, std::memory_order_relaxed) %
        server->max_io_loops;
    if (target_index == 0) {
      auto* box = new TcpWireStream::State::TcpHandleBox{};
      box->handle.data = box;
      const int init_rc = uv_tcp_init(loop0->raw_loop(), &box->handle);
      if (init_rc != 0) {
        delete box;
        return;
      }
      const int accept_rc = uv_accept(
          server_stream, reinterpret_cast<uv_stream_t*>(&box->handle));
      if (accept_rc != 0) {
        uv_close(reinterpret_cast<uv_handle_t*>(&box->handle),
                 &TcpWireStream::State::OnTcpClosed);
        return;
      }
      server->AttachAcceptedBoxOnLoop(std::move(loop0), box);
      return;
    }

#if !defined(_WIN32)
    auto* temp = new uv_tcp_t{};
    if (uv_tcp_init(loop0->raw_loop(), temp) != 0) {
      delete temp;
      return;
    }
    const int accept_rc =
        uv_accept(server_stream, reinterpret_cast<uv_stream_t*>(temp));
    if (accept_rc != 0) {
      uv_close(reinterpret_cast<uv_handle_t*>(temp), &DeleteTempTcp);
      return;
    }
    uv_os_fd_t raw_fd = -1;
    const int fd_rc = uv_fileno(reinterpret_cast<uv_handle_t*>(temp), &raw_fd);
    const int dup_fd = fd_rc == 0 ? fcntl(raw_fd, F_DUPFD_CLOEXEC, 0) : -1;
    uv_close(reinterpret_cast<uv_handle_t*>(temp), &DeleteTempTcp);
    if (dup_fd < 0) {
      return;
    }
    absl::StatusOr<std::shared_ptr<TcpIoLoop>> worker_loop =
        server->GetOrCreateLoop(target_index);
    if (!worker_loop.ok()) {
      (void)::close(dup_fd);
      return;
    }
    const absl::Status posted =
        (*worker_loop)->Post([server, worker = *worker_loop, dup_fd]() mutable {
          auto* box = new TcpWireStream::State::TcpHandleBox{};
          box->handle.data = box;
          if (uv_tcp_init(worker->raw_loop(), &box->handle) != 0) {
            delete box;
            (void)::close(dup_fd);
            return;
          }
          if (uv_tcp_open(&box->handle, dup_fd) != 0) {
            (void)::close(dup_fd);
            uv_close(reinterpret_cast<uv_handle_t*>(&box->handle),
                     &TcpWireStream::State::OnTcpClosed);
            return;
          }
          server->AttachAcceptedBoxOnLoop(std::move(worker), box);
        });
    if (!posted.ok()) {
      (void)::close(dup_fd);
    }
#endif
  }

  mutable thread::Mutex mu;
  const OnTcpStream on_stream;
  const TcpServerOptions options;
  const size_t max_io_loops;
  std::vector<std::shared_ptr<TcpIoLoop>> loops ABSL_GUARDED_BY(mu);
  std::vector<std::weak_ptr<TcpWireStream::State>> active_streams
      ABSL_GUARDED_BY(mu);
  std::atomic<size_t> active_loops{0};
  std::atomic<size_t> next_loop{0};
  std::uint16_t bound_port ABSL_GUARDED_BY(mu) = 0;
  bool running ABSL_GUARDED_BY(mu) = false;
  ListenerBox* absl_nullable listener_box = nullptr;  // Loop 0 only.

 private:
  static size_t EffectiveIoThreads(size_t requested) {
#if defined(_WIN32)
    (void)requested;
    return 1;
#else
    return requested == 0 ? ResolveAutoIoThreads() : requested;
#endif
  }

  State(OnTcpStream stream_callback, TcpServerOptions value_options)
      : on_stream(std::move(stream_callback)),
        options(std::move(value_options)),
        max_io_loops(EffectiveIoThreads(options.io_threads)),
        loops(max_io_loops) {}

  absl::Status Initialize() {
    ABSL_ASSIGN_OR_RETURN(std::shared_ptr<TcpIoLoop> loop0,
                          TcpIoLoop::Create());
    {
      thread::MutexLock lock(&mu);
      loops[0] = loop0;
      active_loops.store(1, std::memory_order_relaxed);
    }
    std::shared_ptr<State> self = SharedSelf();
    const absl::Status bound = loop0->RunSync([self, loop0]() -> absl::Status {
      auto* lbox = new ListenerBox{.handle = {}, .server = self};
      lbox->handle.data = lbox;
      const int init_rc = uv_tcp_init(loop0->raw_loop(), &lbox->handle);
      if (init_rc != 0) {
        delete lbox;
        return UvStatus(init_rc, "uv_tcp_init listener");
      }

      sockaddr_storage addr{};
      sockaddr_in addr4{};
      sockaddr_in6 addr6{};
      if (uv_ip4_addr(self->options.bind_address.c_str(),
                      static_cast<int>(self->options.port), &addr4) == 0) {
        std::memcpy(&addr, &addr4, sizeof(addr4));
      } else if (uv_ip6_addr(self->options.bind_address.c_str(),
                             static_cast<int>(self->options.port),
                             &addr6) == 0) {
        std::memcpy(&addr, &addr6, sizeof(addr6));
      } else {
        uv_close(reinterpret_cast<uv_handle_t*>(&lbox->handle),
                 &OnListenerClosed);
        return absl::InvalidArgumentError(absl::StrCat(
            "Invalid TCP bind address: ", self->options.bind_address));
      }

      const int bind_rc = uv_tcp_bind(
          &lbox->handle, reinterpret_cast<const struct sockaddr*>(&addr), 0);
      if (bind_rc != 0) {
        uv_close(reinterpret_cast<uv_handle_t*>(&lbox->handle),
                 &OnListenerClosed);
        return UvStatus(bind_rc, "uv_tcp_bind");
      }
      const int listen_rc =
          uv_listen(reinterpret_cast<uv_stream_t*>(&lbox->handle),
                    self->options.listen_backlog, &OnIncomingConnection);
      if (listen_rc != 0) {
        uv_close(reinterpret_cast<uv_handle_t*>(&lbox->handle),
                 &OnListenerClosed);
        return UvStatus(listen_rc, "uv_listen");
      }

      sockaddr_storage actual{};
      int actual_len = static_cast<int>(sizeof(actual));
      const int name_rc = uv_tcp_getsockname(
          &lbox->handle, reinterpret_cast<struct sockaddr*>(&actual),
          &actual_len);
      if (name_rc != 0) {
        uv_close(reinterpret_cast<uv_handle_t*>(&lbox->handle),
                 &OnListenerClosed);
        return UvStatus(name_rc, "uv_tcp_getsockname");
      }
      std::uint16_t resolved_port = 0;
      if (actual.ss_family == AF_INET) {
        resolved_port =
            ntohs(reinterpret_cast<const sockaddr_in*>(&actual)->sin_port);
      } else if (actual.ss_family == AF_INET6) {
        resolved_port =
            ntohs(reinterpret_cast<const sockaddr_in6*>(&actual)->sin6_port);
      } else {
        uv_close(reinterpret_cast<uv_handle_t*>(&lbox->handle),
                 &OnListenerClosed);
        return absl::InternalError("Unexpected listener socket family");
      }

      self->listener_box = lbox;
      thread::MutexLock lock(&self->mu);
      self->bound_port = resolved_port;
      self->running = true;
      return absl::OkStatus();
    });
    if (!bound.ok()) {
      (void)Stop();
    }
    return bound;
  }
};

TcpWireServer::State* absl_nonnull TcpWireServer::state() {
  return static_cast<State*>(this);
}

const TcpWireServer::State* absl_nonnull TcpWireServer::state() const {
  return static_cast<const State*>(this);
}

absl::StatusOr<std::shared_ptr<TcpWireServer>> TcpWireServer::Create(
    OnTcpStream on_stream, TcpServerOptions options) {
  if (!on_stream) {
    return absl::InvalidArgumentError("on_stream must be callable");
  }
  ABSL_RETURN_IF_ERROR(options.Validate());
  ABSL_ASSIGN_OR_RETURN(
      std::shared_ptr<State> server,
      State::CreateShared(std::move(on_stream), std::move(options)));
  return std::static_pointer_cast<TcpWireServer>(std::move(server));
}

absl::Status TcpWireServer::Stop() {
  std::vector<std::shared_ptr<TcpIoLoop>> loops_to_stop;
  std::vector<std::weak_ptr<TcpWireStream::State>> streams_to_close;
  {
    thread::MutexLock lock(&state()->mu);
    state()->running = false;
    loops_to_stop.swap(state()->loops);
    streams_to_close.swap(state()->active_streams);
    state()->active_loops.store(0, std::memory_order_relaxed);
  }
  if (loops_to_stop.empty()) {
    return absl::OkStatus();
  }
  // 1. Close listener on loop 0 synchronously so no new connections enter.
  if (loops_to_stop[0] != nullptr) {
    State* raw_state = state();
    (void)loops_to_stop[0]->RunSync([raw_state]() -> absl::Status {
      if (raw_state->listener_box != nullptr) {
        State::ListenerBox* lbox = raw_state->listener_box;
        raw_state->listener_box = nullptr;
        if (!uv_is_closing(reinterpret_cast<uv_handle_t*>(&lbox->handle))) {
          uv_close(reinterpret_cast<uv_handle_t*>(&lbox->handle),
                   &State::OnListenerClosed);
        }
      }
      return absl::OkStatus();
    });
  }
  // 2. Abort all active server streams and schedule immediate socket closure
  // before signalling the worker loops to exit.
  for (const std::weak_ptr<TcpWireStream::State>& weak_stream :
       streams_to_close) {
    if (std::shared_ptr<TcpWireStream::State> stream = weak_stream.lock();
        stream != nullptr) {
      TcpWireStream::State::ForceAbort(
          stream, absl::CancelledError("TCP server stopped"),
          /*can_communicate=*/false);
      (void)stream->io_loop->Post(
          [stream]() { stream->CloseSocketOnLoop(/*graceful=*/false); });
    }
  }
  // 3. Stop and join every started I/O loop thread.
  for (std::shared_ptr<TcpIoLoop>& loop : loops_to_stop) {
    if (loop != nullptr) {
      loop->StopAndJoin();
    }
  }
  return absl::OkStatus();
}

absl::StatusOr<std::uint16_t> TcpWireServer::port() const {
  thread::MutexLock lock(&state()->mu);
  if (!state()->running) {
    return absl::FailedPreconditionError("TCP server is stopped");
  }
  return state()->bound_port;
}

bool TcpWireServer::running() const {
  thread::MutexLock lock(&state()->mu);
  return state()->running;
}

size_t TcpWireServer::active_io_loops() const {
  return state()->active_loops.load(std::memory_order_relaxed);
}

void* absl_nullable TcpWireServer::GetImpl() const {
  return nullptr;
}

}  // namespace a11::net
