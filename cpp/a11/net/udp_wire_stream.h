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
 * @brief Direct UDP WireStream transport and multiplexed UDP server.
 *
 * UdpWireStream carries A11 WireMessage traffic directly over UDP using a
 * compact 24-byte big-endian datagram header ("A11U") with connection-id
 * multiplexing on UdpWireServer.
 *
 * Two delivery modes are supported:
 *  - Reliable mode (`reliable == true`, default): 2-way SYN/SYN_ACK handshake,
 *    ordered length-prefixed framing with optional CompactWireCodec envelopes,
 *    bounded sliding-window transmission, 32-bit selective ACK (SACK), fast
 *    retransmit on 3-dup-SACK, RTO timer recovery, and receiver-driven flow
 *    control (`recv_window`).
 *  - Unreliable mode (`reliable == false`): low-latency fire-and-forget UDP
 *    datagrams using stateless MessagePack and A11's ByteChunking
 *    packetization/reassembly with zero ACK overhead.
 */

#ifndef A11_NET_UDP_WIRE_STREAM_H_
#define A11_NET_UDP_WIRE_STREAM_H_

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
#include "a11/factory.h"
#include "a11/net/wire_stream.h"

namespace a11::net {

/// Minimum valid UDP payload ceiling in bytes.
inline constexpr size_t kMinUdpMtuPayloadBytes = 256;
/// Maximum valid UDP payload ceiling in bytes.
inline constexpr size_t kMaxUdpMtuPayloadBytes = 65000;

/**
 * @brief Per-stream framing, reliability, congestion, and timeout options for
 * UdpWireStream and UdpWireServer.
 */
struct UdpWireOptions {
  /// IPv6-safe MTU payload ceiling per UDP datagram; valid range [256, 65000].
  size_t mtu_payload_bytes = 1200;
  /// When true, provides ordered reliable delivery with sliding-window flow
  /// control, 32-bit SACK, fast retransmit, and RTO recovery. When false,
  /// sends fire-and-forget datagrams using ByteChunking reassembly.
  bool reliable = true;
  /// Encode outbound WireMessages using CompactWireEncoder when reliable is
  /// true. Automatically falls back to stateless MessagePack when reliable is
  /// false since ring dictionaries require ordered delivery.
  bool compact_envelopes = true;
  /// Maximum unacknowledged datagrams in flight in reliable mode.
  size_t send_window_packets = 256;
  /// Retransmission timeout (RTO) floor for reliable mode.
  absl::Duration retransmit_interval = absl::Milliseconds(10);
  /// Maximum time allowed for the initial SYN/SYN_ACK handshake.
  absl::Duration connect_timeout = absl::Seconds(5);
  /// Maximum inactivity duration before an open stream is aborted
  /// (absl::InfiniteDuration() disables the idle timeout).
  absl::Duration idle_timeout = absl::Seconds(30);

  /** @return OK if the options are internally consistent. */
  absl::Status Validate() const;
};

/**
 * @brief Direct UDP implementation of a11::net::WireStream.
 *
 * Client streams are created with CreateClient(); server-accepted streams are
 * delivered to UdpWireServer's on_stream callback. Plugs directly into
 * a11::service::Service and Session::AddStream() with no changes to higher
 * layers.
 */
class UdpWireStream final : public WireStream,
                            public std::enable_shared_from_this<UdpWireStream>,
                            public a11::Factory<UdpWireStream> {
  friend class a11::Factory<UdpWireStream>;

 public:
  using WireStream::HalfClose;
  using WireStream::SetDeadline;

  /**
   * @brief Creates a client UdpWireStream targeting @p host and @p port.
   *
   * The UDP socket and handshake are started asynchronously when Start() is
   * called.
   */
  static absl::StatusOr<std::shared_ptr<UdpWireStream>> CreateClient(
      std::string_view host, std::uint16_t port, WireStreamOptions options = {},
      UdpWireOptions udp_options = {});

  ~UdpWireStream() override;

  UdpWireStream(const UdpWireStream&) = delete;
  UdpWireStream& operator=(const UdpWireStream&) = delete;

  absl::Status Send(data::WireMessage message) override;
  a11::Task Start(OnMessage on_message, OnDone on_done) override;
  a11::Task Accept(OnMessage on_message, OnDone on_done) override;
  absl::Status HalfClose(data::ByteMap trailers) override;
  a11::Task DrainOutgoingMessages() override;
  /// Wait for accepted outbound messages and in-flight packets to drain
  /// without half-closing.
  a11::Task FlushOutgoingMessages();
  /// Immediately discard local transport work, send RST, and close the stream.
  absl::Status AbortLocal(absl::Status status);
  absl::Status Abort(absl::Status status) override;
  absl::Status SetDeadline(absl::Time deadline) override;

  [[nodiscard]] absl::Time deadline() const override;
  [[nodiscard]] absl::Status GetStatus() const override;
  [[nodiscard]] std::optional<data::ByteMap> GetTrailers() const override;
  [[nodiscard]] std::string GetId() const override;
  [[nodiscard]] void* absl_nullable GetImpl() const override;

  /// Whether this stream uses reliable ordered delivery.
  [[nodiscard]] bool reliable() const;
  /// Whether this stream encodes outbound messages with CompactWireEncoder.
  [[nodiscard]] bool compact_envelopes() const;

 private:
  struct State;

  explicit UdpWireStream(std::shared_ptr<State> state);

  a11::Task StartEndpoint(bool accept, OnMessage on_message, OnDone on_done);

  std::shared_ptr<State> state_;

  friend class UdpWireServer;
};

/**
 * @brief Accepts inbound UDP streams on a single bound UDP socket,
 * demultiplexing concurrent clients by (peer sockaddr, conn_id).
 */
class UdpWireServer : public std::enable_shared_from_this<UdpWireServer> {
 public:
  /// Callback invoked on an A11 fiber for each accepted UdpWireStream.
  using OnUdpStream = std::function<a11::Task(std::shared_ptr<UdpWireStream>)>;

  /**
   * @brief Starts a UDP server listening on @p bind_address and @p port.
   *
   * Passing @p port == 0 binds an OS-assigned ephemeral port, queryable via
   * port().
   */
  static absl::StatusOr<std::shared_ptr<UdpWireServer>> Create(
      std::string_view bind_address, std::uint16_t port, OnUdpStream on_stream,
      WireStreamOptions stream_options = {}, UdpWireOptions udp_options = {});

  ~UdpWireServer() = default;

  UdpWireServer(const UdpWireServer&) = delete;
  UdpWireServer& operator=(const UdpWireServer&) = delete;

  /// Stops receiving datagrams, sends RST to active streams, closes the UDP
  /// socket, wakes all waiting fibers, and joins the dedicated libuv I/O
  /// thread. Idempotent.
  absl::Status Stop();
  /// Returns the actual bound UDP port (resolved even when configured with
  /// port 0), or 0 if stopped.
  [[nodiscard]] std::uint16_t port() const;
  /// Whether the server is currently running.
  [[nodiscard]] bool running() const;

 private:
  struct State;

  UdpWireServer() = default;

  State* absl_nonnull state();
  const State* absl_nonnull state() const;
};

}  // namespace a11::net

#endif  // A11_NET_UDP_WIRE_STREAM_H_
