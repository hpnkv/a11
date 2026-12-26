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
 * @brief Same-host zero-copy shared-memory IPC WireStream and server.
 *
 * ShmWireStream carries A11 WireMessage traffic between same-host endpoints
 * over an anonymous OS shared-memory region (a11::io::SharedMemory) partitioned
 * into two cache-line-aligned lock-free SPSC ring buffers (one per direction),
 * paired with a connected AF_UNIX SOCK_STREAM control socket.
 *
 * No external daemon is required: ShmWireServer allocates the shared-memory
 * segment per connection, verifies same-UID peer credentials, negotiates wire
 * framing, and passes the single shared-memory file descriptor to the client
 * via SCM_RIGHTS. After bootstrap, active pipelined streaming performs zero
 * syscalls on the data path; 1-byte doorbell tokens on the AF_UNIX socket wake
 * idle readers or writers, and kernel EOF on the socket provides immediate
 * crash / peer-death detection.
 */

#ifndef A11_NET_SHM_WIRE_STREAM_H_
#define A11_NET_SHM_WIRE_STREAM_H_

#include <cstddef>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include <absl/base/nullability.h>
#include <absl/status/status.h>
#include <absl/status/statusor.h>
#include <absl/time/time.h>

#include "a11/concurrency/future.h"
#include "a11/data/types.h"
#include "a11/factory.h"
#include "a11/net/wire_stream.h"

namespace a11::net {

/// Minimum per-direction SPSC shared-memory ring buffer size (64 KiB).
inline constexpr size_t kMinShmRingBytes = 64 * 1024;
/// Maximum per-direction SPSC shared-memory ring buffer size (64 MiB).
inline constexpr size_t kMaxShmRingBytes = 64 * 1024 * 1024;
/// Default per-direction SPSC shared-memory ring buffer size (2 MiB).
inline constexpr size_t kDefaultShmRingBytes = 2 * 1024 * 1024;

/**
 * @brief Configuration options for ShmWireStream and ShmWireServer.
 */
struct ShmWireOptions {
  /// Per-direction SPSC ring buffer size in bytes. Valid range is
  /// [kMinShmRingBytes, kMaxShmRingBytes] (64 KiB to 64 MiB); non-power-of-two
  /// values within this range are rounded up to the next power of two.
  size_t ring_bytes = kDefaultShmRingBytes;
  /// Negotiate session-scoped CompactWireCodec framing during handshake.
  /// When either peer disables compact envelopes, both sides use MessagePack.
  bool compact_envelopes = true;
  /// Timeout bounding the initial AF_UNIX connect and SCM_RIGHTS handshake.
  absl::Duration connect_timeout = absl::Seconds(5);
  /// Number of libuv I/O loops for ShmWireServer (0 = auto: clamp(hw/2, 1, 8),
  /// maximum 64). Loop 0 accepts connections; worker loops start lazily.
  size_t io_threads = 0;

  /** @return OK if the options are internally consistent. */
  absl::Status Validate() const;
};

/**
 * @brief Same-host shared-memory implementation of a11::net::WireStream.
 *
 * Client streams are created with CreateClient(); server-accepted streams are
 * delivered to ShmWireServer's on_stream callback; paired endpoints backed by
 * real OS SharedMemory and AF_UNIX socketpair are created with CreatePair().
 * Plugs directly into a11::service::Service and Session::AddStream().
 */
class ShmWireStream final : public WireStream,
                            public std::enable_shared_from_this<ShmWireStream>,
                            public a11::Factory<ShmWireStream> {
  friend class a11::Factory<ShmWireStream>;
  friend class ShmWireServer;

 public:
  using WireStream::HalfClose;
  using WireStream::SetDeadline;

  /**
   * @brief Creates a client ShmWireStream targeting a Unix domain socket.
   *
   * Connection, same-UID verification, and SCM_RIGHTS shared-memory import run
   * asynchronously when Start() is called.
   */
  static absl::StatusOr<std::shared_ptr<ShmWireStream>> CreateClient(
      std::string_view socket_path, WireStreamOptions options = {},
      ShmWireOptions shm_options = {});

  /**
   * @brief Creates a connected pair of ShmWireStreams backed by real OS
   *        SharedMemory and a real AF_UNIX socketpair.
   *
   * Useful for in-process testing or parent/child IPC. Either endpoint may be
   * opened with Start() or Accept().
   */
  static absl::StatusOr<
      std::pair<std::shared_ptr<ShmWireStream>, std::shared_ptr<ShmWireStream>>>
  CreatePair(WireStreamOptions options = {}, ShmWireOptions shm_options = {});

  ~ShmWireStream() override;

  absl::Status Send(data::WireMessage message) override;
  a11::Task Start(OnMessage on_message, OnDone on_done) override;
  a11::Task Accept(OnMessage on_message, OnDone on_done) override;
  absl::Status HalfClose(data::ByteMap trailers) override;
  a11::Task DrainOutgoingMessages() override;
  /// Wait for accepted outbound messages to be published into the TX ring
  /// without half-closing.
  a11::Task FlushOutgoingMessages();
  /// Immediately discard local transport work and close the control socket.
  absl::Status AbortLocal(absl::Status status);
  absl::Status Abort(absl::Status status) override;
  absl::Status SetDeadline(absl::Time deadline) override;

  [[nodiscard]] absl::Time deadline() const override;
  [[nodiscard]] absl::Status GetStatus() const override;
  [[nodiscard]] std::optional<data::ByteMap> GetTrailers() const override;
  [[nodiscard]] std::string GetId() const override;
  [[nodiscard]] void* absl_nullable GetImpl() const override;

  /// Whether this stream uses CompactWireCodec framing (negotiated at setup).
  [[nodiscard]] bool compact_envelopes() const;
  /// Effective per-direction shared-memory ring capacity in bytes (0 before
  /// client handshake completes).
  [[nodiscard]] size_t ring_capacity() const;

 private:
  struct State;

  explicit ShmWireStream(std::shared_ptr<State> state);

  a11::Task StartEndpoint(bool accept, OnMessage on_message, OnDone on_done);

  std::shared_ptr<State> state_;
};

/**
 * @brief Accepts inbound AF_UNIX connections, negotiates per-connection shared
 *        memory via SCM_RIGHTS, and dispatches ShmWireStreams across a lazy
 *        round-robin pool of libuv I/O loops.
 */
class ShmWireServer : public std::enable_shared_from_this<ShmWireServer> {
 public:
  /// Callback invoked on an A11 fiber for each accepted ShmWireStream.
  using OnShmStream = std::function<a11::Task(std::shared_ptr<ShmWireStream>)>;

  /**
   * @brief Binds a Unix domain socket at @p socket_path and starts accepting
   *        same-UID shared-memory A11 connections.
   *
   * Safely removes a stale unreferenced socket file at @p socket_path before
   * binding, and unlinks the socket path on Stop().
   */
  static absl::StatusOr<std::shared_ptr<ShmWireServer>> Create(
      std::string_view socket_path, OnShmStream on_stream,
      WireStreamOptions stream_options = {}, ShmWireOptions shm_options = {});

  ~ShmWireServer() = default;

  /// Stops accepting connections, unlinks the socket path, aborts active
  /// server streams, and joins all server I/O loop threads. Idempotent.
  absl::Status Stop();
  /// Returns the bound Unix domain socket path.
  [[nodiscard]] std::string socket_path() const;
  /// Whether the server is currently accepting connections.
  [[nodiscard]] bool running() const;
  /// Number of I/O loops currently started (1 initially, growing lazily up to
  /// io_threads as connections arrive).
  [[nodiscard]] size_t active_io_loops() const;
  /// Returns an opaque handle for advanced interop, or nullptr.
  [[nodiscard]] void* absl_nullable GetImpl() const;

 private:
  struct State;

  ShmWireServer() = default;

  State* absl_nonnull state();
  const State* absl_nonnull state() const;
};

}  // namespace a11::net

#endif  // A11_NET_SHM_WIRE_STREAM_H_
