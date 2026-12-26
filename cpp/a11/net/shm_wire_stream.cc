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

#include "a11/net/shm_wire_stream.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cerrno>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <deque>
#include <functional>
#include <limits>
#include <memory>
#include <new>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

#include <absl/base/no_destructor.h>
#include <absl/base/nullability.h>
#include <absl/base/thread_annotations.h>
#include <absl/log/log.h>
#include <absl/status/status.h>
#include <absl/status/status_macros.h>
#include <absl/status/statusor.h>
#include <absl/strings/match.h>
#include <absl/strings/str_cat.h>
#include <absl/time/clock.h>
#include <absl/time/time.h>

#include "a11/concurrency/executor.h"
#include "a11/concurrency/future.h"
#include "a11/data/msgpack.h"
#include "a11/data/types.h"
#include "a11/factory.h"
#include "a11/io/bytes.h"
#include "a11/io/file.h"
#include "a11/net/internal/exception_guarded_callbacks.h"
#include "a11/net/wire_compact.h"
#include "a11/net/wire_stream.h"
#include "a11/obs/span.h"
#include "a11/obs/tracer.h"
#include "a11/uuid.h"
#include "thread/boost_primitives.h"

#if !defined(__EMSCRIPTEN__) && !defined(_WIN32)
#include <fcntl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#include <uv.h>
#endif

namespace a11::net {

namespace {

constexpr size_t kMaxAutoIoThreads = 8;
constexpr size_t kMaxExplicitIoThreads = 64;

}  // namespace

absl::Status ShmWireOptions::Validate() const {
  if (ring_bytes < kMinShmRingBytes || ring_bytes > kMaxShmRingBytes) {
    return absl::InvalidArgumentError(absl::StrCat(
        "ShmWireOptions::ring_bytes must be in [", kMinShmRingBytes, ", ",
        kMaxShmRingBytes, "], got ", ring_bytes));
  }
  if (connect_timeout <= absl::ZeroDuration()) {
    return absl::InvalidArgumentError(
        "ShmWireOptions::connect_timeout must be positive");
  }
  if (io_threads > kMaxExplicitIoThreads) {
    return absl::InvalidArgumentError(
        "ShmWireOptions::io_threads must not exceed 64");
  }
  return absl::OkStatus();
}

#if defined(__EMSCRIPTEN__) || defined(_WIN32)

struct ShmWireStream::State {};

ShmWireStream::ShmWireStream(std::shared_ptr<State> state)
    : state_(std::move(state)) {}

ShmWireStream::~ShmWireStream() = default;

absl::StatusOr<std::shared_ptr<ShmWireStream>> ShmWireStream::CreateClient(
    std::string_view /*socket_path*/, WireStreamOptions /*options*/,
    ShmWireOptions /*shm_options*/) {
  return absl::UnimplementedError(
      "ShmWireStream is only supported on POSIX hosts");
}

absl::StatusOr<
    std::pair<std::shared_ptr<ShmWireStream>, std::shared_ptr<ShmWireStream>>>
ShmWireStream::CreatePair(WireStreamOptions /*options*/,
                          ShmWireOptions /*shm_options*/) {
  return absl::UnimplementedError(
      "ShmWireStream is only supported on POSIX hosts");
}

absl::Status ShmWireStream::Send(data::WireMessage /*message*/) {
  return absl::UnimplementedError(
      "ShmWireStream is only supported on POSIX hosts");
}

a11::Task ShmWireStream::Start(OnMessage /*on_message*/, OnDone /*on_done*/) {
  return a11::FailedTask(absl::UnimplementedError(
      "ShmWireStream is only supported on POSIX hosts"));
}

a11::Task ShmWireStream::Accept(OnMessage /*on_message*/, OnDone /*on_done*/) {
  return a11::FailedTask(absl::UnimplementedError(
      "ShmWireStream is only supported on POSIX hosts"));
}

a11::Task ShmWireStream::StartEndpoint(bool /*accept*/,
                                       OnMessage /*on_message*/,
                                       OnDone /*on_done*/) {
  return a11::FailedTask(absl::UnimplementedError(
      "ShmWireStream is only supported on POSIX hosts"));
}

absl::Status ShmWireStream::HalfClose(data::ByteMap /*trailers*/) {
  return absl::UnimplementedError(
      "ShmWireStream is only supported on POSIX hosts");
}

a11::Task ShmWireStream::DrainOutgoingMessages() {
  return a11::FailedTask(absl::UnimplementedError(
      "ShmWireStream is only supported on POSIX hosts"));
}

a11::Task ShmWireStream::FlushOutgoingMessages() {
  return a11::FailedTask(absl::UnimplementedError(
      "ShmWireStream is only supported on POSIX hosts"));
}

absl::Status ShmWireStream::AbortLocal(absl::Status /*status*/) {
  return absl::UnimplementedError(
      "ShmWireStream is only supported on POSIX hosts");
}

absl::Status ShmWireStream::Abort(absl::Status /*status*/) {
  return absl::UnimplementedError(
      "ShmWireStream is only supported on POSIX hosts");
}

absl::Status ShmWireStream::SetDeadline(absl::Time /*deadline*/) {
  return absl::UnimplementedError(
      "ShmWireStream is only supported on POSIX hosts");
}

absl::Time ShmWireStream::deadline() const {
  return absl::InfiniteFuture();
}

absl::Status ShmWireStream::GetStatus() const {
  return absl::UnimplementedError(
      "ShmWireStream is only supported on POSIX hosts");
}

std::optional<data::ByteMap> ShmWireStream::GetTrailers() const {
  return std::nullopt;
}

std::string ShmWireStream::GetId() const {
  return {};
}

void* absl_nullable ShmWireStream::GetImpl() const {
  return nullptr;
}

bool ShmWireStream::compact_envelopes() const {
  return false;
}

size_t ShmWireStream::ring_capacity() const {
  return 0;
}

struct ShmWireServer::State final : public ShmWireServer {};

ShmWireServer::State* absl_nonnull ShmWireServer::state() {
  return static_cast<State*>(this);
}

const ShmWireServer::State* absl_nonnull ShmWireServer::state() const {
  return static_cast<const State*>(this);
}

absl::StatusOr<std::shared_ptr<ShmWireServer>> ShmWireServer::Create(
    std::string_view /*socket_path*/, OnShmStream /*on_stream*/,
    WireStreamOptions /*stream_options*/, ShmWireOptions /*shm_options*/) {
  return absl::UnimplementedError(
      "ShmWireServer is only supported on POSIX hosts");
}

absl::Status ShmWireServer::Stop() {
  return absl::OkStatus();
}

std::string ShmWireServer::socket_path() const {
  return {};
}

bool ShmWireServer::running() const {
  return false;
}

size_t ShmWireServer::active_io_loops() const {
  return 0;
}

void* absl_nullable ShmWireServer::GetImpl() const {
  return nullptr;
}

#else  // POSIX (macOS / Linux)

namespace {

constexpr size_t kCacheLineBytes = 64;
constexpr std::uint32_t kShmMagic = 0x53313141U;          // "A11S"
constexpr std::uint32_t kClientHelloMagic = 0x43313141U;  // "A11C"
constexpr std::uint32_t kShmVersion = 1U;
constexpr std::uint32_t kShmFlagCompactEnvelopes = 1U << 0;

constexpr size_t kFrameHeaderBytes = 8;
constexpr std::uint32_t kFrameFlagSingle = 0x00000000U;
constexpr std::uint32_t kFrameFlagChunkStart = 0x00000001U;
constexpr std::uint32_t kFrameFlagChunkCont = 0x00000002U;
constexpr std::uint32_t kFrameFlagChunkEnd = 0x00000004U;

constexpr size_t kClientHelloBytes = 20;
constexpr size_t kServerHelloBytes = 32;
constexpr int kListenBacklog = 511;
constexpr size_t kScratchRetainCeiling = 64 * 1024;
constexpr char kDoorbellData = 'D';
constexpr char kDoorbellSpace = 'S';

enum class ShmRole { kClient, kServer, kPair };
enum class ShmEnd { kNone, kHalfClose, kAbort };
enum class ClientPhase { kConnecting, kSendingHello, kReceivingHello, kActive };
enum class RingWaitStatus { kReady, kRemoteClosed, kFinished };

struct alignas(kCacheLineBytes) ShmLayoutHeader {
  std::uint32_t magic;
  std::uint32_t version;
  std::uint32_t flags;
  std::uint32_t reserved;
  std::uint64_t ring_capacity;
  std::atomic<std::uint32_t> peer_a_closed;
  std::atomic<std::uint32_t> peer_b_closed;
  std::atomic<std::uint32_t> peer_a_aborted;
  std::atomic<std::uint32_t> peer_b_aborted;
};

struct alignas(kCacheLineBytes) ShmRingControl {
  alignas(kCacheLineBytes) std::atomic<std::uint64_t> write_pos;
  alignas(kCacheLineBytes) std::atomic<std::uint64_t> read_pos;
  alignas(kCacheLineBytes) std::atomic<std::uint32_t> reader_sleeping;
  alignas(kCacheLineBytes) std::atomic<std::uint32_t> writer_sleeping;
};

static_assert(sizeof(ShmLayoutHeader) == kCacheLineBytes);
static_assert(sizeof(ShmRingControl) == 4 * kCacheLineBytes);
static_assert(std::atomic<std::uint32_t>::is_always_lock_free);
static_assert(std::atomic<std::uint64_t>::is_always_lock_free);

constexpr size_t kRingAToBOffset = sizeof(ShmLayoutHeader);
constexpr size_t kRingBToAOffset = kRingAToBOffset + sizeof(ShmRingControl);
constexpr size_t kShmDataOffset = kRingBToAOffset + sizeof(ShmRingControl);

size_t EffectiveRingCapacity(size_t requested) {
  return std::clamp<size_t>(std::bit_ceil(requested), kMinShmRingBytes,
                            kMaxShmRingBytes);
}

size_t TotalShmBytes(size_t ring_capacity) {
  return kShmDataOffset + 2 * ring_capacity;
}

absl::Status UvStatus(int code, std::string_view operation) {
  return absl::UnavailableError(
      absl::StrCat(operation, " failed: ", uv_strerror(code)));
}

void IgnoreSigPipeIfDefaulted() {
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
}

size_t ResolveAutoIoThreads() {
  const unsigned int hw = std::thread::hardware_concurrency();
  const size_t half = static_cast<size_t>(hw / 2U);
  return std::clamp<size_t>(half, 1, kMaxAutoIoThreads);
}

absl::Status ConfigureUnixSocket(int fd) {
  const int fd_flags = ::fcntl(fd, F_GETFD, 0);
  if (fd_flags < 0 || ::fcntl(fd, F_SETFD, fd_flags | FD_CLOEXEC) < 0) {
    return absl::ErrnoToStatus(errno, "fcntl(FD_CLOEXEC)");
  }
  const int fl_flags = ::fcntl(fd, F_GETFL, 0);
  if (fl_flags < 0 || ::fcntl(fd, F_SETFL, fl_flags | O_NONBLOCK) < 0) {
    return absl::ErrnoToStatus(errno, "fcntl(O_NONBLOCK)");
  }
#ifdef SO_NOSIGPIPE
  const int one = 1;
  if (::setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one)) < 0) {
    return absl::ErrnoToStatus(errno, "setsockopt(SO_NOSIGPIPE)");
  }
#endif
  return absl::OkStatus();
}

bool SameUser(int fd) {
#if defined(__APPLE__)
  uid_t uid = 0;
  gid_t gid = 0;
  return ::getpeereid(fd, &uid, &gid) == 0 && uid == ::geteuid();
#elif defined(__linux__)
  struct ucred credential{};
  socklen_t length = sizeof(credential);
  return ::getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &credential, &length) == 0 &&
         credential.uid == ::geteuid();
#else
  (void)fd;
  return false;
#endif
}

absl::StatusOr<std::pair<sockaddr_un, socklen_t>> MakeUnixAddress(
    std::string_view path) {
  sockaddr_un addr{};
  if (path.empty() || path.size() >= sizeof(addr.sun_path) ||
      absl::StrContains(path, '\0')) {
    return absl::InvalidArgumentError(
        "Unix domain socket path is empty, contains NUL, or exceeds sun_path");
  }
  addr.sun_family = AF_UNIX;
  std::memcpy(addr.sun_path, path.data(), path.size());
  addr.sun_path[path.size()] = '\0';
  const auto addr_len =
      static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + path.size() + 1);
  return std::make_pair(addr, addr_len);
}

void EncodeClientHello(bool compact, size_t ring_capacity,
                       std::array<char, kClientHelloBytes>* absl_nonnull out) {
  const std::span<char> buf(*out);
  io::StoreLittleEndian<std::uint32_t>(buf.subspan(0, 4), kClientHelloMagic);
  io::StoreLittleEndian<std::uint32_t>(buf.subspan(4, 4), kShmVersion);
  io::StoreLittleEndian<std::uint32_t>(buf.subspan(8, 4),
                                       compact ? kShmFlagCompactEnvelopes : 0U);
  io::StoreLittleEndian<std::uint64_t>(
      buf.subspan(12, 8), static_cast<std::uint64_t>(ring_capacity));
}

struct ParsedClientHello {
  bool compact = true;
  size_t ring_capacity = kDefaultShmRingBytes;
};

absl::StatusOr<ParsedClientHello> DecodeClientHello(std::string_view bytes) {
  if (bytes.size() != kClientHelloBytes) {
    return absl::InvalidArgumentError("Malformed SHM client hello size");
  }
  const std::uint32_t magic =
      io::LoadLittleEndian<std::uint32_t>(bytes.substr(0, 4));
  if (magic != kClientHelloMagic) {
    return absl::InvalidArgumentError("Invalid SHM client hello magic");
  }
  const std::uint32_t version =
      io::LoadLittleEndian<std::uint32_t>(bytes.substr(4, 4));
  if (version != kShmVersion) {
    return absl::InvalidArgumentError(
        absl::StrCat("Unsupported SHM wire version: ", version));
  }
  const std::uint32_t flags =
      io::LoadLittleEndian<std::uint32_t>(bytes.substr(8, 4));
  const std::uint64_t requested =
      io::LoadLittleEndian<std::uint64_t>(bytes.substr(12, 8));
  if (requested < kMinShmRingBytes || requested > kMaxShmRingBytes ||
      !std::has_single_bit(requested)) {
    return absl::InvalidArgumentError("Invalid SHM client ring capacity");
  }
  return ParsedClientHello{
      .compact = (flags & kShmFlagCompactEnvelopes) != 0U,
      .ring_capacity = static_cast<size_t>(requested),
  };
}

void EncodeServerHello(bool compact, size_t ring_capacity, size_t total_bytes,
                       std::array<char, kServerHelloBytes>* absl_nonnull out) {
  const std::span<char> buf(*out);
  io::StoreLittleEndian<std::uint32_t>(buf.subspan(0, 4), kShmMagic);
  io::StoreLittleEndian<std::uint32_t>(buf.subspan(4, 4), kShmVersion);
  io::StoreLittleEndian<std::uint32_t>(buf.subspan(8, 4),
                                       compact ? kShmFlagCompactEnvelopes : 0U);
  io::StoreLittleEndian<std::uint32_t>(buf.subspan(12, 4), 0U);
  io::StoreLittleEndian<std::uint64_t>(
      buf.subspan(16, 8), static_cast<std::uint64_t>(ring_capacity));
  io::StoreLittleEndian<std::uint64_t>(buf.subspan(24, 8),
                                       static_cast<std::uint64_t>(total_bytes));
}

struct ParsedServerHello {
  bool compact = true;
  size_t ring_capacity = kDefaultShmRingBytes;
  size_t total_bytes = 0;
};

absl::StatusOr<ParsedServerHello> DecodeServerHello(std::string_view bytes) {
  if (bytes.size() != kServerHelloBytes) {
    return absl::InvalidArgumentError("Malformed SHM server hello size");
  }
  const std::uint32_t magic =
      io::LoadLittleEndian<std::uint32_t>(bytes.substr(0, 4));
  if (magic != kShmMagic) {
    return absl::InvalidArgumentError("Invalid SHM server hello magic");
  }
  const std::uint32_t version =
      io::LoadLittleEndian<std::uint32_t>(bytes.substr(4, 4));
  if (version != kShmVersion) {
    return absl::InvalidArgumentError(
        absl::StrCat("Unsupported SHM server version: ", version));
  }
  const std::uint32_t flags =
      io::LoadLittleEndian<std::uint32_t>(bytes.substr(8, 4));
  const std::uint64_t ring_cap =
      io::LoadLittleEndian<std::uint64_t>(bytes.substr(16, 8));
  const std::uint64_t total =
      io::LoadLittleEndian<std::uint64_t>(bytes.substr(24, 8));
  if (ring_cap < kMinShmRingBytes || ring_cap > kMaxShmRingBytes ||
      !std::has_single_bit(ring_cap)) {
    return absl::InvalidArgumentError("Invalid SHM server ring capacity");
  }
  const size_t cap = static_cast<size_t>(ring_cap);
  if (total != static_cast<std::uint64_t>(TotalShmBytes(cap))) {
    return absl::InvalidArgumentError("SHM total size does not match layout");
  }
  return ParsedServerHello{
      .compact = (flags & kShmFlagCompactEnvelopes) != 0U,
      .ring_capacity = cap,
      .total_bytes = static_cast<size_t>(total),
  };
}

absl::Status SendHelloWithFd(
    int socket_fd, std::array<char, kServerHelloBytes>* absl_nonnull hello,
    int shm_fd) {
  struct iovec iov{};
  iov.iov_base = hello->data();
  iov.iov_len = hello->size();

  union {
    char buf[CMSG_SPACE(sizeof(int))];
    struct cmsghdr align;
  } control{};

  struct msghdr msg{};
  msg.msg_iov = &iov;
  msg.msg_iovlen = 1;
  msg.msg_control = control.buf;
  msg.msg_controllen =
      static_cast<decltype(msg.msg_controllen)>(CMSG_SPACE(sizeof(int)));

  struct cmsghdr* cmsg = CMSG_FIRSTHDR(&msg);
  if (cmsg == nullptr) {
    return absl::InternalError("Failed to build SCM_RIGHTS control header");
  }
  cmsg->cmsg_level = SOL_SOCKET;
  cmsg->cmsg_type = SCM_RIGHTS;
  cmsg->cmsg_len = static_cast<decltype(cmsg->cmsg_len)>(CMSG_LEN(sizeof(int)));
  std::memcpy(CMSG_DATA(cmsg), &shm_fd, sizeof(int));

  int flags = MSG_DONTWAIT;
#ifdef MSG_NOSIGNAL
  flags |= MSG_NOSIGNAL;
#endif
  ssize_t sent = -1;
  do {
    sent = ::sendmsg(socket_fd, &msg, flags);
  } while (sent < 0 && errno == EINTR);
  if (sent < 0) {
    return absl::ErrnoToStatus(errno, "sendmsg(SCM_RIGHTS)");
  }
  if (static_cast<size_t>(sent) != hello->size()) {
    return absl::UnavailableError("Short write sending SHM handshake");
  }
  return absl::OkStatus();
}

void InitializeShmLayout(char* absl_nonnull base, size_t ring_capacity,
                         bool compact) {
  auto* header = ::new (static_cast<void*>(base)) ShmLayoutHeader;
  header->magic = kShmMagic;
  header->version = kShmVersion;
  header->flags = compact ? kShmFlagCompactEnvelopes : 0U;
  header->reserved = 0U;
  header->ring_capacity = static_cast<std::uint64_t>(ring_capacity);
  header->peer_a_closed.store(0U, std::memory_order_relaxed);
  header->peer_b_closed.store(0U, std::memory_order_relaxed);
  header->peer_a_aborted.store(0U, std::memory_order_relaxed);
  header->peer_b_aborted.store(0U, std::memory_order_relaxed);

  auto init_ring = [](void* absl_nonnull ptr) {
    auto* ctrl = ::new (ptr) ShmRingControl;
    ctrl->write_pos.store(0U, std::memory_order_relaxed);
    ctrl->read_pos.store(0U, std::memory_order_relaxed);
    ctrl->reader_sleeping.store(0U, std::memory_order_relaxed);
    ctrl->writer_sleeping.store(0U, std::memory_order_relaxed);
  };
  init_ring(base + kRingAToBOffset);
  init_ring(base + kRingBToAOffset);
  std::atomic_thread_fence(std::memory_order_release);
}

void WriteRingBytes(char* absl_nonnull ring_data, size_t capacity,
                    std::uint64_t pos, const char* absl_nonnull src,
                    size_t len) {
  const size_t mask = capacity - 1;
  const size_t offset = static_cast<size_t>(pos & mask);
  const size_t first = std::min(len, capacity - offset);
  std::memcpy(ring_data + offset, src, first);
  if (first < len) {
    std::memcpy(ring_data, src + first, len - first);
  }
}

void ReadRingBytes(const char* absl_nonnull ring_data, size_t capacity,
                   std::uint64_t pos, char* absl_nonnull dst, size_t len) {
  const size_t mask = capacity - 1;
  const size_t offset = static_cast<size_t>(pos & mask);
  const size_t first = std::min(len, capacity - offset);
  std::memcpy(dst, ring_data + offset, first);
  if (first < len) {
    std::memcpy(dst + first, ring_data, len - first);
  }
}

void AppendRingBytes(const char* absl_nonnull ring_data, size_t capacity,
                     std::uint64_t pos, size_t len,
                     std::string* absl_nonnull out) {
  const size_t mask = capacity - 1;
  const size_t offset = static_cast<size_t>(pos & mask);
  const size_t first = std::min(len, capacity - offset);
  out->append(ring_data + offset, first);
  if (first < len) {
    out->append(ring_data, len - first);
  }
}

// One dedicated libuv event loop and thread for AF_UNIX control polls and
// listener acceptance.
class ShmIoLoop {
 public:
  static absl::StatusOr<std::shared_ptr<ShmIoLoop>> Create() {
    IgnoreSigPipeIfDefaulted();
    auto loop = std::shared_ptr<ShmIoLoop>(new ShmIoLoop());
    const int init_rc = uv_loop_init(&loop->loop_);
    if (init_rc != 0) {
      return UvStatus(init_rc, "uv_loop_init");
    }
    loop->async_.data = loop.get();
    const int async_rc =
        uv_async_init(&loop->loop_, &loop->async_, &ShmIoLoop::OnAsync);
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

  ~ShmIoLoop() { StopAndJoin(); }

  ShmIoLoop(const ShmIoLoop&) = delete;
  ShmIoLoop& operator=(const ShmIoLoop&) = delete;

  absl::Status Post(std::function<void()> work) {
    if (!work) {
      return absl::InvalidArgumentError("SHM loop work must be callable");
    }
    thread::MutexLock lock(&mu_);
    if (!running_ || stop_requested_ || async_closing_) {
      return absl::FailedPreconditionError("SHM I/O loop is stopped");
    }
    queue_.push_back(std::move(work));
    // Call uv_async_send under mu_ so DrainQueue cannot call uv_close(&async_)
    // or uv_loop_close(&loop_) concurrently with this send.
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
    {
      thread::MutexLock lock(&mu_);
      if (!stop_requested_ && running_ && !async_closing_) {
        stop_requested_ = true;
        (void)uv_async_send(&async_);
      }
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
  ShmIoLoop() = default;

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
    int close_rc = uv_loop_close(&loop_);
    if (close_rc == UV_EBUSY) {
      uv_walk(
          &loop_,
          [](uv_handle_t* absl_nonnull h, void* absl_nullable) {
            if (!uv_is_closing(h)) {
              uv_close(h, nullptr);
            }
          },
          nullptr);
      (void)uv_run(&loop_, UV_RUN_DEFAULT);
      close_rc = uv_loop_close(&loop_);
    }
    if (close_rc != 0) {
      LOG(WARNING) << "SHM uv_loop_close failed: " << uv_strerror(close_rc);
    }
  }

  static void OnAsync(uv_async_t* absl_nonnull handle) {
    auto* self = static_cast<ShmIoLoop*>(handle->data);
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
        if (batch.empty() && stop_requested_ && !async_closing_) {
          async_closing_ = true;
          should_close_async = true;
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
  bool async_closing_ ABSL_GUARDED_BY(mu_) = false;
};

// Lazy round-robin process-wide I/O loop pool for client and pair streams.
class ShmClientLoopPool {
 public:
  static ShmClientLoopPool& Instance() {
    static absl::NoDestructor<ShmClientLoopPool> pool;
    return *pool;
  }

  absl::StatusOr<std::shared_ptr<ShmIoLoop>> Acquire() {
    const size_t slot =
        next_.fetch_add(1, std::memory_order_relaxed) % max_loops_;
    thread::MutexLock lock(&mu_);
    if (loops_[slot] == nullptr) {
      ABSL_ASSIGN_OR_RETURN(loops_[slot], ShmIoLoop::Create());
    }
    return loops_[slot];
  }

 private:
  friend class absl::NoDestructor<ShmClientLoopPool>;

  ShmClientLoopPool()
      : max_loops_(ResolveAutoIoThreads()), loops_(max_loops_) {}

  const size_t max_loops_;
  std::atomic<size_t> next_{0};
  mutable thread::Mutex mu_;
  std::vector<std::shared_ptr<ShmIoLoop>> loops_ ABSL_GUARDED_BY(mu_);
};

}  // namespace

struct ShmWireStream::State : public std::enable_shared_from_this<State> {
  struct Outbound {
    data::WireMessage message;
    ShmEnd end = ShmEnd::kNone;
  };

  struct PollBox {
    uv_poll_t handle{};
    std::shared_ptr<State> state;
  };

  State(std::shared_ptr<ShmIoLoop> value_loop, std::string value_id,
        ShmRole value_role, int value_peer_index, std::string value_socket_path,
        WireStreamOptions value_options, ShmWireOptions value_shm_options)
      : io_loop(std::move(value_loop)),
        id(std::move(value_id)),
        role(value_role),
        peer_index(value_peer_index),
        socket_path(std::move(value_socket_path)),
        options(value_options),
        shm_options(value_shm_options),
        negotiated_compact(value_shm_options.compact_envelopes),
        deadline(value_options.deadline),
        startup_future(startup_promise.future()),
        drain_future(drain_promise.future()) {}

  ~State() {
    startup_promise.Abandon();
    drain_promise.Abandon();
    CloseControlFdNow();
    if (pending_received_shm_fd >= 0) {
      (void)::close(pending_received_shm_fd);
      pending_received_shm_fd = -1;
    }
    outbound_cv.SignalAll();
    data_cv.SignalAll();
    space_cv.SignalAll();
    timing_cv.SignalAll();
    flush_cv.SignalAll();
  }

  void SetControlFd(int fd) {
    thread::MutexLock lock(&fd_mu);
    if (control_fd >= 0) {
      (void)::close(control_fd);
    }
    control_fd = fd;
  }

  void CloseControlFdNow() {
    int fd_to_close = -1;
    {
      thread::MutexLock lock(&fd_mu);
      fd_to_close = std::exchange(control_fd, -1);
    }
    if (fd_to_close >= 0) {
      (void)::close(fd_to_close);
    }
  }

  // Attaches an already-mapped SharedMemory region. Must be called before
  // setting `open = true`.
  absl::Status AttachSharedMemory(io::SharedMemory region,
                                  size_t expected_ring_capacity,
                                  bool expected_compact) {
    const io::MutableBytes bytes = region.bytes();
    if (bytes.data() == nullptr ||
        bytes.size() != TotalShmBytes(expected_ring_capacity)) {
      return absl::InvalidArgumentError("Mapped SHM region size mismatch");
    }
    auto* hdr = std::launder(reinterpret_cast<ShmLayoutHeader*>(bytes.data()));
    if (hdr->magic != kShmMagic || hdr->version != kShmVersion ||
        hdr->ring_capacity !=
            static_cast<std::uint64_t>(expected_ring_capacity)) {
      return absl::InvalidArgumentError("Invalid SHM layout header");
    }
    const bool hdr_compact = (hdr->flags & kShmFlagCompactEnvelopes) != 0U;
    if (hdr_compact != expected_compact) {
      return absl::InvalidArgumentError("SHM header flags mismatch");
    }
    auto* ring_a = std::launder(
        reinterpret_cast<ShmRingControl*>(bytes.data() + kRingAToBOffset));
    auto* ring_b = std::launder(
        reinterpret_cast<ShmRingControl*>(bytes.data() + kRingBToAOffset));
    char* data_a = bytes.data() + kShmDataOffset;
    char* data_b = data_a + expected_ring_capacity;

    shm = std::move(region);
    header = hdr;
    if (peer_index == 0) {
      tx_ctrl = ring_a;
      rx_ctrl = ring_b;
      tx_data = data_a;
      rx_data = data_b;
      local_closed_flag = &hdr->peer_a_closed;
      local_aborted_flag = &hdr->peer_a_aborted;
      peer_closed_flag = &hdr->peer_b_closed;
      peer_aborted_flag = &hdr->peer_b_aborted;
    } else {
      tx_ctrl = ring_b;
      rx_ctrl = ring_a;
      tx_data = data_b;
      rx_data = data_a;
      local_closed_flag = &hdr->peer_b_closed;
      local_aborted_flag = &hdr->peer_b_aborted;
      peer_closed_flag = &hdr->peer_a_closed;
      peer_aborted_flag = &hdr->peer_a_aborted;
    }
    ring_capacity = expected_ring_capacity;
    effective_ring_capacity.store(expected_ring_capacity,
                                  std::memory_order_release);
    negotiated_compact.store(expected_compact, std::memory_order_release);
    return absl::OkStatus();
  }

  void SendDoorbell(char token) {
    bool peer_dead = false;
    {
      thread::MutexLock lock(&fd_mu);
      if (control_fd < 0) {
        return;
      }
      int flags = MSG_DONTWAIT;
#ifdef MSG_NOSIGNAL
      flags |= MSG_NOSIGNAL;
#endif
      ssize_t n = -1;
      do {
        n = ::send(control_fd, &token, 1, flags);
      } while (n < 0 && errno == EINTR);
      if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK) {
        peer_dead = true;
      }
    }
    if (peer_dead) {
      bool should_notify = false;
      {
        thread::MutexLock lock(&mu);
        if (!remote_eof) {
          remote_eof = true;
          doorbell_epoch.fetch_add(1, std::memory_order_release);
          should_notify = true;
        }
      }
      if (should_notify) {
        data_cv.SignalAll();
        space_cv.SignalAll();
      }
    }
  }

  // Loop-thread methods.
  static void OnPollClosed(uv_handle_t* absl_nonnull handle);
  static void OnPollEvent(uv_poll_t* absl_nonnull handle, int status,
                          int events);

  void BeginClientConnectOnLoop();
  void BeginReadyEndpointOnLoop();
  void StartPollOnLoop(int fd, int events);
  void HandleClientConnectWritableOnLoop();
  void TrySendClientHelloOnLoop();
  void TryRecvServerHelloOnLoop();
  void DrainDoorbellsOnLoop();
  void CloseControlOnLoop();
  void ScheduleFinishOffLoop(absl::Status error);

  // Fiber & data-plane methods.
  static void Notify(const std::shared_ptr<State>& state);
  static absl::Status EncodeMessageInto(const std::shared_ptr<State>& state,
                                        const data::WireMessage& message,
                                        std::string* absl_nonnull out);
  static absl::Status WriteFrameToRing(const std::shared_ptr<State>& state,
                                       std::string_view payload,
                                       std::uint32_t flags, bool is_abort);
  static absl::Status WriteEncodedToRing(const std::shared_ptr<State>& state,
                                         std::string_view encoded,
                                         bool is_abort);
  static bool TryFastWriteSingleFrame(const std::shared_ptr<State>& state,
                                      std::string_view payload);
  static RingWaitStatus WaitForRingData(const std::shared_ptr<State>& state,
                                        std::uint64_t read_pos, size_t needed,
                                        std::uint64_t* absl_nonnull out_write);
  static void AdvanceReadPos(const std::shared_ptr<State>& state,
                             std::uint64_t new_read_pos);
  static void DeliverClaimed(const std::shared_ptr<State>& state,
                             const data::WireMessage& message);
  static void Sender(const std::shared_ptr<State>& state);
  static void Receiver(const std::shared_ptr<State>& state);
  static void WatchTiming(const std::shared_ptr<State>& state);
  static void MarkActivity(const std::shared_ptr<State>& state);
  static void ForceAbort(const std::shared_ptr<State>& state,
                         absl::Status status, bool can_communicate = true,
                         bool defer_finish = false);
  static void MaybeFinish(const std::shared_ptr<State>& state);
  static void Finish(const std::shared_ptr<State>& state,
                     std::optional<absl::Status> terminal_error = std::nullopt);

  mutable thread::Mutex mu;
  mutable thread::Mutex fd_mu;
  thread::CondVar outbound_cv;
  thread::CondVar data_cv;
  thread::CondVar space_cv;
  thread::CondVar timing_cv;
  thread::CondVar flush_cv;

  const std::shared_ptr<ShmIoLoop> io_loop;
  const std::string id;
  const ShmRole role;
  const int peer_index;  // 0 = Peer A (server / pair.first), 1 = Peer B.
  const std::string socket_path;
  const WireStreamOptions options;
  const ShmWireOptions shm_options;

  // Immutable once `open == true` under `mu`.
  io::SharedMemory shm;
  ShmLayoutHeader* absl_nullable header = nullptr;
  ShmRingControl* absl_nullable tx_ctrl = nullptr;
  ShmRingControl* absl_nullable rx_ctrl = nullptr;
  char* absl_nullable tx_data = nullptr;
  const char* absl_nullable rx_data = nullptr;
  std::atomic<std::uint32_t>* absl_nullable local_closed_flag = nullptr;
  std::atomic<std::uint32_t>* absl_nullable local_aborted_flag = nullptr;
  std::atomic<std::uint32_t>* absl_nullable peer_closed_flag = nullptr;
  std::atomic<std::uint32_t>* absl_nullable peer_aborted_flag = nullptr;
  size_t ring_capacity = 0;

  std::atomic<bool> negotiated_compact{true};
  std::atomic<size_t> effective_ring_capacity{0};
  std::atomic<std::uint64_t> doorbell_epoch{0};

  // Serialized by `sending == true` across DeliverClaimed and Sender.
  CompactWireEncoder compact_encoder;
  std::string tx_scratch;
  // Owned exclusively by the single Receiver fiber.
  CompactWireDecoder compact_decoder;

  // Protected by `fd_mu`.
  int control_fd ABSL_GUARDED_BY(fd_mu) = -1;

  // Loop-thread-only state.
  PollBox* absl_nullable poll_box = nullptr;
  bool control_closed = false;
  ClientPhase client_phase = ClientPhase::kActive;
  std::array<char, kClientHelloBytes> client_hello_buf{};
  size_t client_hello_sent = 0;
  std::array<char, kServerHelloBytes> server_hello_buf{};
  size_t server_hello_received = 0;
  int pending_received_shm_fd = -1;

  // Shared state protected by `mu`.
  absl::Time deadline ABSL_GUARDED_BY(mu);
  absl::Time connect_deadline ABSL_GUARDED_BY(mu) = absl::InfiniteFuture();
  absl::Time last_activity ABSL_GUARDED_BY(mu) = absl::Now();
  OnMessage on_message ABSL_GUARDED_BY(mu);
  OnDone on_done ABSL_GUARDED_BY(mu);
  bool started ABSL_GUARDED_BY(mu) = false;
  bool open ABSL_GUARDED_BY(mu) = false;
  bool sending ABSL_GUARDED_BY(mu) = false;
  bool finished ABSL_GUARDED_BY(mu) = false;
  bool done_called ABSL_GUARDED_BY(mu) = false;
  bool receiver_done ABSL_GUARDED_BY(mu) = false;
  ShmEnd local_end ABSL_GUARDED_BY(mu) = ShmEnd::kNone;
  ShmEnd local_end_sent ABSL_GUARDED_BY(mu) = ShmEnd::kNone;
  bool remote_half_closed ABSL_GUARDED_BY(mu) = false;
  bool remote_aborted ABSL_GUARDED_BY(mu) = false;
  bool remote_eof ABSL_GUARDED_BY(mu) = false;
  absl::Status status ABSL_GUARDED_BY(mu);
  std::optional<data::ByteMap> trailers ABSL_GUARDED_BY(mu);
  bool has_pending_encoded ABSL_GUARDED_BY(mu) = false;
  std::string pending_encoded ABSL_GUARDED_BY(mu);
  std::deque<Outbound> outgoing ABSL_GUARDED_BY(mu);
  const a11::SharedPromise<a11::Unit> startup_promise;
  const a11::Task startup_future;
  const a11::SharedPromise<a11::Unit> drain_promise;
  const a11::Task drain_future;
  obs::Span span ABSL_GUARDED_BY(mu);
};

// --- ShmWireStream::State loop-thread methods ---

void ShmWireStream::State::OnPollClosed(uv_handle_t* absl_nonnull handle) {
  auto* box = static_cast<PollBox*>(handle->data);
  if (box != nullptr) {
    if (box->state != nullptr) {
      box->state->CloseControlFdNow();
    }
    delete box;
  }
}

void ShmWireStream::State::CloseControlOnLoop() {
  if (control_closed) {
    return;
  }
  control_closed = true;
  if (pending_received_shm_fd >= 0) {
    (void)::close(pending_received_shm_fd);
    pending_received_shm_fd = -1;
  }
  PollBox* box = poll_box;
  poll_box = nullptr;
  if (box == nullptr) {
    CloseControlFdNow();
    return;
  }
  (void)uv_poll_stop(&box->handle);
  if (!uv_is_closing(reinterpret_cast<uv_handle_t*>(&box->handle))) {
    uv_close(reinterpret_cast<uv_handle_t*>(&box->handle), &OnPollClosed);
  }
}

void ShmWireStream::State::ScheduleFinishOffLoop(absl::Status error) {
  std::shared_ptr<State> self = shared_from_this();
  a11::Schedule([state = std::move(self), error = std::move(error)]() mutable {
    Finish(state, std::move(error));
  });
}

void ShmWireStream::State::StartPollOnLoop(int fd, int events) {
  if (control_closed) {
    return;
  }
  if (poll_box == nullptr) {
    auto* box = new PollBox{.handle = {}, .state = shared_from_this()};
    box->handle.data = box;
    const int init_rc = uv_poll_init(io_loop->raw_loop(), &box->handle, fd);
    if (init_rc != 0) {
      delete box;
      CloseControlOnLoop();
      ScheduleFinishOffLoop(UvStatus(init_rc, "uv_poll_init"));
      return;
    }
    poll_box = box;
  }
  const int start_rc = uv_poll_start(&poll_box->handle, events, &OnPollEvent);
  if (start_rc != 0) {
    CloseControlOnLoop();
    ScheduleFinishOffLoop(UvStatus(start_rc, "uv_poll_start"));
  }
}

void ShmWireStream::State::OnPollEvent(uv_poll_t* absl_nonnull handle,
                                       int status, int events) {
  auto* box = static_cast<PollBox*>(handle->data);
  if (box == nullptr || box->state == nullptr) {
    return;
  }
  std::shared_ptr<State> state = box->state;
  if (state->control_closed) {
    return;
  }
  if (status < 0) {
    state->CloseControlOnLoop();
    state->ScheduleFinishOffLoop(UvStatus(status, "SHM control poll"));
    return;
  }
  switch (state->client_phase) {
    case ClientPhase::kConnecting:
      if ((events & (UV_WRITABLE | UV_READABLE | UV_DISCONNECT)) != 0) {
        state->HandleClientConnectWritableOnLoop();
      }
      return;
    case ClientPhase::kSendingHello:
      if ((events & (UV_WRITABLE | UV_DISCONNECT)) != 0) {
        state->TrySendClientHelloOnLoop();
      }
      return;
    case ClientPhase::kReceivingHello:
      if ((events & (UV_READABLE | UV_DISCONNECT)) != 0) {
        state->TryRecvServerHelloOnLoop();
      }
      return;
    case ClientPhase::kActive:
      if ((events & (UV_READABLE | UV_DISCONNECT)) != 0) {
        state->DrainDoorbellsOnLoop();
      }
      return;
  }
}

void ShmWireStream::State::HandleClientConnectWritableOnLoop() {
  int fd = -1;
  {
    thread::MutexLock lock(&fd_mu);
    fd = control_fd;
  }
  if (fd < 0) {
    return;
  }
  int err = 0;
  socklen_t err_len = sizeof(err);
  if (::getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &err_len) < 0) {
    const absl::Status st = absl::ErrnoToStatus(errno, "getsockopt(SO_ERROR)");
    CloseControlOnLoop();
    ScheduleFinishOffLoop(st);
    return;
  }
  if (err != 0) {
    const absl::Status st = absl::ErrnoToStatus(err, "AF_UNIX connect");
    CloseControlOnLoop();
    ScheduleFinishOffLoop(st);
    return;
  }
  if (!SameUser(fd)) {
    CloseControlOnLoop();
    ScheduleFinishOffLoop(
        absl::PermissionDeniedError("SHM server UID does not match client"));
    return;
  }
  client_phase = ClientPhase::kSendingHello;
  TrySendClientHelloOnLoop();
}

void ShmWireStream::State::TrySendClientHelloOnLoop() {
  int fd = -1;
  {
    thread::MutexLock lock(&fd_mu);
    fd = control_fd;
  }
  if (fd < 0) {
    return;
  }
  int flags = MSG_DONTWAIT;
#ifdef MSG_NOSIGNAL
  flags |= MSG_NOSIGNAL;
#endif
  while (client_hello_sent < client_hello_buf.size()) {
    ssize_t n = -1;
    do {
      n = ::send(fd, client_hello_buf.data() + client_hello_sent,
                 client_hello_buf.size() - client_hello_sent, flags);
    } while (n < 0 && errno == EINTR);
    if (n > 0) {
      client_hello_sent += static_cast<size_t>(n);
      continue;
    }
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
      StartPollOnLoop(fd, UV_WRITABLE | UV_DISCONNECT);
      return;
    }
    const absl::Status st =
        n == 0 ? absl::UnavailableError("SHM server closed during hello")
               : absl::ErrnoToStatus(errno, "send SHM client hello");
    CloseControlOnLoop();
    ScheduleFinishOffLoop(st);
    return;
  }
  client_phase = ClientPhase::kReceivingHello;
  StartPollOnLoop(fd, UV_READABLE | UV_DISCONNECT);
  TryRecvServerHelloOnLoop();
}

void ShmWireStream::State::TryRecvServerHelloOnLoop() {
  int fd = -1;
  {
    thread::MutexLock lock(&fd_mu);
    fd = control_fd;
  }
  if (fd < 0) {
    return;
  }
  while (server_hello_received < server_hello_buf.size()) {
    struct iovec iov{};
    iov.iov_base = server_hello_buf.data() + server_hello_received;
    iov.iov_len = server_hello_buf.size() - server_hello_received;

    union {
      char buf[CMSG_SPACE(sizeof(int) * 4)];
      struct cmsghdr align;
    } control{};

    struct msghdr msg{};
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = control.buf;
    msg.msg_controllen =
        static_cast<decltype(msg.msg_controllen)>(sizeof(control.buf));

    int flags = MSG_DONTWAIT;
#ifdef MSG_CMSG_CLOEXEC
    flags |= MSG_CMSG_CLOEXEC;
#endif
    ssize_t n = -1;
    do {
      n = ::recvmsg(fd, &msg, flags);
    } while (n < 0 && errno == EINTR);

    if (n < 0) {
      if (errno == EAGAIN || errno == EWOULDBLOCK) {
        return;
      }
      const absl::Status st =
          absl::ErrnoToStatus(errno, "recvmsg SHM server hello");
      CloseControlOnLoop();
      ScheduleFinishOffLoop(st);
      return;
    }
    if (n == 0) {
      CloseControlOnLoop();
      ScheduleFinishOffLoop(
          absl::UnavailableError("SHM server closed before sending handshake"));
      return;
    }
    if ((msg.msg_flags & MSG_CTRUNC) != 0) {
      CloseControlOnLoop();
      ScheduleFinishOffLoop(
          absl::InternalError("SHM SCM_RIGHTS control message truncated"));
      return;
    }

    for (struct cmsghdr* cmsg = CMSG_FIRSTHDR(&msg); cmsg != nullptr;
         cmsg = CMSG_NXTHDR(&msg, cmsg)) {
      if (cmsg->cmsg_level == SOL_SOCKET && cmsg->cmsg_type == SCM_RIGHTS) {
        const size_t hdr_len = static_cast<size_t>(CMSG_LEN(0));
        if (static_cast<size_t>(cmsg->cmsg_len) < hdr_len) {
          continue;
        }
        const size_t data_len = static_cast<size_t>(cmsg->cmsg_len) - hdr_len;
        const size_t fd_count = data_len / sizeof(int);
        const unsigned char* raw = CMSG_DATA(cmsg);
        for (size_t i = 0; i < fd_count; ++i) {
          int received_fd = -1;
          std::memcpy(&received_fd, raw + i * sizeof(int), sizeof(int));
          if (received_fd >= 0) {
            (void)::fcntl(received_fd, F_SETFD, FD_CLOEXEC);
            if (pending_received_shm_fd < 0) {
              pending_received_shm_fd = received_fd;
            } else {
              (void)::close(received_fd);
            }
          }
        }
      }
    }
    server_hello_received += static_cast<size_t>(n);
  }

  if (pending_received_shm_fd < 0) {
    CloseControlOnLoop();
    ScheduleFinishOffLoop(absl::InvalidArgumentError(
        "SHM server handshake missing SCM_RIGHTS descriptor"));
    return;
  }

  const absl::StatusOr<ParsedServerHello> parsed = DecodeServerHello(
      std::string_view(server_hello_buf.data(), server_hello_buf.size()));
  if (!parsed.ok()) {
    CloseControlOnLoop();
    ScheduleFinishOffLoop(parsed.status());
    return;
  }

  const int shm_fd = std::exchange(pending_received_shm_fd, -1);
  io::SharedMemoryHandle handle = io::SharedMemoryHandle::Adopt(
      shm_fd, parsed->total_bytes,
      io::SharedMemoryHandle::Extent::kGuaranteedStable);
  absl::StatusOr<io::SharedMemory> mapped =
      io::SharedMemory::Import(std::move(handle));
  if (!mapped.ok()) {
    CloseControlOnLoop();
    ScheduleFinishOffLoop(mapped.status());
    return;
  }
  const absl::Status attached = AttachSharedMemory(
      std::move(*mapped), parsed->ring_capacity, parsed->compact);
  if (!attached.ok()) {
    CloseControlOnLoop();
    ScheduleFinishOffLoop(attached);
    return;
  }

  client_phase = ClientPhase::kActive;
  {
    thread::MutexLock lock(&mu);
    if (finished) {
      CloseControlOnLoop();
      return;
    }
    open = true;
    last_activity = absl::Now();
  }
  outbound_cv.SignalAll();
  data_cv.SignalAll();
  timing_cv.SignalAll();
  (void)a11::ResolveTask(&startup_promise, absl::OkStatus());

  // Drain any doorbell byte that may have arrived immediately behind the hello.
  DrainDoorbellsOnLoop();
}

void ShmWireStream::State::DrainDoorbellsOnLoop() {
  int fd = -1;
  {
    thread::MutexLock lock(&fd_mu);
    fd = control_fd;
  }
  if (fd < 0) {
    return;
  }
  std::array<char, 256> scratch{};
  bool got_doorbell = false;
  bool got_eof = false;
  absl::Status read_error;
  for (;;) {
    ssize_t n = -1;
    do {
      n = ::recv(fd, scratch.data(), scratch.size(), MSG_DONTWAIT);
    } while (n < 0 && errno == EINTR);
    if (n > 0) {
      got_doorbell = true;
      continue;
    }
    if (n == 0) {
      got_eof = true;
      break;
    }
    if (errno == EAGAIN || errno == EWOULDBLOCK) {
      break;
    }
    read_error = absl::ErrnoToStatus(errno, "recv SHM doorbell");
    break;
  }

  if (got_doorbell) {
    {
      thread::MutexLock lock(&mu);
      doorbell_epoch.fetch_add(1, std::memory_order_release);
    }
    data_cv.SignalAll();
    space_cv.SignalAll();
  }
  if (got_eof) {
    CloseControlOnLoop();
    {
      thread::MutexLock lock(&mu);
      remote_eof = true;
      doorbell_epoch.fetch_add(1, std::memory_order_release);
    }
    data_cv.SignalAll();
    space_cv.SignalAll();
    return;
  }
  if (!read_error.ok()) {
    CloseControlOnLoop();
    ScheduleFinishOffLoop(std::move(read_error));
  }
}

void ShmWireStream::State::BeginClientConnectOnLoop() {
  if (control_closed) {
    return;
  }
  const absl::StatusOr<std::pair<sockaddr_un, socklen_t>> addr =
      MakeUnixAddress(socket_path);
  if (!addr.ok()) {
    ScheduleFinishOffLoop(addr.status());
    return;
  }
  const int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
  if (fd < 0) {
    ScheduleFinishOffLoop(absl::ErrnoToStatus(errno, "socket(AF_UNIX)"));
    return;
  }
  const absl::Status configured = ConfigureUnixSocket(fd);
  if (!configured.ok()) {
    (void)::close(fd);
    ScheduleFinishOffLoop(configured);
    return;
  }
  SetControlFd(fd);
  EncodeClientHello(shm_options.compact_envelopes,
                    EffectiveRingCapacity(shm_options.ring_bytes),
                    &client_hello_buf);
  client_hello_sent = 0;
  server_hello_received = 0;

  int rc = -1;
  do {
    rc = ::connect(fd, reinterpret_cast<const struct sockaddr*>(&addr->first),
                   addr->second);
  } while (rc < 0 && errno == EINTR);

  if (rc == 0) {
    if (!SameUser(fd)) {
      CloseControlOnLoop();
      ScheduleFinishOffLoop(
          absl::PermissionDeniedError("SHM server UID does not match client"));
      return;
    }
    client_phase = ClientPhase::kSendingHello;
    TrySendClientHelloOnLoop();
    return;
  }
  if (errno == EINPROGRESS || errno == EAGAIN) {
    client_phase = ClientPhase::kConnecting;
    StartPollOnLoop(fd, UV_WRITABLE | UV_DISCONNECT);
    return;
  }
  const absl::Status err = absl::ErrnoToStatus(errno, "connect(AF_UNIX)");
  CloseControlOnLoop();
  ScheduleFinishOffLoop(err);
}

void ShmWireStream::State::BeginReadyEndpointOnLoop() {
  if (control_closed) {
    ScheduleFinishOffLoop(absl::UnavailableError("SHM control socket closed"));
    return;
  }
  int fd = -1;
  {
    thread::MutexLock lock(&fd_mu);
    fd = control_fd;
  }
  if (fd < 0) {
    ScheduleFinishOffLoop(absl::UnavailableError("SHM control socket closed"));
    return;
  }
  client_phase = ClientPhase::kActive;
  StartPollOnLoop(fd, UV_READABLE | UV_DISCONNECT);
  if (control_closed) {
    return;
  }
  {
    thread::MutexLock lock(&mu);
    open = true;
    last_activity = absl::Now();
  }
  outbound_cv.SignalAll();
  data_cv.SignalAll();
  timing_cv.SignalAll();
  (void)a11::ResolveTask(&startup_promise, absl::OkStatus());
  DrainDoorbellsOnLoop();
}

// --- ShmWireStream::State fiber & data-plane methods ---

void ShmWireStream::State::Notify(const std::shared_ptr<State>& state) {
  state->outbound_cv.SignalAll();
  state->data_cv.SignalAll();
  state->space_cv.SignalAll();
  state->timing_cv.SignalAll();
  state->flush_cv.SignalAll();
}

absl::Status ShmWireStream::State::EncodeMessageInto(
    const std::shared_ptr<State>& state, const data::WireMessage& message,
    std::string* absl_nonnull out) {
  out->clear();
  if (state->negotiated_compact.load(std::memory_order_acquire)) {
    ABSL_RETURN_IF_ERROR(state->compact_encoder.EncodeInto(message, out));
  } else {
    A11_CREATE_OR_RETURN(auto writer, data::MsgpackWriter::Create(out));
    const size_t exact_size = message.EncodedMsgpackSize();
    if (!writer->Reserve(exact_size)) {
      return absl::OutOfRangeError("Encoded WireMessage is too large");
    }
    ABSL_RETURN_IF_ERROR(message.ToMsgpackInto(&*writer));
  }
  if (out->size() > state->options.max_single_message_size) {
    return absl::OutOfRangeError(
        "Encoded WireMessage exceeds max_single_message_size");
  }
  return absl::OkStatus();
}

bool ShmWireStream::State::TryFastWriteSingleFrame(
    const std::shared_ptr<State>& state, std::string_view payload) {
  const size_t cap = state->ring_capacity;
  const size_t max_single = (cap / 2) - kFrameHeaderBytes;
  if (payload.size() > max_single) {
    return false;
  }
  const size_t total = kFrameHeaderBytes + payload.size();
  const std::uint64_t w =
      state->tx_ctrl->write_pos.load(std::memory_order_relaxed);
  const std::uint64_t r =
      state->tx_ctrl->read_pos.load(std::memory_order_acquire);
  if (cap - static_cast<size_t>(w - r) < total) {
    return false;
  }
  std::array<char, kFrameHeaderBytes> hdr{};
  io::StoreBigEndian<std::uint32_t>(std::span<char>(hdr.data(), 4),
                                    static_cast<std::uint32_t>(payload.size()));
  io::StoreBigEndian<std::uint32_t>(std::span<char>(hdr.data() + 4, 4),
                                    kFrameFlagSingle);
  WriteRingBytes(state->tx_data, cap, w, hdr.data(), hdr.size());
  if (!payload.empty()) {
    WriteRingBytes(state->tx_data, cap, w + kFrameHeaderBytes, payload.data(),
                   payload.size());
  }
  state->tx_ctrl->write_pos.store(w + static_cast<std::uint64_t>(total),
                                  std::memory_order_seq_cst);
  if (state->tx_ctrl->reader_sleeping.load(std::memory_order_seq_cst) != 0U &&
      state->tx_ctrl->reader_sleeping.exchange(0U, std::memory_order_seq_cst) !=
          0U) {
    state->SendDoorbell(kDoorbellData);
  }
  return true;
}

absl::Status ShmWireStream::State::WriteFrameToRing(
    const std::shared_ptr<State>& state, std::string_view payload,
    std::uint32_t flags, bool is_abort) {
  const size_t cap = state->ring_capacity;
  const size_t total = kFrameHeaderBytes + payload.size();
  if (total > cap) {
    return absl::InternalError("SHM frame exceeds ring capacity");
  }
  const std::uint64_t w =
      state->tx_ctrl->write_pos.load(std::memory_order_relaxed);
  const absl::Time abort_deadline = is_abort
                                        ? (absl::Now() + absl::Milliseconds(50))
                                        : absl::InfiniteFuture();

  bool armed = false;
  for (;;) {
    const std::uint64_t r =
        state->tx_ctrl->read_pos.load(std::memory_order_acquire);
    if (cap - static_cast<size_t>(w - r) >= total) {
      if (armed) {
        state->tx_ctrl->writer_sleeping.store(0U, std::memory_order_relaxed);
      }
      break;
    }
    const std::uint64_t epoch =
        state->doorbell_epoch.load(std::memory_order_acquire);
    state->tx_ctrl->writer_sleeping.store(1U, std::memory_order_seq_cst);
    armed = true;
    const std::uint64_t r2 =
        state->tx_ctrl->read_pos.load(std::memory_order_seq_cst);
    if (cap - static_cast<size_t>(w - r2) >= total) {
      state->tx_ctrl->writer_sleeping.store(0U, std::memory_order_relaxed);
      break;
    }
    thread::MutexLock lock(&state->mu);
    if (state->finished) {
      state->tx_ctrl->writer_sleeping.store(0U, std::memory_order_relaxed);
      return absl::CancelledError("SHM stream finished while writing");
    }
    if (!is_abort && state->local_end == ShmEnd::kAbort) {
      state->tx_ctrl->writer_sleeping.store(0U, std::memory_order_relaxed);
      return absl::AbortedError("SHM stream aborted locally while writing");
    }
    const bool peer_aborted =
        state->peer_aborted_flag->load(std::memory_order_acquire) != 0U;
    if (state->remote_eof || peer_aborted) {
      state->tx_ctrl->writer_sleeping.store(0U, std::memory_order_relaxed);
      return absl::UnavailableError("SHM peer disconnected while writing");
    }
    if (is_abort && absl::Now() >= abort_deadline) {
      state->tx_ctrl->writer_sleeping.store(0U, std::memory_order_relaxed);
      return absl::DeadlineExceededError("Timed out writing SHM abort frame");
    }
    if (state->doorbell_epoch.load(std::memory_order_relaxed) != epoch) {
      continue;
    }
    if (is_abort) {
      state->space_cv.WaitWithDeadline(&state->mu, abort_deadline);
    } else {
      state->space_cv.Wait(&state->mu);
    }
  }

  std::array<char, kFrameHeaderBytes> hdr{};
  io::StoreBigEndian<std::uint32_t>(std::span<char>(hdr.data(), 4),
                                    static_cast<std::uint32_t>(payload.size()));
  io::StoreBigEndian<std::uint32_t>(std::span<char>(hdr.data() + 4, 4), flags);
  WriteRingBytes(state->tx_data, cap, w, hdr.data(), hdr.size());
  if (!payload.empty()) {
    WriteRingBytes(state->tx_data, cap, w + kFrameHeaderBytes, payload.data(),
                   payload.size());
  }
  state->tx_ctrl->write_pos.store(w + static_cast<std::uint64_t>(total),
                                  std::memory_order_seq_cst);
  if (state->tx_ctrl->reader_sleeping.load(std::memory_order_seq_cst) != 0U &&
      state->tx_ctrl->reader_sleeping.exchange(0U, std::memory_order_seq_cst) !=
          0U) {
    state->SendDoorbell(kDoorbellData);
  }
  return absl::OkStatus();
}

absl::Status ShmWireStream::State::WriteEncodedToRing(
    const std::shared_ptr<State>& state, std::string_view encoded,
    bool is_abort) {
  const size_t max_single = (state->ring_capacity / 2) - kFrameHeaderBytes;
  if (encoded.size() <= max_single) {
    return WriteFrameToRing(state, encoded, kFrameFlagSingle, is_abort);
  }
  const size_t chunk_size = state->ring_capacity / 4;
  size_t offset = 0;
  while (offset < encoded.size()) {
    const size_t len = std::min(chunk_size, encoded.size() - offset);
    std::uint32_t flags = kFrameFlagChunkCont;
    if (offset == 0) {
      flags = kFrameFlagChunkStart;
    } else if (offset + len == encoded.size()) {
      flags = kFrameFlagChunkEnd;
    }
    ABSL_RETURN_IF_ERROR(
        WriteFrameToRing(state, encoded.substr(offset, len), flags, is_abort));
    offset += len;
  }
  return absl::OkStatus();
}

RingWaitStatus ShmWireStream::State::WaitForRingData(
    const std::shared_ptr<State>& state, std::uint64_t read_pos, size_t needed,
    std::uint64_t* absl_nonnull out_write) {
  const std::uint64_t needed_u64 = static_cast<std::uint64_t>(needed);
  bool armed = false;
  for (;;) {
    const std::uint64_t w =
        state->rx_ctrl->write_pos.load(std::memory_order_acquire);
    if (w - read_pos >= needed_u64) {
      if (armed) {
        state->rx_ctrl->reader_sleeping.store(0U, std::memory_order_relaxed);
      }
      *out_write = w;
      return RingWaitStatus::kReady;
    }
    const std::uint64_t epoch =
        state->doorbell_epoch.load(std::memory_order_acquire);
    state->rx_ctrl->reader_sleeping.store(1U, std::memory_order_seq_cst);
    armed = true;
    const std::uint64_t w2 =
        state->rx_ctrl->write_pos.load(std::memory_order_seq_cst);
    if (w2 - read_pos >= needed_u64) {
      state->rx_ctrl->reader_sleeping.store(0U, std::memory_order_relaxed);
      *out_write = w2;
      return RingWaitStatus::kReady;
    }
    thread::MutexLock lock(&state->mu);
    if (state->finished) {
      state->rx_ctrl->reader_sleeping.store(0U, std::memory_order_relaxed);
      return RingWaitStatus::kFinished;
    }
    const bool peer_aborted =
        state->peer_aborted_flag->load(std::memory_order_acquire) != 0U;
    if (state->remote_eof || peer_aborted) {
      const std::uint64_t w3 =
          state->rx_ctrl->write_pos.load(std::memory_order_acquire);
      if (w3 - read_pos >= needed_u64) {
        state->rx_ctrl->reader_sleeping.store(0U, std::memory_order_relaxed);
        *out_write = w3;
        return RingWaitStatus::kReady;
      }
      state->rx_ctrl->reader_sleeping.store(0U, std::memory_order_relaxed);
      return RingWaitStatus::kRemoteClosed;
    }
    if (state->doorbell_epoch.load(std::memory_order_relaxed) != epoch) {
      continue;
    }
    state->data_cv.Wait(&state->mu);
  }
}

void ShmWireStream::State::AdvanceReadPos(const std::shared_ptr<State>& state,
                                          std::uint64_t new_read_pos) {
  state->rx_ctrl->read_pos.store(new_read_pos, std::memory_order_seq_cst);
  if (state->rx_ctrl->writer_sleeping.load(std::memory_order_seq_cst) != 0U &&
      state->rx_ctrl->writer_sleeping.exchange(0U, std::memory_order_seq_cst) !=
          0U) {
    state->SendDoorbell(kDoorbellSpace);
  }
}

void ShmWireStream::State::DeliverClaimed(const std::shared_ptr<State>& state,
                                          const data::WireMessage& message) {
  absl::Status failure = EncodeMessageInto(state, message, &state->tx_scratch);
  bool handed_to_sender = false;
  if (failure.ok()) {
    if (!TryFastWriteSingleFrame(state, state->tx_scratch)) {
      handed_to_sender = true;
    }
  }
  if (!handed_to_sender &&
      state->tx_scratch.capacity() > kScratchRetainCeiling) {
    state->tx_scratch.clear();
    io::DetachExcessCapacity(state->tx_scratch, kScratchRetainCeiling);
  }

  bool wake_outbound = false;
  {
    thread::MutexLock lock(&state->mu);
    if (handed_to_sender) {
      state->pending_encoded = std::move(state->tx_scratch);
      state->tx_scratch.clear();
      state->has_pending_encoded = true;
    }
    state->sending = false;
    wake_outbound = state->has_pending_encoded || !state->outgoing.empty();
  }
  if (wake_outbound) {
    state->outbound_cv.SignalAll();
  }
  state->flush_cv.SignalAll();
  if (!failure.ok()) {
    a11::Schedule([state, failure = std::move(failure)]() mutable {
      Finish(state, std::move(failure));
    });
    return;
  }
  if (!handed_to_sender) {
    MarkActivity(state);
  }
}

void ShmWireStream::State::Sender(const std::shared_ptr<State>& state) {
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
        wake_outbound =
            state_->has_pending_encoded || !state_->outgoing.empty();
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
    bool send_preencoded = false;
    std::string preencoded;
    Outbound outbound;
    {
      thread::MutexLock lock(&state->mu);
      while (!state->finished &&
             !(state->started && state->open && !state->sending &&
               (state->has_pending_encoded || !state->outgoing.empty()))) {
        state->outbound_cv.Wait(&state->mu);
      }
      if (state->finished) {
        return;
      }
      state->sending = true;
      if (state->has_pending_encoded) {
        send_preencoded = true;
        preencoded = std::move(state->pending_encoded);
        state->pending_encoded.clear();
        state->has_pending_encoded = false;
      } else {
        outbound = std::move(state->outgoing.front());
        state->outgoing.pop_front();
      }
    }

    const Claim claim(state);
    absl::Status write_status;
    if (send_preencoded) {
      write_status = WriteEncodedToRing(state, preencoded, /*is_abort=*/false);
    } else {
      const absl::Status encoded =
          EncodeMessageInto(state, outbound.message, &state->tx_scratch);
      if (!encoded.ok()) {
        Finish(state, encoded);
        return;
      }
      write_status = WriteEncodedToRing(state, state->tx_scratch,
                                        outbound.end == ShmEnd::kAbort);
      if (state->tx_scratch.capacity() > kScratchRetainCeiling) {
        state->tx_scratch.clear();
        io::DetachExcessCapacity(state->tx_scratch, kScratchRetainCeiling);
      }
    }

    if (!write_status.ok()) {
      if (absl::IsAborted(write_status)) {
        // Interrupted mid-write by a local Abort() while ring was full.
        state->local_aborted_flag->store(1U, std::memory_order_release);
        state->SendDoorbell(kDoorbellData);
        Finish(state);
        return;
      }
      if (absl::IsUnavailable(write_status)) {
        // Peer disconnected or aborted while writing; let Receiver drain any
        // peer abort status first if Receiver is still running.
        bool receiver_already_done = false;
        {
          thread::MutexLock lock(&state->mu);
          receiver_already_done = state->receiver_done;
        }
        if (receiver_already_done) {
          Finish(state, std::move(write_status));
        }
        return;
      }
      if (!send_preencoded && outbound.end == ShmEnd::kAbort) {
        // Timed out writing abort frame into a stalled ring; signal peer via
        // shared header flag + socket close and finish locally.
        state->local_aborted_flag->store(1U, std::memory_order_release);
        state->SendDoorbell(kDoorbellData);
        Finish(state);
        return;
      }
      Finish(state, std::move(write_status));
      return;
    }

    MarkActivity(state);
    if (!send_preencoded && outbound.end != ShmEnd::kNone) {
      if (outbound.end == ShmEnd::kHalfClose) {
        state->local_closed_flag->store(1U, std::memory_order_release);
      } else if (outbound.end == ShmEnd::kAbort) {
        state->local_aborted_flag->store(1U, std::memory_order_release);
      }
      {
        thread::MutexLock lock(&state->mu);
        if (state->finished) {
          return;
        }
        state->local_end_sent = outbound.end;
      }
      if (outbound.end == ShmEnd::kHalfClose) {
        (void)a11::ResolveTask(&state->drain_promise, absl::OkStatus());
      }
      MaybeFinish(state);
      return;
    }
  }
}

void ShmWireStream::State::Receiver(const std::shared_ptr<State>& state) {
  struct ReceiverDoneGuard {
    const std::shared_ptr<State>& state;

    ~ReceiverDoneGuard() {
      thread::MutexLock lock(&state->mu);
      state->receiver_done = true;
    }
  } done_guard{state};

  {
    thread::MutexLock lock(&state->mu);
    while (!state->finished && !state->open) {
      state->data_cv.Wait(&state->mu);
    }
    if (state->finished) {
      return;
    }
  }

  const size_t cap = state->ring_capacity;
  const size_t mask = cap - 1;
  const bool use_compact =
      state->negotiated_compact.load(std::memory_order_acquire);
  std::uint64_t r = state->rx_ctrl->read_pos.load(std::memory_order_relaxed);
  std::string wrap_scratch;
  std::string reassembly_buf;
  bool in_chunked_message = false;

  while (true) {
    std::uint64_t w = 0;
    const RingWaitStatus hdr_wait =
        WaitForRingData(state, r, kFrameHeaderBytes, &w);
    if (hdr_wait == RingWaitStatus::kFinished) {
      return;
    }
    if (hdr_wait == RingWaitStatus::kRemoteClosed) {
      bool expected_eof = false;
      bool peer_aborted_cleanly = false;
      {
        thread::MutexLock lock(&state->mu);
        expected_eof =
            !in_chunked_message &&
            (state->remote_aborted || state->local_end_sent == ShmEnd::kAbort ||
             (state->local_end_sent == ShmEnd::kHalfClose &&
              state->remote_half_closed));
        peer_aborted_cleanly =
            state->peer_aborted_flag->load(std::memory_order_acquire) != 0U;
      }
      if (!expected_eof) {
        Finish(state, peer_aborted_cleanly
                          ? absl::AbortedError("SHM peer aborted the stream")
                          : absl::UnavailableError(
                                "SHM peer closed before A11 termination"));
      } else {
        MaybeFinish(state);
      }
      return;
    }

    std::array<char, kFrameHeaderBytes> hdr{};
    ReadRingBytes(state->rx_data, cap, r, hdr.data(), hdr.size());
    const std::uint32_t frame_len =
        io::LoadBigEndian<std::uint32_t>(std::string_view(hdr.data(), 4));
    const std::uint32_t frame_flags =
        io::LoadBigEndian<std::uint32_t>(std::string_view(hdr.data() + 4, 4));
    if (static_cast<size_t>(frame_len) > cap - kFrameHeaderBytes ||
        static_cast<size_t>(frame_len) >
            state->options.max_single_message_size) {
      ForceAbort(state, absl::OutOfRangeError(
                            "Incoming SHM frame exceeds permitted size"));
      return;
    }

    const size_t total_frame =
        kFrameHeaderBytes + static_cast<size_t>(frame_len);
    const auto total_frame_u64 = static_cast<std::uint64_t>(total_frame);
    if (w - r < total_frame_u64) {
      const RingWaitStatus body_wait =
          WaitForRingData(state, r, total_frame, &w);
      if (body_wait == RingWaitStatus::kFinished) {
        return;
      }
      if (body_wait == RingWaitStatus::kRemoteClosed) {
        Finish(state, absl::UnavailableError("Truncated SHM frame from peer"));
        return;
      }
    }

    absl::StatusOr<data::WireMessage> message;
    if (frame_flags == kFrameFlagSingle) {
      if (in_chunked_message) {
        ForceAbort(state, absl::InvalidArgumentError(
                              "Unexpected single SHM frame during chunking"));
        return;
      }
      const size_t payload_offset =
          static_cast<size_t>((r + kFrameHeaderBytes) & mask);
      if (payload_offset + frame_len <= cap) {
        // Zero-copy fast path: decode directly in-place from shared memory
        // before advancing read_pos.
        const std::string_view direct_view(state->rx_data + payload_offset,
                                           frame_len);
        message = use_compact ? state->compact_decoder.Decode(direct_view)
                              : data::WireMessage::FromMsgpack(direct_view);
        r += total_frame_u64;
        AdvanceReadPos(state, r);
      } else {
        // Frame crosses the ring boundary: assemble into reusable scratch,
        // advance read_pos immediately to free ring space, then decode.
        wrap_scratch.resize(frame_len);
        ReadRingBytes(state->rx_data, cap, r + kFrameHeaderBytes,
                      wrap_scratch.data(), frame_len);
        r += total_frame_u64;
        AdvanceReadPos(state, r);
        message = use_compact ? state->compact_decoder.Decode(wrap_scratch)
                              : data::WireMessage::FromMsgpack(wrap_scratch);
        if (wrap_scratch.capacity() > kScratchRetainCeiling) {
          wrap_scratch.clear();
          io::DetachExcessCapacity(wrap_scratch, kScratchRetainCeiling);
        }
      }
    } else if (frame_flags == kFrameFlagChunkStart ||
               frame_flags == kFrameFlagChunkCont ||
               frame_flags == kFrameFlagChunkEnd) {
      if (frame_flags == kFrameFlagChunkStart) {
        if (in_chunked_message) {
          ForceAbort(state, absl::InvalidArgumentError(
                                "Nested SHM chunk start before end"));
          return;
        }
        reassembly_buf.clear();
        in_chunked_message = true;
      } else if (!in_chunked_message) {
        ForceAbort(state, absl::InvalidArgumentError(
                              "SHM chunk continuation without start"));
        return;
      }
      if (reassembly_buf.size() + frame_len >
          state->options.max_single_message_size) {
        ForceAbort(state,
                   absl::OutOfRangeError("Reassembled SHM message exceeds "
                                         "max_single_message_size"));
        return;
      }
      AppendRingBytes(state->rx_data, cap, r + kFrameHeaderBytes, frame_len,
                      &reassembly_buf);
      r += total_frame_u64;
      AdvanceReadPos(state, r);
      if (frame_flags != kFrameFlagChunkEnd) {
        continue;
      }
      in_chunked_message = false;
      message = use_compact ? state->compact_decoder.Decode(reassembly_buf)
                            : data::WireMessage::FromMsgpack(reassembly_buf);
      reassembly_buf.clear();
      io::DetachExcessCapacity(reassembly_buf, kScratchRetainCeiling);
    } else {
      ForceAbort(state, absl::InvalidArgumentError("Unknown SHM frame flags"));
      return;
    }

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
        if (state->finished || !state->on_message) {
          return;
        }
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
      if (state->finished || !state->on_message) {
        return;
      }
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

void ShmWireStream::State::WatchTiming(const std::shared_ptr<State>& state) {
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
          state->open ? absl::InfiniteFuture() : state->connect_deadline;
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
                 absl::DeadlineExceededError("SHM connect timeout exceeded"),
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

void ShmWireStream::State::MarkActivity(const std::shared_ptr<State>& state) {
  if (state->options.message_timeout == absl::InfiniteDuration()) {
    return;
  }
  thread::MutexLock lock(&state->mu);
  state->last_activity = absl::Now();
}

void ShmWireStream::State::ForceAbort(const std::shared_ptr<State>& state,
                                      absl::Status status, bool can_communicate,
                                      bool defer_finish) {
  if (status.ok()) {
    status = absl::InternalError("Invalid OK stream abort");
  }
  absl::StatusOr<std::string> packed = data::PackStatus(status);
  bool finish_now = false;
  bool was_open = false;
  {
    thread::MutexLock lock(&state->mu);
    if (state->finished ||
        (can_communicate &&
         (state->remote_aborted || state->local_end == ShmEnd::kAbort))) {
      return;
    }
    was_open = state->open;
    state->status = status;
    state->trailers.reset();
    state->local_end = ShmEnd::kAbort;
    state->outgoing.clear();
    if (can_communicate && state->open && packed.ok() &&
        !state->has_pending_encoded) {
      data::WireMessage message;
      message.headers.emplace(std::string(kAbortStatusHeader),
                              std::move(*packed));
      if (message.Validate().ok()) {
        state->outgoing.push_back(
            Outbound{.message = std::move(message), .end = ShmEnd::kAbort});
      } else {
        finish_now = true;
      }
    } else {
      finish_now = true;
    }
  }
  Notify(state);
  if (finish_now) {
    if (was_open && state->local_aborted_flag != nullptr) {
      state->local_aborted_flag->store(1U, std::memory_order_release);
      state->SendDoorbell(kDoorbellData);
    }
    if (defer_finish) {
      a11::Schedule([state]() { Finish(state); });
    } else {
      Finish(state);
    }
  }
}

void ShmWireStream::State::MaybeFinish(const std::shared_ptr<State>& state) {
  bool finish = false;
  {
    thread::MutexLock lock(&state->mu);
    finish = state->remote_aborted || state->local_end_sent == ShmEnd::kAbort ||
             (state->local_end_sent == ShmEnd::kHalfClose &&
              state->remote_half_closed);
  }
  if (finish) {
    Finish(state);
  }
}

void ShmWireStream::State::Finish(const std::shared_ptr<State>& state,
                                  std::optional<absl::Status> terminal_error) {
  OnMessage dropped_on_message;
  OnDone callback;
  OnDone dropped_on_done;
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
    state->outgoing.clear();
    state->pending_encoded.clear();
    state->has_pending_encoded = false;
    // Move callbacks out under mu and drop them outside mu to break any
    // State -> callback -> ShmWireStream -> State reference cycles without
    // risking recursive locking of mu in ~ShmWireStream().
    dropped_on_message = std::move(state->on_message);
    state->on_message = {};
    if (!state->done_called && state->on_done) {
      state->done_called = true;
      callback = std::move(state->on_done);
    } else {
      dropped_on_done = std::move(state->on_done);
    }
    state->on_done = {};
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
  const absl::Status posted =
      state->io_loop->Post([state]() { state->CloseControlOnLoop(); });
  if (!posted.ok()) {
    state->CloseControlFdNow();
  }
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

// --- ShmWireStream public methods ---

ShmWireStream::ShmWireStream(std::shared_ptr<State> state)
    : state_(std::move(state)) {}

ShmWireStream::~ShmWireStream() {
  bool need_close = false;
  bool was_open = false;
  OnMessage dropped_on_message;
  OnDone dropped_on_done;
  {
    thread::MutexLock lock(&state_->mu);
    if (!state_->finished) {
      state_->finished = true;
      was_open = state_->open;
      if (state_->status.ok()) {
        state_->status = absl::CancelledError(
            "ShmWireStream released without an explicit close");
      }
      dropped_on_message = std::move(state_->on_message);
      state_->on_message = {};
      dropped_on_done = std::move(state_->on_done);
      state_->on_done = {};
      state_->outgoing.clear();
      state_->pending_encoded.clear();
      state_->has_pending_encoded = false;
      need_close = true;
    }
  }
  if (need_close) {
    if (was_open && state_->local_aborted_flag != nullptr) {
      state_->local_aborted_flag->store(1U, std::memory_order_release);
      state_->SendDoorbell(kDoorbellData);
    }
    State::Notify(state_);
    const absl::Status posted = state_->io_loop->Post(
        [state = state_]() { state->CloseControlOnLoop(); });
    if (!posted.ok()) {
      state_->CloseControlFdNow();
    }
  }
}

absl::StatusOr<std::shared_ptr<ShmWireStream>> ShmWireStream::CreateClient(
    std::string_view socket_path, WireStreamOptions options,
    ShmWireOptions shm_options) {
  ABSL_RETURN_IF_ERROR(MakeUnixAddress(socket_path).status());
  ABSL_RETURN_IF_ERROR(options.Validate());
  ABSL_RETURN_IF_ERROR(shm_options.Validate());
  ABSL_ASSIGN_OR_RETURN(std::shared_ptr<ShmIoLoop> loop,
                        ShmClientLoopPool::Instance().Acquire());
  auto state = std::make_shared<State>(
      std::move(loop), NewStreamId("shm-"), ShmRole::kClient,
      /*value_peer_index=*/1, std::string(socket_path), options, shm_options);
  return ShmWireStream::CreateShared(std::move(state));
}

absl::StatusOr<
    std::pair<std::shared_ptr<ShmWireStream>, std::shared_ptr<ShmWireStream>>>
ShmWireStream::CreatePair(WireStreamOptions options,
                          ShmWireOptions shm_options) {
  ABSL_RETURN_IF_ERROR(options.Validate());
  ABSL_RETURN_IF_ERROR(shm_options.Validate());
  const size_t ring_cap = EffectiveRingCapacity(shm_options.ring_bytes);
  const size_t total = TotalShmBytes(ring_cap);
  ABSL_ASSIGN_OR_RETURN(io::SharedMemory shm_a,
                        io::SharedMemory::Create(total));
  InitializeShmLayout(shm_a.bytes().data(), ring_cap,
                      shm_options.compact_envelopes);
  ABSL_ASSIGN_OR_RETURN(io::SharedMemoryHandle exported, shm_a.Export());
  ABSL_ASSIGN_OR_RETURN(io::SharedMemory shm_b,
                        io::SharedMemory::Import(std::move(exported)));

  int fds[2] = {-1, -1};
  if (::socketpair(AF_UNIX, SOCK_STREAM, 0, fds) != 0) {
    return absl::ErrnoToStatus(errno, "socketpair(AF_UNIX)");
  }
  const absl::Status cfg_a = ConfigureUnixSocket(fds[0]);
  const absl::Status cfg_b = ConfigureUnixSocket(fds[1]);
  if (!cfg_a.ok() || !cfg_b.ok()) {
    (void)::close(fds[0]);
    (void)::close(fds[1]);
    return !cfg_a.ok() ? cfg_a : cfg_b;
  }

  absl::StatusOr<std::shared_ptr<ShmIoLoop>> loop_a =
      ShmClientLoopPool::Instance().Acquire();
  absl::StatusOr<std::shared_ptr<ShmIoLoop>> loop_b =
      ShmClientLoopPool::Instance().Acquire();
  if (!loop_a.ok() || !loop_b.ok()) {
    (void)::close(fds[0]);
    (void)::close(fds[1]);
    return !loop_a.ok() ? loop_a.status() : loop_b.status();
  }

  auto state_a = std::make_shared<State>(
      std::move(*loop_a), NewStreamId("shm-"), ShmRole::kPair,
      /*value_peer_index=*/0, /*value_socket_path=*/"", options, shm_options);
  auto state_b = std::make_shared<State>(
      std::move(*loop_b), NewStreamId("shm-"), ShmRole::kPair,
      /*value_peer_index=*/1, /*value_socket_path=*/"", options, shm_options);
  state_a->SetControlFd(fds[0]);
  state_b->SetControlFd(fds[1]);
  ABSL_RETURN_IF_ERROR(state_a->AttachSharedMemory(
      std::move(shm_a), ring_cap, shm_options.compact_envelopes));
  ABSL_RETURN_IF_ERROR(state_b->AttachSharedMemory(
      std::move(shm_b), ring_cap, shm_options.compact_envelopes));

  ABSL_ASSIGN_OR_RETURN(std::shared_ptr<ShmWireStream> first,
                        ShmWireStream::CreateShared(std::move(state_a)));
  ABSL_ASSIGN_OR_RETURN(std::shared_ptr<ShmWireStream> second,
                        ShmWireStream::CreateShared(std::move(state_b)));
  return std::make_pair(std::move(first), std::move(second));
}

absl::Status ShmWireStream::Send(data::WireMessage message) {
  ABSL_RETURN_IF_ERROR(message.Validate());
  for (data::NodeFragment& fragment : message.node_fragments) {
    if (auto* chunk = std::get_if<data::Chunk>(&fragment.data);
        chunk != nullptr && chunk->HasObject()) {
      ABSL_RETURN_IF_ERROR(chunk->Materialize());
    }
  }
  bool claimed = false;
  ShmEnd end = ShmEnd::kNone;
  if (data::IsHalfCloseMessage(message)) {
    ABSL_ASSIGN_OR_RETURN(data::ByteMap headers,
                          NormalizeWireHeaders(std::move(message.headers)));
    message.headers = std::move(headers);
    end = message.headers.find(kAbortStatusHeader) != message.headers.end()
              ? ShmEnd::kAbort
              : ShmEnd::kHalfClose;
  }
  bool queued = false;
  {
    thread::MutexLock lock(&state_->mu);
    if (state_->remote_aborted) {
      return absl::FailedPreconditionError("The peer aborted the stream");
    }
    if (state_->local_end != ShmEnd::kNone || state_->finished) {
      return absl::FailedPreconditionError(
          "This endpoint has already terminated");
    }
    if (state_->deadline <= absl::Now()) {
      // Abort after releasing the mutex.
    } else {
      state_->local_end = end;
      if (end == ShmEnd::kAbort && state_->status.ok()) {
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
      if (end == ShmEnd::kNone && !state_->has_pending_encoded &&
          state_->outgoing.empty() && !state_->sending && state_->started &&
          state_->open) {
        state_->sending = true;
        claimed = true;
      } else {
        state_->outgoing.push_back(
            State::Outbound{.message = std::move(message), .end = end});
        queued = true;
      }
    }
  }
  if (claimed) {
    // NOLINTNEXTLINE(bugprone-use-after-move)
    State::DeliverClaimed(state_, message);
    return absl::OkStatus();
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

a11::Task ShmWireStream::Start(OnMessage on_message, OnDone on_done) {
  return StartEndpoint(/*accept=*/false, std::move(on_message),
                       std::move(on_done));
}

a11::Task ShmWireStream::Accept(OnMessage on_message, OnDone on_done) {
  return StartEndpoint(/*accept=*/true, std::move(on_message),
                       std::move(on_done));
}

a11::Task ShmWireStream::StartEndpoint(bool accept, OnMessage on_message,
                                       OnDone on_done) {
  if (!on_message || !on_done) {
    return a11::FailedTask(
        absl::InvalidArgumentError("on_message and on_done must be callable"));
  }
  bool expired = false;
  bool already_failed = false;
  bool needs_client_connect = false;
  {
    thread::MutexLock lock(&state_->mu);
    if (state_->started) {
      return a11::FailedTask(
          absl::FailedPreconditionError("WireStream is already started"));
    }
    if ((accept && state_->role == ShmRole::kClient) ||
        (!accept && state_->role == ShmRole::kServer)) {
      return a11::FailedTask(absl::UnimplementedError(
          accept ? "This ShmWireStream cannot accept"
                 : "This ShmWireStream cannot start as a client"));
    }
    if (state_->finished) {
      return a11::FailedTask(
          state_->status.ok()
              ? absl::FailedPreconditionError("WireStream is already finished")
              : state_->status);
    }
    state_->started = true;
    state_->on_message = internal::GuardOnMessage(std::move(on_message));
    state_->on_done = internal::GuardOnDone(std::move(on_done));
    const absl::Time now = absl::Now();
    state_->last_activity = now;
    needs_client_connect = (state_->role == ShmRole::kClient);
    if (needs_client_connect &&
        state_->shm_options.connect_timeout != absl::InfiniteDuration()) {
      state_->connect_deadline = now + state_->shm_options.connect_timeout;
    }
    state_->span = obs::Tracer::StartRootSpan(
        "a11.shm_wire_stream", obs::SpanKind::kInternal, state_->id);
    if (state_->span.IsRecording()) {
      state_->span.SetAttribute("a11.stream.id", state_->id);
      const char* role_name = "pair";
      if (state_->role == ShmRole::kClient) {
        role_name = "client";
      } else if (state_->role == ShmRole::kServer) {
        role_name = "server";
      }
      state_->span.SetAttribute("a11.stream.role", role_name);
    }
    already_failed = !state_->status.ok();
    expired = state_->finished || state_->deadline <= now ||
              state_->local_end == ShmEnd::kAbort;
  }

  a11::Schedule([state = state_]() { State::Sender(state); });
  a11::Schedule([state = state_]() { State::Receiver(state); });
  a11::Schedule([state = state_]() { State::WatchTiming(state); });

  if (expired) {
    if (!already_failed) {
      State::ForceAbort(
          state_, absl::DeadlineExceededError("WireStream deadline exceeded"),
          /*can_communicate=*/false);
    }
    State::Finish(state_);
    return state_->startup_future;
  }

  const absl::Status posted =
      state_->io_loop->Post([state = state_, needs_client_connect]() {
        if (needs_client_connect) {
          state->BeginClientConnectOnLoop();
        } else {
          state->BeginReadyEndpointOnLoop();
        }
      });
  if (!posted.ok()) {
    State::Finish(state_, posted);
    return a11::FailedTask(posted);
  }
  return state_->startup_future;
}

absl::Status ShmWireStream::HalfClose(data::ByteMap trailers) {
  {
    thread::MutexLock lock(&state_->mu);
    if (state_->local_end != ShmEnd::kNone || state_->finished) {
      return absl::OkStatus();
    }
  }
  ABSL_ASSIGN_OR_RETURN(data::ByteMap normalized,
                        NormalizeWireHeaders(std::move(trailers)));
  return Send(data::MakeHalfCloseMessage(std::move(normalized)));
}

a11::Task ShmWireStream::DrainOutgoingMessages() {
  thread::MutexLock lock(&state_->mu);
  if (state_->local_end != ShmEnd::kHalfClose) {
    return a11::FailedTask(absl::FailedPreconditionError(
        "DrainOutgoingMessages requires HalfClose first"));
  }
  if (state_->local_end_sent == ShmEnd::kHalfClose) {
    return a11::ReadyTask();
  }
  return state_->drain_future;
}

a11::Task ShmWireStream::FlushOutgoingMessages() {
  return a11::SubmitTask([state = state_]() -> absl::Status {
    thread::MutexLock lock(&state->mu);
    if (!state->started) {
      return absl::FailedPreconditionError("WireStream has not started");
    }
    const thread::WaitResult waited =
        state->flush_cv.WaitUntil(&state->mu, [&]() {
          state->mu.AssertHeld();
          return state->finished ||
                 (!state->sending && !state->has_pending_encoded &&
                  state->outgoing.empty());
        });
    if (waited == thread::WaitResult::kCancelled) {
      return absl::CancelledError("WireStream flush waiter cancelled");
    }
    return state->finished ? state->status : absl::OkStatus();
  });
}

absl::Status ShmWireStream::AbortLocal(absl::Status status) {
  if (status.ok()) {
    return absl::InvalidArgumentError("AbortLocal status must be non-OK");
  }
  State::ForceAbort(state_, std::move(status), /*can_communicate=*/false,
                    /*defer_finish=*/true);
  return absl::OkStatus();
}

absl::Status ShmWireStream::Abort(absl::Status status) {
  if (status.ok()) {
    return absl::InvalidArgumentError("Abort status must be non-OK");
  }
  bool can_communicate = true;
  {
    thread::MutexLock lock(&state_->mu);
    if (state_->finished || state_->local_end == ShmEnd::kAbort) {
      return absl::OkStatus();
    }
    can_communicate = (state_->local_end != ShmEnd::kHalfClose);
  }
  State::ForceAbort(state_, std::move(status), can_communicate,
                    /*defer_finish=*/true);
  return absl::OkStatus();
}

absl::Status ShmWireStream::SetDeadline(absl::Time deadline) {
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

absl::Time ShmWireStream::deadline() const {
  thread::MutexLock lock(&state_->mu);
  return state_->deadline;
}

absl::Status ShmWireStream::GetStatus() const {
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

std::optional<data::ByteMap> ShmWireStream::GetTrailers() const {
  thread::MutexLock lock(&state_->mu);
  return state_->trailers;
}

std::string ShmWireStream::GetId() const {
  return state_->id;
}

void* absl_nullable ShmWireStream::GetImpl() const {
  return nullptr;
}

bool ShmWireStream::compact_envelopes() const {
  return state_->negotiated_compact.load(std::memory_order_acquire);
}

size_t ShmWireStream::ring_capacity() const {
  return state_->effective_ring_capacity.load(std::memory_order_acquire);
}

// --- ShmWireServer ---

struct ShmWireServer::State final : public ShmWireServer,
                                    public a11::Factory<ShmWireServer::State> {
  friend class a11::Factory<ShmWireServer::State>;

  struct ListenerBox {
    uv_poll_t handle{};
    int listen_fd = -1;
    std::weak_ptr<State> server;
  };

  struct PendingHandshake
      : public std::enable_shared_from_this<PendingHandshake> {
    uv_poll_t poll{};
    uv_timer_t timer{};
    bool poll_initialized = false;
    bool timer_initialized = false;
    int open_handles = 0;
    bool closing = false;
    int client_fd = -1;
    std::array<char, kClientHelloBytes> hello_buf{};
    size_t hello_read = 0;
    std::shared_ptr<ShmIoLoop> loop;
    std::weak_ptr<State> server;
    std::shared_ptr<ShmWireStream::State> ready_stream;
    std::shared_ptr<PendingHandshake> self_keepalive;

    ~PendingHandshake() {
      if (client_fd >= 0) {
        (void)::close(client_fd);
        client_fd = -1;
      }
    }

    static void OnHandleClosed(uv_handle_t* absl_nonnull handle) {
      auto* self = static_cast<PendingHandshake*>(handle->data);
      if (self == nullptr) {
        return;
      }
      --self->open_handles;
      if (self->open_handles > 0) {
        return;
      }
      std::shared_ptr<PendingHandshake> keep = std::move(self->self_keepalive);
      std::shared_ptr<ShmWireStream::State> ready =
          std::move(self->ready_stream);
      if (std::shared_ptr<State> srv = self->server.lock(); srv != nullptr) {
        srv->RemovePendingHandshake(self);
        if (ready != nullptr) {
          srv->DispatchAcceptedStream(std::move(ready));
        }
      }
    }

    void CloseHandlesOnLoop() {
      if (closing) {
        return;
      }
      closing = true;
      if (poll_initialized) {
        (void)uv_poll_stop(&poll);
        if (!uv_is_closing(reinterpret_cast<uv_handle_t*>(&poll))) {
          uv_close(reinterpret_cast<uv_handle_t*>(&poll), &OnHandleClosed);
        }
      }
      if (timer_initialized) {
        (void)uv_timer_stop(&timer);
        if (!uv_is_closing(reinterpret_cast<uv_handle_t*>(&timer))) {
          uv_close(reinterpret_cast<uv_handle_t*>(&timer), &OnHandleClosed);
        }
      }
      if (open_handles == 0) {
        if (client_fd >= 0) {
          (void)::close(client_fd);
          client_fd = -1;
        }
        std::shared_ptr<PendingHandshake> keep = std::move(self_keepalive);
        if (std::shared_ptr<State> srv = server.lock(); srv != nullptr) {
          srv->RemovePendingHandshake(this);
        }
      }
    }

    static void OnTimeout(uv_timer_t* absl_nonnull handle) {
      auto* self = static_cast<PendingHandshake*>(handle->data);
      if (self != nullptr) {
        self->CloseHandlesOnLoop();
      }
    }

    static void OnPoll(uv_poll_t* absl_nonnull handle, int status, int events) {
      auto* self = static_cast<PendingHandshake*>(handle->data);
      if (self == nullptr || self->closing) {
        return;
      }
      if (status < 0) {
        self->CloseHandlesOnLoop();
        return;
      }
      if ((events & (UV_READABLE | UV_DISCONNECT)) != 0) {
        self->ReadHelloOnLoop();
      }
    }

    void ReadHelloOnLoop() {
      if (closing || client_fd < 0) {
        return;
      }
      while (hello_read < hello_buf.size()) {
        ssize_t n = -1;
        do {
          n = ::recv(client_fd, hello_buf.data() + hello_read,
                     hello_buf.size() - hello_read, MSG_DONTWAIT);
        } while (n < 0 && errno == EINTR);
        if (n > 0) {
          hello_read += static_cast<size_t>(n);
          continue;
        }
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
          return;
        }
        CloseHandlesOnLoop();
        return;
      }

      std::shared_ptr<State> srv = server.lock();
      if (srv == nullptr) {
        CloseHandlesOnLoop();
        return;
      }
      const absl::StatusOr<ParsedClientHello> parsed = DecodeClientHello(
          std::string_view(hello_buf.data(), hello_buf.size()));
      if (!parsed.ok()) {
        LOG(WARNING) << "Rejecting invalid SHM client hello: "
                     << parsed.status();
        CloseHandlesOnLoop();
        return;
      }
      const bool compact =
          srv->shm_options.compact_envelopes && parsed->compact;
      const size_t server_cap =
          EffectiveRingCapacity(srv->shm_options.ring_bytes);
      const size_t ring_cap = std::min(server_cap, parsed->ring_capacity);
      const size_t total = TotalShmBytes(ring_cap);

      absl::StatusOr<io::SharedMemory> region = io::SharedMemory::Create(total);
      if (!region.ok()) {
        LOG(WARNING) << "Failed to allocate SHM region: " << region.status();
        CloseHandlesOnLoop();
        return;
      }
      InitializeShmLayout(region->bytes().data(), ring_cap, compact);
      absl::StatusOr<io::SharedMemoryHandle> exported = region->Export();
      if (!exported.ok()) {
        LOG(WARNING) << "Failed to export SHM handle: " << exported.status();
        CloseHandlesOnLoop();
        return;
      }
      std::array<char, kServerHelloBytes> server_hello{};
      EncodeServerHello(compact, ring_cap, total, &server_hello);
      const absl::Status sent = SendHelloWithFd(
          client_fd, &server_hello, static_cast<int>(exported->get()));
      if (!sent.ok()) {
        LOG(WARNING) << "Failed to send SHM server hello: " << sent;
        CloseHandlesOnLoop();
        return;
      }

      ShmWireOptions effective_opts = srv->shm_options;
      effective_opts.compact_envelopes = compact;
      effective_opts.ring_bytes = ring_cap;
      auto stream_state = std::make_shared<ShmWireStream::State>(
          loop, NewStreamId("shm-"), ShmRole::kServer,
          /*value_peer_index=*/0, srv->bound_socket_path, srv->stream_options,
          effective_opts);
      const absl::Status attached = stream_state->AttachSharedMemory(
          std::move(*region), ring_cap, compact);
      if (!attached.ok()) {
        CloseHandlesOnLoop();
        return;
      }
      stream_state->SetControlFd(std::exchange(client_fd, -1));
      ready_stream = std::move(stream_state);
      CloseHandlesOnLoop();
    }

    void StartOnLoop(absl::Duration timeout) {
      if (closing || client_fd < 0) {
        return;
      }
      self_keepalive = shared_from_this();
      poll.data = this;
      if (uv_poll_init(loop->raw_loop(), &poll, client_fd) != 0) {
        CloseHandlesOnLoop();
        return;
      }
      poll_initialized = true;
      ++open_handles;

      if (timeout != absl::InfiniteDuration()) {
        timer.data = this;
        if (uv_timer_init(loop->raw_loop(), &timer) == 0) {
          timer_initialized = true;
          ++open_handles;
          const auto ms = static_cast<std::uint64_t>(
              std::max<std::int64_t>(1, absl::ToInt64Milliseconds(timeout)));
          (void)uv_timer_start(&timer, &OnTimeout, ms, 0);
        }
      }
      if (uv_poll_start(&poll, UV_READABLE | UV_DISCONNECT, &OnPoll) != 0) {
        CloseHandlesOnLoop();
        return;
      }
      // Client hello may already be readable immediately on accept.
      ReadHelloOnLoop();
    }
  };

  ~State() { (void)Stop(); }

  std::shared_ptr<State> SharedSelf() {
    return std::static_pointer_cast<State>(shared_from_this());
  }

  static void OnListenerClosed(uv_handle_t* absl_nonnull handle) {
    auto* box = static_cast<ListenerBox*>(handle->data);
    if (box != nullptr) {
      if (box->listen_fd >= 0) {
        (void)::close(box->listen_fd);
        box->listen_fd = -1;
      }
      delete box;
    }
  }

  void RemovePendingHandshake(const PendingHandshake* absl_nonnull target) {
    thread::MutexLock lock(&mu);
    std::erase_if(pending_handshakes,
                  [target](const std::weak_ptr<PendingHandshake>& entry) {
                    const std::shared_ptr<PendingHandshake> locked =
                        entry.lock();
                    return locked == nullptr || locked.get() == target;
                  });
  }

  void DispatchAcceptedStream(
      std::shared_ptr<ShmWireStream::State> stream_state) {
    {
      thread::MutexLock lock(&mu);
      if (!running) {
        stream_state->CloseControlOnLoop();
        return;
      }
      std::erase_if(active_streams,
                    [](const std::weak_ptr<ShmWireStream::State>& entry) {
                      return entry.expired();
                    });
      active_streams.push_back(stream_state);
    }
    absl::StatusOr<std::shared_ptr<ShmWireStream>> stream =
        ShmWireStream::CreateShared(std::move(stream_state));
    if (!stream.ok()) {
      LOG(WARNING) << "Failed to construct accepted ShmWireStream: "
                   << stream.status();
      return;
    }
    a11::Schedule(
        [callback = on_stream, created = std::move(*stream)]() mutable {
          (void)callback(std::move(created)).Await();
        });
  }

  absl::StatusOr<std::shared_ptr<ShmIoLoop>> GetOrCreateLoop(size_t index) {
    thread::MutexLock lock(&mu);
    if (!running || index >= loops.size()) {
      return absl::FailedPreconditionError("SHM server is not running");
    }
    if (loops[index] == nullptr) {
      ABSL_ASSIGN_OR_RETURN(loops[index], ShmIoLoop::Create());
      active_loops.fetch_add(1, std::memory_order_relaxed);
    }
    return loops[index];
  }

  static void OnListenerReadable(uv_poll_t* absl_nonnull handle, int status,
                                 int events) {
    if (status < 0 || (events & UV_READABLE) == 0) {
      return;
    }
    auto* lbox = static_cast<ListenerBox*>(handle->data);
    if (lbox == nullptr || lbox->listen_fd < 0) {
      return;
    }
    std::shared_ptr<State> server = lbox->server.lock();
    if (server == nullptr) {
      return;
    }
    for (;;) {
      int client_fd = -1;
      do {
        client_fd = ::accept(lbox->listen_fd, nullptr, nullptr);
      } while (client_fd < 0 && errno == EINTR);
      if (client_fd < 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
          return;
        }
        LOG(WARNING) << "SHM accept failed: " << std::strerror(errno);
        return;
      }
      if (!ConfigureUnixSocket(client_fd).ok()) {
        (void)::close(client_fd);
        continue;
      }
      if (!SameUser(client_fd)) {
        LOG(WARNING) << "Rejecting SHM client with mismatched UID";
        (void)::close(client_fd);
        continue;
      }
      const size_t target_index =
          server->next_loop.fetch_add(1, std::memory_order_relaxed) %
          server->max_io_loops;
      absl::StatusOr<std::shared_ptr<ShmIoLoop>> worker_loop =
          server->GetOrCreateLoop(target_index);
      if (!worker_loop.ok()) {
        (void)::close(client_fd);
        return;
      }
      auto pending = std::make_shared<PendingHandshake>();
      pending->client_fd = client_fd;
      pending->loop = *worker_loop;
      pending->server = server;
      {
        thread::MutexLock lock(&server->mu);
        if (!server->running) {
          (void)::close(client_fd);
          pending->client_fd = -1;
          return;
        }
        server->pending_handshakes.push_back(pending);
      }
      const absl::Duration timeout = server->shm_options.connect_timeout;
      const absl::Status posted = (*worker_loop)->Post([pending, timeout]() {
        pending->StartOnLoop(timeout);
      });
      if (!posted.ok()) {
        server->RemovePendingHandshake(pending.get());
        if (pending->client_fd >= 0) {
          (void)::close(pending->client_fd);
          pending->client_fd = -1;
        }
      }
    }
  }

  mutable thread::Mutex mu;
  const std::string bound_socket_path;
  const OnShmStream on_stream;
  const WireStreamOptions stream_options;
  const ShmWireOptions shm_options;
  const size_t max_io_loops;
  std::vector<std::shared_ptr<ShmIoLoop>> loops ABSL_GUARDED_BY(mu);
  std::vector<std::weak_ptr<ShmWireStream::State>> active_streams
      ABSL_GUARDED_BY(mu);
  std::vector<std::weak_ptr<PendingHandshake>> pending_handshakes
      ABSL_GUARDED_BY(mu);
  std::atomic<size_t> active_loops{0};
  std::atomic<size_t> next_loop{0};
  bool running ABSL_GUARDED_BY(mu) = false;
  bool socket_bound ABSL_GUARDED_BY(mu) = false;
  ListenerBox* absl_nullable listener_box = nullptr;  // Loop 0 only.

 private:
  static size_t EffectiveIoThreads(size_t requested) {
    return requested == 0 ? ResolveAutoIoThreads() : requested;
  }

  static absl::Status CleanupStaleSocket(const std::string& path,
                                         const sockaddr_un& addr,
                                         socklen_t addr_len) {
    struct stat st{};
    if (::lstat(path.c_str(), &st) != 0) {
      if (errno == ENOENT) {
        return absl::OkStatus();
      }
      return absl::ErrnoToStatus(errno, "lstat SHM socket path");
    }
    if (!S_ISSOCK(st.st_mode)) {
      return absl::AlreadyExistsError(
          absl::StrCat("Path exists and is not a Unix socket: ", path));
    }
    // Probe whether an active server is listening before unlinking.
    const int probe = ::socket(AF_UNIX, SOCK_STREAM, 0);
    if (probe >= 0) {
      (void)ConfigureUnixSocket(probe);
      int rc = -1;
      do {
        rc = ::connect(probe, reinterpret_cast<const struct sockaddr*>(&addr),
                       addr_len);
      } while (rc < 0 && errno == EINTR);
      const int saved_errno = errno;
      (void)::close(probe);
      if (rc == 0 || saved_errno == EINPROGRESS) {
        return absl::AlreadyExistsError(
            absl::StrCat("Another server is already listening on: ", path));
      }
    }
    if (::unlink(path.c_str()) != 0 && errno != ENOENT) {
      return absl::ErrnoToStatus(errno, "unlink stale SHM socket");
    }
    return absl::OkStatus();
  }

  State(std::string path, OnShmStream stream_callback,
        WireStreamOptions value_stream_options,
        ShmWireOptions value_shm_options)
      : bound_socket_path(std::move(path)),
        on_stream(std::move(stream_callback)),
        stream_options(value_stream_options),
        shm_options(value_shm_options),
        max_io_loops(EffectiveIoThreads(value_shm_options.io_threads)),
        loops(max_io_loops) {}

  absl::Status Initialize() {
    ABSL_ASSIGN_OR_RETURN(const auto addr_pair,
                          MakeUnixAddress(bound_socket_path));
    ABSL_RETURN_IF_ERROR(CleanupStaleSocket(bound_socket_path, addr_pair.first,
                                            addr_pair.second));

    const int listen_fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
    if (listen_fd < 0) {
      return absl::ErrnoToStatus(errno, "socket(AF_UNIX) listener");
    }
    const absl::Status configured = ConfigureUnixSocket(listen_fd);
    if (!configured.ok()) {
      (void)::close(listen_fd);
      return configured;
    }
    if (::bind(listen_fd,
               reinterpret_cast<const struct sockaddr*>(&addr_pair.first),
               addr_pair.second) != 0) {
      const absl::Status err =
          absl::ErrnoToStatus(errno, "bind(AF_UNIX) listener");
      (void)::close(listen_fd);
      return err;
    }
    if (::chmod(bound_socket_path.c_str(), 0600) != 0) {
      const absl::Status err =
          absl::ErrnoToStatus(errno, "chmod(0600) SHM listener socket");
      (void)::close(listen_fd);
      (void)::unlink(bound_socket_path.c_str());
      return err;
    }
    if (::listen(listen_fd, kListenBacklog) != 0) {
      const absl::Status err =
          absl::ErrnoToStatus(errno, "listen(AF_UNIX) listener");
      (void)::close(listen_fd);
      (void)::unlink(bound_socket_path.c_str());
      return err;
    }

    absl::StatusOr<std::shared_ptr<ShmIoLoop>> loop0 = ShmIoLoop::Create();
    if (!loop0.ok()) {
      (void)::close(listen_fd);
      (void)::unlink(bound_socket_path.c_str());
      return loop0.status();
    }
    {
      thread::MutexLock lock(&mu);
      loops[0] = *loop0;
      socket_bound = true;
      active_loops.store(1, std::memory_order_relaxed);
    }

    std::shared_ptr<State> self = SharedSelf();
    const absl::Status started =
        (*loop0)->RunSync([self, loop = *loop0, listen_fd]() -> absl::Status {
          auto* lbox = new ListenerBox{
              .handle = {}, .listen_fd = listen_fd, .server = self};
          lbox->handle.data = lbox;
          const int init_rc =
              uv_poll_init(loop->raw_loop(), &lbox->handle, listen_fd);
          if (init_rc != 0) {
            (void)::close(listen_fd);
            delete lbox;
            return UvStatus(init_rc, "uv_poll_init listener");
          }
          const int start_rc =
              uv_poll_start(&lbox->handle, UV_READABLE, &OnListenerReadable);
          if (start_rc != 0) {
            uv_close(reinterpret_cast<uv_handle_t*>(&lbox->handle),
                     &OnListenerClosed);
            return UvStatus(start_rc, "uv_poll_start listener");
          }
          self->listener_box = lbox;
          thread::MutexLock lock(&self->mu);
          self->running = true;
          return absl::OkStatus();
        });
    if (!started.ok()) {
      (void)Stop();
    }
    return started;
  }
};

ShmWireServer::State* absl_nonnull ShmWireServer::state() {
  return static_cast<State*>(this);
}

const ShmWireServer::State* absl_nonnull ShmWireServer::state() const {
  return static_cast<const State*>(this);
}

absl::StatusOr<std::shared_ptr<ShmWireServer>> ShmWireServer::Create(
    std::string_view socket_path, OnShmStream on_stream,
    WireStreamOptions stream_options, ShmWireOptions shm_options) {
  if (!on_stream) {
    return absl::InvalidArgumentError("on_stream must be callable");
  }
  ABSL_RETURN_IF_ERROR(MakeUnixAddress(socket_path).status());
  ABSL_RETURN_IF_ERROR(stream_options.Validate());
  ABSL_RETURN_IF_ERROR(shm_options.Validate());
  ABSL_ASSIGN_OR_RETURN(
      std::shared_ptr<State> server,
      State::CreateShared(std::string(socket_path), std::move(on_stream),
                          stream_options, shm_options));
  return std::static_pointer_cast<ShmWireServer>(std::move(server));
}

absl::Status ShmWireServer::Stop() {
  std::vector<std::shared_ptr<ShmIoLoop>> loops_to_stop;
  std::vector<std::weak_ptr<ShmWireStream::State>> streams_to_close;
  std::vector<std::weak_ptr<State::PendingHandshake>> handshakes_to_cancel;
  bool should_unlink = false;
  std::string path_to_unlink;
  {
    thread::MutexLock lock(&state()->mu);
    state()->running = false;
    should_unlink = std::exchange(state()->socket_bound, false);
    path_to_unlink = state()->bound_socket_path;
    loops_to_stop.swap(state()->loops);
    streams_to_close.swap(state()->active_streams);
    handshakes_to_cancel.swap(state()->pending_handshakes);
    state()->active_loops.store(0, std::memory_order_relaxed);
  }
  if (loops_to_stop.empty()) {
    if (should_unlink && !path_to_unlink.empty()) {
      (void)::unlink(path_to_unlink.c_str());
    }
    return absl::OkStatus();
  }
  // 1. Close listener on loop 0 synchronously so no new connections enter.
  if (loops_to_stop[0] != nullptr) {
    State* raw_state = state();
    (void)loops_to_stop[0]->RunSync([raw_state]() -> absl::Status {
      if (raw_state->listener_box != nullptr) {
        State::ListenerBox* lbox = raw_state->listener_box;
        raw_state->listener_box = nullptr;
        (void)uv_poll_stop(&lbox->handle);
        if (!uv_is_closing(reinterpret_cast<uv_handle_t*>(&lbox->handle))) {
          uv_close(reinterpret_cast<uv_handle_t*>(&lbox->handle),
                   &State::OnListenerClosed);
        }
      }
      return absl::OkStatus();
    });
  }
  // 2. Unlink the Unix socket path once the listener has stopped accepting.
  if (should_unlink && !path_to_unlink.empty()) {
    (void)::unlink(path_to_unlink.c_str());
  }
  // 3. Cancel any pending handshakes on their worker loops.
  for (const std::weak_ptr<State::PendingHandshake>& weak_hs :
       handshakes_to_cancel) {
    if (std::shared_ptr<State::PendingHandshake> hs = weak_hs.lock();
        hs != nullptr && hs->loop != nullptr) {
      (void)hs->loop->Post([hs]() { hs->CloseHandlesOnLoop(); });
    }
  }
  // 4. Abort active server streams and schedule control-socket closure before
  // shutting down the worker loops.
  for (const std::weak_ptr<ShmWireStream::State>& weak_stream :
       streams_to_close) {
    if (std::shared_ptr<ShmWireStream::State> stream = weak_stream.lock();
        stream != nullptr) {
      ShmWireStream::State::ForceAbort(
          stream, absl::CancelledError("SHM server stopped"),
          /*can_communicate=*/false, /*defer_finish=*/true);
      (void)stream->io_loop->Post([stream]() { stream->CloseControlOnLoop(); });
    }
  }
  // 5. Stop and join every started I/O loop thread.
  for (std::shared_ptr<ShmIoLoop>& loop : loops_to_stop) {
    if (loop != nullptr) {
      loop->StopAndJoin();
    }
  }
  // Fallback cleanup if loop0 had already stopped before RunSync could close
  // the listener box.
  if (state()->listener_box != nullptr) {
    State::ListenerBox* lbox = std::exchange(state()->listener_box, nullptr);
    if (lbox->listen_fd >= 0) {
      (void)::close(lbox->listen_fd);
      lbox->listen_fd = -1;
    }
    delete lbox;
  }
  return absl::OkStatus();
}

std::string ShmWireServer::socket_path() const {
  return state()->bound_socket_path;
}

bool ShmWireServer::running() const {
  thread::MutexLock lock(&state()->mu);
  return state()->running;
}

size_t ShmWireServer::active_io_loops() const {
  return state()->active_loops.load(std::memory_order_relaxed);
}

void* absl_nullable ShmWireServer::GetImpl() const {
  return nullptr;
}

#endif  // !defined(__EMSCRIPTEN__) && !defined(_WIN32)

}  // namespace a11::net
