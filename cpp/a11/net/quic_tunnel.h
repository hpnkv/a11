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
 * @brief Raw-QUIC reverse tunnel for zero-RTT relayed A11 sessions.
 *
 * A hosted agent opens one persistent outbound QUIC connection (ALPN
 * `a11-tunnel/1`) to a relay (`QuicTunnelServer`), authenticates on
 * client-initiated control stream 0, and accepts server-initiated bidirectional
 * QUIC streams (IDs 1, 5, 9, ...) as independent `WireStream`s handed straight
 * to `a11::Service::Accept()`.
 *
 * Each relayed caller gets its own isolated QUIC stream, `ChannelWireStream`,
 * and `Session` in 0 RTT without redoing ICE/TURN/DTLS/SCTP, while direct P2P
 * WebRTC remains completely orthogonal.
 */

#ifndef A11_NET_QUIC_TUNNEL_H_
#define A11_NET_QUIC_TUNNEL_H_

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>

#include <absl/status/status.h>
#include <absl/status/statusor.h>
#include <absl/time/time.h>

#include "a11/concurrency/future.h"
#include "a11/factory.h"
#include "a11/net/http2.h"
#include "a11/net/wire_stream.h"

namespace a11::net {

/// ALPN protocol token negotiated for A11 QUIC reverse tunnels.
inline constexpr std::string_view kQuicTunnelAlpn = "a11-tunnel/1";

/// Credentials presented by a hosted agent on control stream 0.
struct QuicTunnelAdmission {
  std::string identity;
  HttpHeaders headers;
};

/// Async admission policy invoked on stream 0 `hello` before accepting streams.
using OnQuicTunnelAdmission = std::function<a11::Task(QuicTunnelAdmission)>;

/// Notified when an admitted host's tunnel connection departs.
using OnQuicTunnelDeparture = std::function<void(std::string identity)>;

/// Invoked on the hosted agent for each server-initiated caller stream.
using OnQuicTunnelStream =
    std::function<a11::Task(std::shared_ptr<WireStream>)>;

struct QuicTunnelClientOptions {
  Http2TlsOptions tls;
  absl::Time deadline = absl::InfiniteFuture();
  absl::Duration connect_timeout = absl::Seconds(10);
  absl::Duration idle_timeout = absl::Seconds(45);
  absl::Duration keepalive_interval = absl::Seconds(15);
  uint64_t max_concurrent_streams = 64;
  size_t max_frame_size = 32 * 1024 * 1024;
  size_t initial_stream_window_bytes = 2 * 1024 * 1024;
  size_t initial_connection_window_bytes = 16 * 1024 * 1024;
  HttpHeaders headers;
  WireStreamOptions stream_options;

  absl::Status Validate() const;
};

struct QuicTunnelServerOptions {
  std::string bind_address = "0.0.0.0";
  std::uint16_t port = 0;  ///< 0 requests an ephemeral UDP port.
  Http2TlsOptions tls;
  absl::Duration idle_timeout = absl::Seconds(45);
  absl::Duration handshake_timeout = absl::Seconds(10);
  uint64_t max_concurrent_streams = 64;
  size_t max_connections = 1024;
  size_t max_frame_size = 32 * 1024 * 1024;
  size_t initial_stream_window_bytes = 2 * 1024 * 1024;
  size_t initial_connection_window_bytes = 16 * 1024 * 1024;
  bool replace_existing = false;
  OnQuicTunnelAdmission on_admit;
  OnQuicTunnelDeparture on_departed;
  WireStreamOptions stream_options;

  absl::Status Validate() const;
};

/**
 * @brief Outbound QUIC reverse tunnel client run by a hosted A11 agent.
 *
 * Connects to a `QuicTunnelServer`, authenticates on stream 0, keeps the
 * connection alive across NATs, and delivers each server-initiated stream to
 * `on_stream` as a fresh server-role `WireStream`.
 */
class QuicTunnelClient final
    : public std::enable_shared_from_this<QuicTunnelClient> {
 public:
  /**
   * @brief Connects to `quic://host:port` (or `host:port`) and registers
   * `identity`.
   */
  static a11::Future<std::shared_ptr<QuicTunnelClient>> Connect(
      std::string url, std::string identity, OnQuicTunnelStream on_stream,
      QuicTunnelClientOptions options = {});

  ~QuicTunnelClient();

  absl::Status Close();
  absl::Status SetOnStream(OnQuicTunnelStream on_stream);
  [[nodiscard]] std::string identity() const;
  [[nodiscard]] bool connected() const;
  [[nodiscard]] absl::Status GetStatus() const;

 private:
  struct Impl;
  explicit QuicTunnelClient(std::shared_ptr<Impl> impl);
  std::shared_ptr<Impl> impl_;
};

/**
 * @brief Inbound QUIC reverse tunnel server run inside `a11x-relay`.
 *
 * Accepts outbound QUIC connections from hosted agents, admits them via
 * `on_admit`, and lets the relay open server-initiated `WireStream`s to any
 * connected identity in 0 RTT via `OpenStream()`.
 */
class QuicTunnelServer final
    : public std::enable_shared_from_this<QuicTunnelServer> {
 public:
  static absl::StatusOr<std::shared_ptr<QuicTunnelServer>> Create(
      QuicTunnelServerOptions options);

  ~QuicTunnelServer();

  /**
   * @brief Opens a new server-initiated bidirectional QUIC stream to `identity`
   * and wraps it as a client-role `WireStream`.
   *
   * Returns `NOT_FOUND` if `identity` has no active tunnel, or
   * `RESOURCE_EXHAUSTED` if the host's stream credit is currently saturated.
   */
  absl::StatusOr<std::shared_ptr<WireStream>> OpenStream(
      std::string_view identity,
      std::optional<WireStreamOptions> options = std::nullopt);

  [[nodiscard]] bool HasIdentity(std::string_view identity) const;
  absl::Status Disconnect(std::string_view identity);
  absl::Status ReloadTls(std::string cert_file, std::string key_file);
  absl::Status Stop();
  [[nodiscard]] std::uint16_t port() const;
  [[nodiscard]] bool running() const;

 private:
  struct Impl;
  explicit QuicTunnelServer(std::shared_ptr<Impl> impl);
  std::shared_ptr<Impl> impl_;
};

}  // namespace a11::net

#endif  // A11_NET_QUIC_TUNNEL_H_
