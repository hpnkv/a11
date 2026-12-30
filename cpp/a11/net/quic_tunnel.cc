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

#include "a11/net/quic_tunnel.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <deque>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <absl/base/thread_annotations.h>
#include <absl/cleanup/cleanup.h>
#include <absl/container/flat_hash_map.h>
#include <absl/container/inlined_vector.h>
#include <absl/log/check.h>
#include <absl/log/log.h>
#include <absl/status/status.h>
#include <absl/status/status_macros.h>
#include <absl/status/statusor.h>
#include <absl/strings/match.h>
#include <absl/strings/str_cat.h>
#include <absl/time/clock.h>
#include <absl/time/time.h>
#include <ngtcp2/ngtcp2.h>
#include <ngtcp2/ngtcp2_crypto.h>
#include <ngtcp2/ngtcp2_crypto_ossl.h>
#include <nlohmann/json.hpp>
#include <openssl/rand.h>
#include <openssl/ssl.h>
#include <uv.h>

#include "a11/concurrency/executor.h"
#include "a11/concurrency/future.h"
#include "a11/data/types.h"
#include "a11/json_codec.h"
#include "a11/net/channel_wire_stream.h"
#include "a11/net/http/url.h"
#include "a11/net/internal/binary_channel.h"
#include "a11/net/internal/http_transport.h"
#include "thread/boost_primitives.h"

namespace a11::net {
namespace {

using internal::RunOnUv;
using internal::RunStatusOnUv;
using internal::SslContext;
using internal::UvError;
using internal::UvExecutor;

constexpr size_t kCidLength = 18;
constexpr size_t kMaxDatagramPayload = 1452;
constexpr size_t kPacketBatch = 32;
constexpr int64_t kControlStreamId = 0;
constexpr size_t kControlFrameLimit = 256 * 1024;
constexpr size_t kLowWaterMarkBytes = 256 * 1024;
constexpr uint64_t kAppErrNoError = 0;

// Length-prefixed ALPN wire encoding for "a11-tunnel/1".
constexpr unsigned char kAlpnWire[] = {12,  'a', '1', '1', '-', 't', 'u',
                                       'n', 'n', 'e', 'l', '/', '1'};

uint64_t TimestampNs() {
  return static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(
          std::chrono::steady_clock::now().time_since_epoch())
          .count());
}

absl::Status QuicError(int code) {
  return absl::UnavailableError(
      absl::StrCat("QUIC tunnel: ", ngtcp2_strerror(code)));
}

std::string CidKey(const uint8_t* data, size_t size) {
  return {reinterpret_cast<const char*>(data), size};
}

socklen_t AddressSize(const sockaddr* address) {
  return address->sa_family == AF_INET6 ? sizeof(sockaddr_in6)
                                        : sizeof(sockaddr_in);
}

std::string EncodeFrame(std::string_view payload) {
  const uint32_t len = static_cast<uint32_t>(payload.size());
  std::string out;
  out.resize(4 + payload.size());
  out[0] = static_cast<char>((len >> 24) & 0xFF);
  out[1] = static_cast<char>((len >> 16) & 0xFF);
  out[2] = static_cast<char>((len >> 8) & 0xFF);
  out[3] = static_cast<char>(len & 0xFF);
  if (!payload.empty()) {
    std::memcpy(out.data() + 4, payload.data(), payload.size());
  }
  return out;
}

uint32_t DecodeUint32Be(const char* p) {
  return (static_cast<uint32_t>(static_cast<uint8_t>(p[0])) << 24) |
         (static_cast<uint32_t>(static_cast<uint8_t>(p[1])) << 16) |
         (static_cast<uint32_t>(static_cast<uint8_t>(p[2])) << 8) |
         static_cast<uint32_t>(static_cast<uint8_t>(p[3]));
}

uint64_t AppErrorFromStatus(const absl::Status& status) {
  const int raw = static_cast<int>(status.code());
  return raw > 0 ? static_cast<uint64_t>(raw) : 2ULL;  // UNKNOWN
}

absl::Status StatusFromAppError(uint64_t code, std::string_view fallback) {
  if (code == kAppErrNoError) {
    return absl::OkStatus();
  }
  if (code <= static_cast<uint64_t>(absl::StatusCode::kUnauthenticated)) {
    return absl::Status(static_cast<absl::StatusCode>(code), fallback);
  }
  return absl::CancelledError(fallback);
}

absl::StatusOr<std::pair<std::string, uint16_t>> ParseTunnelEndpoint(
    std::string_view url) {
  std::string normalized(url);
  if (absl::StartsWith(normalized, "quic://")) {
    normalized = absl::StrCat("https://", normalized.substr(7));
  } else if (normalized.find("://") == std::string::npos) {
    normalized = absl::StrCat("https://", normalized);
  } else {
    return absl::InvalidArgumentError(
        "QUIC tunnel URL must start with quic:// or host:port");
  }
  ABSL_ASSIGN_OR_RETURN(ParsedUrl parsed, ParseUrl(normalized));
  if (parsed.host.empty()) {
    return absl::InvalidArgumentError("QUIC tunnel URL is missing host");
  }
  // If no explicit port was given in quic://host, default to 4433.
  const bool had_colon_port = [&]() {
    std::string_view authority = url;
    if (absl::StartsWith(authority, "quic://")) {
      authority.remove_prefix(7);
    }
    const size_t slash = authority.find('/');
    if (slash != std::string_view::npos) {
      authority = authority.substr(0, slash);
    }
    if (!authority.empty() && authority.front() == '[') {
      const size_t close = authority.find(']');
      return close != std::string_view::npos && close + 1 < authority.size() &&
             authority[close + 1] == ':';
    }
    return authority.rfind(':') != std::string_view::npos;
  }();
  const uint16_t port = had_colon_port ? parsed.port : 4433;
  return std::make_pair(std::move(parsed.host), port);
}

absl::StatusOr<SslContext> CreateTunnelTlsContext(
    const Http2TlsOptions& options, bool server) {
  Http2TlsOptions tls = options;
  tls.enabled = true;
  ABSL_ASSIGN_OR_RETURN(auto context, internal::CreateTlsContext(tls, server));
  if (SSL_CTX_set_min_proto_version(context.get(), TLS1_3_VERSION) != 1 ||
      SSL_CTX_set_max_proto_version(context.get(), TLS1_3_VERSION) != 1) {
    return absl::InternalError("QUIC tunnel TLS 1.3 configuration failed");
  }
  if (server) {
    SSL_CTX_set_alpn_select_cb(
        context.get(),
        [](SSL*, const unsigned char** out, unsigned char* len,
           const unsigned char* in, unsigned int size, void*) {
          return SSL_select_next_proto(const_cast<unsigned char**>(out), len,
                                       kAlpnWire, sizeof(kAlpnWire), in,
                                       size) == OPENSSL_NPN_NEGOTIATED
                     ? SSL_TLSEXT_ERR_OK
                     : SSL_TLSEXT_ERR_ALERT_FATAL;
        },
        nullptr);
  }
  return context;
}

// --- Libuv UDP socket wrapper (loop-thread owned) ----------------------------

struct TunnelDatagramSocket
    : std::enable_shared_from_this<TunnelDatagramSocket> {
  uv_udp_t handle{};
  uv_check_t check{};
  bool check_initialized = false;
  absl::InlinedVector<std::function<void()>, 8> deferred;
  sockaddr_storage local{};
  std::function<void(const uint8_t*, size_t, const sockaddr*)> receive;
  std::array<char, 65536> input{};
  bool closing = false;

  static absl::StatusOr<std::shared_ptr<TunnelDatagramSocket>> Bind(
      const sockaddr* address) {
    auto sock = std::make_shared<TunnelDatagramSocket>();
    int rv = uv_udp_init(UvExecutor::Instance().loop()->raw(), &sock->handle);
    if (rv != 0) {
      return UvError(rv, "QUIC tunnel UDP init");
    }
    sock->handle.data = new std::shared_ptr<TunnelDatagramSocket>(sock);
    rv = uv_check_init(UvExecutor::Instance().loop()->raw(), &sock->check);
    if (rv != 0) {
      sock->Close();
      return UvError(rv, "QUIC tunnel check init");
    }
    sock->check_initialized = true;
    sock->check.data = new std::shared_ptr<TunnelDatagramSocket>(sock);

    rv = uv_udp_bind(&sock->handle, address, 0);
    if (rv != 0) {
      sock->Close();
      return UvError(rv, "QUIC tunnel UDP bind");
    }
    int buf_bytes = 4 * 1024 * 1024;
    (void)uv_recv_buffer_size(reinterpret_cast<uv_handle_t*>(&sock->handle),
                              &buf_bytes);
    (void)uv_send_buffer_size(reinterpret_cast<uv_handle_t*>(&sock->handle),
                              &buf_bytes);

    int len = sizeof(sock->local);
    rv = uv_udp_getsockname(&sock->handle,
                            reinterpret_cast<sockaddr*>(&sock->local), &len);
    if (rv != 0) {
      sock->Close();
      return UvError(rv, "QUIC tunnel getsockname");
    }

    rv = uv_udp_recv_start(
        &sock->handle,
        [](uv_handle_t* handle, size_t, uv_buf_t* buffer) {
          auto& s =
              **static_cast<std::shared_ptr<TunnelDatagramSocket>*>(
                  handle->data);
          *buffer = uv_buf_init(s.input.data(),
                                static_cast<unsigned int>(s.input.size()));
        },
        [](uv_udp_t* handle, ssize_t size, const uv_buf_t* buffer,
           const sockaddr* peer, unsigned flags) {
          auto s = *static_cast<std::shared_ptr<TunnelDatagramSocket>*>(
              handle->data);
          if (size > 0 && peer != nullptr && !(flags & UV_UDP_PARTIAL) &&
              s->receive) {
            s->receive(reinterpret_cast<const uint8_t*>(buffer->base),
                       static_cast<size_t>(size), peer);
          }
        });
    if (rv != 0) {
      sock->Close();
      return UvError(rv, "QUIC tunnel UDP recv_start");
    }
    return sock;
  }

  absl::Status Send(const uint8_t* data, size_t size, const sockaddr* peer) {
    if (closing) {
      return absl::CancelledError("QUIC tunnel UDP socket closed");
    }
    uv_buf_t buf =
        uv_buf_init(reinterpret_cast<char*>(const_cast<uint8_t*>(data)),
                    static_cast<unsigned int>(size));
    int rv = uv_udp_try_send(&handle, &buf, 1, peer);
    if (rv >= 0 || rv == UV_EMSGSIZE) {
      return absl::OkStatus();
    }
    if (rv != UV_EAGAIN || handle.send_queue_count >= 128) {
      return UvError(rv, "QUIC tunnel UDP send");
    }
    struct Pending {
      uv_udp_send_t req{};
      std::string data;
    };
    auto pending = std::make_unique<Pending>();
    pending->data.assign(reinterpret_cast<const char*>(data), size);
    buf = uv_buf_init(pending->data.data(),
                      static_cast<unsigned int>(pending->data.size()));
    pending->req.data = pending.get();
    rv = uv_udp_send(&pending->req, &handle, &buf, 1, peer,
                     [](uv_udp_send_t* req, int) {
                       delete static_cast<Pending*>(req->data);
                     });
    if (rv != 0) {
      return UvError(rv, "QUIC tunnel UDP async send");
    }
    (void)pending.release();
    return absl::OkStatus();
  }

  void Defer(std::function<void()> work) {
    if (closing) {
      return;
    }
    const bool first = deferred.empty();
    deferred.push_back(std::move(work));
    if (!first) {
      return;
    }
    (void)uv_check_start(&check, [](uv_check_t* h) {
      auto s = *static_cast<std::shared_ptr<TunnelDatagramSocket>*>(h->data);
      uv_check_stop(h);
      auto pending = std::move(s->deferred);
      s->deferred.clear();
      for (auto& fn : pending) {
        fn();
      }
    });
  }

  void Close() {
    if (closing) {
      return;
    }
    closing = true;
    receive = {};
    deferred.clear();
    if (check_initialized) {
      uv_check_stop(&check);
      uv_close(reinterpret_cast<uv_handle_t*>(&check), [](uv_handle_t* h) {
        delete static_cast<std::shared_ptr<TunnelDatagramSocket>*>(h->data);
      });
    }
    uv_udp_recv_stop(&handle);
    uv_close(reinterpret_cast<uv_handle_t*>(&handle), [](uv_handle_t* h) {
      delete static_cast<std::shared_ptr<TunnelDatagramSocket>*>(h->data);
    });
  }
};

// --- Forward declarations ----------------------------------------------------

class TunnelConnection;

// BinaryChannel backed by one bidirectional QUIC stream on a TunnelConnection.
// Buffers early frames that arrive before ChannelWireStream calls Open() so
// zero-RTT first packets on server-initiated streams are never dropped.
class QuicStreamBinaryChannel final
    : public internal::BinaryChannel,
      public std::enable_shared_from_this<QuicStreamBinaryChannel> {
 public:
  QuicStreamBinaryChannel(std::weak_ptr<TunnelConnection> conn,
                          int64_t stream_id)
      : conn_(std::move(conn)), stream_id_(stream_id) {}

  absl::Status SetCallbacks(internal::BinaryChannelCallbacks callbacks) override;
  absl::Status ResetCallbacks() override;
  absl::Status Open() override;
  absl::Status Send(std::string bytes) override;
  absl::StatusOr<size_t> BufferedAmount() const override;
  absl::StatusOr<bool> IsOpen() const override;
  absl::Status Close() override;
  absl::Status Abort(absl::Status status) override;
  void* absl_nullable GetImpl() const override { return nullptr; }

  // Called from the libuv loop thread by TunnelConnection.
  void DeliverFrame(std::string frame);
  void DeliverClosed();
  void DeliverError(absl::Status status);
  void NotifyBufferedAmount(size_t bytes);

 private:
  std::weak_ptr<TunnelConnection> conn_;
  const int64_t stream_id_;
  mutable thread::Mutex mu_;
  internal::BinaryChannelCallbacks callbacks_ ABSL_GUARDED_BY(mu_);
  bool opened_ ABSL_GUARDED_BY(mu_) = false;
  bool local_closed_ ABSL_GUARDED_BY(mu_) = false;
  bool peer_closed_ ABSL_GUARDED_BY(mu_) = false;
  bool failed_ ABSL_GUARDED_BY(mu_) = false;
  absl::Status error_ ABSL_GUARDED_BY(mu_);
  std::deque<std::string> pre_open_frames_ ABSL_GUARDED_BY(mu_);
  size_t buffered_bytes_ ABSL_GUARDED_BY(mu_) = 0;
  bool was_above_low_water_ ABSL_GUARDED_BY(mu_) = false;
};

// Concrete ChannelWireStream wrapping a QuicStreamBinaryChannel.
class QuicChannelWireStream final : public ChannelWireStream {
 public:
  static absl::StatusOr<std::shared_ptr<QuicChannelWireStream>> Create(
      std::shared_ptr<QuicStreamBinaryChannel> channel, std::string id,
      ChannelEndpointRole role, WireStreamOptions options) {
    ABSL_ASSIGN_OR_RETURN(
        std::shared_ptr<State> state,
        MakeState(std::move(channel), std::move(id), role, OpenOperation{},
                  std::move(options), ChannelFramingOptions{}));
    return std::shared_ptr<QuicChannelWireStream>(
        new QuicChannelWireStream(std::move(state)));
  }

 private:
  explicit QuicChannelWireStream(std::shared_ptr<State> state)
      : ChannelWireStream(std::move(state)) {}
};

// --- TunnelConnection (one QUIC connection, client or server) ----------------

struct TunnelConnectionConfig {
  bool server = false;
  Http2TlsOptions tls;
  absl::Duration connect_timeout = absl::Seconds(10);
  absl::Duration idle_timeout = absl::Seconds(45);
  absl::Duration keepalive_interval = absl::Seconds(15);
  uint64_t max_concurrent_streams = 64;
  size_t max_frame_size = 32 * 1024 * 1024;
  size_t initial_stream_window_bytes = 2 * 1024 * 1024;
  size_t initial_connection_window_bytes = 16 * 1024 * 1024;
  std::string identity;
  HttpHeaders headers;
  WireStreamOptions stream_options;
};

class TunnelConnection final
    : public std::enable_shared_from_this<TunnelConnection> {
 public:
  struct TxChunk {
    uint64_t offset = 0;
    std::string data;
  };

  struct StreamData {
    int64_t id = -1;
    std::deque<TxChunk> tx_queue;
    uint64_t tx_total_enqueued = 0;
    uint64_t tx_sent_offset = 0;
    uint64_t tx_acked_offset = 0;
    bool tx_fin_queued = false;
    bool tx_fin_sent = false;
    bool tx_blocked = false;
    bool rx_fin = false;
    std::string rx_buf;
    std::shared_ptr<QuicStreamBinaryChannel> channel;
  };

  // Server-side admission callback: receives identity, headers, and connection.
  using OnServerHello = std::function<void(std::shared_ptr<TunnelConnection>,
                                           QuicTunnelAdmission)>;
  using OnClosed = std::function<void(TunnelConnection*)>;

  TunnelConnection(std::shared_ptr<TunnelDatagramSocket> socket,
                   TunnelConnectionConfig cfg, SslContext context = {})
      : socket_(std::move(socket)),
        cfg_(std::move(cfg)),
        context_(std::move(context)) {}

  ~TunnelConnection() {
    if (ssl_ != nullptr) {
      SSL_set_app_data(ssl_, nullptr);
      SSL_free(ssl_);
    }
    if (crypto_ != nullptr) {
      ngtcp2_crypto_ossl_ctx_del(crypto_);
    }
    if (quic_ != nullptr) {
      ngtcp2_conn_del(quic_);
    }
  }

  // Callbacks wired by server or client owner before Initialize().
  std::function<void(const ngtcp2_cid&, std::shared_ptr<TunnelConnection>)>
      register_cid;
  std::function<void(const ngtcp2_cid&)> retire_cid;
  OnServerHello on_server_hello;
  OnClosed on_closed;

  void SetOnClientStream(OnQuicTunnelStream cb) {
    thread::MutexLock lock(&cb_mu_);
    on_client_stream_ = std::move(cb);
  }

  a11::Task Ready() const { return ready_promise_.future(); }

  bool connected() const { return connected_.load(std::memory_order_acquire); }

  absl::Status status() const {
    thread::MutexLock lock(&status_mu_);
    return status_;
  }

  std::string admitted_identity() const {
    thread::MutexLock lock(&status_mu_);
    return admitted_identity_;
  }

  uint64_t serial() const { return serial_; }
  void set_serial(uint64_t s) { serial_ = s; }

  absl::Status Initialize(const sockaddr* peer, const ngtcp2_pkt_hd* initial,
                          std::string_view server_name) {
    static const int init_rv = ngtcp2_crypto_ossl_init();
    if (init_rv != 0) {
      return absl::InternalError("QUIC crypto initialization failed");
    }
    std::memcpy(&peer_, peer, AddressSize(peer));

    ngtcp2_cid dcid{}, scid{};
    scid.datalen = kCidLength;
    if (RAND_bytes(scid.data, static_cast<int>(scid.datalen)) != 1) {
      return absl::InternalError("QUIC SCID generation failed");
    }
    if (cfg_.server) {
      dcid = initial->scid;
    } else {
      dcid.datalen = NGTCP2_MIN_INITIAL_DCIDLEN;
      if (RAND_bytes(dcid.data, static_cast<int>(dcid.datalen)) != 1) {
        return absl::InternalError("QUIC DCID generation failed");
      }
    }

    ngtcp2_path path = MakePath(peer);
    ngtcp2_settings settings;
    ngtcp2_settings_default(&settings);
    settings.initial_ts = TimestampNs();
    settings.max_tx_udp_payload_size = kMaxDatagramPayload;
    settings.cc_algo = NGTCP2_CC_ALGO_BBR;
    settings.handshake_timeout = static_cast<uint64_t>(
        std::max<int64_t>(1, absl::ToInt64Nanoseconds(cfg_.connect_timeout)));

    ngtcp2_transport_params params;
    ngtcp2_transport_params_default(&params);
    // Client allows server-initiated bidi streams (`max_concurrent_streams`);
    // Server only needs control stream 0 from client (allow 4 for headroom).
    params.initial_max_streams_bidi =
        cfg_.server ? 4 : cfg_.max_concurrent_streams;
    params.initial_max_streams_uni = 0;
    params.initial_max_stream_data_bidi_local =
        cfg_.initial_stream_window_bytes;
    params.initial_max_stream_data_bidi_remote =
        cfg_.initial_stream_window_bytes;
    params.initial_max_data = cfg_.initial_connection_window_bytes;
    params.max_idle_timeout = static_cast<uint64_t>(
        std::max<int64_t>(0, absl::ToInt64Nanoseconds(cfg_.idle_timeout)));
    params.max_ack_delay = NGTCP2_MILLISECONDS;
    params.active_connection_id_limit = 4;
    if (cfg_.server) {
      params.original_dcid = initial->dcid;
      params.original_dcid_present = 1;
    }

    ngtcp2_callbacks callbacks{};
    callbacks.client_initial = ngtcp2_crypto_client_initial_cb;
    callbacks.recv_client_initial = ngtcp2_crypto_recv_client_initial_cb;
    callbacks.recv_crypto_data = ngtcp2_crypto_recv_crypto_data_cb;
    callbacks.encrypt = ngtcp2_crypto_encrypt_cb;
    callbacks.decrypt = ngtcp2_crypto_decrypt_cb;
    callbacks.hp_mask = ngtcp2_crypto_hp_mask_cb;
    callbacks.recv_retry = ngtcp2_crypto_recv_retry_cb;
    callbacks.update_key = ngtcp2_crypto_update_key_cb;
    callbacks.delete_crypto_aead_ctx = ngtcp2_crypto_delete_crypto_aead_ctx_cb;
    callbacks.delete_crypto_cipher_ctx =
        ngtcp2_crypto_delete_crypto_cipher_ctx_cb;
    callbacks.version_negotiation = ngtcp2_crypto_version_negotiation_cb;
    callbacks.get_path_challenge_data2 =
        ngtcp2_crypto_get_path_challenge_data2_cb;
    callbacks.rand = [](uint8_t* out, size_t len, const ngtcp2_rand_ctx*) {
      CHECK_EQ(RAND_bytes(out, static_cast<int>(len)), 1);
    };
    callbacks.get_new_connection_id2 = [](ngtcp2_conn*, ngtcp2_cid* cid,
                                          ngtcp2_stateless_reset_token* token,
                                          size_t len, void* user) {
      if (RAND_bytes(cid->data, static_cast<int>(len)) != 1 ||
          RAND_bytes(token->data, sizeof(token->data)) != 1) {
        return NGTCP2_ERR_CALLBACK_FAILURE;
      }
      cid->datalen = len;
      auto* self = static_cast<TunnelConnection*>(user);
      if (self->register_cid) {
        self->register_cid(*cid, self->shared_from_this());
      }
      return 0;
    };
    callbacks.remove_connection_id = [](ngtcp2_conn*, const ngtcp2_cid* cid,
                                        void* user) {
      auto* self = static_cast<TunnelConnection*>(user);
      if (self->retire_cid) {
        self->retire_cid(*cid);
      }
      return 0;
    };
    callbacks.handshake_completed = [](ngtcp2_conn*, void* user) {
      auto* self = static_cast<TunnelConnection*>(user);
      self->OnHandshakeCompleted();
      return 0;
    };
    callbacks.recv_stream_data = [](ngtcp2_conn*, uint32_t flags, int64_t id,
                                    uint64_t, const uint8_t* data, size_t size,
                                    void* user, void*) {
      auto* self = static_cast<TunnelConnection*>(user);
      return self->OnRecvStreamData(
          id, data, size, (flags & NGTCP2_STREAM_DATA_FLAG_FIN) != 0);
    };
    callbacks.acked_stream_data_offset = [](ngtcp2_conn*, int64_t id,
                                            uint64_t offset, uint64_t size,
                                            void* user, void*) {
      auto* self = static_cast<TunnelConnection*>(user);
      self->OnAckedStreamData(id, offset, size);
      return 0;
    };
    callbacks.extend_max_stream_data = [](ngtcp2_conn*, int64_t id, uint64_t,
                                          void* user, void*) {
      auto* self = static_cast<TunnelConnection*>(user);
      auto it = self->streams_.find(id);
      if (it != self->streams_.end()) {
        it->second->tx_blocked = false;
        self->ScheduleFlush();
      }
      return 0;
    };
    callbacks.stream_close = [](ngtcp2_conn*, uint32_t, int64_t id,
                                uint64_t app_error_code, void* user, void*) {
      auto* self = static_cast<TunnelConnection*>(user);
      self->OnStreamClose(id, app_error_code);
      return 0;
    };
    callbacks.stream_reset = [](ngtcp2_conn*, int64_t id, uint64_t,
                                uint64_t app_error_code, void* user, void*) {
      auto* self = static_cast<TunnelConnection*>(user);
      self->OnStreamReset(id, app_error_code);
      return 0;
    };
    callbacks.stream_stop_sending = [](ngtcp2_conn*, int64_t id,
                                       uint64_t app_error_code, void* user,
                                       void*) {
      auto* self = static_cast<TunnelConnection*>(user);
      self->OnStreamReset(id, app_error_code);
      return 0;
    };

    const int rv =
        cfg_.server
            ? ngtcp2_conn_server_new(&quic_, &dcid, &scid, &path,
                                     initial->version, &callbacks, &settings,
                                     &params, nullptr, this)
            : ngtcp2_conn_client_new(&quic_, &dcid, &scid, &path,
                                     NGTCP2_PROTO_VER_V1, &callbacks, &settings,
                                     &params, nullptr, this);
    if (rv != 0) {
      return QuicError(rv);
    }
    if (register_cid) {
      register_cid(scid, shared_from_this());
    }
    if (cfg_.server && register_cid) {
      register_cid(initial->dcid, shared_from_this());
    }

    if (context_ == nullptr) {
      ABSL_ASSIGN_OR_RETURN(context_,
                            CreateTunnelTlsContext(cfg_.tls, cfg_.server));
    }
    ssl_ = SSL_new(context_.get());
    if (ssl_ == nullptr) {
      return absl::InternalError("QUIC tunnel SSL_new failed");
    }
    crypto_ref_.get_conn = [](ngtcp2_crypto_conn_ref* ref) {
      return static_cast<TunnelConnection*>(ref->user_data)->quic_;
    };
    crypto_ref_.user_data = this;
    SSL_set_app_data(ssl_, &crypto_ref_);
    if (ngtcp2_crypto_ossl_ctx_new(&crypto_, ssl_) != 0) {
      return absl::InternalError("QUIC tunnel crypto ctx allocation failed");
    }
    ngtcp2_conn_set_tls_native_handle(quic_, crypto_);

    if (cfg_.server) {
      if (ngtcp2_crypto_ossl_configure_server_session(ssl_) != 0) {
        return absl::InternalError("QUIC tunnel server TLS setup failed");
      }
      SSL_set_accept_state(ssl_);
    } else {
      if (ngtcp2_crypto_ossl_configure_client_session(ssl_) != 0) {
        return absl::InternalError("QUIC tunnel client TLS setup failed");
      }
      SSL_set_connect_state(ssl_);
      if (SSL_set_alpn_protos(ssl_, kAlpnWire, sizeof(kAlpnWire)) != 0) {
        return absl::InternalError("QUIC tunnel ALPN setup failed");
      }
      std::string sni(server_name);
      SSL_set_tlsext_host_name(ssl_, sni.c_str());
      if (cfg_.tls.verify_peer) {
        std::array<unsigned char, 16> ip{};
        auto* verify = SSL_get0_param(ssl_);
        if (uv_inet_pton(AF_INET, sni.c_str(), ip.data()) == 0 ||
            uv_inet_pton(AF_INET6, sni.c_str(), ip.data()) == 0) {
          if (X509_VERIFY_PARAM_set1_ip_asc(verify, sni.c_str()) != 1) {
            return absl::InternalError("QUIC tunnel IP verify setup failed");
          }
        } else if (SSL_set1_host(ssl_, sni.c_str()) != 1) {
          return absl::InternalError("QUIC tunnel host verify setup failed");
        }
      }
    }

    timer_ = UvExecutor::Instance().loop()->resource<uvw::timer_handle>();
    std::weak_ptr<TunnelConnection> weak = shared_from_this();
    timer_->on<uvw::timer_event>([weak](const auto&, auto&) {
      if (auto self = weak.lock()) {
        self->OnTimer();
      }
    });
    return absl::OkStatus();
  }

  // Called on the libuv loop thread when a UDP datagram arrives.
  void Receive(const uint8_t* data, size_t size, const sockaddr* peer) {
    if (closed_) {
      return;
    }
    // Update peer address on NAT rebinding / migration.
    std::memcpy(&peer_, peer, AddressSize(peer));
    ngtcp2_path path = MakePath(peer);
    ngtcp2_pkt_info info{};
    int rv = 0;
    {
      processing_packets_ = true;
      const absl::Cleanup done = [this] { processing_packets_ = false; };
      rv = ngtcp2_conn_read_pkt(quic_, &path, &info, data, size, TimestampNs());
    }
    if (rv != 0) {
      if (rv == NGTCP2_ERR_DRAINING || rv == NGTCP2_ERR_CLOSING) {
        CloseOnLoop(absl::UnavailableError("QUIC tunnel closed by peer"));
      } else {
        CloseOnLoop(QuicError(rv));
      }
      return;
    }
    if (connected_.load(std::memory_order_relaxed)) {
      ScheduleFlush();
    } else {
      absl::Status st = Flush();
      if (!st.ok()) {
        CloseOnLoop(st);
      }
    }
  }

  // Server calls this on the libuv loop thread after on_admit finishes.
  void FinishServerAdmission(const std::string& identity,
                             const absl::Status& decision) {
    if (closed_) {
      return;
    }
    if (!decision.ok()) {
      nlohmann::json msg = {
          {"type", "welcome"},
          {"ok", false},
          {"code", static_cast<int>(decision.code())},
          {"message", std::string(decision.message())},
      };
      SendControlJsonOnLoop(msg);
      auto* ctrl = FindStream(kControlStreamId);
      if (ctrl != nullptr) {
        ctrl->tx_fin_queued = true;
      }
      (void)Flush();
      // Give the rejection packet a brief chance to transmit before closing.
      std::weak_ptr<TunnelConnection> weak = shared_from_this();
      socket_->Defer([weak, decision]() {
        if (auto self = weak.lock()) {
          self->CloseOnLoop(decision);
        }
      });
      return;
    }
    {
      thread::MutexLock lock(&status_mu_);
      admitted_identity_ = identity;
    }
    connected_.store(true, std::memory_order_release);
    nlohmann::json msg = {
        {"type", "welcome"},
        {"ok", true},
        {"max_streams", cfg_.max_concurrent_streams},
    };
    SendControlJsonOnLoop(msg);
    (void)Flush();
  }

  // Server opens a brand-new server-initiated bidirectional QUIC stream (0 RTT)
  // and wraps it as a client-role ChannelWireStream.
  absl::StatusOr<std::shared_ptr<WireStream>> OpenServerStream(
      WireStreamOptions stream_options) {
    std::shared_ptr<TunnelConnection> self = shared_from_this();
    return RunOnUv<std::shared_ptr<WireStream>>(
        [self, opts = std::move(stream_options)]() mutable
            -> absl::StatusOr<std::shared_ptr<WireStream>> {
          if (self->closed_ || !self->connected_.load()) {
            return absl::UnavailableError("QUIC tunnel is not connected");
          }
          int64_t stream_id = -1;
          const int rv =
              ngtcp2_conn_open_bidi_stream(self->quic_, &stream_id, nullptr);
          if (rv == NGTCP2_ERR_STREAM_ID_BLOCKED) {
            return absl::ResourceExhaustedError(
                "QUIC tunnel max concurrent streams reached");
          }
          if (rv != 0) {
            return QuicError(rv);
          }
          auto channel =
              std::make_shared<QuicStreamBinaryChannel>(self, stream_id);
          auto sdata = std::make_unique<StreamData>();
          sdata->id = stream_id;
          sdata->channel = channel;
          self->streams_.emplace(stream_id, std::move(sdata));
          self->stream_order_.push_back(stream_id);
          return QuicChannelWireStream::Create(
              std::move(channel),
              absl::StrCat("quic-tunnel-", stream_id),
              ChannelEndpointRole::kClient, std::move(opts));
        },
        this);
  }

  // Called by QuicStreamBinaryChannel from any thread.
  absl::Status SendFrameFromChannel(int64_t stream_id, std::string payload) {
    if (payload.size() > cfg_.max_frame_size) {
      return absl::InvalidArgumentError("QUIC tunnel frame exceeds limit");
    }
    std::string encoded = EncodeFrame(payload);
    std::shared_ptr<TunnelConnection> self = shared_from_this();
    const absl::Status posted = UvExecutor::Instance().Post(
        [self, stream_id, encoded = std::move(encoded)]() mutable {
          self->EnqueueStreamBytesOnLoop(stream_id, std::move(encoded));
        },
        this);
    return posted;
  }

  absl::Status CloseStreamFromChannel(int64_t stream_id) {
    std::shared_ptr<TunnelConnection> self = shared_from_this();
    return UvExecutor::Instance().Post(
        [self, stream_id]() { self->QueueStreamFinOnLoop(stream_id); }, this);
  }

  absl::Status AbortStreamFromChannel(int64_t stream_id, absl::Status status) {
    std::shared_ptr<TunnelConnection> self = shared_from_this();
    return UvExecutor::Instance().Post(
        [self, stream_id, status = std::move(status)]() {
          self->AbortStreamOnLoop(stream_id, status);
        },
        this);
  }

  absl::Status Close(absl::Status reason) {
    std::shared_ptr<TunnelConnection> self = shared_from_this();
    return RunStatusOnUv(
        [self, reason = std::move(reason)]() {
          if (self->processing_packets_) {
            self->socket_->Defer([self, reason]() { self->CloseOnLoop(reason); });
          } else {
            self->CloseOnLoop(reason);
          }
          return absl::OkStatus();
        },
        this);
  }

  void CloseOnLoop(const absl::Status& reason) {
    if (closed_) {
      return;
    }
    closed_ = true;
    connected_.store(false, std::memory_order_release);
    {
      thread::MutexLock lock(&status_mu_);
      if (status_.ok()) {
        status_ = reason.ok() ? absl::CancelledError("QUIC tunnel closed")
                              : reason;
      }
    }
    if (quic_ != nullptr) {
      ngtcp2_ccerr err;
      ngtcp2_ccerr_default(&err);
      ngtcp2_ccerr_set_application_error(
          &err, reason.ok() ? kAppErrNoError : AppErrorFromStatus(reason),
          nullptr, 0);
      std::array<uint8_t, 1280> pkt{};
      ngtcp2_path_storage path;
      ngtcp2_path_storage_zero(&path);
      ngtcp2_pkt_info info{};
      const ngtcp2_ssize n = ngtcp2_conn_write_connection_close(
          quic_, &path.path, &info, pkt.data(), pkt.size(), &err,
          TimestampNs());
      if (n > 0) {
        socket_->Send(pkt.data(), static_cast<size_t>(n), path.path.remote.addr)
            .IgnoreError();
      }
    }
    if (keepalive_timer_ != nullptr && !keepalive_timer_->closing()) {
      keepalive_timer_->stop();
      keepalive_timer_->close();
    }
    if (timer_ != nullptr && !timer_->closing()) {
      timer_->stop();
      timer_->close();
    }
    ready_promise_
        .SetStatus(reason.ok() ? absl::CancelledError("QUIC tunnel closed")
                               : reason)
        .IgnoreError();

    auto active = std::move(streams_);
    streams_.clear();
    stream_order_.clear();
    for (auto& [id, s] : active) {
      (void)id;
      if (s->channel != nullptr) {
        s->channel->DeliverError(
            reason.ok() ? absl::UnavailableError("QUIC tunnel closed")
                        : reason);
      }
    }
    if (!cfg_.server && socket_ != nullptr) {
      socket_->Close();
    }
    if (on_closed) {
      on_closed(this);
    }
  }

  absl::Status Flush() {
    if (closed_) {
      return absl::OkStatus();
    }
    if (processing_packets_) {
      ScheduleFlush();
      return absl::OkStatus();
    }
    processing_packets_ = true;
    const absl::Cleanup done = [this] { processing_packets_ = false; };

    std::array<uint8_t, kMaxDatagramPayload> packet{};
    for (size_t pkt = 0; pkt < kPacketBatch; ++pkt) {
      StreamData* writable = PickWritableStreamOnLoop();
      int64_t stream_id = -1;
      uint32_t flags = NGTCP2_WRITE_STREAM_FLAG_NONE;
      std::array<ngtcp2_vec, 16> vecs{};
      size_t nvec = 0;
      bool covers_fin = false;

      if (writable != nullptr) {
        stream_id = writable->id;
        uint64_t cursor = writable->tx_sent_offset;
        for (const TxChunk& chunk : writable->tx_queue) {
          const uint64_t chunk_end = chunk.offset + chunk.data.size();
          if (chunk_end <= cursor) {
            continue;
          }
          const size_t skip = static_cast<size_t>(cursor - chunk.offset);
          vecs[nvec] = {
              reinterpret_cast<uint8_t*>(
                  const_cast<char*>(chunk.data.data() + skip)),
              chunk.data.size() - skip};
          cursor = chunk_end;
          ++nvec;
          if (nvec == vecs.size()) {
            break;
          }
        }
        if (writable->tx_fin_queued && !writable->tx_fin_sent &&
            cursor == writable->tx_total_enqueued) {
          flags |= NGTCP2_WRITE_STREAM_FLAG_FIN;
          covers_fin = true;
        }
      }

      ngtcp2_ssize written = -1;
      ngtcp2_path_storage path;
      ngtcp2_path_storage_zero(&path);
      ngtcp2_pkt_info info{};
      const ngtcp2_ssize n = ngtcp2_conn_writev_stream(
          quic_, &path.path, &info, packet.data(), packet.size(), &written,
          flags, stream_id, vecs.data(), nvec, TimestampNs());

      if (n == NGTCP2_ERR_STREAM_DATA_BLOCKED && writable != nullptr) {
        writable->tx_blocked = true;
        continue;
      }
      if (n == NGTCP2_ERR_STREAM_SHUT_WR && writable != nullptr) {
        writable->tx_fin_sent = true;
        writable->tx_queue.clear();
        continue;
      }
      if (n < 0) {
        return QuicError(static_cast<int>(n));
      }
      if (writable != nullptr) {
        if (written > 0) {
          writable->tx_sent_offset += static_cast<uint64_t>(written);
        }
        if (n > 0 && covers_fin &&
            writable->tx_sent_offset == writable->tx_total_enqueued) {
          writable->tx_fin_sent = true;
        }
      }
      if (n == 0) {
        break;
      }
      ABSL_RETURN_IF_ERROR(socket_->Send(packet.data(), static_cast<size_t>(n),
                                         path.path.remote.addr));
      ngtcp2_conn_update_pkt_tx_time(quic_, TimestampNs());
    }
    ArmTimer();
    return absl::OkStatus();
  }

 private:
  ngtcp2_path MakePath(const sockaddr* peer) const {
    return ngtcp2_path{
        .local = {const_cast<sockaddr*>(
                      reinterpret_cast<const sockaddr*>(&socket_->local)),
                  AddressSize(
                      reinterpret_cast<const sockaddr*>(&socket_->local))},
        .remote = {const_cast<sockaddr*>(peer), AddressSize(peer)},
    };
  }

  StreamData* FindStream(int64_t id) {
    auto it = streams_.find(id);
    return it == streams_.end() ? nullptr : it->second.get();
  }

  StreamData* PickWritableStreamOnLoop() {
    // Always prioritize control stream 0 if it has pending data.
    if (StreamData* ctrl = FindStream(kControlStreamId); ctrl != nullptr) {
      if (!ctrl->tx_blocked &&
          (ctrl->tx_sent_offset < ctrl->tx_total_enqueued ||
           (ctrl->tx_fin_queued && !ctrl->tx_fin_sent))) {
        return ctrl;
      }
    }
    const size_t n = stream_order_.size();
    for (size_t i = 0; i < n; ++i) {
      const size_t idx = (rr_cursor_ + i) % n;
      const int64_t id = stream_order_[idx];
      if (id == kControlStreamId) {
        continue;
      }
      StreamData* s = FindStream(id);
      if (s == nullptr || s->tx_blocked) {
        continue;
      }
      if (s->tx_sent_offset < s->tx_total_enqueued ||
          (s->tx_fin_queued && !s->tx_fin_sent)) {
        rr_cursor_ = (idx + 1) % n;
        return s;
      }
    }
    return nullptr;
  }

  void EnqueueStreamBytesOnLoop(int64_t stream_id, std::string encoded) {
    if (closed_) {
      return;
    }
    StreamData* s = FindStream(stream_id);
    if (s == nullptr || s->tx_fin_queued) {
      return;
    }
    const uint64_t offset = s->tx_total_enqueued;
    s->tx_total_enqueued += encoded.size();
    s->tx_queue.push_back(TxChunk{offset, std::move(encoded)});
    if (s->channel != nullptr) {
      s->channel->NotifyBufferedAmount(
          static_cast<size_t>(s->tx_total_enqueued - s->tx_acked_offset));
    }
    ScheduleFlush();
  }

  void QueueStreamFinOnLoop(int64_t stream_id) {
    if (closed_) {
      return;
    }
    StreamData* s = FindStream(stream_id);
    if (s == nullptr || s->tx_fin_queued) {
      return;
    }
    s->tx_fin_queued = true;
    ScheduleFlush();
  }

  void AbortStreamOnLoop(int64_t stream_id, const absl::Status& status) {
    if (closed_) {
      return;
    }
    auto it = streams_.find(stream_id);
    if (it != streams_.end()) {
      it->second->tx_queue.clear();
      it->second->tx_fin_queued = true;
      it->second->tx_fin_sent = true;
    }
    if (quic_ != nullptr) {
      (void)ngtcp2_conn_shutdown_stream(quic_, 0, stream_id,
                                        AppErrorFromStatus(status));
    }
    ScheduleFlush();
  }

  void SendControlJsonOnLoop(const nlohmann::json& doc) {
    absl::StatusOr<std::string> dumped = a11::DumpJson(doc, "tunnel_control");
    if (!dumped.ok()) {
      return;
    }
    EnqueueStreamBytesOnLoop(kControlStreamId, EncodeFrame(*dumped));
  }

  void OnHandshakeCompleted() {
    if (cfg_.server) {
      return;
    }
    // Client opens control stream 0 and sends HostHello.
    int64_t ctrl_id = -1;
    const int rv = ngtcp2_conn_open_bidi_stream(quic_, &ctrl_id, nullptr);
    if (rv != 0 || ctrl_id != kControlStreamId) {
      CloseOnLoop(absl::InternalError("Failed to open QUIC control stream 0"));
      return;
    }
    auto ctrl = std::make_unique<StreamData>();
    ctrl->id = kControlStreamId;
    streams_.emplace(kControlStreamId, std::move(ctrl));
    stream_order_.push_back(kControlStreamId);

    nlohmann::json hdrs = nlohmann::json::array();
    for (const auto& [k, v] : cfg_.headers) {
      hdrs.push_back(nlohmann::json::array({k, v}));
    }
    nlohmann::json hello = {
        {"type", "hello"},
        {"version", 1},
        {"identity", cfg_.identity},
        {"headers", std::move(hdrs)},
    };
    SendControlJsonOnLoop(hello);
    ScheduleFlush();
  }

  int OnRecvStreamData(int64_t id, const uint8_t* data, size_t size, bool fin) {
    if (size > 0) {
      ngtcp2_conn_extend_max_stream_offset(quic_, id, size);
      ngtcp2_conn_extend_max_offset(quic_, size);
    }

    if (id == kControlStreamId) {
      return HandleControlData(data, size, fin);
    }

    // Server-initiated bidi streams (`(id & 3) == 1`) arrive on client;
    // client replies arrive on server's already-created StreamData.
    StreamData* s = FindStream(id);
    if (s == nullptr) {
      if (cfg_.server || (id & 0x03) != 0x01) {
        // Unexpected stream initiated by wrong side.
        (void)ngtcp2_conn_shutdown_stream(
            quic_, 0, id,
            static_cast<uint64_t>(absl::StatusCode::kPermissionDenied));
        return 0;
      }
      auto channel =
          std::make_shared<QuicStreamBinaryChannel>(shared_from_this(), id);
      auto owned = std::make_unique<StreamData>();
      owned->id = id;
      owned->channel = channel;
      s = owned.get();
      streams_.emplace(id, std::move(owned));
      stream_order_.push_back(id);

      absl::StatusOr<std::shared_ptr<QuicChannelWireStream>> wire_stream =
          QuicChannelWireStream::Create(channel,
                                        absl::StrCat("quic-tunnel-", id),
                                        ChannelEndpointRole::kServer,
                                        cfg_.stream_options);
      if (!wire_stream.ok()) {
        (void)ngtcp2_conn_shutdown_stream(
            quic_, 0, id, AppErrorFromStatus(wire_stream.status()));
        streams_.erase(id);
        return 0;
      }
      OnQuicTunnelStream handler;
      {
        thread::MutexLock lock(&cb_mu_);
        handler = on_client_stream_;
      }
      if (!handler) {
        (void)ngtcp2_conn_shutdown_stream(
            quic_, 0, id,
            static_cast<uint64_t>(absl::StatusCode::kUnavailable));
        streams_.erase(id);
        return 0;
      }
      std::shared_ptr<WireStream> accepted = std::move(*wire_stream);
      a11::Schedule([handler = std::move(handler),
                     accepted = std::move(accepted)]() mutable {
        absl::Status st = handler(accepted).Await().status();
        if (!st.ok()) {
          (void)accepted->Abort(st);
        }
      });
    }

    if (size > 0) {
      s->rx_buf.append(reinterpret_cast<const char*>(data), size);
    }
    while (s->rx_buf.size() >= 4) {
      const uint32_t frame_len = DecodeUint32Be(s->rx_buf.data());
      if (frame_len > cfg_.max_frame_size) {
        if (s->channel != nullptr) {
          s->channel->DeliverError(absl::ResourceExhaustedError(
              "QUIC tunnel inbound frame exceeds max_frame_size"));
        }
        AbortStreamOnLoop(
            id, absl::ResourceExhaustedError("Frame exceeds max_frame_size"));
        return 0;
      }
      if (s->rx_buf.size() < 4 + frame_len) {
        break;
      }
      std::string payload(s->rx_buf.data() + 4, frame_len);
      s->rx_buf.erase(0, 4 + frame_len);
      if (s->channel != nullptr) {
        s->channel->DeliverFrame(std::move(payload));
      }
    }
    if (fin && !s->rx_fin) {
      s->rx_fin = true;
      if (s->channel != nullptr) {
        if (!s->rx_buf.empty()) {
          s->channel->DeliverError(
              absl::DataLossError("Truncated frame on QUIC tunnel stream"));
        } else {
          s->channel->DeliverClosed();
        }
      }
    }
    return 0;
  }

  int HandleControlData(const uint8_t* data, size_t size, bool fin) {
    StreamData* ctrl = FindStream(kControlStreamId);
    if (ctrl == nullptr) {
      auto owned = std::make_unique<StreamData>();
      owned->id = kControlStreamId;
      ctrl = owned.get();
      streams_.emplace(kControlStreamId, std::move(owned));
      stream_order_.push_back(kControlStreamId);
    }
    if (size > 0) {
      ctrl->rx_buf.append(reinterpret_cast<const char*>(data), size);
    }
    while (ctrl->rx_buf.size() >= 4) {
      const uint32_t len = DecodeUint32Be(ctrl->rx_buf.data());
      if (len > kControlFrameLimit) {
        CloseOnLoop(
            absl::InvalidArgumentError("QUIC tunnel control frame too large"));
        return 0;
      }
      if (ctrl->rx_buf.size() < 4 + len) {
        break;
      }
      std::string raw(ctrl->rx_buf.data() + 4, len);
      ctrl->rx_buf.erase(0, 4 + len);
      HandleControlMessage(raw);
    }
    if (fin) {
      CloseOnLoop(
          absl::UnavailableError("QUIC tunnel control stream closed by peer"));
    }
    return 0;
  }

  void HandleControlMessage(std::string_view raw) {
    absl::StatusOr<nlohmann::json> parsed =
        a11::ParseJson(raw, "tunnel_control");
    if (!parsed.ok() || !parsed->is_object()) {
      CloseOnLoop(absl::InvalidArgumentError("Malformed tunnel control JSON"));
      return;
    }
    const std::string type = parsed->value("type", std::string{});
    if (cfg_.server) {
      if (type == "hello") {
        if (hello_received_) {
          return;
        }
        hello_received_ = true;
        QuicTunnelAdmission admission;
        admission.identity = parsed->value("identity", std::string{});
        if (auto it = parsed->find("headers");
            it != parsed->end() && it->is_array()) {
          for (const auto& pair : *it) {
            if (pair.is_array() && pair.size() == 2 && pair[0].is_string() &&
                pair[1].is_string()) {
              admission.headers.emplace_back(pair[0].get<std::string>(),
                                             pair[1].get<std::string>());
            }
          }
        }
        NormalizeHttpHeaders(&admission.headers);
        if (on_server_hello) {
          on_server_hello(shared_from_this(), std::move(admission));
        } else {
          FinishServerAdmission(admission.identity, absl::OkStatus());
        }
      } else if (type == "ping") {
        SendControlJsonOnLoop({{"type", "pong"}});
        ScheduleFlush();
      }
    } else {
      if (type == "welcome") {
        const bool ok = parsed->value("ok", false);
        if (!ok) {
          const int code = parsed->value(
              "code", static_cast<int>(absl::StatusCode::kPermissionDenied));
          const std::string msg =
              parsed->value("message", std::string("Tunnel admission denied"));
          CloseOnLoop(
              absl::Status(static_cast<absl::StatusCode>(code), msg));
          return;
        }
        connected_.store(true, std::memory_order_release);
        ready_promise_.SetValue(a11::Unit{}).IgnoreError();
        StartClientKeepalive();
      } else if (type == "pong") {
        // Keepalive acknowledged.
      }
    }
  }

  void StartClientKeepalive() {
    if (closed_ || cfg_.server ||
        cfg_.keepalive_interval <= absl::ZeroDuration()) {
      return;
    }
    keepalive_timer_ =
        UvExecutor::Instance().loop()->resource<uvw::timer_handle>();
    const uint64_t ms = static_cast<uint64_t>(
        std::max<int64_t>(1000, absl::ToInt64Milliseconds(cfg_.keepalive_interval)));
    std::weak_ptr<TunnelConnection> weak = shared_from_this();
    keepalive_timer_->on<uvw::timer_event>([weak](const auto&, auto&) {
      if (auto self = weak.lock()) {
        if (!self->closed_ && self->connected_.load()) {
          self->SendControlJsonOnLoop({{"type", "ping"}});
          self->ScheduleFlush();
        }
      }
    });
    keepalive_timer_->start(uvw::timer_handle::time{ms},
                            uvw::timer_handle::time{ms});
  }

  void OnAckedStreamData(int64_t id, uint64_t offset, uint64_t size) {
    StreamData* s = FindStream(id);
    if (s == nullptr) {
      return;
    }
    s->tx_acked_offset = std::max(s->tx_acked_offset, offset + size);
    while (!s->tx_queue.empty() &&
           s->tx_queue.front().offset + s->tx_queue.front().data.size() <=
               s->tx_acked_offset) {
      s->tx_queue.pop_front();
    }
    if (s->channel != nullptr) {
      s->channel->NotifyBufferedAmount(
          static_cast<size_t>(s->tx_total_enqueued - s->tx_acked_offset));
    }
  }

  void OnStreamReset(int64_t id, uint64_t app_error_code) {
    if (id == kControlStreamId) {
      CloseOnLoop(StatusFromAppError(app_error_code,
                                     "QUIC tunnel control stream reset"));
      return;
    }
    StreamData* s = FindStream(id);
    if (s != nullptr && s->channel != nullptr) {
      s->channel->DeliverError(
          StatusFromAppError(app_error_code, "QUIC tunnel stream reset"));
    }
  }

  void OnStreamClose(int64_t id, uint64_t app_error_code) {
    auto it = streams_.find(id);
    if (it != streams_.end()) {
      auto owned = std::move(it->second);
      streams_.erase(it);
      stream_order_.erase(
          std::remove(stream_order_.begin(), stream_order_.end(), id),
          stream_order_.end());
      if (owned->channel != nullptr) {
        if (app_error_code == kAppErrNoError) {
          owned->channel->DeliverClosed();
        } else {
          owned->channel->DeliverError(StatusFromAppError(
              app_error_code, "QUIC tunnel stream closed"));
        }
      }
    }
    if (!cfg_.server && (id & 0x03) == 0x01 && quic_ != nullptr) {
      // Replenish server-initiated bidi stream credit on the client.
      ngtcp2_conn_extend_max_streams_bidi(quic_, 1);
      ScheduleFlush();
    }
  }

  void ScheduleFlush() {
    if (closed_ || flush_scheduled_) {
      return;
    }
    flush_scheduled_ = true;
    std::weak_ptr<TunnelConnection> weak = shared_from_this();
    socket_->Defer([weak]() {
      auto self = weak.lock();
      if (self == nullptr || self->closed_) {
        return;
      }
      self->flush_scheduled_ = false;
      absl::Status st = self->Flush();
      if (!st.ok()) {
        self->CloseOnLoop(st);
      }
    });
  }

  void ArmTimer() {
    if (closed_ || timer_ == nullptr || quic_ == nullptr) {
      return;
    }
    const uint64_t now = TimestampNs();
    const uint64_t expiry = ngtcp2_conn_get_expiry(quic_);
    if (expiry == UINT64_MAX) {
      timer_->stop();
      return;
    }
    const uint64_t delay_ms =
        expiry > now ? (expiry - now + 999999ULL) / 1000000ULL : 1ULL;
    timer_->start(uvw::timer_handle::time{delay_ms},
                  uvw::timer_handle::time{0});
  }

  void OnTimer() {
    if (closed_ || quic_ == nullptr) {
      return;
    }
    const int rv = ngtcp2_conn_handle_expiry(quic_, TimestampNs());
    if (rv != 0) {
      CloseOnLoop(rv == NGTCP2_ERR_IDLE_CLOSE
                      ? absl::DeadlineExceededError("QUIC tunnel idle timeout")
                      : QuicError(rv));
      return;
    }
    absl::Status st = Flush();
    if (!st.ok()) {
      CloseOnLoop(st);
    }
  }

  std::shared_ptr<TunnelDatagramSocket> socket_;
  TunnelConnectionConfig cfg_;
  SslContext context_;
  a11::SharedPromise<a11::Unit> ready_promise_;
  std::atomic<bool> connected_{false};
  mutable thread::Mutex status_mu_;
  absl::Status status_ ABSL_GUARDED_BY(status_mu_);
  std::string admitted_identity_ ABSL_GUARDED_BY(status_mu_);
  mutable thread::Mutex cb_mu_;
  OnQuicTunnelStream on_client_stream_ ABSL_GUARDED_BY(cb_mu_);
  uint64_t serial_ = 0;

  bool closed_ = false;
  bool hello_received_ = false;
  bool flush_scheduled_ = false;
  bool processing_packets_ = false;
  sockaddr_storage peer_{};
  ngtcp2_conn* quic_ = nullptr;
  SSL* ssl_ = nullptr;
  ngtcp2_crypto_ossl_ctx* crypto_ = nullptr;
  ngtcp2_crypto_conn_ref crypto_ref_{};
  std::shared_ptr<uvw::timer_handle> timer_;
  std::shared_ptr<uvw::timer_handle> keepalive_timer_;
  absl::flat_hash_map<int64_t, std::unique_ptr<StreamData>> streams_;
  std::vector<int64_t> stream_order_;
  size_t rr_cursor_ = 0;
};

// --- QuicStreamBinaryChannel methods -----------------------------------------

absl::Status QuicStreamBinaryChannel::SetCallbacks(
    internal::BinaryChannelCallbacks callbacks) {
  thread::MutexLock lock(&mu_);
  callbacks_ = std::move(callbacks);
  return absl::OkStatus();
}

absl::Status QuicStreamBinaryChannel::ResetCallbacks() {
  thread::MutexLock lock(&mu_);
  callbacks_ = {};
  return absl::OkStatus();
}

absl::Status QuicStreamBinaryChannel::Open() {
  std::function<void()> on_open;
  std::function<void(std::string)> on_msg;
  std::function<void()> on_closed;
  std::function<void(absl::Status)> on_err;
  std::deque<std::string> queued;
  bool peer_closed = false;
  bool failed = false;
  absl::Status err;
  {
    thread::MutexLock lock(&mu_);
    opened_ = true;
    on_open = callbacks_.on_open;
    on_msg = callbacks_.on_message;
    on_closed = callbacks_.on_closed;
    on_err = callbacks_.on_error;
    queued.swap(pre_open_frames_);
    peer_closed = peer_closed_;
    failed = failed_;
    err = error_;
  }
  if (on_open) {
    on_open();
  }
  for (std::string& frame : queued) {
    if (on_msg) {
      on_msg(std::move(frame));
    }
  }
  if (failed) {
    if (on_err) {
      on_err(err);
    }
  } else if (peer_closed) {
    if (on_closed) {
      on_closed();
    }
  }
  return absl::OkStatus();
}

absl::Status QuicStreamBinaryChannel::Send(std::string bytes) {
  {
    thread::MutexLock lock(&mu_);
    if (local_closed_ || failed_) {
      return failed_ ? error_
                     : absl::FailedPreconditionError(
                           "QUIC tunnel stream is closed");
    }
  }
  std::shared_ptr<TunnelConnection> conn = conn_.lock();
  if (conn == nullptr) {
    return absl::UnavailableError("QUIC tunnel connection closed");
  }
  return conn->SendFrameFromChannel(stream_id_, std::move(bytes));
}

absl::StatusOr<size_t> QuicStreamBinaryChannel::BufferedAmount() const {
  thread::MutexLock lock(&mu_);
  return buffered_bytes_;
}

absl::StatusOr<bool> QuicStreamBinaryChannel::IsOpen() const {
  thread::MutexLock lock(&mu_);
  return opened_ && !local_closed_ && !failed_;
}

absl::Status QuicStreamBinaryChannel::Close() {
  {
    thread::MutexLock lock(&mu_);
    if (local_closed_) {
      return absl::OkStatus();
    }
    local_closed_ = true;
  }
  if (std::shared_ptr<TunnelConnection> conn = conn_.lock()) {
    return conn->CloseStreamFromChannel(stream_id_);
  }
  return absl::OkStatus();
}

absl::Status QuicStreamBinaryChannel::Abort(absl::Status status) {
  {
    thread::MutexLock lock(&mu_);
    local_closed_ = true;
    failed_ = true;
    error_ = status;
  }
  if (std::shared_ptr<TunnelConnection> conn = conn_.lock()) {
    return conn->AbortStreamFromChannel(stream_id_, std::move(status));
  }
  return absl::OkStatus();
}

void QuicStreamBinaryChannel::DeliverFrame(std::string frame) {
  std::function<void(std::string)> on_msg;
  {
    thread::MutexLock lock(&mu_);
    if (!opened_) {
      pre_open_frames_.push_back(std::move(frame));
      return;
    }
    on_msg = callbacks_.on_message;
  }
  if (on_msg) {
    on_msg(std::move(frame));
  }
}

void QuicStreamBinaryChannel::DeliverClosed() {
  std::function<void()> on_closed;
  {
    thread::MutexLock lock(&mu_);
    if (peer_closed_ || failed_) {
      return;
    }
    peer_closed_ = true;
    if (!opened_) {
      return;
    }
    on_closed = callbacks_.on_closed;
  }
  if (on_closed) {
    on_closed();
  }
}

void QuicStreamBinaryChannel::DeliverError(absl::Status status) {
  std::function<void(absl::Status)> on_err;
  {
    thread::MutexLock lock(&mu_);
    if (failed_) {
      return;
    }
    failed_ = true;
    error_ = status;
    if (!opened_) {
      return;
    }
    on_err = callbacks_.on_error;
  }
  if (on_err) {
    on_err(std::move(status));
  }
}

void QuicStreamBinaryChannel::NotifyBufferedAmount(size_t bytes) {
  std::function<void()> on_low;
  {
    thread::MutexLock lock(&mu_);
    buffered_bytes_ = bytes;
    if (bytes > kLowWaterMarkBytes) {
      was_above_low_water_ = true;
    } else if (was_above_low_water_) {
      was_above_low_water_ = false;
      on_low = callbacks_.on_buffered_amount_low;
    }
  }
  if (on_low) {
    on_low();
  }
}

}  // namespace

// --- Options Validation ------------------------------------------------------

absl::Status QuicTunnelClientOptions::Validate() const {
  if (deadline <= absl::InfinitePast()) {
    return absl::InvalidArgumentError("QUIC tunnel deadline is invalid");
  }
  if (connect_timeout <= absl::ZeroDuration()) {
    return absl::InvalidArgumentError("QUIC tunnel connect_timeout must be > 0");
  }
  if (max_concurrent_streams == 0) {
    return absl::InvalidArgumentError(
        "QUIC tunnel max_concurrent_streams must be positive");
  }
  if (max_frame_size == 0) {
    return absl::InvalidArgumentError(
        "QUIC tunnel max_frame_size must be positive");
  }
  return stream_options.Validate();
}

absl::Status QuicTunnelServerOptions::Validate() const {
  if (bind_address.empty()) {
    return absl::InvalidArgumentError("QUIC tunnel bind_address is empty");
  }
  if (tls.certificate_pem_file.empty() || tls.key_pem_file.empty()) {
    return absl::InvalidArgumentError(
        "QUIC tunnel server requires TLS certificate and private key files");
  }
  if (max_concurrent_streams == 0 || max_connections == 0 ||
      max_frame_size == 0) {
    return absl::InvalidArgumentError(
        "QUIC tunnel server limits must be positive");
  }
  return stream_options.Validate();
}

// --- QuicTunnelClient --------------------------------------------------------

struct QuicTunnelClient::Impl {
  std::string identity;
  std::shared_ptr<TunnelConnection> conn;
};

QuicTunnelClient::QuicTunnelClient(std::shared_ptr<Impl> impl)
    : impl_(std::move(impl)) {}

QuicTunnelClient::~QuicTunnelClient() { (void)Close(); }

a11::Future<std::shared_ptr<QuicTunnelClient>> QuicTunnelClient::Connect(
    std::string url, std::string identity, OnQuicTunnelStream on_stream,
    QuicTunnelClientOptions options) {
  return a11::Submit<std::shared_ptr<QuicTunnelClient>>(
      [url = std::move(url), identity = std::move(identity),
       on_stream = std::move(on_stream),
       options = std::move(options)]() mutable
          -> absl::StatusOr<std::shared_ptr<QuicTunnelClient>> {
        ABSL_RETURN_IF_ERROR(data::ValidateName(identity));
        ABSL_RETURN_IF_ERROR(options.Validate());
        ABSL_ASSIGN_OR_RETURN(auto host_port, ParseTunnelEndpoint(url));
        const std::string& host = host_port.first;
        const uint16_t port = host_port.second;

        const absl::Time effective_deadline =
            std::min(options.deadline, absl::Now() + options.connect_timeout);
        if (effective_deadline <= absl::Now()) {
          return absl::DeadlineExceededError(
              "QUIC tunnel connect deadline exceeded");
        }

        // Resolve peer address on libuv.
        a11::SharedPromise<sockaddr_storage> resolved;
        ABSL_RETURN_IF_ERROR(RunStatusOnUv([resolved, host, port]() {
          auto req =
              UvExecutor::Instance().loop()->resource<uvw::get_addr_info_req>();
          req->on<uvw::addr_info_event>([resolved](const auto& ev, auto&) {
            if (ev.data == nullptr) {
              resolved
                  .SetStatus(absl::UnavailableError(
                      "QUIC tunnel DNS returned no address"))
                  .IgnoreError();
              return;
            }
            // Prefer IPv4 when available for widest NAT/UDP compatibility.
            const addrinfo* chosen = ev.data.get();
            for (const addrinfo* p = ev.data.get(); p != nullptr;
                 p = p->ai_next) {
              if (p->ai_family == AF_INET) {
                chosen = p;
                break;
              }
            }
            sockaddr_storage addr{};
            std::memcpy(&addr, chosen->ai_addr, chosen->ai_addrlen);
            resolved.SetValue(addr).IgnoreError();
          });
          req->on<uvw::error_event>([resolved](const auto& ev, auto&) {
            resolved.SetStatus(UvError(ev.code(), "QUIC tunnel DNS"))
                .IgnoreError();
          });
          addrinfo hints{};
          hints.ai_family = AF_UNSPEC;
          hints.ai_socktype = SOCK_DGRAM;
          const int rv = req->addr_info(host, absl::StrCat(port), &hints);
          return rv == 0 ? absl::OkStatus()
                         : UvError(rv, "QUIC tunnel DNS start");
        }));
        ABSL_ASSIGN_OR_RETURN(sockaddr_storage peer,
                              resolved.future().Await(effective_deadline));

        TunnelConnectionConfig conn_cfg;
        conn_cfg.server = false;
        conn_cfg.tls = options.tls;
        conn_cfg.tls.enabled = true;
        conn_cfg.connect_timeout = options.connect_timeout;
        conn_cfg.idle_timeout = options.idle_timeout;
        conn_cfg.keepalive_interval = options.keepalive_interval;
        conn_cfg.max_concurrent_streams = options.max_concurrent_streams;
        conn_cfg.max_frame_size = options.max_frame_size;
        conn_cfg.initial_stream_window_bytes =
            options.initial_stream_window_bytes;
        conn_cfg.initial_connection_window_bytes =
            options.initial_connection_window_bytes;
        conn_cfg.identity = identity;
        conn_cfg.headers = options.headers;
        conn_cfg.stream_options = options.stream_options;

        ABSL_ASSIGN_OR_RETURN(
            std::shared_ptr<TunnelConnection> conn,
            RunOnUv<std::shared_ptr<TunnelConnection>>(
                [peer, host, conn_cfg = std::move(conn_cfg),
                 on_stream = std::move(on_stream)]() mutable
                    -> absl::StatusOr<std::shared_ptr<TunnelConnection>> {
                  sockaddr_storage bind{};
                  const auto* remote =
                      reinterpret_cast<const sockaddr*>(&peer);
                  if (remote->sa_family == AF_INET6) {
                    uv_ip6_addr("::", 0,
                                reinterpret_cast<sockaddr_in6*>(&bind));
                  } else {
                    uv_ip4_addr("0.0.0.0", 0,
                                reinterpret_cast<sockaddr_in*>(&bind));
                  }
                  ABSL_ASSIGN_OR_RETURN(
                      auto sock,
                      TunnelDatagramSocket::Bind(
                          reinterpret_cast<const sockaddr*>(&bind)));
                  auto c = std::make_shared<TunnelConnection>(
                      sock, std::move(conn_cfg));
                  c->SetOnClientStream(std::move(on_stream));
                  absl::Status init_st = c->Initialize(remote, nullptr, host);
                  if (!init_st.ok()) {
                    c->CloseOnLoop(init_st);
                    return init_st;
                  }
                  std::weak_ptr<TunnelConnection> weak = c;
                  sock->receive = [weak](const uint8_t* data, size_t size,
                                         const sockaddr* from) {
                    if (auto held = weak.lock()) {
                      held->Receive(data, size, from);
                    }
                  };
                  absl::Status fl = c->Flush();
                  if (!fl.ok()) {
                    c->CloseOnLoop(fl);
                    return fl;
                  }
                  return c;
                }));

        const absl::Status ready_st =
            conn->Ready().Await(effective_deadline).status();
        if (!ready_st.ok()) {
          (void)conn->Close(ready_st);
          return ready_st;
        }
        auto impl = std::make_shared<Impl>();
        impl->identity = std::move(identity);
        impl->conn = std::move(conn);
        return std::shared_ptr<QuicTunnelClient>(
            new QuicTunnelClient(std::move(impl)));
      });
}

absl::Status QuicTunnelClient::Close() {
  if (impl_ == nullptr || impl_->conn == nullptr) {
    return absl::OkStatus();
  }
  return impl_->conn->Close(absl::CancelledError("QUIC tunnel client closed"));
}

absl::Status QuicTunnelClient::SetOnStream(OnQuicTunnelStream on_stream) {
  if (impl_ == nullptr || impl_->conn == nullptr) {
    return absl::FailedPreconditionError("QUIC tunnel client is closed");
  }
  impl_->conn->SetOnClientStream(std::move(on_stream));
  return absl::OkStatus();
}

std::string QuicTunnelClient::identity() const {
  return impl_ == nullptr ? "" : impl_->identity;
}

bool QuicTunnelClient::connected() const {
  return impl_ != nullptr && impl_->conn != nullptr && impl_->conn->connected();
}

absl::Status QuicTunnelClient::GetStatus() const {
  if (impl_ == nullptr || impl_->conn == nullptr) {
    return absl::CancelledError("QUIC tunnel client closed");
  }
  return impl_->conn->status();
}

// --- QuicTunnelServer --------------------------------------------------------

struct QuicTunnelServer::Impl
    : public std::enable_shared_from_this<QuicTunnelServer::Impl> {
  QuicTunnelServerOptions options;
  std::shared_ptr<TunnelDatagramSocket> socket;
  SslContext tls_context;  // Loop-thread owned.
  uint16_t bound_port = 0;

  // Loop-thread owned CID routing table.
  absl::flat_hash_map<std::string, std::shared_ptr<TunnelConnection>> by_cid;

  // Thread-safe admitted identity lookup table.
  mutable thread::Mutex mu;
  bool running ABSL_GUARDED_BY(mu) = true;
  uint64_t next_serial ABSL_GUARDED_BY(mu) = 1;
  absl::flat_hash_map<std::string, std::shared_ptr<TunnelConnection>>
      by_identity ABSL_GUARDED_BY(mu);

  void HandleDatagram(const uint8_t* data, size_t size, const sockaddr* peer) {
    ngtcp2_version_cid pkt{};
    if (ngtcp2_pkt_decode_version_cid(&pkt, data, size, kCidLength) != 0) {
      return;
    }
    auto it = by_cid.find(CidKey(pkt.dcid, pkt.dcidlen));
    std::shared_ptr<TunnelConnection> conn;
    if (it != by_cid.end()) {
      conn = it->second;
    } else {
      if (by_cid.size() >= options.max_connections * 4) {
        return;
      }
      ngtcp2_pkt_hd initial{};
      if (ngtcp2_accept(&initial, data, size) != 0) {
        return;
      }
      TunnelConnectionConfig cfg;
      cfg.server = true;
      cfg.tls = options.tls;
      cfg.tls.enabled = true;
      cfg.connect_timeout = options.handshake_timeout;
      cfg.idle_timeout = options.idle_timeout;
      cfg.max_concurrent_streams = options.max_concurrent_streams;
      cfg.max_frame_size = options.max_frame_size;
      cfg.initial_stream_window_bytes = options.initial_stream_window_bytes;
      cfg.initial_connection_window_bytes =
          options.initial_connection_window_bytes;
      cfg.stream_options = options.stream_options;

      conn = std::make_shared<TunnelConnection>(socket, std::move(cfg),
                                                tls_context);
      {
        thread::MutexLock lock(&mu);
        if (!running) {
          return;
        }
        conn->set_serial(next_serial++);
      }
      std::weak_ptr<Impl> weak = shared_from_this();
      conn->register_cid = [weak](const ngtcp2_cid& cid,
                                  std::shared_ptr<TunnelConnection> c) {
        if (auto self = weak.lock()) {
          self->by_cid[CidKey(cid.data, cid.datalen)] = std::move(c);
        }
      };
      conn->retire_cid = [weak](const ngtcp2_cid& cid) {
        if (auto self = weak.lock()) {
          self->by_cid.erase(CidKey(cid.data, cid.datalen));
        }
      };
      conn->on_server_hello = [weak](std::shared_ptr<TunnelConnection> c,
                                     QuicTunnelAdmission admission) {
        if (auto self = weak.lock()) {
          self->AdmitConnection(std::move(c), std::move(admission));
        }
      };
      conn->on_closed = [weak](TunnelConnection* raw) {
        if (auto self = weak.lock()) {
          self->OnConnectionClosedOnLoop(raw);
        }
      };

      absl::Status init_st = conn->Initialize(peer, &initial, {});
      if (!init_st.ok()) {
        conn->CloseOnLoop(init_st);
        return;
      }
    }
    conn->Receive(data, size, peer);
  }

  void AdmitConnection(std::shared_ptr<TunnelConnection> conn,
                       QuicTunnelAdmission admission) {
    absl::Status name_st = data::ValidateName(admission.identity);
    if (!name_st.ok()) {
      conn->FinishServerAdmission(admission.identity, name_st);
      return;
    }
    std::shared_ptr<Impl> self = shared_from_this();
    a11::Schedule([self, conn = std::move(conn),
                   admission = std::move(admission)]() mutable {
      absl::Status decision = absl::OkStatus();
      if (self->options.on_admit) {
        decision = self->options.on_admit(admission).Await().status();
      }
      if (!decision.ok()) {
        (void)UvExecutor::Instance().Post([conn, id = admission.identity,
                                           decision]() {
          conn->FinishServerAdmission(id, decision);
        });
        return;
      }

      std::shared_ptr<TunnelConnection> displaced;
      bool rejected_duplicate = false;
      bool server_stopped = false;
      {
        thread::MutexLock lock(&self->mu);
        if (!self->running) {
          server_stopped = true;
        } else {
          auto it = self->by_identity.find(admission.identity);
          if (it != self->by_identity.end()) {
            if (self->options.replace_existing) {
              displaced = std::move(it->second);
              it->second = conn;
            } else {
              rejected_duplicate = true;
            }
          } else {
            self->by_identity.emplace(admission.identity, conn);
          }
        }
      }

      if (server_stopped) {
        (void)UvExecutor::Instance().Post([conn, id = admission.identity]() {
          conn->FinishServerAdmission(
              id, absl::CancelledError("QUIC tunnel server stopped"));
        });
        return;
      }
      if (rejected_duplicate) {
        (void)UvExecutor::Instance().Post([conn, id = admission.identity]() {
          conn->FinishServerAdmission(
              id, absl::AlreadyExistsError(
                      absl::StrCat("Identity already has a tunnel: ", id)));
        });
        return;
      }
      if (displaced != nullptr) {
        (void)displaced->Close(
            absl::CancelledError("Replaced by newer tunnel connection"));
      }
      (void)UvExecutor::Instance().Post([conn, id = admission.identity]() {
        conn->FinishServerAdmission(id, absl::OkStatus());
      });
    });
  }

  void OnConnectionClosedOnLoop(TunnelConnection* raw) {
    absl::erase_if(by_cid,
                   [raw](const auto& kv) { return kv.second.get() == raw; });
    const std::string id = raw->admitted_identity();
    if (id.empty()) {
      return;
    }
    bool departed = false;
    {
      thread::MutexLock lock(&mu);
      auto it = by_identity.find(id);
      if (it != by_identity.end() && it->second->serial() == raw->serial()) {
        by_identity.erase(it);
        departed = true;
      }
    }
    if (departed && options.on_departed) {
      auto cb = options.on_departed;
      a11::Schedule([cb = std::move(cb), id]() { cb(id); });
    }
  }
};

QuicTunnelServer::QuicTunnelServer(std::shared_ptr<Impl> impl)
    : impl_(std::move(impl)) {}

QuicTunnelServer::~QuicTunnelServer() { (void)Stop(); }

absl::StatusOr<std::shared_ptr<QuicTunnelServer>> QuicTunnelServer::Create(
    QuicTunnelServerOptions options) {
  ABSL_RETURN_IF_ERROR(options.Validate());
  ABSL_ASSIGN_OR_RETURN(SslContext tls_ctx,
                        CreateTunnelTlsContext(options.tls, /*server=*/true));

  sockaddr_storage bind{};
  int rv = uv_ip4_addr(options.bind_address.c_str(), options.port,
                       reinterpret_cast<sockaddr_in*>(&bind));
  if (rv != 0) {
    rv = uv_ip6_addr(options.bind_address.c_str(), options.port,
                     reinterpret_cast<sockaddr_in6*>(&bind));
  }
  if (rv != 0) {
    return UvError(rv, "QUIC tunnel bind address");
  }

  auto impl = std::make_shared<Impl>();
  impl->options = std::move(options);
  impl->tls_context = std::move(tls_ctx);

  ABSL_RETURN_IF_ERROR(RunStatusOnUv([impl, bind]() mutable -> absl::Status {
    ABSL_ASSIGN_OR_RETURN(
        impl->socket,
        TunnelDatagramSocket::Bind(reinterpret_cast<const sockaddr*>(&bind)));
    const auto* addr = reinterpret_cast<const sockaddr*>(&impl->socket->local);
    impl->bound_port = ntohs(
        addr->sa_family == AF_INET6
            ? reinterpret_cast<const sockaddr_in6*>(addr)->sin6_port
            : reinterpret_cast<const sockaddr_in*>(addr)->sin_port);
    std::weak_ptr<Impl> weak = impl;
    impl->socket->receive = [weak](const uint8_t* data, size_t size,
                                   const sockaddr* peer) {
      if (auto self = weak.lock()) {
        self->HandleDatagram(data, size, peer);
      }
    };
    return absl::OkStatus();
  }));

  return std::shared_ptr<QuicTunnelServer>(
      new QuicTunnelServer(std::move(impl)));
}

absl::StatusOr<std::shared_ptr<WireStream>> QuicTunnelServer::OpenStream(
    std::string_view identity, std::optional<WireStreamOptions> options) {
  std::shared_ptr<TunnelConnection> conn;
  WireStreamOptions opts;
  {
    thread::MutexLock lock(&impl_->mu);
    if (!impl_->running) {
      return absl::CancelledError("QUIC tunnel server is stopped");
    }
    auto it = impl_->by_identity.find(std::string(identity));
    if (it == impl_->by_identity.end()) {
      return absl::NotFoundError(
          absl::StrCat("No active QUIC tunnel for ", identity));
    }
    conn = it->second;
    opts = options.value_or(impl_->options.stream_options);
  }
  return conn->OpenServerStream(std::move(opts));
}

bool QuicTunnelServer::HasIdentity(std::string_view identity) const {
  thread::MutexLock lock(&impl_->mu);
  auto it = impl_->by_identity.find(std::string(identity));
  return it != impl_->by_identity.end() && it->second->connected();
}

absl::Status QuicTunnelServer::Disconnect(std::string_view identity) {
  std::shared_ptr<TunnelConnection> conn;
  {
    thread::MutexLock lock(&impl_->mu);
    auto it = impl_->by_identity.find(std::string(identity));
    if (it == impl_->by_identity.end()) {
      return absl::NotFoundError(
          absl::StrCat("No active QUIC tunnel for ", identity));
    }
    conn = std::move(it->second);
    impl_->by_identity.erase(it);
  }
  absl::Status st =
      conn->Close(absl::CancelledError("QUIC tunnel disconnected by server"));
  if (impl_->options.on_departed) {
    auto cb = impl_->options.on_departed;
    std::string id(identity);
    a11::Schedule([cb = std::move(cb), id = std::move(id)]() { cb(id); });
  }
  return st;
}

absl::Status QuicTunnelServer::ReloadTls(std::string cert_file,
                                         std::string key_file) {
  if (cert_file.empty() || key_file.empty()) {
    return absl::InvalidArgumentError(
        "QUIC tunnel TLS reload requires cert and key files");
  }
  Http2TlsOptions updated = impl_->options.tls;
  updated.enabled = true;
  updated.certificate_pem_file = std::move(cert_file);
  updated.key_pem_file = std::move(key_file);
  ABSL_ASSIGN_OR_RETURN(SslContext new_ctx,
                        CreateTunnelTlsContext(updated, /*server=*/true));
  SslContext old_ctx;
  auto impl = impl_;
  return RunStatusOnUv(
      [impl, new_ctx = std::move(new_ctx), &old_ctx]() mutable -> absl::Status {
        if (impl->socket == nullptr || impl->socket->closing) {
          return absl::FailedPreconditionError("QUIC tunnel server is stopped");
        }
        old_ctx = std::move(impl->tls_context);
        impl->tls_context = std::move(new_ctx);
        return absl::OkStatus();
      });
}

absl::Status QuicTunnelServer::Stop() {
  if (impl_ == nullptr) {
    return absl::OkStatus();
  }
  absl::flat_hash_map<std::string, std::shared_ptr<TunnelConnection>> conns;
  {
    thread::MutexLock lock(&impl_->mu);
    if (!impl_->running) {
      return absl::OkStatus();
    }
    impl_->running = false;
    conns.swap(impl_->by_identity);
  }
  auto impl = impl_;
  return RunStatusOnUv([impl, conns = std::move(conns)]() mutable {
    auto all = std::move(impl->by_cid);
    impl->by_cid.clear();
    for (auto& [k, c] : all) {
      (void)k;
      if (c != nullptr) {
        c->on_closed = {};
        c->CloseOnLoop(absl::CancelledError("QUIC tunnel server stopped"));
      }
    }
    for (auto& [k, c] : conns) {
      (void)k;
      if (c != nullptr) {
        c->on_closed = {};
        c->CloseOnLoop(absl::CancelledError("QUIC tunnel server stopped"));
      }
    }
    if (impl->socket != nullptr) {
      impl->socket->Close();
    }
    return absl::OkStatus();
  });
}

std::uint16_t QuicTunnelServer::port() const {
  return impl_ == nullptr ? 0 : impl_->bound_port;
}

bool QuicTunnelServer::running() const {
  if (impl_ == nullptr) {
    return false;
  }
  thread::MutexLock lock(&impl_->mu);
  return impl_->running;
}

}  // namespace a11::net
