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
 * @brief Shared TCP/TLS/libuv transport for HTTP connections.
 *
 * HttpTransport owns the socket, optional OpenSSL BIO pump and libuv lifecycle
 * shared by HTTP/1.1 and HTTP/2 connections. Derived connections handle
 * plaintext input, protocol preambles and closure. The libuv executor and
 * RunOnUv helpers come from a11/uv/loop.h.
 */

#ifndef A11_NET_INTERNAL_HTTP_TRANSPORT_H_
#define A11_NET_INTERNAL_HTTP_TRANSPORT_H_

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <uvw.hpp>
#include <vector>

#include <absl/base/no_destructor.h>
#include <absl/base/nullability.h>
#include <absl/container/flat_hash_map.h>
#include <absl/container/flat_hash_set.h>
#include <absl/log/log.h>
#include <absl/status/status.h>
#include <absl/status/status_macros.h>
#include <absl/status/statusor.h>
#include <absl/strings/str_cat.h>
#include <absl/time/time.h>
#include <openssl/err.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>
#include <uv.h>

#include "a11/concurrency/future.h"
#include "a11/factory.h"
#include "a11/internal/environment.h"
#include "a11/io/read_buffer.h"
#include "a11/net/http2.h"
#include "a11/net/internal/http_session.h"
#if defined(_WIN32)
#include "a11/net/internal/tls_windows.h"
#elif defined(__APPLE__)
#include <TargetConditionals.h>
#if TARGET_OS_IPHONE
#include "a11/net/internal/tls_apple.h"
#endif
#elif defined(__ANDROID__)
#include "a11/net/internal/tls_android.h"
#endif
#include "a11/uv/loop.h"
#include "thread/boost_primitives.h"

namespace a11::net::internal {

// The loop, the executor and the marshalling helpers now live in a11::uv -- an
// event loop is not an HTTP concept, and the Flow standard library needs the
// same one.
using ::a11::uv::RunOnUv;
using ::a11::uv::RunStatusOnUv;
using ::a11::uv::UvError;
using ::a11::uv::UvExecutor;

inline std::string OpenSslErrorMessage(std::string_view operation) {
  const unsigned long code = ERR_get_error();
  if (code == 0) {
    return std::string(operation);
  }
  char message[256];
  ERR_error_string_n(code, message, sizeof(message));
  return absl::StrCat(operation, ": ", message);
}

inline absl::Status TlsError(std::string_view operation) {
  return absl::UnavailableError(OpenSslErrorMessage(operation));
}

using SslContext = std::shared_ptr<SSL_CTX>;

/**
 * The socket receive buffer requested for every HTTP connection.
 *
 * Sized as a bandwidth-delay product for a fast path -- a few gigabits at tens
 * of milliseconds -- because the kernel default is small enough to cap a single
 * connection well below the link. It doubles as the slack that absorbs data
 * already in flight when a reader pauses.
 */
constexpr std::size_t kSocketReceiveBufferSize = 4 * 1024 * 1024;

/**
 * How much plaintext to pull out of OpenSSL per SSL_read_ex.
 *
 * Reused across reads rather than allocated per call, and not
 * zero-initialised: a `std::array<char, N> buf{}` costs a memset of the whole
 * buffer on every TCP read for bytes that are about to be overwritten. Held on
 * the transport rather than on the stack because the libuv loop runs on a
 * std::thread, whose default stack is far smaller than the main thread's.
 */
constexpr std::size_t kTlsPlaintextBufferSize = 256 * 1024;

// ALPN protocol identifiers in OpenSSL wire form (length-prefixed).
inline constexpr unsigned char kH2Alpn[] = {2, 'h', '2'};
inline constexpr unsigned char kHttp1Alpn[] = {8,   'h', 't', 't', 'p',
                                               '/', '1', '.', '1'};

/**
 * @brief The set of HTTP protocols a transport is willing to speak.
 *
 * Threaded from Http2Options into the TLS context (which ALPN identifiers to
 * advertise/select) and the cleartext path (which prior-knowledge bytes to
 * accept). At least one flavour is always enabled.
 */
struct ProtocolPolicy {
  bool enable_h2 = true;     ///< HTTP/2 over TLS (ALPN "h2").
  bool enable_h2c = true;    ///< HTTP/2 cleartext, prior-knowledge preface.
  bool enable_http1 = true;  ///< HTTP/1.1 (ALPN "http/1.1" and/or cleartext).
  /// Client-side ALPN/attempt ordering and downgrade behaviour.
  Http2Options::ProtocolPreference client_preference =
      Http2Options::ProtocolPreference::kAuto;

  static ProtocolPolicy FromOptions(const Http2Options& options) {
    return ProtocolPolicy{.enable_h2 = options.enable_h2,
                          .enable_h2c = options.enable_h2c,
                          .enable_http1 = options.enable_http1,
                          .client_preference = options.client_preference};
  }
};

// Whether the client's length-prefixed ALPN list offers @p protocol.
inline bool AlpnListOffers(const unsigned char* absl_nonnull input,
                           unsigned int length, std::string_view protocol) {
  unsigned int offset = 0;
  while (offset < length) {
    const unsigned int entry_length = input[offset];
    if (entry_length == 0 || offset + 1 + entry_length > length) {
      return false;
    }
    const std::string_view entry(
        reinterpret_cast<const char*>(input + offset + 1), entry_length);
    if (entry == protocol) {
      return true;
    }
    offset += 1 + entry_length;
  }
  return false;
}

// Server ALPN selection callback. Prefers h2 over http/1.1 among the protocols
// both offered and enabled by the policy. The returned pointer references the
// static ALPN constants so it stays valid after the callback returns.
inline int SelectAlpn(SSL* absl_nullable,
                      const unsigned char* absl_nonnull* absl_nonnull output,
                      unsigned char* absl_nonnull output_length,
                      const unsigned char* absl_nonnull input,
                      unsigned int input_length,
                      void* absl_nullable argument) noexcept {
  const auto* policy = static_cast<const ProtocolPolicy*>(argument);
  const bool allow_h2 = policy == nullptr || policy->enable_h2;
  const bool allow_http1 = policy != nullptr && policy->enable_http1;
  if (allow_h2 && AlpnListOffers(input, input_length, "h2")) {
    *output = &kH2Alpn[1];  // "h2" without the length prefix.
    *output_length = 2;
    return SSL_TLSEXT_ERR_OK;
  }
  if (allow_http1 && AlpnListOffers(input, input_length, "http/1.1")) {
    *output = &kHttp1Alpn[1];  // "http/1.1" without the length prefix.
    *output_length = 8;
    return SSL_TLSEXT_ERR_OK;
  }
  return SSL_TLSEXT_ERR_ALERT_FATAL;
}

inline absl::Status LoadCertificateAndKey(SSL_CTX* absl_nonnull context,
                                          const Http2TlsOptions& options) {
  if (options.certificate_pem_file.empty()) {
    return absl::OkStatus();
  }
  ERR_clear_error();
  if (SSL_CTX_use_certificate_chain_file(
          context, options.certificate_pem_file.c_str()) != 1) {
    return absl::InvalidArgumentError(
        OpenSslErrorMessage("Loading the TLS certificate"));
  }
  ERR_clear_error();
  if (SSL_CTX_use_PrivateKey_file(context, options.key_pem_file.c_str(),
                                  SSL_FILETYPE_PEM) != 1) {
    return absl::InvalidArgumentError(
        OpenSslErrorMessage("Loading the TLS private key"));
  }
  ERR_clear_error();
  if (SSL_CTX_check_private_key(context) != 1) {
    return absl::InvalidArgumentError(
        OpenSslErrorMessage("Checking the TLS private key"));
  }
  return absl::OkStatus();
}

/** Builds an OpenSSL context advertising the policy's ALPN protocols. */
/**
 * @brief Builds an OpenSSL context advertising the policy's ALPN protocols.
 *
 * @param options TLS certificate/verification policy.
 * @param server Whether this is a server (accept) or client (connect) context.
 * @param policy Which HTTP protocols to advertise/select over ALPN. The server
 *     ALPN callback keeps a copy alive via SSL_CTX app data.
 */
inline std::string DiscoverCaBundle() {
  if (const auto custom = a11::internal::EnvironmentValue("SSL_CERT_FILE");
      custom.has_value() && !custom->empty()) {
    return *custom;
  }
#if !defined(_WIN32)
  static constexpr std::array<const char*, 6> kCandidates = {
      "/etc/ssl/cert.pem",                     // macOS, BSD
      "/etc/ssl/certs/ca-certificates.crt",    // Debian, Ubuntu, Alpine
      "/etc/pki/tls/certs/ca-bundle.crt",      // Fedora, RHEL
      "/etc/ssl/ca-bundle.pem",                // openSUSE
      "/opt/homebrew/etc/openssl@3/cert.pem",  // Homebrew, Apple silicon
      "/usr/local/etc/openssl@3/cert.pem",     // Homebrew, Intel
  };
  for (const char* candidate : kCandidates) {
    std::error_code error;
    if (std::filesystem::is_regular_file(candidate, error)) {
      return candidate;
    }
  }
#endif
  return "";
}

inline absl::StatusOr<SslContext> CreateTlsContext(
    const Http2TlsOptions& options, bool server,
    ProtocolPolicy policy = ProtocolPolicy{}) {
  ABSL_RETURN_IF_ERROR(options.Validate());
  if (!options.enabled) {
    return SslContext{};
  }
  if (server && options.certificate_pem_file.empty()) {
    return absl::InvalidArgumentError(
        "A TLS HTTP server requires a certificate and private key");
  }

  ERR_clear_error();
  SSL_CTX* raw =
      SSL_CTX_new(server ? TLS_server_method() : TLS_client_method());
  if (raw == nullptr) {
    return absl::InternalError(OpenSslErrorMessage("Creating the TLS context"));
  }
  SslContext context(raw, SSL_CTX_free);
  if (SSL_CTX_set_min_proto_version(context.get(), TLS1_2_VERSION) != 1) {
    return absl::InternalError(
        OpenSslErrorMessage("Setting the minimum TLS version"));
  }
  SSL_CTX_set_options(context.get(),
                      SSL_OP_NO_COMPRESSION | SSL_OP_NO_RENEGOTIATION);
  (void)SSL_CTX_set_ciphersuites(
      context.get(),
      "TLS_AES_128_GCM_SHA256:TLS_AES_256_GCM_SHA384:"
      "TLS_CHACHA20_POLY1305_SHA256");
  (void)SSL_CTX_set_cipher_list(
      context.get(),
      "ECDHE-ECDSA-AES128-GCM-SHA256:ECDHE-RSA-AES128-GCM-SHA256:"
      "ECDHE-ECDSA-AES256-GCM-SHA384:ECDHE-RSA-AES256-GCM-SHA384:"
      "ECDHE-ECDSA-CHACHA20-POLY1305:ECDHE-RSA-CHACHA20-POLY1305");
  SSL_CTX_set_mode(context.get(), SSL_MODE_RELEASE_BUFFERS |
                                      SSL_MODE_ENABLE_PARTIAL_WRITE |
                                      SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER);
  SSL_CTX_set_session_cache_mode(
      context.get(), server ? SSL_SESS_CACHE_SERVER : SSL_SESS_CACHE_CLIENT);
  if (server) {
    // The ALPN callback reads the policy through its argument pointer. It must
    // outlive every connection using the context; contexts are process-scoped
    // per server, so a single owned copy is intentionally never freed.
    auto* held_policy = new ProtocolPolicy(policy);
    SSL_CTX_set_alpn_select_cb(context.get(), &SelectAlpn, held_policy);
  } else if (options.verify_peer) {
    SSL_CTX_set_verify(context.get(), SSL_VERIFY_PEER, nullptr);
    ERR_clear_error();
    int trusted = 0;
    if (!options.ca_certificate_pem_file.empty()) {
      trusted = SSL_CTX_load_verify_locations(
          context.get(), options.ca_certificate_pem_file.c_str(), nullptr);
    } else {
#if defined(_WIN32)
      const std::string bundle = DiscoverCaBundle();
      if (bundle.empty()) {
        ConfigureWindowsSystemTrust(context.get());
        trusted = 1;
      } else {
        trusted = SSL_CTX_load_verify_locations(context.get(), bundle.c_str(),
                                                nullptr);
      }
#elif defined(__APPLE__) && TARGET_OS_IPHONE
      const std::string bundle = DiscoverCaBundle();
      if (bundle.empty()) {
        ConfigureAppleSystemTrust(context.get());
        trusted = 1;
      } else {
        trusted = SSL_CTX_load_verify_locations(context.get(), bundle.c_str(),
                                                nullptr);
      }
#elif defined(__ANDROID__)
      const std::string bundle = DiscoverCaBundle();
      if (bundle.empty()) {
        const absl::Status trust_status =
            ConfigureAndroidSystemTrust(context.get());
        if (!trust_status.ok()) {
          return trust_status;
        }
        trusted = 1;
      } else {
        trusted = SSL_CTX_load_verify_locations(context.get(), bundle.c_str(),
                                                nullptr);
      }
#else
      // Both, and in this order.
      trusted = SSL_CTX_set_default_verify_paths(context.get());
      const std::string bundle = DiscoverCaBundle();
      if (!bundle.empty()) {
        ERR_clear_error();
        if (SSL_CTX_load_verify_locations(context.get(), bundle.c_str(),
                                          nullptr) == 1) {
          trusted = 1;
        }
      }
#endif
    }
    if (trusted != 1) {
      return absl::InvalidArgumentError(
          OpenSslErrorMessage("Loading TLS trust roots"));
    }
  } else {
    SSL_CTX_set_verify(context.get(), SSL_VERIFY_NONE, nullptr);
  }
  ABSL_RETURN_IF_ERROR(LoadCertificateAndKey(context.get(), options));
  return context;
}

inline bool IsIpAddress(std::string_view host) {
  in_addr ipv4{};
  in6_addr ipv6{};
  const std::string value(host);
  return uv_inet_pton(AF_INET, value.c_str(), &ipv4) == 0 ||
         uv_inet_pton(AF_INET6, value.c_str(), &ipv6) == 0;
}

/**
 * How many application bytes may be queued for the loop before a writer waits.
 *
 * Outbound writes are posted to the loop and not awaited (see
 * HttpTransport::PostWrite), so nothing but this bounds how far a fast producer
 * can run ahead of the socket. Crossing it makes the next write take the
 * awaited path, which does not return until the loop has drained everything
 * queued before it -- backpressure to the caller, in the one place where the
 * caller being a fiber makes blocking cheap.
 *
 * Sized well above a single large message so that ordinary traffic never pays
 * the crossing, and well below anything that would matter as memory.
 */
constexpr std::size_t kMaxQueuedWriteBytes = 4 * 1024 * 1024;

/// Endpoint role for an HTTP transport connection.
enum class HttpRole { kClient, kServer };

/**
 * @brief TCP + optional TLS transport shared by the HTTP connections.
 *
 * Owns the libuv socket, the OpenSSL handshake/encrypt/decrypt pump, and the
 * ready/closed lifecycle. Derived protocol connections implement the three
 * pure-virtual seams. All non-const methods run on the libuv loop thread.
 */
class HttpTransport : public HttpSession,
                      public std::enable_shared_from_this<HttpTransport> {
 public:
  using Role = HttpRole;

  ~HttpTransport() override {
    if (ssl_ != nullptr) {
      SSL_free(ssl_);
    }
  }

  [[nodiscard]] a11::Task Ready() const override { return ready_future_; }

  [[nodiscard]] bool connected() const override { return connected_.load(); }

  [[nodiscard]] bool secure() const override { return ssl_context_ != nullptr; }

  [[nodiscard]] void* absl_nonnull GetImpl() const override {
    return tcp_.get();
  }

  using HttpSession::Close;

  absl::Status Close(absl::Status status) override {
    std::shared_ptr<HttpTransport> self = shared_from_this();
    return RunStatusOnUvForConnection(
        [self = std::move(self), status = std::move(status)]() {
          self->CloseOnLoop(status);
          return absl::OkStatus();
        });
  }

 protected:
  HttpTransport(InitTag<Role::kClient>, std::shared_ptr<uvw::tcp_handle> tcp,
                Http2Options options, SslContext tls_context,
                std::string tls_server_name,
                std::function<void(HttpTransport* absl_nonnull)> on_closed = {})
      : tcp_(std::move(tcp)),
        role_(Role::kClient),
        options_(std::move(options)),
        ssl_context_(std::move(tls_context)),
        tls_server_name_(std::move(tls_server_name)),
        on_closed_(std::move(on_closed)),
        ready_future_(ready_promise_.future()) {}

  HttpTransport(InitTag<Role::kServer>, std::shared_ptr<uvw::tcp_handle> tcp,
                Http2Options options, SslContext tls_context,
                std::function<void(HttpTransport* absl_nonnull)> on_closed = {})
      : tcp_(std::move(tcp)),
        role_(Role::kServer),
        options_(std::move(options)),
        ssl_context_(std::move(tls_context)),
        on_closed_(std::move(on_closed)),
        ready_future_(ready_promise_.future()) {}

  // --- Seams implemented by the protocol connection. ---

  /// Feeds received (already-decrypted) plaintext into the protocol codec.
  virtual absl::Status OnInboundPlaintext(const char* absl_nonnull data,
                                          size_t size) = 0;
  /// Emits any startup bytes once the transport is ready to send (e.g. the
  /// HTTP/2 SETTINGS preface). Returning an error fails the connection.
  virtual absl::Status SendProtocolPreamble() = 0;
  /// Tears down protocol-level state during close (finish streams, etc.).
  virtual void OnClose(const absl::Status& status) = 0;

  /// The ALPN protocols this client offers, in wire form (may be empty).
  virtual std::vector<unsigned char> ClientAlpnWire() const {
    return {std::begin(kH2Alpn), std::end(kH2Alpn)};
  }

  /// Validates/records the ALPN protocol the TLS peer negotiated.
  virtual absl::Status OnAlpnNegotiated(std::string_view protocol) {
    if (protocol != "h2") {
      return absl::FailedPreconditionError(
          "TLS peer did not negotiate the h2 ALPN protocol");
    }
    return absl::OkStatus();
  }

  // --- Shared transport plumbing. ---

  // Wires the libuv socket callbacks and begins the TLS handshake (or the
  // cleartext preamble). Call once from the derived Initialize(), after the
  // protocol codec has been created.
  /**
   * @brief Stop or resume reading from the socket.
   *
   * The backpressure primitive. A reader whose buffers are full asks for a
   * pause; the kernel receive buffer then fills, the TCP window closes, and the
   * peer stops sending -- all the way back to its own sender. This is what
   * makes
   * a large HTTP/2 window safe: the window governs how much may be *in flight*,
   * and this governs whether we are willing to take more at all.
   *
   * Without it the only bound on a fast peer is how quickly the application
   * drains, and a consumer slower than the link overflows its buffer and the
   * transfer fails -- which is exactly what happens on a loopback or
   * multi-gigabit path.
   *
   * Safe from any thread and idempotent; the work happens on the loop.
   */
  void SetReadPaused(bool paused) {
    if (read_paused_.exchange(paused) == paused) {
      return;
    }
    std::weak_ptr<HttpTransport> weak = shared_from_this();
    const auto apply = [weak, paused] {
      std::shared_ptr<HttpTransport> self = weak.lock();
      if (self == nullptr || self->closed_ || self->tcp_ == nullptr) {
        return;
      }
      if (paused) {
        self->tcp_->stop();
      } else {
        self->tcp_->read();
      }
    };
    if (UvExecutor::Instance().IsLoopThread()) {
      apply();
    } else {
      (void)UvExecutor::Instance().Post(apply, this);
    }
  }

  /** Runs an outbound write on the loop without waiting for it. */
  /**
   * @brief Runs an outbound write on the loop without waiting for it.
   *
   * The write path's equivalent of SetReadPaused: what a sender needs from the
   * loop is that the bytes go out in order, not that they have gone out before
   * it continues. Awaiting each one -- which is what RunStatusOnUv does -- puts
   * a full loop crossing (7.4us) plus a fiber park and wake in front of every
   * message, on both endpoints, and it is pure latency: the caller has nothing
   * to do with the answer, because a transport write failure reaches the
   * application through the stream's lifecycle rather than through the return
   * of the send that happened to trigger it.
   *
   * Ordering is preserved because posted and awaited work share one FIFO queue
   * on the executor, so a later awaited call (a Finish, a header write) still
   * lands behind writes posted before it.
   *
   * Three cases go down the old awaited path instead, where the semantics are
   * exactly what they were: already on the loop thread (nothing to post),
   * a connection that is not up (so the caller still gets the real error), and
   * a queue past kMaxQueuedWriteBytes (so a producer faster than the socket
   * waits rather than growing the queue).
   *
   * @param bytes  Size of the data the operation will write, for the queue
   * bound. @param write  The work to run on the loop thread.
   */
  template <typename T>
  absl::StatusOr<T> RunOnUvForConnection(
      std::function<absl::StatusOr<T>()> operation) {
    return RunOnUv<T>(std::move(operation), this);
  }

  /// RunStatusOnUv keyed to this connection. See RunOnUvForConnection.
  absl::Status RunStatusOnUvForConnection(
      std::function<absl::Status()> operation) {
    return RunStatusOnUv(std::move(operation), this);
  }

  absl::Status PostWrite(std::size_t bytes,
                         std::function<absl::Status()> write) {
    if (!write) {
      return absl::InvalidArgumentError("write work must be callable");
    }
    if (UvExecutor::Instance().IsLoopThread() || !connected_.load() ||
        queued_write_bytes_.load(std::memory_order_relaxed) >=
            kMaxQueuedWriteBytes) {
      // Keyed like the posted path: this is the same socket, and a fallback
      // write that lost its key could be reordered ahead of writes already
      // queued for this connection.
      return RunStatusOnUvForConnection(std::move(write));
    }
    std::shared_ptr<HttpTransport> self = shared_from_this();
    queued_write_bytes_.fetch_add(bytes, std::memory_order_relaxed);
    const absl::Status posted = UvExecutor::Instance().Post(
        [self = std::move(self), bytes, write = std::move(write)]() mutable {
          absl::Status status = write();
          self->queued_write_bytes_.fetch_sub(bytes, std::memory_order_relaxed);
          // Nobody is waiting for this status, so the connection carries it:
          // closing is what tells every stream on it, which is the same thing
          // that happens when the socket itself fails.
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

  absl::Status InitializeTransport(InitTag<Role::kClient>) {
    ABSL_RETURN_IF_ERROR(InitializeSocket());
    if (ssl_context_ != nullptr) {
      return InitializeTls(InitTag<Role::kClient>{});
    }
    return StartProtocol();
  }

  absl::Status InitializeTransport(InitTag<Role::kServer>,
                                   std::string prebuffered = {}) {
    ABSL_RETURN_IF_ERROR(InitializeSocket());
    if (ssl_context_ != nullptr) {
      return InitializeTls(InitTag<Role::kServer>{});
    }
    ABSL_RETURN_IF_ERROR(StartProtocol());
    if (!prebuffered.empty() && !closed_) {
      // Replay bytes consumed during cleartext protocol detection, in order,
      // before any freshly-read data_event can fire on the loop thread.
      OnTcpData(prebuffered.data(), prebuffered.size());
    }
    return absl::OkStatus();
  }

  absl::Status StartProtocol() {
    if (protocol_started_) {
      return absl::OkStatus();
    }
    absl::Status status = SendProtocolPreamble();
    if (!status.ok()) {
      PublishReady(status);
      return status;
    }
    protocol_started_ = true;
    connected_.store(true);
    PublishReady(absl::OkStatus());
    return absl::OkStatus();
  }

  void OnTcpData(const char* absl_nonnull data, size_t size) {
    if (closed_) {
      return;
    }
    absl::Status status = ssl_ == nullptr ? OnInboundPlaintext(data, size)
                                          : ReceiveTlsData(data, size);
    if (!status.ok()) {
      CloseOnLoop(status);
    }
  }

  absl::Status WriteApplicationData(const std::uint8_t* absl_nonnull data,
                                    size_t length) {
    if (ssl_ == nullptr) {
      return WriteTcp(reinterpret_cast<const char*>(data), length);
    }
    if (!tls_handshake_complete_) {
      return absl::FailedPreconditionError(
          "Cannot write HTTP data before the TLS handshake");
    }
    size_t offset = 0;
    while (offset < length) {
      size_t written = 0;
      ERR_clear_error();
      const int result =
          SSL_write_ex(ssl_, data + offset, length - offset, &written);
      if (result == 1) {
        if (written == 0) {
          return absl::InternalError("TLS accepted no HTTP output data");
        }
        offset += written;
        ABSL_RETURN_IF_ERROR(FlushTlsOutput());
        continue;
      }
      const int error = SSL_get_error(ssl_, result);
      if (error == SSL_ERROR_WANT_WRITE) {
        ABSL_RETURN_IF_ERROR(FlushTlsOutput());
        continue;
      }
      return TlsError("Encrypting HTTP TLS data");
    }
    return absl::OkStatus();
  }

  void CloseOnLoop(absl::Status status) {
    if (closed_) {
      return;
    }
    closed_ = true;
    connected_.store(false);
    if (status.ok()) {
      status = absl::CancelledError("HTTP connection closed");
    }
    PublishReady(status);
    OnClose(status);
    if (tcp_ != nullptr && !tcp_->closing()) {
      tcp_->close();
    }
    std::function<void(HttpTransport*)> on_closed = std::move(on_closed_);
    if (on_closed) {
      // A11's own: the connection registry's removal hook.
      on_closed(this);
    }
  }

  void PublishReady(const absl::Status& status) {
    if (ready_published_) {
      return;
    }
    ready_published_ = true;
    (void)a11::ResolveTask(&ready_promise_, status);
  }

  // Accessors for derived protocol connections.
  [[nodiscard]] Role role() const { return role_; }

  [[nodiscard]] bool server() const { return role_ == Role::kServer; }

  [[nodiscard]] const Http2Options& options() const { return options_; }

  [[nodiscard]] bool closed() const { return closed_; }

  const std::shared_ptr<uvw::tcp_handle> tcp_;
  const Role role_;
  const Http2Options options_;
  const SslContext ssl_context_;
  const std::string tls_server_name_;
  std::function<void(HttpTransport* absl_nonnull)> on_closed_;
  SSL* absl_nullable ssl_ = nullptr;
  a11::Promise<a11::Unit> ready_promise_;
  const a11::Task ready_future_;
  std::atomic<bool> connected_ = false;
  /// Whether SetReadPaused has stopped the socket read; atomic because a reader
  /// asks for it from a fiber while the loop thread acts on it.
  std::atomic<bool> read_paused_ = false;
  /// Application bytes posted to the loop by PostWrite and not yet written.
  std::atomic<std::size_t> queued_write_bytes_ = 0;
  /// Decrypted-plaintext scratch, reused across reads; only the loop thread
  /// touches it.
  io::ReadBuffer plaintext_;
  /// Active zero-copy inbound ciphertext view and partial-record spillover for
  /// the custom TLS BIO; only the loop thread touches these.
  std::string_view tls_rx_view_{};
  std::string tls_rx_spill_{};
  size_t tls_rx_spill_pos_ = 0;
  absl::Status bio_write_error_ = absl::OkStatus();
  bool closed_ = false;
  bool ready_published_ = false;
  bool tls_handshake_complete_ = false;
  bool protocol_started_ = false;

 private:
  absl::Status InitializeSocket() {
    if (tcp_ == nullptr) {
      return absl::InvalidArgumentError("TCP handle must not be null");
    }
    std::weak_ptr<HttpTransport> weak = shared_from_this();
    tcp_->on<uvw::data_event>(
        [weak](const uvw::data_event& event, uvw::tcp_handle&) {
          if (std::shared_ptr<HttpTransport> self = weak.lock()) {
            self->OnTcpData(event.data.get(), event.length);
          }
        });
    tcp_->on<uvw::error_event>(
        [weak](const uvw::error_event& event, uvw::tcp_handle&) {
          if (std::shared_ptr<HttpTransport> self = weak.lock()) {
            self->CloseOnLoop(absl::UnavailableError(
                absl::StrCat("HTTP TCP error: ", event.what())));
          }
        });
    tcp_->on<uvw::end_event>([weak](const uvw::end_event&, uvw::tcp_handle&) {
      if (std::shared_ptr<HttpTransport> self = weak.lock()) {
        self->CloseOnLoop(
            absl::UnavailableError("HTTP peer closed the TCP connection"));
      }
    });
    tcp_->on<uvw::close_event>(
        [weak](const uvw::close_event&, uvw::tcp_handle&) {
          if (std::shared_ptr<HttpTransport> self = weak.lock()) {
            self->connected_.store(false);
          }
        });
    tcp_->no_delay(true);
    // A receive buffer sized for a fast path.
    tcp_->recv_buffer_size(static_cast<int>(kSocketReceiveBufferSize));
    tcp_->read();
    return absl::OkStatus();
  }

  static const BIO_METHOD* absl_nullable DirectTlsBioMethod() {
    static const BIO_METHOD* const kMethod = []() -> const BIO_METHOD* {
      BIO_METHOD* m = BIO_meth_new(BIO_TYPE_SOURCE_SINK, "a11_uv_tls");
      if (m == nullptr) {
        return nullptr;
      }
      BIO_meth_set_create(m, [](BIO* bio) -> int {
        BIO_set_init(bio, 1);
        return 1;
      });
      BIO_meth_set_destroy(m, [](BIO*) -> int { return 1; });
      BIO_meth_set_write(m, [](BIO* bio, const char* data, int len) -> int {
        if (len <= 0) {
          return 0;
        }
        auto* self = static_cast<HttpTransport*>(BIO_get_data(bio));
        if (self == nullptr) {
          return -1;
        }
        absl::Status st = self->WriteTcp(data, static_cast<size_t>(len));
        if (!st.ok()) {
          self->bio_write_error_ = std::move(st);
          return -1;
        }
        return len;
      });
      BIO_meth_set_read(m, [](BIO* bio, char* out, int out_len) -> int {
        BIO_clear_retry_flags(bio);
        if (out_len <= 0) {
          return 0;
        }
        auto* self = static_cast<HttpTransport*>(BIO_get_data(bio));
        if (self == nullptr) {
          return -1;
        }
        size_t copied = 0;
        const size_t cap = static_cast<size_t>(out_len);
        if (self->tls_rx_spill_pos_ < self->tls_rx_spill_.size()) {
          const size_t avail =
              self->tls_rx_spill_.size() - self->tls_rx_spill_pos_;
          const size_t take = std::min(cap, avail);
          std::memcpy(out, self->tls_rx_spill_.data() + self->tls_rx_spill_pos_,
                      take);
          self->tls_rx_spill_pos_ += take;
          copied += take;
          if (self->tls_rx_spill_pos_ == self->tls_rx_spill_.size()) {
            self->tls_rx_spill_.clear();
            self->tls_rx_spill_pos_ = 0;
          }
        }
        if (copied < cap && !self->tls_rx_view_.empty()) {
          const size_t take = std::min(cap - copied, self->tls_rx_view_.size());
          std::memcpy(out + copied, self->tls_rx_view_.data(), take);
          self->tls_rx_view_.remove_prefix(take);
          copied += take;
        }
        if (copied == 0) {
          BIO_set_retry_read(bio);
          return -1;
        }
        return static_cast<int>(copied);
      });
      BIO_meth_set_ctrl(m, [](BIO* bio, int cmd, long, void*) -> long {
        auto* self = static_cast<HttpTransport*>(BIO_get_data(bio));
        switch (cmd) {
          case BIO_CTRL_FLUSH:
            return 1;
          case BIO_CTRL_PENDING: {
            if (self == nullptr) {
              return 0;
            }
            const size_t spill_rem =
                self->tls_rx_spill_.size() - self->tls_rx_spill_pos_;
            return static_cast<long>(spill_rem + self->tls_rx_view_.size());
          }
          case BIO_CTRL_WPENDING:
          case BIO_CTRL_EOF:
            return 0;
          default:
            return 0;
        }
      });
      return m;
    }();
    return kMethod;
  }

  absl::Status InitializeSslObject() {
    ERR_clear_error();
    ssl_ = SSL_new(ssl_context_.get());
    if (ssl_ == nullptr) {
      return absl::InternalError(
          OpenSslErrorMessage("Creating a TLS connection"));
    }
#if defined(_WIN32)
    std::weak_ptr<HttpTransport> weak = shared_from_this();
    ABSL_RETURN_IF_ERROR(ConfigureWindowsTrustRetry(ssl_, [weak] {
      auto self = weak.lock();
      if (self != nullptr && !self->closed_) {
        const auto status = self->ReceiveTlsData("", 0);
        if (!status.ok()) {
          self->CloseOnLoop(status);
        }
      }
    }));
#elif defined(__APPLE__) && TARGET_OS_IPHONE
    std::weak_ptr<HttpTransport> weak = shared_from_this();
    ABSL_RETURN_IF_ERROR(ConfigureAppleTrustRetry(ssl_, [weak] {
      auto self = weak.lock();
      if (self != nullptr && !self->closed_) {
        const auto status = self->ReceiveTlsData("", 0);
        if (!status.ok()) {
          self->CloseOnLoop(status);
        }
      }
    }));
#elif defined(__ANDROID__)
    std::weak_ptr<HttpTransport> weak = shared_from_this();
    ABSL_RETURN_IF_ERROR(ConfigureAndroidTrustRetry(ssl_, [weak] {
      auto self = weak.lock();
      if (self != nullptr && !self->closed_) {
        const auto status = self->ReceiveTlsData("", 0);
        if (!status.ok()) {
          self->CloseOnLoop(status);
        }
      }
    }));
#endif
    BIO* direct_bio = BIO_new(DirectTlsBioMethod());
    if (direct_bio == nullptr) {
      return absl::InternalError("Creating direct TLS BIO");
    }
    BIO_set_data(direct_bio, this);
    // SSL owns direct_bio after this call (used for both read and write).
    SSL_set_bio(ssl_, direct_bio, direct_bio);
    return absl::OkStatus();
  }

  absl::Status InitializeTls(InitTag<Role::kServer>) {
    ABSL_RETURN_IF_ERROR(InitializeSslObject());
    SSL_set_accept_state(ssl_);
    return AdvanceTlsHandshake();
  }

  absl::Status InitializeTls(InitTag<Role::kClient>) {
    ABSL_RETURN_IF_ERROR(InitializeSslObject());
    SSL_set_connect_state(ssl_);
    const std::vector<unsigned char> alpn = ClientAlpnWire();
    if (!alpn.empty() &&
        SSL_set_alpn_protos(ssl_, alpn.data(),
                            static_cast<unsigned int>(alpn.size())) != 0) {
      return absl::InternalError(OpenSslErrorMessage("Configuring HTTP ALPN"));
    }
    if (tls_server_name_.empty()) {
      return absl::InvalidArgumentError(
          "A TLS HTTP client requires a server name");
    }
    const bool ip_address = IsIpAddress(tls_server_name_);
    if (!ip_address &&
        SSL_set_tlsext_host_name(ssl_, tls_server_name_.c_str()) != 1) {
      return absl::InvalidArgumentError(
          OpenSslErrorMessage("Configuring TLS SNI"));
    }
    if (options_.tls.verify_peer) {
      X509_VERIFY_PARAM* parameters = SSL_get0_param(ssl_);
      if (parameters == nullptr) {
        return absl::InternalError(
            "The TLS connection has no verification parameters");
      }
      X509_VERIFY_PARAM_set_hostflags(parameters,
                                      X509_CHECK_FLAG_NO_PARTIAL_WILDCARDS);
      const int configured =
          ip_address ? X509_VERIFY_PARAM_set1_ip_asc(parameters,
                                                     tls_server_name_.c_str())
                     : SSL_set1_host(ssl_, tls_server_name_.c_str());
      if (configured != 1) {
        return absl::InvalidArgumentError(
            OpenSslErrorMessage("Configuring TLS hostname verification"));
      }
    }
    return AdvanceTlsHandshake();
  }

  absl::Status WriteTcp(const char* absl_nonnull data, size_t length) {
    size_t offset = 0;
    {
      // Hand it to the socket directly first.
      while (offset < length && tcp_->write_queue_size() == 0) {
        const size_t remaining = length - offset;
        const unsigned int attempt = static_cast<unsigned int>(std::min(
            remaining,
            static_cast<size_t>(std::numeric_limits<unsigned int>::max())));
        const int accepted =
            tcp_->try_write(const_cast<char*>(data + offset), attempt);
        if (accepted > 0) {
          offset += static_cast<size_t>(accepted);
          continue;
        }
        if (accepted != 0 && accepted != UV_EAGAIN && accepted != UV_ENOSYS) {
          return UvError(accepted, "Writing HTTP TCP data");
        }
        break;  // Took nothing: fall through to the queued write.
      }
      while (offset < length) {
        const size_t remaining = std::min(
            length - offset,
            static_cast<size_t>(std::numeric_limits<unsigned int>::max()));
        auto output = std::make_unique_for_overwrite<char[]>(remaining);
        std::memcpy(output.get(), data + offset, remaining);
        const int written = tcp_->write(std::move(output),
                                        static_cast<unsigned int>(remaining));
        if (written != 0) {
          return UvError(written, "Writing HTTP TCP data");
        }
        offset += remaining;
      }
    }
    return absl::OkStatus();
  }

  absl::Status FlushTlsOutput() {
    if (!bio_write_error_.ok()) {
      absl::Status err = std::move(bio_write_error_);
      bio_write_error_ = absl::OkStatus();
      return err;
    }
    return absl::OkStatus();
  }

  absl::Status AdvanceTlsHandshake() {
    if (tls_handshake_complete_) {
      return absl::OkStatus();
    }
    ERR_clear_error();
    const int result = SSL_do_handshake(ssl_);
    const int error =
        result == 1 ? SSL_ERROR_NONE : SSL_get_error(ssl_, result);
    ABSL_RETURN_IF_ERROR(FlushTlsOutput());
    if (result == 1) {
      const unsigned char* protocol = nullptr;
      unsigned int protocol_length = 0;
      SSL_get0_alpn_selected(ssl_, &protocol, &protocol_length);
      const std::string_view negotiated(reinterpret_cast<const char*>(protocol),
                                        protocol_length);
      ABSL_RETURN_IF_ERROR(OnAlpnNegotiated(negotiated));
      if (role_ == Role::kClient && options_.tls.verify_peer) {
        const long verification = SSL_get_verify_result(ssl_);
        if (verification != X509_V_OK) {
          return absl::UnauthenticatedError(
              absl::StrCat("TLS certificate verification failed: ",
                           X509_verify_cert_error_string(verification)));
        }
      }
      tls_handshake_complete_ = true;
      return StartProtocol();
    }
    if (error == SSL_ERROR_WANT_READ || error == SSL_ERROR_WANT_WRITE ||
        error == SSL_ERROR_WANT_RETRY_VERIFY) {
      return absl::OkStatus();
    }
    const long verification = SSL_get_verify_result(ssl_);
    if (role_ == Role::kClient && options_.tls.verify_peer &&
        verification != X509_V_OK) {
      return absl::UnauthenticatedError(
          absl::StrCat("TLS certificate verification failed: ",
                       X509_verify_cert_error_string(verification)));
    }
    return TlsError("TLS handshake failed");
  }

  absl::Status ReceiveTlsData(const char* absl_nonnull data, size_t size) {
    struct SpillGuard {
      HttpTransport* absl_nonnull self;
      ~SpillGuard() {
        if (!self->tls_rx_view_.empty()) {
          if (self->tls_rx_spill_pos_ > 0) {
            self->tls_rx_spill_.erase(0, self->tls_rx_spill_pos_);
            self->tls_rx_spill_pos_ = 0;
          }
          self->tls_rx_spill_.append(self->tls_rx_view_.data(),
                                     self->tls_rx_view_.size());
          self->tls_rx_view_ = {};
        }
      }
    };
    if (size > 0) {
      tls_rx_view_ = std::string_view(data, size);
    }
    SpillGuard spill_guard{this};

    absl::Status status = AdvanceTlsHandshake();
    if (!status.ok() || !tls_handshake_complete_) {
      return status;
    }
    // A reused member buffer: see kTlsPlaintextBufferSize. Sizing it well past
    // a TLS record's 16 KiB means one SSL_read_ex drains many records per call.
    // Prepare() allocates uninitialized storage on first use and retains it.
    const std::span<char> scratch = plaintext_.Prepare(kTlsPlaintextBufferSize);
    // SSL_read_ex returns at most one TLS record -- 16 KiB -- per call, however
    // large the buffer.
    size_t filled = 0;
    const auto dispatch = [this, scratch, &filled]() -> absl::Status {
      if (filled == 0) {
        return absl::OkStatus();
      }
      const size_t ready = filled;
      filled = 0;
      return OnInboundPlaintext(scratch.data(), ready);
    };

    while (true) {
      size_t length = 0;
      ERR_clear_error();
      const int read = SSL_read_ex(ssl_, scratch.data() + filled,
                                   scratch.size() - filled, &length);
      if (read == 1) {
        filled += length;
        if (filled == scratch.size()) {
          ABSL_RETURN_IF_ERROR(dispatch());
        }
        continue;
      }
      const int error = SSL_get_error(ssl_, read);
      if (error == SSL_ERROR_WANT_READ) {
        break;
      }
      if (error == SSL_ERROR_WANT_WRITE) {
        // Hand over what has been decrypted before blocking on the write side,
        // so a stalled writer cannot hold finished data hostage.
        ABSL_RETURN_IF_ERROR(dispatch());
        ABSL_RETURN_IF_ERROR(FlushTlsOutput());
        continue;
      }
      if (error == SSL_ERROR_ZERO_RETURN) {
        ABSL_RETURN_IF_ERROR(dispatch());
        return absl::UnavailableError("TLS peer closed the connection");
      }
      ABSL_RETURN_IF_ERROR(dispatch());
      return TlsError("Decrypting HTTP TLS data");
    }
    ABSL_RETURN_IF_ERROR(dispatch());
    return FlushTlsOutput();
  }
};

}  // namespace a11::net::internal

#endif  // A11_NET_INTERNAL_HTTP_TRANSPORT_H_
