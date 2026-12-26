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

#include "a11/net/udp_wire_stream.h"

#include <algorithm>
#include <array>
#include <atomic>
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
#include <netdb.h>
#include <sys/socket.h>
#endif

#include <absl/base/no_destructor.h>
#include <absl/base/nullability.h>
#include <absl/base/thread_annotations.h>
#include <absl/container/flat_hash_map.h>
#include <absl/container/inlined_vector.h>
#include <absl/hash/hash.h>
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
#include "a11/net/byte_chunking.h"
#include "a11/net/internal/exception_guarded_callbacks.h"
#include "a11/net/wire_compact.h"
#include "a11/net/wire_stream.h"
#include "a11/obs/span.h"
#include "a11/obs/tracer.h"
#include "a11/uuid.h"
#include "thread/boost_primitives.h"

namespace a11::net {
namespace {

constexpr std::string_view kUdpMagic("A11U", 4);
constexpr std::uint8_t kUdpProtocolVersion = 1;
constexpr size_t kUdpHeaderBytes = 24;
constexpr size_t kFrameHeaderBytes = sizeof(std::uint32_t);
constexpr size_t kUdpReadBufferBytes = 65536;
constexpr int kUdpSocketBufferBytes = 4 * 1024 * 1024;
constexpr size_t kMaxAutoIoThreads = 8;
constexpr size_t kMaxBatchFrameBytes = 16 * 1024;
constexpr size_t kMaxOooWindowPackets = 1024;
constexpr size_t kMaxRetransmitsPerTick = 16;
constexpr size_t kByteCompleteMetadataSize = sizeof(std::uint64_t) + 1;
constexpr absl::Duration kAbortDrainTimeout = absl::Milliseconds(250);
constexpr absl::Duration kMaxRtoDuration = absl::Seconds(2);
constexpr absl::Duration kMaxSynRtoDuration = absl::Milliseconds(500);

constexpr std::uint8_t kFlagSyn = 1U << 0U;
constexpr std::uint8_t kFlagSynAck = 1U << 1U;
constexpr std::uint8_t kFlagData = 1U << 2U;
constexpr std::uint8_t kFlagAck = 1U << 3U;
constexpr std::uint8_t kFlagFin = 1U << 4U;
constexpr std::uint8_t kFlagRst = 1U << 5U;
constexpr std::uint8_t kFlagCompact = 1U << 6U;
constexpr std::uint8_t kFlagReliable = 1U << 7U;

enum class UdpRole { kClient, kServer };
enum class UdpEnd { kNone, kHalfClose, kAbort };

struct UdpPacketHeader {
  std::uint8_t version = kUdpProtocolVersion;
  std::uint8_t flags = 0;
  std::uint16_t window_or_mtu = 0;
  std::uint32_t conn_id = 0;
  std::uint32_t seq = 0;
  std::uint32_t ack_seq = 0;
  std::uint32_t sack_bits = 0;
};

struct PeerKey {
  std::uint16_t family = 0;
  std::uint16_t port = 0;
  std::array<std::uint8_t, 16> addr{};
  std::uint32_t conn_id = 0;

  bool operator==(const PeerKey& other) const = default;

  template <typename H>
  friend H AbslHashValue(H h, const PeerKey& key) {
    return H::combine(std::move(h), key.family, key.port, key.addr,
                      key.conn_id);
  }
};

struct UdpSendReq {
  uv_udp_send_t req{};
  std::string datagram;
};

constexpr bool SeqLess(std::uint32_t a, std::uint32_t b) {
  return static_cast<std::int32_t>(a - b) < 0;
}

absl::Status UvStatus(int code, std::string_view operation) {
  return absl::UnavailableError(
      absl::StrCat(operation, " failed: ", uv_strerror(code)));
}

size_t ResolveAutoIoThreads() {
  const unsigned int hw = std::thread::hardware_concurrency();
  const size_t half = static_cast<size_t>(hw / 2U);
  return std::clamp<size_t>(half, 1, kMaxAutoIoThreads);
}

std::uint32_t GenerateConnId() {
  std::uint32_t id = static_cast<std::uint32_t>(a11::RandomUint64());
  if (id == 0) {
    id = 1;
  }
  return id;
}

std::optional<PeerKey> MakePeerKey(const struct sockaddr* absl_nonnull addr,
                                   std::uint32_t conn_id) {
  PeerKey key;
  key.family = static_cast<std::uint16_t>(addr->sa_family);
  key.conn_id = conn_id;
  if (addr->sa_family == AF_INET) {
    const auto* v4 = reinterpret_cast<const sockaddr_in*>(addr);
    key.port = static_cast<std::uint16_t>(ntohs(v4->sin_port));
    std::memcpy(key.addr.data(), &v4->sin_addr, sizeof(v4->sin_addr));
    return key;
  }
  if (addr->sa_family == AF_INET6) {
    const auto* v6 = reinterpret_cast<const sockaddr_in6*>(addr);
    key.port = static_cast<std::uint16_t>(ntohs(v6->sin6_port));
    std::memcpy(key.addr.data(), &v6->sin6_addr, sizeof(v6->sin6_addr));
    return key;
  }
  return std::nullopt;
}

bool SockaddrMatches(const struct sockaddr* absl_nonnull a,
                     const struct sockaddr* absl_nonnull b) {
  if (a->sa_family != b->sa_family) {
    return false;
  }
  if (a->sa_family == AF_INET) {
    const auto* av4 = reinterpret_cast<const sockaddr_in*>(a);
    const auto* bv4 = reinterpret_cast<const sockaddr_in*>(b);
    return av4->sin_port == bv4->sin_port &&
           std::memcmp(&av4->sin_addr, &bv4->sin_addr, sizeof(av4->sin_addr)) ==
               0;
  }
  if (a->sa_family == AF_INET6) {
    const auto* av6 = reinterpret_cast<const sockaddr_in6*>(a);
    const auto* bv6 = reinterpret_cast<const sockaddr_in6*>(b);
    return av6->sin6_port == bv6->sin6_port &&
           std::memcmp(&av6->sin6_addr, &bv6->sin6_addr,
                       sizeof(av6->sin6_addr)) == 0;
  }
  return false;
}

void ConfigureUdpSocket(uv_udp_t* absl_nonnull handle) {
  int recv_size = kUdpSocketBufferBytes;
  (void)uv_recv_buffer_size(reinterpret_cast<uv_handle_t*>(handle), &recv_size);
  int send_size = kUdpSocketBufferBytes;
  (void)uv_send_buffer_size(reinterpret_cast<uv_handle_t*>(handle), &send_size);
}

std::string EncodeUdpDatagram(const UdpPacketHeader& header,
                              std::string_view payload) {
  std::string out(kUdpHeaderBytes + payload.size(), '\0');
  std::memcpy(out.data(), kUdpMagic.data(), kUdpMagic.size());
  out[4] = static_cast<char>(header.version);
  out[5] = static_cast<char>(header.flags);
  io::StoreBigEndian<std::uint16_t>(std::span<char>(out.data() + 6, 2),
                                    header.window_or_mtu);
  io::StoreBigEndian<std::uint32_t>(std::span<char>(out.data() + 8, 4),
                                    header.conn_id);
  io::StoreBigEndian<std::uint32_t>(std::span<char>(out.data() + 12, 4),
                                    header.seq);
  io::StoreBigEndian<std::uint32_t>(std::span<char>(out.data() + 16, 4),
                                    header.ack_seq);
  io::StoreBigEndian<std::uint32_t>(std::span<char>(out.data() + 20, 4),
                                    header.sack_bits);
  if (!payload.empty()) {
    std::memcpy(out.data() + kUdpHeaderBytes, payload.data(), payload.size());
  }
  return out;
}

bool ParseUdpHeader(std::string_view datagram,
                    UdpPacketHeader* absl_nonnull out,
                    std::string_view* absl_nonnull payload) {
  if (datagram.size() < kUdpHeaderBytes) {
    return false;
  }
  if (datagram.substr(0, kUdpMagic.size()) != kUdpMagic) {
    return false;
  }
  const auto version = static_cast<std::uint8_t>(datagram[4]);
  if (version != kUdpProtocolVersion) {
    return false;
  }
  out->version = version;
  out->flags = static_cast<std::uint8_t>(datagram[5]);
  out->window_or_mtu = io::LoadBigEndian<std::uint16_t>(datagram.substr(6, 2));
  out->conn_id = io::LoadBigEndian<std::uint32_t>(datagram.substr(8, 4));
  out->seq = io::LoadBigEndian<std::uint32_t>(datagram.substr(12, 4));
  out->ack_seq = io::LoadBigEndian<std::uint32_t>(datagram.substr(16, 4));
  out->sack_bits = io::LoadBigEndian<std::uint32_t>(datagram.substr(20, 4));
  *payload = datagram.substr(kUdpHeaderBytes);
  return true;
}

void SendRawDatagramOnLoop(uv_udp_t* absl_nonnull handle,
                           const struct sockaddr* absl_nonnull peer_addr,
                           std::string datagram) {
  if (datagram.empty() ||
      uv_is_closing(reinterpret_cast<uv_handle_t*>(handle))) {
    return;
  }
  uv_buf_t buf =
      uv_buf_init(datagram.data(), static_cast<unsigned int>(datagram.size()));
  const int try_rc = uv_udp_try_send(handle, &buf, 1, peer_addr);
  if (try_rc >= 0) {
    return;
  }
  if (try_rc != UV_EAGAIN && try_rc != UV_ENOSYS) {
    return;
  }
  auto* sreq = new UdpSendReq{.req = {}, .datagram = std::move(datagram)};
  sreq->req.data = sreq;
  uv_buf_t async_buf = uv_buf_init(
      sreq->datagram.data(), static_cast<unsigned int>(sreq->datagram.size()));
  const int rc =
      uv_udp_send(&sreq->req, handle, &async_buf, 1, peer_addr,
                  [](uv_udp_send_t* absl_nonnull raw_req, int /*status*/) {
                    delete static_cast<UdpSendReq*>(raw_req->data);
                  });
  if (rc != 0) {
    delete sreq;
  }
}

// One dedicated libuv event loop and thread for UDP I/O.
class UdpIoLoop {
 public:
  static absl::StatusOr<std::shared_ptr<UdpIoLoop>> Create() {
    auto loop = std::shared_ptr<UdpIoLoop>(new UdpIoLoop());
    const int init_rc = uv_loop_init(&loop->loop_);
    if (init_rc != 0) {
      return UvStatus(init_rc, "uv_loop_init");
    }
    loop->async_.data = loop.get();
    const int async_rc =
        uv_async_init(&loop->loop_, &loop->async_, &UdpIoLoop::OnAsync);
    if (async_rc != 0) {
      (void)uv_loop_close(&loop->loop_);
      return UvStatus(async_rc, "uv_async_init");
    }
    {
      thread::MutexLock lock(&loop->mu_);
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

  ~UdpIoLoop() { StopAndJoin(); }

  UdpIoLoop(const UdpIoLoop&) = delete;
  UdpIoLoop& operator=(const UdpIoLoop&) = delete;

  absl::Status Post(std::function<void()> work) {
    if (!work) {
      return absl::InvalidArgumentError("UDP loop work must be callable");
    }
    {
      thread::MutexLock lock(&mu_);
      if (!running_ || stop_requested_) {
        return absl::FailedPreconditionError("UDP I/O loop is stopped");
      }
      queue_.push_back(std::move(work));
    }
    const int rc = uv_async_send(&async_);
    if (rc != 0) {
      return UvStatus(rc, "uv_async_send");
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
      thread::MutexLock lock(&mu_);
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
  UdpIoLoop() = default;

  void RunLoop() {
    {
      thread::MutexLock lock(&mu_);
      thread_id_ = std::this_thread::get_id();
      started_ = true;
      cv_.SignalAll();
    }
    (void)uv_run(&loop_, UV_RUN_DEFAULT);
    {
      thread::MutexLock lock(&mu_);
      running_ = false;
      queue_.clear();
    }
    (void)uv_loop_close(&loop_);
  }

  static void OnAsync(uv_async_t* absl_nonnull handle) {
    auto* self = static_cast<UdpIoLoop*>(handle->data);
    if (self != nullptr) {
      self->DrainQueue();
    }
  }

  void DrainQueue() {
    for (;;) {
      std::deque<std::function<void()>> batch;
      bool should_close_async = false;
      {
        thread::MutexLock lock(&mu_);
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
  std::deque<std::function<void()>> queue_ ABSL_GUARDED_BY(mu_);
  std::optional<std::thread::id> thread_id_ ABSL_GUARDED_BY(mu_);
  bool started_ ABSL_GUARDED_BY(mu_) = false;
  bool running_ ABSL_GUARDED_BY(mu_) = false;
  bool stop_requested_ ABSL_GUARDED_BY(mu_) = false;
  bool async_closing_ = false;  // Loop-thread only.
};

// Lazy round-robin process-wide I/O loop pool for client UdpWireStreams.
class ClientUdpLoopPool {
 public:
  static ClientUdpLoopPool& Instance() {
    static absl::NoDestructor<ClientUdpLoopPool> pool;
    return *pool;
  }

  absl::StatusOr<std::shared_ptr<UdpIoLoop>> Acquire() {
    const size_t slot =
        next_.fetch_add(1, std::memory_order_relaxed) % max_loops_;
    thread::MutexLock lock(&mu_);
    if (loops_[slot] == nullptr) {
      ABSL_ASSIGN_OR_RETURN(loops_[slot], UdpIoLoop::Create());
    }
    return loops_[slot];
  }

 private:
  friend class absl::NoDestructor<ClientUdpLoopPool>;

  ClientUdpLoopPool()
      : max_loops_(ResolveAutoIoThreads()), loops_(max_loops_) {}

  const size_t max_loops_;
  std::atomic<size_t> next_{0};
  mutable thread::Mutex mu_;
  std::vector<std::shared_ptr<UdpIoLoop>> loops_ ABSL_GUARDED_BY(mu_);
};

}  // namespace

struct UdpWireStream::State : public std::enable_shared_from_this<State> {
  struct Outbound {
    data::WireMessage message;
    UdpEnd end = UdpEnd::kNone;
  };

  struct PendingPacket {
    std::uint8_t flags = 0;
    std::string payload;
  };

  struct InFlightPacket {
    std::uint32_t seq = 0;
    std::uint8_t flags = 0;
    std::string payload;
    absl::Time first_sent = absl::InfinitePast();
    absl::Time last_sent = absl::InfinitePast();
    std::uint32_t dup_sack_count = 0;
    std::uint32_t retransmit_count = 0;
    bool sacked = false;
  };

  struct OooEntry {
    std::string payload;
    bool is_fin = false;
  };

  struct UdpHandleBox {
    uv_udp_t handle{};
    std::shared_ptr<State> state;
  };

  struct TimerBox {
    uv_timer_t handle{};
    std::shared_ptr<State> state;
  };

  struct AddrInfoReq {
    uv_getaddrinfo_t req{};
    std::shared_ptr<State> state;
  };

  State(std::shared_ptr<UdpIoLoop> value_loop, std::string value_id,
        UdpRole value_role, std::string value_host, std::uint16_t value_port,
        std::uint32_t value_conn_id, WireStreamOptions value_options,
        UdpWireOptions value_udp_options)
      : io_loop(std::move(value_loop)),
        id(std::move(value_id)),
        role(value_role),
        host(std::move(value_host)),
        port(value_port),
        conn_id(value_conn_id),
        options(value_options),
        udp_options(value_udp_options),
        rto(value_udp_options.retransmit_interval),
        syn_rto(value_udp_options.retransmit_interval),
        loop_effective_mtu(value_udp_options.mtu_payload_bytes),
        loop_effective_reliable(value_udp_options.reliable),
        loop_effective_compact(value_udp_options.reliable &&
                               value_udp_options.compact_envelopes),
        deadline(value_options.deadline),
        effective_reliable(value_udp_options.reliable),
        effective_compact(value_udp_options.reliable &&
                          value_udp_options.compact_envelopes),
        effective_mtu(value_udp_options.mtu_payload_bytes),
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

  // Loop-thread callbacks & helpers.
  static void OnUdpClosed(uv_handle_t* absl_nonnull handle);
  static void OnTimerClosed(uv_handle_t* absl_nonnull handle);
  static void OnAlloc(uv_handle_t* absl_nonnull handle, size_t suggested_size,
                      uv_buf_t* absl_nonnull buf);
  static void OnClientUdpRecv(uv_udp_t* absl_nonnull handle, ssize_t nread,
                              const uv_buf_t* absl_nonnull buf,
                              const struct sockaddr* absl_nullable addr,
                              unsigned flags);
  static void OnAddrInfo(uv_getaddrinfo_t* absl_nonnull raw_req, int status,
                         struct addrinfo* absl_nullable res);
  static void OnTimer(uv_timer_t* absl_nonnull handle);

  void BeginClientConnectOnLoop();
  void ConnectToSockaddrOnLoop(const struct sockaddr* absl_nonnull addr);
  void BeginServerSessionOnLoop(const struct sockaddr* absl_nonnull addr,
                                bool negotiated_reliable,
                                bool negotiated_compact, size_t negotiated_mtu,
                                std::function<void(std::string)> send_fn,
                                std::function<void()> detach_fn);
  void BeginAcceptedOnLoop();
  void StartTimerOnLoop();
  void InitUnreliableReassemblerOnLoop();
  void SendDatagramOnLoop(std::string datagram);
  void SendSynOnLoop();
  void SendSynAckOnLoop();
  void SendAckOnLoop(bool is_probe);
  void SendRstOnLoop();
  void OnDatagramOnLoop(const UdpPacketHeader& header,
                        std::string_view payload);
  void HandleReliableDataOnLoop(const UdpPacketHeader& header,
                                std::string_view payload);
  void HandleUnreliableDataOnLoop(std::string_view payload);
  void ProcessAckOnLoop(std::uint32_t ack_seq, std::uint32_t sack_bits,
                        std::uint16_t recv_window);
  void EnqueueReliableBytesOnLoop(std::string bytes, UdpEnd end);
  void SendUnreliablePacketsOnLoop(absl::InlinedVector<std::string, 1> packets,
                                   UdpEnd end);
  void FlushTxWindowOnLoop();
  void ConsumeReliableBytesOnLoop(std::string_view data);
  void DrainOooPacketsOnLoop();
  void SendWindowUpdateOnLoop();
  void TickTimerOnLoop();
  [[nodiscard]] std::uint16_t CurrentRecvWindowOnLoop();
  [[nodiscard]] std::uint32_t ComputeSackBitsOnLoop() const;
  [[nodiscard]] bool CanAcceptIncomingOnLoop() const;
  void PushIncomingFramesOnLoop(std::vector<std::string> frames);
  void UpdateTxAccountingOnLoop(bool complete_post = false);
  void CloseOnLoop(bool send_rst, bool flush_ack);
  void ScheduleFinishOffLoop(absl::Status error);

  // Fiber & protocol helpers.
  static void Notify(const std::shared_ptr<State>& state);
  static void Sender(const std::shared_ptr<State>& state);
  static void Receiver(const std::shared_ptr<State>& state);
  static void WatchTiming(const std::shared_ptr<State>& state);
  static void MarkActivity(const std::shared_ptr<State>& state);
  static absl::StatusOr<std::string> EncodeReliableFrame(
      const std::shared_ptr<State>& state, const data::WireMessage& message,
      bool use_compact);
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

  const std::shared_ptr<UdpIoLoop> io_loop;
  const std::string id;
  const UdpRole role;
  const std::string host;
  const std::uint16_t port;
  const std::uint32_t conn_id;
  const WireStreamOptions options;
  const UdpWireOptions udp_options;

  // Owned exclusively by the single Sender fiber.
  CompactWireEncoder compact_encoder;
  std::uint64_t next_transient_id = 1;
  // Owned exclusively by the single Receiver fiber.
  CompactWireDecoder compact_decoder;

  // Loop-thread-only state (never touched outside io_loop thread).
  UdpHandleBox* absl_nullable udp_box = nullptr;
  TimerBox* absl_nullable timer_box = nullptr;
  sockaddr_storage peer_addr{};
  bool has_peer_addr = false;
  std::function<void(std::string)> server_send_fn;
  std::function<void()> detach_from_server;
  bool loop_closed = false;
  bool handshake_done = false;
  absl::Time handshake_started = absl::InfinitePast();
  absl::Time last_syn_sent = absl::InfinitePast();
  absl::Time last_peer_rx = absl::InfinitePast();
  absl::Time last_probe_sent = absl::InfinitePast();
  absl::Time abort_drain_deadline = absl::InfiniteFuture();
  absl::Duration srtt = absl::ZeroDuration();
  bool has_srtt = false;
  absl::Duration rto;
  absl::Duration syn_rto;
  size_t loop_effective_mtu = 1200;
  bool loop_effective_reliable = true;
  bool loop_effective_compact = true;
  std::uint32_t next_tx_seq = 1;
  std::uint32_t next_expected_seq = 1;
  std::uint16_t peer_recv_window = 256;
  std::uint16_t last_advertised_recv_window = 256;
  size_t packets_since_ack = 0;
  bool ack_pending = false;
  bool fin_queued = false;
  bool abort_queued = false;
  bool peer_fin_received = false;
  std::deque<PendingPacket> tx_pending;
  std::deque<InFlightPacket> in_flight;
  absl::flat_hash_map<std::uint32_t, OooEntry> ooo_packets;
  size_t ooo_bytes = 0;
  std::array<char, kFrameHeaderBytes> frame_len_buf{};
  size_t frame_len_read = 0;
  std::uint32_t expected_frame_len = 0;
  bool reading_payload = false;
  std::string partial_frame;
  io::ReadBuffer read_scratch;
  std::unique_ptr<ByteReassembler> byte_reassembler;

  // Shared state protected by `mu`.
  absl::Time deadline ABSL_GUARDED_BY(mu);
  absl::Time last_activity ABSL_GUARDED_BY(mu) = absl::Now();
  OnMessage on_message ABSL_GUARDED_BY(mu);
  OnDone on_done ABSL_GUARDED_BY(mu);
  bool effective_reliable ABSL_GUARDED_BY(mu);
  bool effective_compact ABSL_GUARDED_BY(mu);
  size_t effective_mtu ABSL_GUARDED_BY(mu);
  bool started ABSL_GUARDED_BY(mu) = false;
  bool open ABSL_GUARDED_BY(mu) = false;
  bool sending ABSL_GUARDED_BY(mu) = false;
  bool recv_window_zero ABSL_GUARDED_BY(mu) = false;
  bool finished ABSL_GUARDED_BY(mu) = false;
  bool done_called ABSL_GUARDED_BY(mu) = false;
  UdpEnd local_end ABSL_GUARDED_BY(mu) = UdpEnd::kNone;
  UdpEnd local_end_sent ABSL_GUARDED_BY(mu) = UdpEnd::kNone;
  bool remote_half_closed ABSL_GUARDED_BY(mu) = false;
  bool remote_aborted ABSL_GUARDED_BY(mu) = false;
  absl::Status status ABSL_GUARDED_BY(mu);
  std::optional<data::ByteMap> trailers ABSL_GUARDED_BY(mu);
  std::deque<Outbound> outgoing ABSL_GUARDED_BY(mu);
  std::deque<std::string> incoming ABSL_GUARDED_BY(mu);
  size_t incoming_bytes ABSL_GUARDED_BY(mu) = 0;
  size_t queued_tx_packets ABSL_GUARDED_BY(mu) = 0;
  size_t pending_loop_posts ABSL_GUARDED_BY(mu) = 0;
  const a11::SharedPromise<a11::Unit> startup_promise;
  const a11::Task startup_future;
  const a11::SharedPromise<a11::Unit> drain_promise;
  const a11::Task drain_future;
  obs::Span span ABSL_GUARDED_BY(mu);
};

// --- Options validation ---

absl::Status UdpWireOptions::Validate() const {
  if (mtu_payload_bytes < kMinUdpMtuPayloadBytes ||
      mtu_payload_bytes > kMaxUdpMtuPayloadBytes) {
    return absl::InvalidArgumentError(absl::StrCat(
        "UDP mtu_payload_bytes must be in [", kMinUdpMtuPayloadBytes, ", ",
        kMaxUdpMtuPayloadBytes, "]"));
  }
  if (send_window_packets == 0 ||
      send_window_packets >
          static_cast<size_t>(std::numeric_limits<std::uint16_t>::max())) {
    return absl::InvalidArgumentError(
        "UDP send_window_packets must be in [1, 65535]");
  }
  if (retransmit_interval <= absl::ZeroDuration() ||
      retransmit_interval == absl::InfiniteDuration()) {
    return absl::InvalidArgumentError(
        "UDP retransmit_interval must be positive and finite");
  }
  if (connect_timeout <= absl::ZeroDuration()) {
    return absl::InvalidArgumentError("UDP connect_timeout must be positive");
  }
  if (idle_timeout <= absl::ZeroDuration()) {
    return absl::InvalidArgumentError(
        "UDP idle_timeout must be positive or infinite");
  }
  return absl::OkStatus();
}

// --- UdpWireStream::State loop-thread methods ---

void UdpWireStream::State::OnUdpClosed(uv_handle_t* absl_nonnull handle) {
  auto* box = static_cast<UdpHandleBox*>(handle->data);
  delete box;
}

void UdpWireStream::State::OnTimerClosed(uv_handle_t* absl_nonnull handle) {
  auto* tbox = static_cast<TimerBox*>(handle->data);
  delete tbox;
}

void UdpWireStream::State::ScheduleFinishOffLoop(absl::Status error) {
  std::shared_ptr<State> self = shared_from_this();
  a11::Schedule([state = std::move(self), error = std::move(error)]() mutable {
    Finish(state, std::move(error));
  });
}

void UdpWireStream::State::SendDatagramOnLoop(std::string datagram) {
  if (loop_closed || datagram.empty()) {
    return;
  }
  if (role == UdpRole::kServer) {
    if (server_send_fn) {
      server_send_fn(std::move(datagram));
    }
    return;
  }
  if (udp_box != nullptr && has_peer_addr) {
    SendRawDatagramOnLoop(&udp_box->handle,
                          reinterpret_cast<const struct sockaddr*>(&peer_addr),
                          std::move(datagram));
  }
}

void UdpWireStream::State::StartTimerOnLoop() {
  if (loop_closed || timer_box != nullptr) {
    return;
  }
  auto* tbox = new TimerBox{.handle = {}, .state = shared_from_this()};
  tbox->handle.data = tbox;
  const int init_rc = uv_timer_init(io_loop->raw_loop(), &tbox->handle);
  if (init_rc != 0) {
    delete tbox;
    CloseOnLoop(/*send_rst=*/false, /*flush_ack=*/false);
    ScheduleFinishOffLoop(UvStatus(init_rc, "uv_timer_init"));
    return;
  }
  timer_box = tbox;
  const std::uint64_t half_rto_ms =
      static_cast<std::uint64_t>(std::clamp<std::int64_t>(
          absl::ToInt64Milliseconds(udp_options.retransmit_interval) / 2, 2,
          50));
  const int start_rc =
      uv_timer_start(&tbox->handle, &OnTimer, half_rto_ms, half_rto_ms);
  if (start_rc != 0) {
    CloseOnLoop(/*send_rst=*/false, /*flush_ack=*/false);
    ScheduleFinishOffLoop(UvStatus(start_rc, "uv_timer_start"));
  }
}

void UdpWireStream::State::InitUnreliableReassemblerOnLoop() {
  if (byte_reassembler != nullptr) {
    return;
  }
  size_t packet_size = loop_effective_mtu;
  if (options.max_single_message_size <=
      std::numeric_limits<size_t>::max() - kByteCompleteMetadataSize) {
    packet_size = std::min(packet_size, options.max_single_message_size +
                                            kByteCompleteMetadataSize);
  }
  packet_size = std::max(packet_size, kMinimumBytePacketSize);
  ByteChunkingOptions chunk_options;
  chunk_options.packet_size = packet_size;
  chunk_options.max_message_size = options.max_single_message_size;
  chunk_options.max_pending_messages = 64;
  chunk_options.max_pending_bytes = std::max<size_t>(
      options.max_buffered_incoming_bytes, options.max_single_message_size);
  byte_reassembler = std::make_unique<ByteReassembler>(chunk_options);
}

void UdpWireStream::State::SendSynOnLoop() {
  UdpPacketHeader header;
  header.flags = kFlagSyn;
  if (udp_options.reliable) {
    header.flags |= kFlagReliable;
    if (udp_options.compact_envelopes) {
      header.flags |= kFlagCompact;
    }
  }
  header.window_or_mtu =
      static_cast<std::uint16_t>(udp_options.mtu_payload_bytes);
  header.conn_id = conn_id;
  header.seq = 0;
  header.ack_seq = next_expected_seq;
  header.sack_bits = 0;
  last_syn_sent = absl::Now();
  SendDatagramOnLoop(EncodeUdpDatagram(header, {}));
}

void UdpWireStream::State::SendSynAckOnLoop() {
  UdpPacketHeader header;
  header.flags = kFlagSynAck;
  if (loop_effective_reliable) {
    header.flags |= kFlagReliable;
    if (loop_effective_compact) {
      header.flags |= kFlagCompact;
    }
  }
  header.window_or_mtu = static_cast<std::uint16_t>(loop_effective_mtu);
  header.conn_id = conn_id;
  header.seq = 0;
  header.ack_seq = next_expected_seq;
  header.sack_bits = 0;
  SendDatagramOnLoop(EncodeUdpDatagram(header, {}));
}

std::uint16_t UdpWireStream::State::CurrentRecvWindowOnLoop() {
  size_t buffered_msgs = 0;
  size_t buffered_bytes = 0;
  {
    thread::MutexLock lock(&mu);
    buffered_msgs = incoming.size();
    buffered_bytes = incoming_bytes;
  }
  const size_t total_bytes = buffered_bytes + ooo_bytes;
  if (buffered_msgs == 0 && ooo_packets.empty()) {
    const size_t by_bytes = options.max_buffered_incoming_bytes /
                            std::max<size_t>(1, loop_effective_mtu);
    const size_t window = std::clamp<size_t>(
        by_bytes, 1,
        static_cast<size_t>(std::numeric_limits<std::uint16_t>::max()));
    return static_cast<std::uint16_t>(window);
  }
  if (buffered_msgs >= options.max_buffered_incoming_messages ||
      total_bytes >= options.max_buffered_incoming_bytes) {
    {
      thread::MutexLock lock(&mu);
      recv_window_zero = true;
    }
    return 0;
  }
  const size_t avail_bytes = options.max_buffered_incoming_bytes - total_bytes;
  const size_t packets = avail_bytes / std::max<size_t>(1, loop_effective_mtu);
  if (packets == 0) {
    {
      thread::MutexLock lock(&mu);
      recv_window_zero = true;
    }
    return 0;
  }
  return static_cast<std::uint16_t>(std::min<size_t>(
      packets, static_cast<size_t>(std::numeric_limits<std::uint16_t>::max())));
}

std::uint32_t UdpWireStream::State::ComputeSackBitsOnLoop() const {
  if (ooo_packets.empty()) {
    return 0;
  }
  std::uint32_t sack = 0;
  for (std::uint32_t bit = 0; bit < 32U; ++bit) {
    if (ooo_packets.contains(next_expected_seq + 1U + bit)) {
      sack |= (std::uint32_t{1} << bit);
    }
  }
  return sack;
}

bool UdpWireStream::State::CanAcceptIncomingOnLoop() const {
  if (reading_payload) {
    return true;
  }
  thread::MutexLock lock(&mu);
  if (incoming.empty()) {
    return true;
  }
  return incoming.size() < options.max_buffered_incoming_messages &&
         incoming_bytes < options.max_buffered_incoming_bytes;
}

void UdpWireStream::State::SendAckOnLoop(bool is_probe) {
  if (loop_closed || !loop_effective_reliable) {
    return;
  }
  const std::uint16_t recv_window = CurrentRecvWindowOnLoop();
  last_advertised_recv_window = recv_window;
  UdpPacketHeader header;
  header.flags = static_cast<std::uint8_t>(kFlagAck | kFlagReliable);
  if (loop_effective_compact) {
    header.flags |= kFlagCompact;
  }
  header.window_or_mtu = recv_window;
  header.conn_id = conn_id;
  // Normal pure ACKs carry seq == 0 (never trigger a reply).
  // Zero-window probes carry seq == 1 so the peer replies once.
  header.seq = is_probe ? 1U : 0U;
  header.ack_seq = next_expected_seq;
  header.sack_bits = ComputeSackBitsOnLoop();
  ack_pending = false;
  packets_since_ack = 0;
  SendDatagramOnLoop(EncodeUdpDatagram(header, {}));
}

void UdpWireStream::State::SendRstOnLoop() {
  if (loop_closed || !has_peer_addr) {
    return;
  }
  UdpPacketHeader header;
  header.flags = kFlagRst;
  header.window_or_mtu = 0;
  header.conn_id = conn_id;
  header.seq = 0;
  header.ack_seq = next_expected_seq;
  header.sack_bits = 0;
  SendDatagramOnLoop(EncodeUdpDatagram(header, {}));
}

void UdpWireStream::State::UpdateTxAccountingOnLoop(bool complete_post) {
  const size_t total_queued = in_flight.size() + tx_pending.size();
  bool wake_outbound = false;
  bool wake_flush = false;
  {
    thread::MutexLock lock(&mu);
    if (complete_post && pending_loop_posts > 0) {
      --pending_loop_posts;
    }
    queued_tx_packets = total_queued;
    if (total_queued <= udp_options.send_window_packets) {
      wake_outbound = true;
    }
    if (total_queued == 0 && pending_loop_posts == 0) {
      wake_outbound = true;
      wake_flush = true;
    }
  }
  if (wake_outbound) {
    outbound_cv.SignalAll();
  }
  if (wake_flush) {
    flush_cv.SignalAll();
  }
}

void UdpWireStream::State::FlushTxWindowOnLoop() {
  if (loop_closed || !loop_effective_reliable || !handshake_done) {
    return;
  }
  size_t allowed_window = std::min<size_t>(
      udp_options.send_window_packets, static_cast<size_t>(peer_recv_window));
  if (abort_queued && allowed_window == 0) {
    allowed_window = 1;
  }
  const absl::Time now = absl::Now();
  while (!tx_pending.empty() && in_flight.size() < allowed_window) {
    PendingPacket next = std::move(tx_pending.front());
    tx_pending.pop_front();
    const std::uint32_t seq = next_tx_seq++;
    const std::uint16_t recv_window = CurrentRecvWindowOnLoop();
    last_advertised_recv_window = recv_window;
    UdpPacketHeader header;
    header.flags =
        static_cast<std::uint8_t>(next.flags | kFlagAck | kFlagReliable);
    if (loop_effective_compact) {
      header.flags |= kFlagCompact;
    }
    header.window_or_mtu = recv_window;
    header.conn_id = conn_id;
    header.seq = seq;
    header.ack_seq = next_expected_seq;
    header.sack_bits = ComputeSackBitsOnLoop();
    ack_pending = false;
    packets_since_ack = 0;

    SendDatagramOnLoop(EncodeUdpDatagram(header, next.payload));
    in_flight.push_back(InFlightPacket{.seq = seq,
                                       .flags = next.flags,
                                       .payload = std::move(next.payload),
                                       .first_sent = now,
                                       .last_sent = now});
  }
  UpdateTxAccountingOnLoop();
}

void UdpWireStream::State::EnqueueReliableBytesOnLoop(std::string bytes,
                                                      UdpEnd end) {
  if (loop_closed) {
    UpdateTxAccountingOnLoop(/*complete_post=*/true);
    return;
  }
  const size_t chunk_cap = std::max<size_t>(1, loop_effective_mtu);
  size_t offset = 0;
  while (offset < bytes.size()) {
    const size_t take = std::min(chunk_cap, bytes.size() - offset);
    tx_pending.push_back(PendingPacket{
        .flags = kFlagData,
        .payload = bytes.substr(offset, take),
    });
    offset += take;
  }
  if (end == UdpEnd::kHalfClose) {
    tx_pending.push_back(PendingPacket{.flags = kFlagFin, .payload = {}});
    fin_queued = true;
  } else if (end == UdpEnd::kAbort) {
    abort_queued = true;
    abort_drain_deadline = absl::Now() + kAbortDrainTimeout;
  }
  FlushTxWindowOnLoop();
  UpdateTxAccountingOnLoop(/*complete_post=*/true);
}

void UdpWireStream::State::SendUnreliablePacketsOnLoop(
    absl::InlinedVector<std::string, 1> packets, UdpEnd end) {
  if (loop_closed) {
    UpdateTxAccountingOnLoop(/*complete_post=*/true);
    return;
  }
  for (const std::string& packet : packets) {
    UdpPacketHeader header;
    header.flags = kFlagData;
    header.window_or_mtu = 0;
    header.conn_id = conn_id;
    header.seq = next_tx_seq++;
    header.ack_seq = 0;
    header.sack_bits = 0;
    SendDatagramOnLoop(EncodeUdpDatagram(header, packet));
  }
  if (end == UdpEnd::kHalfClose) {
    UdpPacketHeader fin_header;
    fin_header.flags = kFlagFin;
    fin_header.conn_id = conn_id;
    fin_header.seq = next_tx_seq++;
    SendDatagramOnLoop(EncodeUdpDatagram(fin_header, {}));
  }
  UpdateTxAccountingOnLoop(/*complete_post=*/true);
  if (end != UdpEnd::kNone) {
    {
      thread::MutexLock lock(&mu);
      if (finished) {
        return;
      }
      local_end_sent = end;
    }
    if (end == UdpEnd::kHalfClose) {
      (void)a11::ResolveTask(&drain_promise, absl::OkStatus());
    }
    std::shared_ptr<State> self = shared_from_this();
    a11::Schedule([state = std::move(self)]() { MaybeFinish(state); });
  }
}

void UdpWireStream::State::ProcessAckOnLoop(std::uint32_t ack_seq,
                                            std::uint32_t sack_bits,
                                            std::uint16_t recv_window) {
  peer_recv_window = recv_window;
  const absl::Time now = absl::Now();

  // 1. Cumulative ACK.
  while (!in_flight.empty() && SeqLess(in_flight.front().seq, ack_seq)) {
    const InFlightPacket& acked = in_flight.front();
    if (acked.retransmit_count == 0 &&
        acked.first_sent != absl::InfinitePast()) {
      const absl::Duration sample = now - acked.first_sent;
      if (sample > absl::ZeroDuration()) {
        if (!has_srtt) {
          srtt = sample;
          has_srtt = true;
        } else {
          srtt = (srtt * 7 + sample) / 8;
        }
        rto = std::clamp(srtt * 2, udp_options.retransmit_interval,
                         kMaxRtoDuration);
      }
    }
    in_flight.pop_front();
  }

  // 2. Selective ACK + 3-dup-SACK fast retransmit.
  if (sack_bits != 0 && !in_flight.empty()) {
    std::uint32_t highest_sacked = ack_seq;
    for (std::uint32_t bit = 0; bit < 32U; ++bit) {
      if ((sack_bits & (std::uint32_t{1} << bit)) != 0) {
        highest_sacked = ack_seq + 1U + bit;
      }
    }
    const std::uint16_t local_recv_window = CurrentRecvWindowOnLoop();
    const std::uint32_t local_sack = ComputeSackBitsOnLoop();
    size_t fast_retx_sent = 0;
    for (InFlightPacket& pkt : in_flight) {
      if (!SeqLess(pkt.seq, highest_sacked) && pkt.seq != highest_sacked) {
        break;
      }
      if (SeqLess(ack_seq, pkt.seq)) {
        const std::uint32_t delta = pkt.seq - ack_seq;
        if (delta >= 1U && delta <= 32U &&
            ((sack_bits & (std::uint32_t{1} << (delta - 1U))) != 0)) {
          pkt.sacked = true;
          continue;
        }
      }
      if (!pkt.sacked && SeqLess(pkt.seq, highest_sacked)) {
        ++pkt.dup_sack_count;
        if (pkt.dup_sack_count >= 3U &&
            fast_retx_sent < kMaxRetransmitsPerTick &&
            (pkt.retransmit_count == 0 ||
             now - pkt.last_sent >= udp_options.retransmit_interval / 2)) {
          UdpPacketHeader header;
          header.flags =
              static_cast<std::uint8_t>(pkt.flags | kFlagAck | kFlagReliable);
          if (loop_effective_compact) {
            header.flags |= kFlagCompact;
          }
          header.window_or_mtu = local_recv_window;
          header.conn_id = conn_id;
          header.seq = pkt.seq;
          header.ack_seq = next_expected_seq;
          header.sack_bits = local_sack;
          last_advertised_recv_window = local_recv_window;
          ack_pending = false;
          packets_since_ack = 0;
          SendDatagramOnLoop(EncodeUdpDatagram(header, pkt.payload));
          pkt.last_sent = now;
          ++pkt.retransmit_count;
          pkt.dup_sack_count = 0;
          ++fast_retx_sent;
        }
      }
    }
  }

  // 3. Slide window forward and check terminal drain.
  FlushTxWindowOnLoop();
  if ((fin_queued || abort_queued) && in_flight.empty() && tx_pending.empty()) {
    const UdpEnd completed_end =
        abort_queued ? UdpEnd::kAbort : UdpEnd::kHalfClose;
    fin_queued = false;
    abort_queued = false;
    abort_drain_deadline = absl::InfiniteFuture();
    bool notify_done = false;
    {
      thread::MutexLock lock(&mu);
      if (!finished && local_end_sent == UdpEnd::kNone) {
        local_end_sent = completed_end;
        notify_done = true;
      }
    }
    if (notify_done) {
      if (completed_end == UdpEnd::kHalfClose) {
        (void)a11::ResolveTask(&drain_promise, absl::OkStatus());
      }
      std::shared_ptr<State> self = shared_from_this();
      a11::Schedule([state = std::move(self)]() { MaybeFinish(state); });
    }
  }
}

void UdpWireStream::State::PushIncomingFramesOnLoop(
    std::vector<std::string> frames) {
  if (frames.empty()) {
    return;
  }
  {
    thread::MutexLock lock(&mu);
    if (finished) {
      return;
    }
    for (std::string& frame : frames) {
      incoming_bytes += frame.size();
      incoming.push_back(std::move(frame));
    }
    if (options.message_timeout != absl::InfiniteDuration()) {
      last_activity = absl::Now();
    }
  }
  incoming_cv.SignalAll();
}

void UdpWireStream::State::ConsumeReliableBytesOnLoop(std::string_view data) {
  std::vector<std::string> completed;
  while (!data.empty()) {
    if (!reading_payload) {
      if (frame_len_read == 0 && data.size() >= kFrameHeaderBytes) {
        const std::uint32_t frame_len =
            io::LoadBigEndian<std::uint32_t>(data.substr(0, kFrameHeaderBytes));
        data.remove_prefix(kFrameHeaderBytes);
        if (frame_len > options.max_single_message_size) {
          CloseOnLoop(/*send_rst=*/true, /*flush_ack=*/false);
          ScheduleFinishOffLoop(absl::OutOfRangeError(
              "Incoming UDP WireMessage exceeds max_single_message_size"));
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
            CloseOnLoop(/*send_rst=*/true, /*flush_ack=*/false);
            ScheduleFinishOffLoop(absl::OutOfRangeError(
                "Incoming UDP WireMessage exceeds max_single_message_size"));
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
  PushIncomingFramesOnLoop(std::move(completed));
}

void UdpWireStream::State::DrainOooPacketsOnLoop() {
  while (!loop_closed) {
    const auto it = ooo_packets.find(next_expected_seq);
    if (it == ooo_packets.end()) {
      break;
    }
    if (!it->second.is_fin && !CanAcceptIncomingOnLoop()) {
      break;
    }
    OooEntry entry = std::move(it->second);
    ooo_bytes = entry.payload.size() >= ooo_bytes
                    ? 0
                    : ooo_bytes - entry.payload.size();
    ooo_packets.erase(it);
    ++next_expected_seq;
    if (entry.is_fin) {
      peer_fin_received = true;
    } else if (!entry.payload.empty()) {
      ConsumeReliableBytesOnLoop(entry.payload);
    }
  }
}

void UdpWireStream::State::SendWindowUpdateOnLoop() {
  if (loop_closed || !loop_effective_reliable || !handshake_done) {
    return;
  }
  DrainOooPacketsOnLoop();
  if (CurrentRecvWindowOnLoop() > 0) {
    SendAckOnLoop(/*is_probe=*/false);
  }
}

void UdpWireStream::State::HandleReliableDataOnLoop(
    const UdpPacketHeader& header, std::string_view payload) {
  const bool is_fin = (header.flags & kFlagFin) != 0;
  const std::uint32_t seq = header.seq;
  if (SeqLess(seq, next_expected_seq)) {
    // Duplicate packet; ACK immediately so sender can advance its window.
    SendAckOnLoop(/*is_probe=*/false);
    return;
  }
  if (seq == next_expected_seq) {
    if (!is_fin && !CanAcceptIncomingOnLoop()) {
      // Receive buffer full; drop without advancing next_expected_seq and
      // advertise a zero receive window so sender pauses cleanly.
      SendAckOnLoop(/*is_probe=*/false);
      return;
    }
    ++next_expected_seq;
    if (is_fin) {
      peer_fin_received = true;
    } else if (!payload.empty()) {
      ConsumeReliableBytesOnLoop(payload);
    }
    if (loop_closed) {
      return;
    }
    DrainOooPacketsOnLoop();
    if (loop_closed) {
      return;
    }
    ++packets_since_ack;
    ack_pending = true;
    if (is_fin || peer_fin_received || packets_since_ack >= 2 ||
        !ooo_packets.empty() || !CanAcceptIncomingOnLoop()) {
      SendAckOnLoop(/*is_probe=*/false);
    }
    return;
  }

  // Out-of-order packet: buffer within window & byte budget and SACK
  // immediately to drive 3-dup-SACK fast retransmit.
  const std::uint32_t ahead = seq - next_expected_seq;
  if (ahead <= kMaxOooWindowPackets && !ooo_packets.contains(seq)) {
    const size_t max_ooo_bytes = std::max<size_t>(
        options.max_buffered_incoming_bytes, loop_effective_mtu * 64);
    if (ooo_bytes + payload.size() <= max_ooo_bytes) {
      ooo_bytes += payload.size();
      ooo_packets.emplace(
          seq, OooEntry{.payload = std::string(payload), .is_fin = is_fin});
    }
  }
  SendAckOnLoop(/*is_probe=*/false);
}

void UdpWireStream::State::HandleUnreliableDataOnLoop(
    std::string_view payload) {
  InitUnreliableReassemblerOnLoop();
  absl::StatusOr<std::optional<std::string>> assembled =
      byte_reassembler->Feed(std::string(payload));
  if (!assembled.ok()) {
    if (assembled.status().code() == absl::StatusCode::kOutOfRange) {
      CloseOnLoop(/*send_rst=*/true, /*flush_ack=*/false);
      ScheduleFinishOffLoop(assembled.status());
    }
    return;
  }
  if (!assembled->has_value()) {
    return;
  }
  std::string message = std::move(**assembled);
  {
    thread::MutexLock lock(&mu);
    if (finished) {
      return;
    }
    if (incoming.size() >= options.max_buffered_incoming_messages ||
        (incoming_bytes + message.size() >
             options.max_buffered_incoming_bytes &&
         !incoming.empty())) {
      // Unreliable mode drops excess frames when the inbound buffer is full.
      return;
    }
    incoming_bytes += message.size();
    incoming.push_back(std::move(message));
    if (options.message_timeout != absl::InfiniteDuration()) {
      last_activity = absl::Now();
    }
  }
  incoming_cv.SignalAll();
}

void UdpWireStream::State::OnDatagramOnLoop(const UdpPacketHeader& header,
                                            std::string_view payload) {
  if (loop_closed || header.conn_id != conn_id) {
    return;
  }
  last_peer_rx = absl::Now();

  if ((header.flags & kFlagRst) != 0) {
    bool already_remote_aborted = false;
    {
      thread::MutexLock lock(&mu);
      already_remote_aborted = remote_aborted;
      remote_aborted = true;
    }
    CloseOnLoop(/*send_rst=*/false, /*flush_ack=*/false);
    if (!already_remote_aborted) {
      ScheduleFinishOffLoop(absl::AbortedError("UDP connection reset by peer"));
    }
    return;
  }

  // Client completing SYN -> SYN_ACK handshake.
  if (role == UdpRole::kClient && (header.flags & kFlagSynAck) != 0) {
    if (!handshake_done) {
      handshake_done = true;
      loop_effective_reliable =
          udp_options.reliable && ((header.flags & kFlagReliable) != 0);
      loop_effective_compact = loop_effective_reliable &&
                               udp_options.compact_envelopes &&
                               ((header.flags & kFlagCompact) != 0);
      const size_t server_mtu = std::clamp<size_t>(
          header.window_or_mtu, kMinUdpMtuPayloadBytes, kMaxUdpMtuPayloadBytes);
      loop_effective_mtu = std::min(udp_options.mtu_payload_bytes, server_mtu);
      if (!loop_effective_reliable) {
        InitUnreliableReassemblerOnLoop();
      }
      {
        thread::MutexLock lock(&mu);
        effective_reliable = loop_effective_reliable;
        effective_compact = loop_effective_compact;
        effective_mtu = loop_effective_mtu;
        open = true;
        last_activity = absl::Now();
      }
      outbound_cv.SignalAll();
      (void)a11::ResolveTask(&startup_promise, absl::OkStatus());
    }
    return;
  }

  // Server handling retransmitted SYN (in case SYN_ACK was lost).
  if (role == UdpRole::kServer && (header.flags & kFlagSyn) != 0) {
    SendSynAckOnLoop();
    return;
  }

  if (!handshake_done) {
    return;
  }

  if (loop_effective_reliable) {
    if ((header.flags & kFlagAck) != 0) {
      ProcessAckOnLoop(header.ack_seq, header.sack_bits, header.window_or_mtu);
      if (loop_closed) {
        return;
      }
    }
    const bool has_data_or_fin = (header.flags & (kFlagData | kFlagFin)) != 0;
    if (has_data_or_fin) {
      HandleReliableDataOnLoop(header, payload);
    } else if ((header.flags & kFlagAck) != 0 && header.seq != 0) {
      // Zero-window probe from peer: reply once with a normal pure ACK.
      SendAckOnLoop(/*is_probe=*/false);
    }
  } else {
    if ((header.flags & kFlagData) != 0) {
      HandleUnreliableDataOnLoop(payload);
    }
  }
}

void UdpWireStream::State::TickTimerOnLoop() {
  if (loop_closed) {
    return;
  }
  const absl::Time now = absl::Now();

  // 1. Client SYN retransmit & connect timeout.
  if (role == UdpRole::kClient && !handshake_done) {
    if (handshake_started != absl::InfinitePast() &&
        now - handshake_started >= udp_options.connect_timeout) {
      CloseOnLoop(/*send_rst=*/false, /*flush_ack=*/false);
      ScheduleFinishOffLoop(
          absl::DeadlineExceededError("UDP connect timeout exceeded"));
      return;
    }
    if (has_peer_addr && now - last_syn_sent >= syn_rto) {
      SendSynOnLoop();
      syn_rto = std::min(syn_rto * 2, kMaxSynRtoDuration);
    }
    return;
  }

  // 2. Abort drain fallback timeout (in case peer is dead while aborting).
  if (abort_queued && now >= abort_drain_deadline) {
    abort_queued = false;
    abort_drain_deadline = absl::InfiniteFuture();
    CloseOnLoop(/*send_rst=*/true, /*flush_ack=*/false);
    ScheduleFinishOffLoop(absl::AbortedError("UDP abort drain timed out"));
    return;
  }

  // 3. Idle timeout on open connections.
  if (handshake_done && udp_options.idle_timeout != absl::InfiniteDuration() &&
      last_peer_rx != absl::InfinitePast() &&
      now - last_peer_rx >= udp_options.idle_timeout) {
    CloseOnLoop(/*send_rst=*/true, /*flush_ack=*/false);
    ScheduleFinishOffLoop(
        absl::DeadlineExceededError("UDP stream idle timeout exceeded"));
    return;
  }

  if (!loop_effective_reliable) {
    return;
  }

  // 4. RTO retransmission of unacknowledged in-flight packets.
  if (!in_flight.empty()) {
    const std::uint16_t local_recv_window = CurrentRecvWindowOnLoop();
    const std::uint32_t local_sack = ComputeSackBitsOnLoop();
    size_t retx_count = 0;
    for (InFlightPacket& pkt : in_flight) {
      if (pkt.sacked) {
        continue;
      }
      const std::uint32_t shift =
          std::min<std::uint32_t>(pkt.retransmit_count, 5U);
      const absl::Duration pkt_rto = std::min(
          rto * static_cast<std::int64_t>(1U << shift), kMaxRtoDuration);
      if (now - pkt.last_sent >= pkt_rto) {
        UdpPacketHeader header;
        header.flags =
            static_cast<std::uint8_t>(pkt.flags | kFlagAck | kFlagReliable);
        if (loop_effective_compact) {
          header.flags |= kFlagCompact;
        }
        header.window_or_mtu = local_recv_window;
        header.conn_id = conn_id;
        header.seq = pkt.seq;
        header.ack_seq = next_expected_seq;
        header.sack_bits = local_sack;
        last_advertised_recv_window = local_recv_window;
        ack_pending = false;
        packets_since_ack = 0;
        SendDatagramOnLoop(EncodeUdpDatagram(header, pkt.payload));
        pkt.last_sent = now;
        ++pkt.retransmit_count;
        pkt.dup_sack_count = 0;
        ++retx_count;
        if (retx_count >= kMaxRetransmitsPerTick) {
          break;
        }
      }
    }
  }

  // 5. Zero-window persistence probe when peer advertised recv_window == 0.
  if (!tx_pending.empty() && in_flight.empty() && peer_recv_window == 0 &&
      now - last_probe_sent >= rto) {
    last_probe_sent = now;
    SendAckOnLoop(/*is_probe=*/true);
  }

  // 6. Flush any delayed coalesced ACK.
  if (ack_pending) {
    SendAckOnLoop(/*is_probe=*/false);
  }
}

void UdpWireStream::State::OnTimer(uv_timer_t* absl_nonnull handle) {
  auto* tbox = static_cast<TimerBox*>(handle->data);
  if (tbox == nullptr || tbox->state == nullptr) {
    return;
  }
  tbox->state->TickTimerOnLoop();
}

void UdpWireStream::State::OnAlloc(uv_handle_t* absl_nonnull handle,
                                   size_t /*suggested_size*/,
                                   uv_buf_t* absl_nonnull buf) {
  auto* box = static_cast<UdpHandleBox*>(handle->data);
  if (box == nullptr || box->state == nullptr) {
    buf->base = nullptr;
    buf->len = 0;
    return;
  }
  const std::span<char> span =
      box->state->read_scratch.Prepare(kUdpReadBufferBytes);
  buf->base = span.data();
  buf->len = static_cast<decltype(buf->len)>(span.size());
}

void UdpWireStream::State::OnClientUdpRecv(
    uv_udp_t* absl_nonnull handle, ssize_t nread,
    const uv_buf_t* absl_nonnull /*buf*/,
    const struct sockaddr* absl_nullable addr, unsigned flags) {
  auto* box = static_cast<UdpHandleBox*>(handle->data);
  if (box == nullptr || box->state == nullptr) {
    return;
  }
  std::shared_ptr<State> state = box->state;
  if (nread < 0) {
    state->CloseOnLoop(/*send_rst=*/false, /*flush_ack=*/false);
    state->ScheduleFinishOffLoop(UvStatus(static_cast<int>(nread), "UDP recv"));
    return;
  }
  if (nread == 0 || addr == nullptr || (flags & UV_UDP_PARTIAL) != 0) {
    return;
  }
  if (!state->read_scratch.Commit(static_cast<size_t>(nread)).ok()) {
    return;
  }
  if (!state->has_peer_addr ||
      !SockaddrMatches(
          addr, reinterpret_cast<const struct sockaddr*>(&state->peer_addr))) {
    return;
  }
  UdpPacketHeader header;
  std::string_view payload;
  if (!ParseUdpHeader(state->read_scratch.bytes(), &header, &payload)) {
    return;
  }
  state->OnDatagramOnLoop(header, payload);
}

void UdpWireStream::State::ConnectToSockaddrOnLoop(
    const struct sockaddr* absl_nonnull addr) {
  if (loop_closed) {
    return;
  }
  const size_t copy_len =
      addr->sa_family == AF_INET6 ? sizeof(sockaddr_in6) : sizeof(sockaddr_in);
  std::memset(&peer_addr, 0, sizeof(peer_addr));
  std::memcpy(&peer_addr, addr, copy_len);
  has_peer_addr = true;

  auto* box = new UdpHandleBox{.handle = {}, .state = shared_from_this()};
  box->handle.data = box;
  const int init_rc = uv_udp_init(io_loop->raw_loop(), &box->handle);
  if (init_rc != 0) {
    delete box;
    CloseOnLoop(/*send_rst=*/false, /*flush_ack=*/false);
    ScheduleFinishOffLoop(UvStatus(init_rc, "uv_udp_init"));
    return;
  }
  udp_box = box;

  sockaddr_storage local_bind{};
  if (addr->sa_family == AF_INET6) {
    sockaddr_in6 v6{};
    (void)uv_ip6_addr("::", 0, &v6);
    std::memcpy(&local_bind, &v6, sizeof(v6));
  } else {
    sockaddr_in v4{};
    (void)uv_ip4_addr("0.0.0.0", 0, &v4);
    std::memcpy(&local_bind, &v4, sizeof(v4));
  }
  const int bind_rc = uv_udp_bind(
      &box->handle, reinterpret_cast<const struct sockaddr*>(&local_bind), 0);
  if (bind_rc != 0) {
    CloseOnLoop(/*send_rst=*/false, /*flush_ack=*/false);
    ScheduleFinishOffLoop(UvStatus(bind_rc, "uv_udp_bind client"));
    return;
  }
  ConfigureUdpSocket(&box->handle);

  const int recv_rc =
      uv_udp_recv_start(&box->handle, &OnAlloc, &OnClientUdpRecv);
  if (recv_rc != 0) {
    CloseOnLoop(/*send_rst=*/false, /*flush_ack=*/false);
    ScheduleFinishOffLoop(UvStatus(recv_rc, "uv_udp_recv_start"));
    return;
  }
  SendSynOnLoop();
}

void UdpWireStream::State::OnAddrInfo(uv_getaddrinfo_t* absl_nonnull raw_req,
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
      state->CloseOnLoop(/*send_rst=*/false, /*flush_ack=*/false);
      state->ScheduleFinishOffLoop(UvStatus(status, "UDP DNS resolution"));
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

void UdpWireStream::State::BeginClientConnectOnLoop() {
  if (loop_closed) {
    return;
  }
  handshake_started = absl::Now();
  last_peer_rx = handshake_started;
  StartTimerOnLoop();
  if (loop_closed) {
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
  hints.ai_socktype = SOCK_DGRAM;
  auto* areq = new AddrInfoReq{.req = {}, .state = shared_from_this()};
  areq->req.data = areq;
  const std::string port_str = absl::StrCat(port);
  const int rc = uv_getaddrinfo(io_loop->raw_loop(), &areq->req, &OnAddrInfo,
                                host.c_str(), port_str.c_str(), &hints);
  if (rc != 0) {
    delete areq;
    CloseOnLoop(/*send_rst=*/false, /*flush_ack=*/false);
    ScheduleFinishOffLoop(UvStatus(rc, "uv_getaddrinfo"));
  }
}

void UdpWireStream::State::BeginServerSessionOnLoop(
    const struct sockaddr* absl_nonnull addr, bool negotiated_reliable,
    bool negotiated_compact, size_t negotiated_mtu,
    std::function<void(std::string)> send_fn, std::function<void()> detach_fn) {
  const size_t copy_len =
      addr->sa_family == AF_INET6 ? sizeof(sockaddr_in6) : sizeof(sockaddr_in);
  std::memset(&peer_addr, 0, sizeof(peer_addr));
  std::memcpy(&peer_addr, addr, copy_len);
  has_peer_addr = true;
  server_send_fn = std::move(send_fn);
  detach_from_server = std::move(detach_fn);
  loop_effective_reliable = negotiated_reliable;
  loop_effective_compact = negotiated_compact;
  loop_effective_mtu = negotiated_mtu;
  handshake_done = true;
  last_peer_rx = absl::Now();
  if (!loop_effective_reliable) {
    InitUnreliableReassemblerOnLoop();
  }
  {
    thread::MutexLock lock(&mu);
    effective_reliable = loop_effective_reliable;
    effective_compact = loop_effective_compact;
    effective_mtu = loop_effective_mtu;
  }
  StartTimerOnLoop();
  SendSynAckOnLoop();
}

void UdpWireStream::State::BeginAcceptedOnLoop() {
  if (loop_closed) {
    ScheduleFinishOffLoop(absl::UnavailableError("Accepted UDP stream closed"));
    return;
  }
  {
    thread::MutexLock lock(&mu);
    open = true;
    last_activity = absl::Now();
  }
  outbound_cv.SignalAll();
  incoming_cv.SignalAll();
  (void)a11::ResolveTask(&startup_promise, absl::OkStatus());
}

void UdpWireStream::State::CloseOnLoop(bool send_rst, bool flush_ack) {
  if (loop_closed) {
    return;
  }
  if (flush_ack && ack_pending && loop_effective_reliable) {
    SendAckOnLoop(/*is_probe=*/false);
  }
  if (send_rst) {
    SendRstOnLoop();
  }
  loop_closed = true;
  read_scratch.Release();
  std::string{}.swap(partial_frame);
  tx_pending.clear();
  in_flight.clear();
  ooo_packets.clear();
  ooo_bytes = 0;
  if (byte_reassembler != nullptr) {
    byte_reassembler->Clear();
  }
  if (timer_box != nullptr) {
    TimerBox* tbox = timer_box;
    timer_box = nullptr;
    (void)uv_timer_stop(&tbox->handle);
    if (!uv_is_closing(reinterpret_cast<uv_handle_t*>(&tbox->handle))) {
      uv_close(reinterpret_cast<uv_handle_t*>(&tbox->handle), &OnTimerClosed);
    }
  }
  if (udp_box != nullptr) {
    UdpHandleBox* box = udp_box;
    udp_box = nullptr;
    (void)uv_udp_recv_stop(&box->handle);
    if (!uv_is_closing(reinterpret_cast<uv_handle_t*>(&box->handle))) {
      uv_close(reinterpret_cast<uv_handle_t*>(&box->handle), &OnUdpClosed);
    }
  }
  if (detach_from_server) {
    std::function<void()> detach = std::move(detach_from_server);
    detach_from_server = {};
    detach();
  }
  server_send_fn = {};
  UpdateTxAccountingOnLoop();
}

// --- UdpWireStream::State fiber & protocol methods ---

void UdpWireStream::State::Notify(const std::shared_ptr<State>& state) {
  state->outbound_cv.SignalAll();
  state->incoming_cv.SignalAll();
  state->timing_cv.SignalAll();
  state->flush_cv.SignalAll();
}

absl::StatusOr<std::string> UdpWireStream::State::EncodeReliableFrame(
    const std::shared_ptr<State>& state, const data::WireMessage& message,
    bool use_compact) {
  std::string frame(kFrameHeaderBytes, '\0');
  if (use_compact) {
    ABSL_RETURN_IF_ERROR(state->compact_encoder.EncodeInto(message, &frame));
  } else {
    ABSL_ASSIGN_OR_RETURN(std::string encoded, message.ToMsgpack());
    frame.append(encoded);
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

void UdpWireStream::State::Sender(const std::shared_ptr<State>& state) {
  class Claim {
   public:
    explicit Claim(const std::shared_ptr<State>& value_state)
        : state_(value_state) {}

    Claim(const Claim&) = delete;
    Claim& operator=(const Claim&) = delete;

    ~Claim() {
      bool wake_outbound = false;
      {
        thread::MutexLock lock(&state_->mu);
        state_->sending = false;
        wake_outbound = !state_->outgoing.empty();
      }
      if (wake_outbound) {
        state_->outbound_cv.SignalAll();
      }
      state_->flush_cv.SignalAll();
    }

   private:
    const std::shared_ptr<State>& state_;
  };

  while (true) {
    std::vector<Outbound> batch;
    bool use_reliable = true;
    bool use_compact = true;
    size_t mtu = 1200;
    {
      thread::MutexLock lock(&state->mu);
      while (!state->finished &&
             !(state->started && state->open && !state->outgoing.empty() &&
               !state->sending)) {
        state->outbound_cv.Wait(&state->mu);
      }
      if (state->finished) {
        return;
      }
      use_reliable = state->effective_reliable;
      use_compact = state->effective_compact;
      mtu = state->effective_mtu;

      // Apply sliding-window backpressure for non-abort reliable traffic.
      if (use_reliable && state->outgoing.front().end != UdpEnd::kAbort &&
          state->queued_tx_packets >=
              state->udp_options.send_window_packets * 2) {
        while (!state->finished && !state->outgoing.empty() &&
               state->outgoing.front().end != UdpEnd::kAbort &&
               state->queued_tx_packets >
                   state->udp_options.send_window_packets) {
          state->outbound_cv.Wait(&state->mu);
        }
        continue;
      }

      batch.push_back(std::move(state->outgoing.front()));
      state->outgoing.pop_front();
      state->sending = true;

      if (use_reliable && batch.front().end == UdpEnd::kNone) {
        size_t approx = batch.front().message.ApproxBytes();
        while (!state->outgoing.empty() &&
               state->outgoing.front().end == UdpEnd::kNone &&
               approx < kMaxBatchFrameBytes) {
          const size_t next_approx =
              state->outgoing.front().message.ApproxBytes();
          if (approx + next_approx > kMaxBatchFrameBytes) {
            break;
          }
          approx += next_approx;
          batch.push_back(std::move(state->outgoing.front()));
          state->outgoing.pop_front();
        }
      }
    }

    const Claim claim(state);
    const UdpEnd end = batch.back().end;

    if (use_reliable) {
      std::string framed_batch;
      for (const Outbound& item : batch) {
        absl::StatusOr<std::string> framed =
            EncodeReliableFrame(state, item.message, use_compact);
        if (!framed.ok()) {
          Finish(state, framed.status());
          return;
        }
        framed_batch.append(*framed);
      }
      {
        thread::MutexLock lock(&state->mu);
        ++state->pending_loop_posts;
      }
      const absl::Status posted = state->io_loop->Post(
          [state, bytes = std::move(framed_batch), end]() mutable {
            state->EnqueueReliableBytesOnLoop(std::move(bytes), end);
          });
      if (!posted.ok()) {
        {
          thread::MutexLock lock(&state->mu);
          if (state->pending_loop_posts > 0) {
            --state->pending_loop_posts;
          }
        }
        Finish(state, posted);
        return;
      }
    } else {
      absl::StatusOr<std::string> encoded = batch.front().message.ToMsgpack();
      if (!encoded.ok()) {
        Finish(state, encoded.status());
        return;
      }
      size_t packet_size = mtu;
      if (state->options.max_single_message_size <=
          std::numeric_limits<size_t>::max() - kByteCompleteMetadataSize) {
        packet_size =
            std::min(packet_size, state->options.max_single_message_size +
                                      kByteCompleteMetadataSize);
      }
      packet_size = std::max(packet_size, kMinimumBytePacketSize);
      absl::StatusOr<absl::InlinedVector<std::string, 1>> packets =
          SplitOwnedBytesIntoPacketsInline(
              std::move(*encoded), state->next_transient_id++, packet_size);
      if (!packets.ok()) {
        Finish(state, packets.status());
        return;
      }
      {
        thread::MutexLock lock(&state->mu);
        ++state->pending_loop_posts;
      }
      const absl::Status posted = state->io_loop->Post(
          [state, tx_packets = std::move(*packets), end]() mutable {
            state->SendUnreliablePacketsOnLoop(std::move(tx_packets), end);
          });
      if (!posted.ok()) {
        {
          thread::MutexLock lock(&state->mu);
          if (state->pending_loop_posts > 0) {
            --state->pending_loop_posts;
          }
        }
        Finish(state, posted);
        return;
      }
    }

    MarkActivity(state);
    if (end != UdpEnd::kNone) {
      return;
    }
  }
}

void UdpWireStream::State::Receiver(const std::shared_ptr<State>& state) {
  const size_t low_messages =
      std::max<size_t>(1, state->options.max_buffered_incoming_messages / 2);
  const size_t low_bytes =
      std::max<size_t>(1, state->options.max_buffered_incoming_bytes / 2);

  while (true) {
    std::string bytes;
    bool use_compact = true;
    bool notify_window_open = false;
    {
      thread::MutexLock lock(&state->mu);
      while (state->incoming.empty() && !state->finished) {
        state->incoming_cv.Wait(&state->mu);
      }
      if (state->finished) {
        return;
      }
      bytes = std::move(state->incoming.front());
      state->incoming.pop_front();
      state->incoming_bytes -= bytes.size();
      use_compact = state->effective_compact;
      if (state->recv_window_zero &&
          (state->incoming.empty() || (state->incoming.size() < low_messages &&
                                       state->incoming_bytes < low_bytes))) {
        state->recv_window_zero = false;
        notify_window_open = true;
      }
    }
    if (notify_window_open) {
      (void)state->io_loop->Post(
          [state]() { state->SendWindowUpdateOnLoop(); });
    }

    absl::StatusOr<data::WireMessage> message =
        use_compact ? state->compact_decoder.Decode(bytes)
                    : data::WireMessage::FromMsgpack(bytes);
    if (!message.ok()) {
      ForceAbort(state, message.status());
      continue;
    }
    MarkActivity(state);
    if (!data::IsHalfCloseMessage(*message)) {
      OnMessage callback;
      bool invalid = false;
      {
        thread::MutexLock lock(&state->mu);
        invalid = state->remote_half_closed || state->remote_aborted;
        callback = state->on_message;
      }
      if (invalid) {
        ForceAbort(state, absl::FailedPreconditionError(
                              "Peer sent data after a terminal message"));
        continue;
      }
      const absl::Status callback_status =
          callback(std::move(*message)).Await().status();
      if (!callback_status.ok()) {
        ForceAbort(state, callback_status);
      }
      continue;
    }

    absl::StatusOr<data::ByteMap> headers =
        NormalizeWireHeaders(std::move(message->headers));
    if (!headers.ok()) {
      ForceAbort(state, headers.status());
      continue;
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
        state->trailers.reset();
        if (state->status.ok()) {
          state->status = remote_status;
        }
      }
      Finish(state);
      return;
    }

    OnMessage callback;
    {
      thread::MutexLock lock(&state->mu);
      state->remote_half_closed = true;
      state->trailers = std::move(*headers);
      callback = state->on_message;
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
}

void UdpWireStream::State::WatchTiming(const std::shared_ptr<State>& state) {
  while (true) {
    absl::Time wake;
    bool deadline_first = false;
    {
      thread::MutexLock lock(&state->mu);
      if (state->finished) {
        return;
      }
      const absl::Time inactivity =
          state->options.message_timeout == absl::InfiniteDuration()
              ? absl::InfiniteFuture()
              : state->last_activity + state->options.message_timeout;
      wake = std::min(state->deadline, inactivity);
      deadline_first = state->deadline <= inactivity;
      if (wake > absl::Now()) {
        state->timing_cv.WaitWithDeadline(&state->mu, wake);
        continue;
      }
    }
    ForceAbort(state,
               deadline_first
                   ? absl::DeadlineExceededError("WireStream deadline exceeded")
                   : absl::DeadlineExceededError(
                         "Timed out waiting for WireStream activity"),
               /*can_communicate=*/true);
    return;
  }
}

void UdpWireStream::State::MarkActivity(const std::shared_ptr<State>& state) {
  if (state->options.message_timeout == absl::InfiniteDuration()) {
    return;
  }
  thread::MutexLock lock(&state->mu);
  state->last_activity = absl::Now();
}

void UdpWireStream::State::ForceAbort(const std::shared_ptr<State>& state,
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
         (state->remote_aborted || state->local_end == UdpEnd::kAbort))) {
      return;
    }
    state->status = status;
    state->trailers.reset();
    state->local_end = UdpEnd::kAbort;
    state->outgoing.clear();
    if (can_communicate && state->open && packed.ok()) {
      data::WireMessage message;
      message.headers.emplace(std::string(kAbortStatusHeader),
                              std::move(*packed));
      if (message.Validate().ok()) {
        state->outgoing.push_back(
            Outbound{.message = std::move(message), .end = UdpEnd::kAbort});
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

void UdpWireStream::State::MaybeFinish(const std::shared_ptr<State>& state) {
  bool finish = false;
  {
    thread::MutexLock lock(&state->mu);
    finish = state->remote_aborted || state->local_end_sent == UdpEnd::kAbort ||
             (state->local_end_sent == UdpEnd::kHalfClose &&
              state->remote_half_closed);
  }
  if (finish) {
    Finish(state);
  }
}

void UdpWireStream::State::Finish(const std::shared_ptr<State>& state,
                                  std::optional<absl::Status> terminal_error) {
  OnDone callback;
  bool send_rst = false;
  bool flush_ack = false;
  obs::Span span;
  absl::Status span_status;
  {
    thread::MutexLock lock(&state->mu);
    if (state->finished) {
      return;
    }
    state->finished = true;
    if (terminal_error.has_value() && state->status.ok()) {
      state->status = *terminal_error;
    }
    const bool graceful = !terminal_error.has_value() && state->status.ok();
    send_rst = !graceful && !state->remote_aborted &&
               state->local_end_sent != UdpEnd::kAbort;
    flush_ack = graceful || state->remote_aborted;
    state->incoming.clear();
    state->incoming_bytes = 0;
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
  (void)state->io_loop->Post([state, send_rst, flush_ack]() {
    state->CloseOnLoop(send_rst, flush_ack);
  });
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

// --- UdpWireStream public methods ---

UdpWireStream::UdpWireStream(std::shared_ptr<State> state)
    : state_(std::move(state)) {}

absl::StatusOr<std::shared_ptr<UdpWireStream>> UdpWireStream::CreateClient(
    std::string_view host, std::uint16_t port, WireStreamOptions options,
    UdpWireOptions udp_options) {
  if (host.empty()) {
    return absl::InvalidArgumentError("UDP host must not be empty");
  }
  if (port == 0) {
    return absl::InvalidArgumentError("UDP client port must be non-zero");
  }
  ABSL_RETURN_IF_ERROR(options.Validate());
  ABSL_RETURN_IF_ERROR(udp_options.Validate());
  if (!udp_options.reliable) {
    udp_options.compact_envelopes = false;
  }
  ABSL_ASSIGN_OR_RETURN(std::shared_ptr<UdpIoLoop> loop,
                        ClientUdpLoopPool::Instance().Acquire());
  auto state = std::make_shared<State>(
      std::move(loop), NewStreamId("udp-"), UdpRole::kClient, std::string(host),
      port, GenerateConnId(), options, udp_options);
  return UdpWireStream::CreateShared(std::move(state));
}

UdpWireStream::~UdpWireStream() {
  bool need_close = false;
  {
    thread::MutexLock lock(&state_->mu);
    if (!state_->finished) {
      state_->finished = true;
      if (state_->status.ok()) {
        state_->status = absl::CancelledError(
            "UdpWireStream released without an explicit close");
      }
      state_->on_message = {};
      state_->on_done = {};
      state_->incoming.clear();
      state_->incoming_bytes = 0;
      need_close = true;
    }
  }
  if (need_close) {
    State::Notify(state_);
    (void)state_->io_loop->Post([state = state_]() {
      state->CloseOnLoop(/*send_rst=*/true, /*flush_ack=*/false);
    });
  }
}

absl::Status UdpWireStream::Send(data::WireMessage message) {
  ABSL_RETURN_IF_ERROR(message.Validate());
  UdpEnd end = UdpEnd::kNone;
  if (data::IsHalfCloseMessage(message)) {
    ABSL_ASSIGN_OR_RETURN(data::ByteMap headers,
                          NormalizeWireHeaders(std::move(message.headers)));
    message.headers = std::move(headers);
    end = message.headers.find(kAbortStatusHeader) != message.headers.end()
              ? UdpEnd::kAbort
              : UdpEnd::kHalfClose;
  }
  bool queued = false;
  {
    thread::MutexLock lock(&state_->mu);
    if (state_->remote_aborted) {
      return absl::FailedPreconditionError("The peer aborted the stream");
    }
    if (state_->local_end != UdpEnd::kNone || state_->finished) {
      return absl::FailedPreconditionError(
          "This endpoint has already terminated");
    }
    if (state_->deadline > absl::Now()) {
      state_->local_end = end;
      if (end == UdpEnd::kAbort) {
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
      state_->outgoing.push_back(
          State::Outbound{.message = std::move(message), .end = end});
      queued = true;
    }
  }
  if (queued) {
    state_->outbound_cv.SignalAll();
    return absl::OkStatus();
  }
  State::ForceAbort(state_,
                    absl::DeadlineExceededError("WireStream deadline exceeded"),
                    /*can_communicate=*/false);
  return absl::FailedPreconditionError("WireStream deadline exceeded");
}

a11::Task UdpWireStream::Start(OnMessage on_message, OnDone on_done) {
  return StartEndpoint(/*accept=*/false, std::move(on_message),
                       std::move(on_done));
}

a11::Task UdpWireStream::Accept(OnMessage on_message, OnDone on_done) {
  return StartEndpoint(/*accept=*/true, std::move(on_message),
                       std::move(on_done));
}

a11::Task UdpWireStream::StartEndpoint(bool accept, OnMessage on_message,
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
    if ((accept && state_->role == UdpRole::kClient) ||
        (!accept && state_->role == UdpRole::kServer)) {
      return a11::FailedTask(absl::UnimplementedError(
          accept ? "This UdpWireStream cannot accept"
                 : "This UdpWireStream cannot start as a client"));
    }
    state_->started = true;
    state_->on_message = internal::GuardOnMessage(std::move(on_message));
    state_->on_done = internal::GuardOnDone(std::move(on_done));
    state_->last_activity = absl::Now();
    state_->span = obs::Tracer::StartRootSpan(
        "a11.udp_wire_stream", obs::SpanKind::kInternal, state_->id);
    if (state_->span.IsRecording()) {
      state_->span.SetAttribute("a11.stream.id", state_->id);
      state_->span.SetAttribute(
          "a11.stream.role",
          state_->role == UdpRole::kClient ? "client" : "server");
    }
    expired =
        state_->deadline <= absl::Now() || state_->local_end == UdpEnd::kAbort;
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

absl::Status UdpWireStream::HalfClose(data::ByteMap trailers) {
  {
    thread::MutexLock lock(&state_->mu);
    if (state_->local_end != UdpEnd::kNone || state_->finished) {
      return absl::OkStatus();
    }
  }
  ABSL_ASSIGN_OR_RETURN(data::ByteMap normalized,
                        NormalizeWireHeaders(std::move(trailers)));
  return Send(data::MakeHalfCloseMessage(std::move(normalized)));
}

a11::Task UdpWireStream::DrainOutgoingMessages() {
  thread::MutexLock lock(&state_->mu);
  if (state_->local_end != UdpEnd::kHalfClose) {
    return a11::FailedTask(absl::FailedPreconditionError(
        "DrainOutgoingMessages requires HalfClose first"));
  }
  if (state_->local_end_sent == UdpEnd::kHalfClose) {
    return a11::ReadyTask();
  }
  return state_->drain_future;
}

a11::Task UdpWireStream::FlushOutgoingMessages() {
  return a11::SubmitTask([state = state_]() -> absl::Status {
    thread::MutexLock lock(&state->mu);
    if (!state->started) {
      return absl::FailedPreconditionError("WireStream has not started");
    }
    const thread::WaitResult waited =
        state->flush_cv.WaitUntil(&state->mu, [&]() {
          state->mu.AssertHeld();
          return state->finished ||
                 (!state->sending && state->outgoing.empty() &&
                  state->pending_loop_posts == 0 &&
                  state->queued_tx_packets == 0);
        });
    if (waited == thread::WaitResult::kCancelled) {
      return absl::CancelledError("WireStream flush waiter cancelled");
    }
    return state->finished ? state->status : absl::OkStatus();
  });
}

absl::Status UdpWireStream::AbortLocal(absl::Status status) {
  if (status.ok()) {
    return absl::InvalidArgumentError("AbortLocal status must be non-OK");
  }
  a11::Schedule([state = state_, status = std::move(status)]() mutable {
    State::ForceAbort(state, std::move(status), /*can_communicate=*/false);
  });
  return absl::OkStatus();
}

absl::Status UdpWireStream::Abort(absl::Status status) {
  if (status.ok()) {
    return absl::InvalidArgumentError("Abort status must be non-OK");
  }
  bool upgrade = false;
  {
    thread::MutexLock lock(&state_->mu);
    if (state_->finished || state_->local_end == UdpEnd::kAbort) {
      return absl::OkStatus();
    }
    upgrade = state_->local_end == UdpEnd::kHalfClose || !state_->open;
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

absl::Status UdpWireStream::SetDeadline(absl::Time deadline) {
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

absl::Time UdpWireStream::deadline() const {
  thread::MutexLock lock(&state_->mu);
  return state_->deadline;
}

absl::Status UdpWireStream::GetStatus() const {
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

std::optional<data::ByteMap> UdpWireStream::GetTrailers() const {
  thread::MutexLock lock(&state_->mu);
  return state_->trailers;
}

std::string UdpWireStream::GetId() const {
  return state_->id;
}

void* absl_nullable UdpWireStream::GetImpl() const {
  return nullptr;
}

bool UdpWireStream::reliable() const {
  thread::MutexLock lock(&state_->mu);
  return state_->effective_reliable;
}

bool UdpWireStream::compact_envelopes() const {
  thread::MutexLock lock(&state_->mu);
  return state_->effective_compact;
}

// --- UdpWireServer ---

struct UdpWireServer::State final : public UdpWireServer,
                                    public a11::Factory<UdpWireServer::State> {
  friend class a11::Factory<UdpWireServer::State>;

  struct ServerSocketBox {
    uv_udp_t handle{};
    std::weak_ptr<State> server;
  };

  ~State() { (void)Stop(); }

  std::shared_ptr<State> SharedSelf() {
    return std::static_pointer_cast<State>(shared_from_this());
  }

  static void OnSocketClosed(uv_handle_t* absl_nonnull handle) {
    auto* box = static_cast<ServerSocketBox*>(handle->data);
    delete box;
  }

  static void OnAlloc(uv_handle_t* absl_nonnull handle,
                      size_t /*suggested_size*/, uv_buf_t* absl_nonnull buf) {
    auto* box = static_cast<ServerSocketBox*>(handle->data);
    if (box == nullptr) {
      buf->base = nullptr;
      buf->len = 0;
      return;
    }
    std::shared_ptr<State> server = box->server.lock();
    if (server == nullptr) {
      buf->base = nullptr;
      buf->len = 0;
      return;
    }
    const std::span<char> span =
        server->read_scratch.Prepare(kUdpReadBufferBytes);
    buf->base = span.data();
    buf->len = static_cast<decltype(buf->len)>(span.size());
  }

  static void OnUdpRecv(uv_udp_t* absl_nonnull handle, ssize_t nread,
                        const uv_buf_t* absl_nonnull /*buf*/,
                        const struct sockaddr* absl_nullable addr,
                        unsigned flags) {
    auto* box = static_cast<ServerSocketBox*>(handle->data);
    if (box == nullptr) {
      return;
    }
    std::shared_ptr<State> server = box->server.lock();
    if (server == nullptr) {
      return;
    }
    if (nread <= 0 || addr == nullptr || (flags & UV_UDP_PARTIAL) != 0) {
      return;
    }
    if (!server->read_scratch.Commit(static_cast<size_t>(nread)).ok()) {
      return;
    }
    server->HandleDatagramOnLoop(server->read_scratch.bytes(), addr);
  }

  void HandleDatagramOnLoop(std::string_view datagram,
                            const struct sockaddr* absl_nonnull addr) {
    if (socket_box == nullptr) {
      return;
    }
    UdpPacketHeader header;
    std::string_view payload;
    if (!ParseUdpHeader(datagram, &header, &payload)) {
      return;
    }
    if (header.conn_id == 0) {
      return;
    }
    const std::optional<PeerKey> peer_key = MakePeerKey(addr, header.conn_id);
    if (!peer_key.has_value()) {
      return;
    }
    const auto it = sessions.find(*peer_key);
    if (it != sessions.end()) {
      it->second->OnDatagramOnLoop(header, payload);
      return;
    }

    // Only accept new sessions on SYN (or unreliable DATA if SYN was missed).
    const bool is_syn = (header.flags & kFlagSyn) != 0;
    const bool is_unreliable_data =
        (header.flags & kFlagData) != 0 && (header.flags & kFlagReliable) == 0;
    if (!is_syn && !is_unreliable_data) {
      return;
    }

    std::shared_ptr<UdpIoLoop> active_loop;
    {
      thread::MutexLock lock(&mu);
      if (!running || io_loop == nullptr) {
        return;
      }
      active_loop = io_loop;
    }

    const bool negotiated_reliable =
        udp_options.reliable && ((header.flags & kFlagReliable) != 0);
    const bool negotiated_compact = negotiated_reliable &&
                                    udp_options.compact_envelopes &&
                                    ((header.flags & kFlagCompact) != 0);
    const size_t client_mtu =
        is_syn
            ? std::clamp<size_t>(header.window_or_mtu, kMinUdpMtuPayloadBytes,
                                 kMaxUdpMtuPayloadBytes)
            : udp_options.mtu_payload_bytes;
    const size_t negotiated_mtu =
        std::min(udp_options.mtu_payload_bytes, client_mtu);

    UdpWireOptions session_udp_opts = udp_options;
    session_udp_opts.reliable = negotiated_reliable;
    session_udp_opts.compact_envelopes = negotiated_compact;
    session_udp_opts.mtu_payload_bytes = negotiated_mtu;

    auto stream_state = std::make_shared<UdpWireStream::State>(
        std::move(active_loop), NewStreamId("udp-"), UdpRole::kServer,
        /*value_host=*/"", /*value_port=*/0, header.conn_id, stream_options,
        session_udp_opts);

    sockaddr_storage peer_copy{};
    const size_t copy_len = addr->sa_family == AF_INET6 ? sizeof(sockaddr_in6)
                                                        : sizeof(sockaddr_in);
    std::memcpy(&peer_copy, addr, copy_len);

    std::weak_ptr<State> weak_server = SharedSelf();
    const PeerKey key_copy = *peer_key;
    std::weak_ptr<UdpWireStream::State> weak_stream = stream_state;

    auto send_fn = [weak_server, peer_copy](std::string out_datagram) {
      std::shared_ptr<State> srv = weak_server.lock();
      if (srv == nullptr || srv->socket_box == nullptr) {
        return;
      }
      SendRawDatagramOnLoop(
          &srv->socket_box->handle,
          reinterpret_cast<const struct sockaddr*>(&peer_copy),
          std::move(out_datagram));
    };
    auto detach_fn = [weak_server, key_copy, weak_stream]() {
      std::shared_ptr<State> srv = weak_server.lock();
      if (srv == nullptr) {
        return;
      }
      const auto found = srv->sessions.find(key_copy);
      if (found != srv->sessions.end()) {
        std::shared_ptr<UdpWireStream::State> locked = weak_stream.lock();
        if (locked == nullptr || found->second == locked) {
          srv->sessions.erase(found);
        }
      }
    };

    sessions.emplace(*peer_key, stream_state);
    stream_state->BeginServerSessionOnLoop(
        addr, negotiated_reliable, negotiated_compact, negotiated_mtu,
        std::move(send_fn), std::move(detach_fn));

    if (is_unreliable_data) {
      stream_state->OnDatagramOnLoop(header, payload);
    }

    absl::StatusOr<std::shared_ptr<UdpWireStream>> created =
        UdpWireStream::CreateShared(std::move(stream_state));
    if (!created.ok()) {
      return;
    }
    a11::Schedule(
        [callback = on_stream, stream = std::move(*created)]() mutable {
          (void)callback(std::move(stream)).Await();
        });
  }

  mutable thread::Mutex mu;
  const std::string bind_address;
  const std::uint16_t requested_port;
  const OnUdpStream on_stream;
  const WireStreamOptions stream_options;
  const UdpWireOptions udp_options;
  std::shared_ptr<UdpIoLoop> io_loop ABSL_GUARDED_BY(mu);
  std::uint16_t bound_port ABSL_GUARDED_BY(mu) = 0;
  bool running ABSL_GUARDED_BY(mu) = false;

  // Loop-thread-only state.
  ServerSocketBox* absl_nullable socket_box = nullptr;
  io::ReadBuffer read_scratch;
  absl::flat_hash_map<PeerKey, std::shared_ptr<UdpWireStream::State>> sessions;

 private:
  State(std::string value_bind_address, std::uint16_t value_port,
        OnUdpStream stream_callback, WireStreamOptions value_stream_options,
        UdpWireOptions value_udp_options)
      : bind_address(std::move(value_bind_address)),
        requested_port(value_port),
        on_stream(std::move(stream_callback)),
        stream_options(value_stream_options),
        udp_options(value_udp_options) {}

  absl::Status Initialize() {
    ABSL_ASSIGN_OR_RETURN(std::shared_ptr<UdpIoLoop> loop, UdpIoLoop::Create());
    {
      thread::MutexLock lock(&mu);
      io_loop = loop;
    }
    std::shared_ptr<State> self = SharedSelf();
    const absl::Status bound = loop->RunSync([self, loop]() -> absl::Status {
      auto* sbox = new ServerSocketBox{.handle = {}, .server = self};
      sbox->handle.data = sbox;
      const int init_rc = uv_udp_init(loop->raw_loop(), &sbox->handle);
      if (init_rc != 0) {
        delete sbox;
        return UvStatus(init_rc, "uv_udp_init server");
      }

      sockaddr_storage addr{};
      sockaddr_in addr4{};
      sockaddr_in6 addr6{};
      if (uv_ip4_addr(self->bind_address.c_str(),
                      static_cast<int>(self->requested_port), &addr4) == 0) {
        std::memcpy(&addr, &addr4, sizeof(addr4));
      } else if (uv_ip6_addr(self->bind_address.c_str(),
                             static_cast<int>(self->requested_port),
                             &addr6) == 0) {
        std::memcpy(&addr, &addr6, sizeof(addr6));
      } else {
        uv_close(reinterpret_cast<uv_handle_t*>(&sbox->handle),
                 &OnSocketClosed);
        return absl::InvalidArgumentError(
            absl::StrCat("Invalid UDP bind address: ", self->bind_address));
      }

      const int bind_rc = uv_udp_bind(
          &sbox->handle, reinterpret_cast<const struct sockaddr*>(&addr), 0);
      if (bind_rc != 0) {
        uv_close(reinterpret_cast<uv_handle_t*>(&sbox->handle),
                 &OnSocketClosed);
        return UvStatus(bind_rc, "uv_udp_bind server");
      }
      ConfigureUdpSocket(&sbox->handle);

      sockaddr_storage actual{};
      int actual_len = static_cast<int>(sizeof(actual));
      const int name_rc = uv_udp_getsockname(
          &sbox->handle, reinterpret_cast<struct sockaddr*>(&actual),
          &actual_len);
      if (name_rc != 0) {
        uv_close(reinterpret_cast<uv_handle_t*>(&sbox->handle),
                 &OnSocketClosed);
        return UvStatus(name_rc, "uv_udp_getsockname");
      }
      std::uint16_t resolved_port = 0;
      if (actual.ss_family == AF_INET) {
        resolved_port = static_cast<std::uint16_t>(
            ntohs(reinterpret_cast<const sockaddr_in*>(&actual)->sin_port));
      } else if (actual.ss_family == AF_INET6) {
        resolved_port = static_cast<std::uint16_t>(
            ntohs(reinterpret_cast<const sockaddr_in6*>(&actual)->sin6_port));
      } else {
        uv_close(reinterpret_cast<uv_handle_t*>(&sbox->handle),
                 &OnSocketClosed);
        return absl::InternalError("Unexpected UDP socket family");
      }

      const int recv_rc =
          uv_udp_recv_start(&sbox->handle, &OnAlloc, &OnUdpRecv);
      if (recv_rc != 0) {
        uv_close(reinterpret_cast<uv_handle_t*>(&sbox->handle),
                 &OnSocketClosed);
        return UvStatus(recv_rc, "uv_udp_recv_start server");
      }

      self->socket_box = sbox;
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

UdpWireServer::State* absl_nonnull UdpWireServer::state() {
  return static_cast<State*>(this);
}

const UdpWireServer::State* absl_nonnull UdpWireServer::state() const {
  return static_cast<const State*>(this);
}

absl::StatusOr<std::shared_ptr<UdpWireServer>> UdpWireServer::Create(
    std::string_view bind_address, std::uint16_t port, OnUdpStream on_stream,
    WireStreamOptions stream_options, UdpWireOptions udp_options) {
  if (bind_address.empty()) {
    return absl::InvalidArgumentError("UDP bind_address must not be empty");
  }
  if (!on_stream) {
    return absl::InvalidArgumentError("on_stream must be callable");
  }
  ABSL_RETURN_IF_ERROR(stream_options.Validate());
  ABSL_RETURN_IF_ERROR(udp_options.Validate());
  if (!udp_options.reliable) {
    udp_options.compact_envelopes = false;
  }
  ABSL_ASSIGN_OR_RETURN(
      std::shared_ptr<State> server,
      State::CreateShared(std::string(bind_address), port, std::move(on_stream),
                          stream_options, udp_options));
  return std::static_pointer_cast<UdpWireServer>(std::move(server));
}

absl::Status UdpWireServer::Stop() {
  std::shared_ptr<UdpIoLoop> loop_to_stop;
  {
    thread::MutexLock lock(&state()->mu);
    state()->running = false;
    state()->bound_port = 0;
    loop_to_stop = std::move(state()->io_loop);
  }
  if (loop_to_stop == nullptr) {
    return absl::OkStatus();
  }

  std::vector<std::shared_ptr<UdpWireStream::State>> active_sessions;
  State* raw_state = state();
  (void)loop_to_stop->RunSync([raw_state, &active_sessions]() -> absl::Status {
    active_sessions.reserve(raw_state->sessions.size());
    for (auto& [key, session] : raw_state->sessions) {
      (void)key;
      active_sessions.push_back(session);
    }
    raw_state->sessions.clear();
    // Send RST and close every active session's timer while the server socket
    // is still open, then close the server socket itself.
    for (const std::shared_ptr<UdpWireStream::State>& session :
         active_sessions) {
      session->detach_from_server = {};
      session->CloseOnLoop(/*send_rst=*/true, /*flush_ack=*/false);
    }
    raw_state->read_scratch.Release();
    if (raw_state->socket_box != nullptr) {
      State::ServerSocketBox* sbox = raw_state->socket_box;
      raw_state->socket_box = nullptr;
      (void)uv_udp_recv_stop(&sbox->handle);
      if (!uv_is_closing(reinterpret_cast<uv_handle_t*>(&sbox->handle))) {
        uv_close(reinterpret_cast<uv_handle_t*>(&sbox->handle),
                 &State::OnSocketClosed);
      }
    }
    return absl::OkStatus();
  });

  // Wake all waiting fibers on every stopped server stream.
  for (const std::shared_ptr<UdpWireStream::State>& session : active_sessions) {
    UdpWireStream::State::ForceAbort(session,
                                     absl::CancelledError("UDP server stopped"),
                                     /*can_communicate=*/false);
  }

  // Stop and join the server's dedicated libuv I/O thread cleanly.
  loop_to_stop->StopAndJoin();
  return absl::OkStatus();
}

std::uint16_t UdpWireServer::port() const {
  thread::MutexLock lock(&state()->mu);
  return state()->running ? state()->bound_port : 0;
}

bool UdpWireServer::running() const {
  thread::MutexLock lock(&state()->mu);
  return state()->running;
}

}  // namespace a11::net
