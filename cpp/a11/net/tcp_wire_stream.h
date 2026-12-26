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
 * @brief Direct framed TCP WireStream transport and multi-loop TCP server.
 *
 * TcpWireStream carries A11 WireMessage traffic directly over TCP without
 * HTTP/1.1, HTTP/2, WebSocket RFC 6455 masking, or double byte-chunking
 * overhead. Each side opens with a 5-byte preface ("A11T\x01" for compact
 * session-scoped wire envelopes, or "A11T\x00" for plain MessagePack), followed
 * by length-prefixed frames: [4-byte big-endian payload length][payload bytes].
 *
 * TcpWireServer scales accepted connections across a lazy round-robin pool of
 * libuv I/O loops (up to clamp(hardware_concurrency / 2, 1, 8) by default), so
 * a single connection uses a single loop while concurrent connections scale
 * across loops with true TCP-level read/write backpressure.
 */

#ifndef A11_NET_TCP_WIRE_STREAM_H_
#define A11_NET_TCP_WIRE_STREAM_H_

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

#include <absl/base/nullability.h>
#include <absl/status/status.h>
#include <absl/status/statusor.h>
#include <absl/time/time.h>

#include "a11/concurrency/future.h"
#include "a11/data/types.h"
#include "a11/net/wire_stream.h"

namespace a11::net {

/// 5-byte connection preface announcing compact session-scoped wire envelopes.
inline constexpr std::string_view kTcpPrefaceCompact("A11T\x01", 5);
/// 5-byte connection preface announcing plain MessagePack wire envelopes.
inline constexpr std::string_view kTcpPrefaceMsgpack("A11T\x00", 5);

/**
 * @brief Per-connection framing, socket, and backpressure options for
 * TcpWireStream.
 */
struct TcpWireOptions {
  /// Encode outbound WireMessages using CompactWireEncoder ("A11T\x01").
  /// When false, encodes outbound WireMessages as plain MessagePack
  /// ("A11T\x00"). Inbound decoding automatically follows the peer's preface.
  bool compact_envelopes = true;
  /// Disable Nagle's algorithm (TCP_NODELAY) for low-latency RPC framing.
  bool tcp_no_delay = true;
  /// Requested kernel socket receive buffer size (0 leaves the OS default).
  size_t socket_receive_buffer_size = 4 * 1024 * 1024;
  /// Outbound write queue high watermark before the sender applies
  /// backpressure.
  size_t write_high_water_bytes = 4 * 1024 * 1024;
  /// Outbound write queue low watermark where a paused sender resumes.
  size_t write_low_water_bytes = 1 * 1024 * 1024;
  /// Optional deadline bounding the initial TCP connect only.
  absl::Time connect_deadline = absl::InfiniteFuture();

  /** @return OK if the options are internally consistent. */
  absl::Status Validate() const;
};

/**
 * @brief Direct framed TCP implementation of a11::net::WireStream.
 *
 * Client streams are created with CreateClient(); server-accepted streams are
 * delivered to TcpWireServer's on_stream callback. Plugs directly into
 * a11::service::Service and Session::AddStream() with no changes to higher
 * layers.
 */
class TcpWireStream final : public WireStream,
                            public std::enable_shared_from_this<TcpWireStream> {
 public:
  using WireStream::HalfClose;
  using WireStream::SetDeadline;

  /**
   * @brief Creates a client TcpWireStream targeting @p host and @p port.
   *
   * The TCP connection is established asynchronously when Start() is called.
   */
  static absl::StatusOr<std::shared_ptr<TcpWireStream>> CreateClient(
      std::string_view host, std::uint16_t port, WireStreamOptions options = {},
      TcpWireOptions tcp_options = {});

  ~TcpWireStream() override;

  absl::Status Send(data::WireMessage message) override;
  absl::Status SendValidated(data::WireMessage message) override;
  a11::Task Start(OnMessage on_message, OnDone on_done) override;
  a11::Task Accept(OnMessage on_message, OnDone on_done) override;
  absl::Status HalfClose(data::ByteMap trailers) override;
  a11::Task DrainOutgoingMessages() override;
  /// Wait for accepted outbound messages and the local socket write queue to
  /// empty without half-closing.
  a11::Task FlushOutgoingMessages();
  /// Immediately discard local transport work and close the socket.
  absl::Status AbortLocal(absl::Status status);
  absl::Status Abort(absl::Status status) override;
  absl::Status SetDeadline(absl::Time deadline) override;

  [[nodiscard]] absl::Time deadline() const override;
  [[nodiscard]] absl::Status GetStatus() const override;
  [[nodiscard]] std::optional<data::ByteMap> GetTrailers() const override;
  [[nodiscard]] std::string GetId() const override;
  [[nodiscard]] void* absl_nullable GetImpl() const override;

  [[nodiscard]] bool ValidatesIncomingMessages() const override { return true; }

  void BeginSendBatch() override;
  void EndSendBatch() override;

  /// Whether this endpoint encodes outbound messages with CompactWireEncoder.
  [[nodiscard]] bool compact_envelopes() const;

 private:
  struct State;

  explicit TcpWireStream(std::shared_ptr<State> state)
      : state_(std::move(state)) {}

  a11::Task StartEndpoint(bool accept, OnMessage on_message, OnDone on_done);

  std::shared_ptr<State> state_;

  friend class TcpWireServer;
};

/**
 * @brief Listen address, loop scaling, and per-stream defaults for
 * TcpWireServer.
 */
struct TcpServerOptions {
  std::string bind_address = "127.0.0.1";  ///< Local listen IPv4/IPv6 address.
  std::uint16_t port = 0;  ///< Listen port; zero requests an ephemeral port.
  /// Number of libuv I/O loops (0 = auto: clamp(hw / 2, 1, 8)).
  /// Loop 0 accepts connections; additional loops start lazily as connections
  /// arrive.
  size_t io_threads = 0;
  /// TCP listen backlog.
  int listen_backlog = 511;
  WireStreamOptions stream_options;  ///< Defaults for accepted streams.
  TcpWireOptions tcp_options;        ///< Framing/socket options for accepted
                                     ///< streams.

  /** @return OK if the options are internally consistent. */
  absl::Status Validate() const;
};

/// Callback invoked on an A11 fiber for each accepted TcpWireStream.
using OnTcpStream = std::function<a11::Task(std::shared_ptr<TcpWireStream>)>;

/**
 * @brief Accepts inbound framed TCP connections and distributes them across a
 * lazy round-robin pool of libuv I/O loops.
 */
class TcpWireServer : public std::enable_shared_from_this<TcpWireServer> {
 public:
  /**
   * @brief Starts a framed TCP server accepting A11 connections.
   *
   * @param on_stream Callback invoked concurrently for each accepted stream.
   * @param options Listen address, port, loop count, and per-stream defaults.
   * @return The running server, or an error status.
   */
  static absl::StatusOr<std::shared_ptr<TcpWireServer>> Create(
      OnTcpStream on_stream, TcpServerOptions options = {});

  ~TcpWireServer() = default;

  /// Stops accepting connections, aborts active server streams, and joins all
  /// server I/O loop threads. Idempotent.
  absl::Status Stop();
  /// Returns the actual bound port (resolved even when configured with port 0).
  absl::StatusOr<std::uint16_t> port() const;
  /// Whether the server is currently accepting connections.
  [[nodiscard]] bool running() const;
  /// Number of I/O loops currently started (1 initially, growing lazily up to
  /// io_threads as connections arrive).
  [[nodiscard]] size_t active_io_loops() const;
  /// Returns an opaque handle for advanced interop, or nullptr.
  [[nodiscard]] void* absl_nullable GetImpl() const;

 private:
  struct State;

  TcpWireServer() = default;

  State* absl_nonnull state();
  const State* absl_nonnull state() const;
};

}  // namespace a11::net

#endif  // A11_NET_TCP_WIRE_STREAM_H_
