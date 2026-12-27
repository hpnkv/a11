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

#include "a11/c_api/net.h"

#include <cstring>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <absl/status/status.h>
#include <absl/status/statusor.h>
#include <absl/strings/cord.h>
#include <absl/time/clock.h>
#include <absl/time/time.h>

#include "a11/c_api/internal.h"
#include "a11/net/compressing_wire_stream.h"
#include "a11/net/in_process_wire_stream.h"
#include "a11/net/wire_stream.h"
#include "a11/service/service.h"
#include "a11/service/serving.h"

#if defined(A11_C_API_HAS_HTTP)
#include "a11/net/http2.h"
#include "a11/net/http_sse_wire_stream.h"
#include "a11/net/tcp_wire_stream.h"
#include "a11/net/udp_wire_stream.h"
#include "a11/net/websocket_wire_stream.h"
#if defined(__ANDROID__)
#include "a11/net/internal/tls_android.h"
#endif
#endif

#if defined(A11_C_API_HAS_WEBRTC)
#include "a11/net/signalling.h"
#include "a11/net/webrtc_wire_stream.h"
#if defined(A11_C_API_HAS_HTTP)
#include "a11/net/websocket_signalling.h"
#endif
#endif

using a11::c_api::internal::ConstructIn;
using a11::c_api::internal::CopyStringToCaller;
using a11::c_api::internal::Counters;
using a11::c_api::internal::DestroyFuture;
using a11::c_api::internal::DestroySharedHandle;
using a11::c_api::internal::InitFuture;
using a11::c_api::internal::InitFutureExact;
using a11::c_api::internal::InitOwnedString;
using a11::c_api::internal::InitSharedHandle;
using a11::c_api::internal::IsZeroed;
using a11::c_api::internal::Place;
using a11::c_api::internal::RefSharedHandle;
using a11::c_api::internal::ToAbslTime;
using a11::c_api::internal::ToStringView;
using a11::c_api::internal::UnwrapStatus;
using a11::c_api::internal::WrapStatus;

namespace {

struct CallbackContext {
  void* ctx = nullptr;
  a11_destroy_ctx_fn destroy = nullptr;
  CallbackContext(void* c, a11_destroy_ctx_fn d) : ctx(c), destroy(d) {}
  ~CallbackContext() {
    if (destroy != nullptr) {
      destroy(ctx);
    }
  }
};

a11::net::OnMessage WrapWireOnMessage(
    a11_on_wire_message_fn fn, void* user_ctx, a11_destroy_ctx_fn destroy_ctx) {
  if (fn == nullptr) {
    if (destroy_ctx != nullptr) {
      destroy_ctx(user_ctx);
    }
    return [](std::optional<a11::data::WireMessage>) -> a11::Task {
      return a11::CompletedFuture<a11::Unit>(a11::Unit{});
    };
  }
  auto holder = std::make_shared<CallbackContext>(user_ctx, destroy_ctx);
  return [fn, holder = std::move(holder)](
             std::optional<a11::data::WireMessage> msg) -> a11::Task {
    a11::SharedPromise<a11::Unit> promise;
    a11::Task future = promise.future();
    a11_promise_unit_t c_promise{};
    ConstructIn<a11::SharedPromise<a11::Unit>>(&c_promise, std::move(promise));
    Counters().promises.fetch_add(1, std::memory_order_relaxed);
    if (msg.has_value()) {
      a11_wire_message_t c_msg{};
      ConstructIn<a11::data::WireMessage>(&c_msg, std::move(*msg));
      Counters().runtime_handles.fetch_add(1, std::memory_order_relaxed);
      fn(holder->ctx, true, &c_msg, &c_promise);
    } else {
      fn(holder->ctx, false, nullptr, &c_promise);
    }
    return future;
  };
}

a11::net::OnDone WrapWireOnDone(a11_on_done_fn fn, void* user_ctx,
                                a11_destroy_ctx_fn destroy_ctx) {
  if (fn == nullptr) {
    if (destroy_ctx != nullptr) {
      destroy_ctx(user_ctx);
    }
    return []() -> a11::Task {
      return a11::CompletedFuture<a11::Unit>(a11::Unit{});
    };
  }
  auto holder = std::make_shared<CallbackContext>(user_ctx, destroy_ctx);
  return [fn, holder = std::move(holder)]() -> a11::Task {
    a11::SharedPromise<a11::Unit> promise;
    a11::Task future = promise.future();
    a11_promise_unit_t c_promise{};
    ConstructIn<a11::SharedPromise<a11::Unit>>(&c_promise, std::move(promise));
    Counters().promises.fetch_add(1, std::memory_order_relaxed);
    fn(holder->ctx, &c_promise);
    return future;
  };
}

template <typename StreamT>
std::function<a11::Task(std::shared_ptr<StreamT>)> WrapOnStream(
    a11_on_stream_fn fn, void* user_ctx, a11_destroy_ctx_fn destroy_ctx) {
  auto holder = std::make_shared<CallbackContext>(user_ctx, destroy_ctx);
  return [fn, holder = std::move(holder)](
             std::shared_ptr<StreamT> stream) -> a11::Task {
    a11::SharedPromise<a11::Unit> promise;
    a11::Task future = promise.future();
    a11_wire_stream_t c_stream{};
    InitSharedHandle<a11::net::WireStream>(
        &c_stream, std::move(stream), &Counters().runtime_handles);
    a11_promise_unit_t c_promise{};
    ConstructIn<a11::SharedPromise<a11::Unit>>(&c_promise, std::move(promise));
    Counters().promises.fetch_add(1, std::memory_order_relaxed);
    fn(holder->ctx, &c_stream, &c_promise);
    return future;
  };
}

}  // namespace

extern "C" {

/* --- WireStreams --------------------------------------------------------- */

A11_C_API a11_status_t a11_in_process_wire_stream_create_pair(
    a11_wire_stream_t* out_first, a11_wire_stream_t* out_second) {
  if (out_first == nullptr || out_second == nullptr) {
    return WrapStatus(absl::InvalidArgumentError("invalid arguments"));
  }
  auto pair = a11::net::InProcessWireStream::CreatePair();
  if (!pair.ok()) {
    return WrapStatus(pair.status());
  }
  InitSharedHandle<a11::net::WireStream>(out_first, std::move(pair->first),
                                         &Counters().runtime_handles);
  InitSharedHandle<a11::net::WireStream>(out_second, std::move(pair->second),
                                         &Counters().runtime_handles);
  return A11_STATUS_OK_VALUE;
}

A11_C_API a11_status_t a11_websocket_wire_stream_create_client(
    a11_string_view_t url, a11_string_view_t ca_pem_file, bool verify_peer,
    a11_wire_stream_t* out_stream) {
  if (out_stream == nullptr) {
    return WrapStatus(absl::InvalidArgumentError("out_stream is null"));
  }
#if defined(A11_C_API_HAS_HTTP)
  a11::net::WebSocketClientOptions ws_opts;
  ws_opts.http2_options.tls.verify_peer = verify_peer;
  const std::string_view ca = ToStringView(ca_pem_file);
  if (!ca.empty()) {
    ws_opts.http2_options.tls.ca_certificate_pem_file = std::string(ca);
  }
  auto stream = a11::net::WebSocketWireStream::CreateClient(
      std::string(ToStringView(url)), {}, ws_opts);
  if (!stream.ok()) {
    return WrapStatus(stream.status());
  }
  InitSharedHandle<a11::net::WireStream>(out_stream, std::move(*stream),
                                         &Counters().runtime_handles);
  return A11_STATUS_OK_VALUE;
#else
  (void)url;
  (void)ca_pem_file;
  (void)verify_peer;
  return WrapStatus(absl::UnimplementedError("HTTP/WebSocket not enabled"));
#endif
}

A11_C_API a11_status_t a11_tcp_wire_stream_create_client(
    a11_string_view_t host, uint16_t port, bool compact_envelopes,
    a11_wire_stream_t* out_stream) {
  if (out_stream == nullptr) {
    return WrapStatus(absl::InvalidArgumentError("out_stream is null"));
  }
#if defined(A11_C_API_HAS_HTTP)
  a11::net::TcpWireOptions tcp_opts;
  tcp_opts.compact_envelopes = compact_envelopes;
  auto stream = a11::net::TcpWireStream::CreateClient(
      std::string(ToStringView(host)), port, {}, tcp_opts);
  if (!stream.ok()) {
    return WrapStatus(stream.status());
  }
  InitSharedHandle<a11::net::WireStream>(out_stream, std::move(*stream),
                                         &Counters().runtime_handles);
  return A11_STATUS_OK_VALUE;
#else
  (void)host;
  (void)port;
  (void)compact_envelopes;
  return WrapStatus(absl::UnimplementedError("TCP transport not enabled"));
#endif
}

A11_C_API a11_status_t a11_udp_wire_stream_create_client(
    a11_string_view_t host, uint16_t port, bool reliable,
    bool compact_envelopes, a11_wire_stream_t* out_stream) {
  if (out_stream == nullptr) {
    return WrapStatus(absl::InvalidArgumentError("out_stream is null"));
  }
#if defined(A11_C_API_HAS_HTTP)
  a11::net::UdpWireOptions udp_opts;
  udp_opts.reliable = reliable;
  udp_opts.compact_envelopes = compact_envelopes;
  auto stream = a11::net::UdpWireStream::CreateClient(
      std::string(ToStringView(host)), port, {}, udp_opts);
  if (!stream.ok()) {
    return WrapStatus(stream.status());
  }
  InitSharedHandle<a11::net::WireStream>(out_stream, std::move(*stream),
                                         &Counters().runtime_handles);
  return A11_STATUS_OK_VALUE;
#else
  (void)host;
  (void)port;
  (void)reliable;
  (void)compact_envelopes;
  return WrapStatus(absl::UnimplementedError("UDP transport not enabled"));
#endif
}

A11_C_API a11_status_t a11_http_sse_client_wire_stream_create(
    a11_string_view_t url, a11_string_view_t ca_pem_file, bool verify_peer,
    bool streamed_outbound, a11_wire_stream_t* out_stream) {
  if (out_stream == nullptr) {
    return WrapStatus(absl::InvalidArgumentError("out_stream is null"));
  }
#if defined(A11_C_API_HAS_HTTP)
  a11::net::HttpSseOptions opts;
  opts.http2_options.tls.verify_peer = verify_peer;
  const std::string_view ca = ToStringView(ca_pem_file);
  if (!ca.empty()) {
    opts.http2_options.tls.ca_certificate_pem_file = std::string(ca);
  }
  opts.outbound = streamed_outbound ? a11::net::SseOutboundDelivery::kStream
                                    : a11::net::SseOutboundDelivery::kPost;
  auto stream = a11::net::HttpSseClientWireStream::CreateShared(
      ToStringView(url), std::move(opts));
  if (!stream.ok()) {
    return WrapStatus(stream.status());
  }
  InitSharedHandle<a11::net::WireStream>(out_stream, std::move(*stream),
                                         &Counters().runtime_handles);
  return A11_STATUS_OK_VALUE;
#else
  (void)url;
  (void)ca_pem_file;
  (void)verify_peer;
  (void)streamed_outbound;
  return WrapStatus(absl::UnimplementedError("HTTP SSE not enabled"));
#endif
}

A11_C_API a11_status_t a11_compressing_wire_stream_create(
    const a11_wire_stream_t* inner, int32_t algorithm, bool streaming_mode,
    a11_wire_stream_t* out_stream) {
  if (inner == nullptr || out_stream == nullptr) {
    return WrapStatus(absl::InvalidArgumentError("invalid arguments"));
  }
  const auto& inner_sp = RefSharedHandle<a11::net::WireStream>(inner);
  if (inner_sp == nullptr) {
    return WrapStatus(absl::FailedPreconditionError("inner stream is empty"));
  }
  a11::net::CompressingWireStreamOptions opts;
  switch (algorithm) {
    case A11_COMPRESS_AUTO:
      opts.preferred = a11::net::CompressionAlgorithm::kAuto;
      opts.activation_headers[std::string(a11::net::kCompressionHeader)] =
          "zstd, gzip";
      break;
    case A11_COMPRESS_ZSTD:
      opts.preferred = a11::net::CompressionAlgorithm::kZstd;
      opts.activation_headers[std::string(a11::net::kCompressionHeader)] =
          "zstd";
      break;
    case A11_COMPRESS_GZIP:
      opts.preferred = a11::net::CompressionAlgorithm::kGzip;
      opts.activation_headers[std::string(a11::net::kCompressionHeader)] =
          "gzip";
      break;
    default:
      opts.preferred = a11::net::CompressionAlgorithm::kNone;
      break;
  }
  opts.mode = streaming_mode ? a11::net::CompressionMode::kStreaming
                             : a11::net::CompressionMode::kPerMessage;
  auto wrapped =
      a11::net::CompressingWireStream::CreateShared(inner_sp, opts);
  if (!wrapped.ok()) {
    return WrapStatus(wrapped.status());
  }
  InitSharedHandle<a11::net::WireStream>(out_stream, std::move(*wrapped),
                                         &Counters().runtime_handles);
  return A11_STATUS_OK_VALUE;
}

A11_C_API a11_status_t a11_wire_stream_get_id_copy(
    const a11_wire_stream_t* stream, char* dst, size_t cap, size_t* out_len) {
  if (stream == nullptr) {
    return WrapStatus(absl::InvalidArgumentError("stream is null"));
  }
  const auto& sp = RefSharedHandle<a11::net::WireStream>(stream);
  if (sp == nullptr) {
    return WrapStatus(absl::FailedPreconditionError("stream is empty"));
  }
  return CopyStringToCaller(sp->GetId(), dst, cap, out_len);
}

A11_C_API a11_status_t a11_wire_stream_send(a11_wire_stream_t* stream,
                                            const a11_wire_message_t* message) {
  if (stream == nullptr || message == nullptr) {
    return WrapStatus(absl::InvalidArgumentError("invalid arguments"));
  }
  auto& sp = RefSharedHandle<a11::net::WireStream>(stream);
  if (sp == nullptr) {
    return WrapStatus(absl::FailedPreconditionError("stream is empty"));
  }
  return WrapStatus(sp->Send(*Place<a11::data::WireMessage>(message)));
}

A11_C_API a11_status_t a11_wire_stream_start(
    a11_wire_stream_t* stream, a11_on_wire_message_fn on_message,
    void* on_message_ctx, a11_destroy_ctx_fn on_message_destroy,
    a11_on_done_fn on_done, void* on_done_ctx,
    a11_destroy_ctx_fn on_done_destroy, a11_future_unit_t* out_future) {
  if (stream == nullptr || out_future == nullptr) {
    if (on_message_destroy != nullptr) {
      on_message_destroy(on_message_ctx);
    }
    if (on_done_destroy != nullptr) {
      on_done_destroy(on_done_ctx);
    }
    return WrapStatus(absl::InvalidArgumentError("invalid arguments"));
  }
  auto& sp = RefSharedHandle<a11::net::WireStream>(stream);
  if (sp == nullptr) {
    if (on_message_destroy != nullptr) {
      on_message_destroy(on_message_ctx);
    }
    if (on_done_destroy != nullptr) {
      on_done_destroy(on_done_ctx);
    }
    return WrapStatus(absl::FailedPreconditionError("stream is empty"));
  }
  InitFuture(out_future,
             sp->Start(WrapWireOnMessage(on_message, on_message_ctx,
                                         on_message_destroy),
                       WrapWireOnDone(on_done, on_done_ctx, on_done_destroy)));
  return A11_STATUS_OK_VALUE;
}

A11_C_API a11_status_t a11_wire_stream_accept(
    a11_wire_stream_t* stream, a11_on_wire_message_fn on_message,
    void* on_message_ctx, a11_destroy_ctx_fn on_message_destroy,
    a11_on_done_fn on_done, void* on_done_ctx,
    a11_destroy_ctx_fn on_done_destroy, a11_future_unit_t* out_future) {
  if (stream == nullptr || out_future == nullptr) {
    if (on_message_destroy != nullptr) {
      on_message_destroy(on_message_ctx);
    }
    if (on_done_destroy != nullptr) {
      on_done_destroy(on_done_ctx);
    }
    return WrapStatus(absl::InvalidArgumentError("invalid arguments"));
  }
  auto& sp = RefSharedHandle<a11::net::WireStream>(stream);
  if (sp == nullptr) {
    if (on_message_destroy != nullptr) {
      on_message_destroy(on_message_ctx);
    }
    if (on_done_destroy != nullptr) {
      on_done_destroy(on_done_ctx);
    }
    return WrapStatus(absl::FailedPreconditionError("stream is empty"));
  }
  InitFuture(out_future,
             sp->Accept(WrapWireOnMessage(on_message, on_message_ctx,
                                          on_message_destroy),
                        WrapWireOnDone(on_done, on_done_ctx, on_done_destroy)));
  return A11_STATUS_OK_VALUE;
}

A11_C_API a11_status_t a11_wire_stream_half_close(a11_wire_stream_t* stream) {
  if (stream == nullptr) {
    return WrapStatus(absl::InvalidArgumentError("stream is null"));
  }
  auto& sp = RefSharedHandle<a11::net::WireStream>(stream);
  if (sp == nullptr) {
    return WrapStatus(absl::FailedPreconditionError("stream is empty"));
  }
  return WrapStatus(sp->HalfClose());
}

A11_C_API a11_status_t a11_wire_stream_drain_outgoing(
    a11_wire_stream_t* stream, a11_future_unit_t* out_future) {
  if (stream == nullptr || out_future == nullptr) {
    return WrapStatus(absl::InvalidArgumentError("invalid arguments"));
  }
  auto& sp = RefSharedHandle<a11::net::WireStream>(stream);
  if (sp == nullptr) {
    return WrapStatus(absl::FailedPreconditionError("stream is empty"));
  }
  InitFuture(out_future, sp->DrainOutgoingMessages());
  return A11_STATUS_OK_VALUE;
}

A11_C_API a11_status_t a11_wire_stream_abort(a11_wire_stream_t* stream,
                                             a11_status_t status) {
  if (stream == nullptr) {
    return WrapStatus(absl::InvalidArgumentError("stream is null"));
  }
  auto& sp = RefSharedHandle<a11::net::WireStream>(stream);
  if (sp == nullptr) {
    return WrapStatus(absl::FailedPreconditionError("stream is empty"));
  }
  return WrapStatus(sp->Abort(UnwrapStatus(status)));
}

A11_C_API void a11_wire_stream_destroy(a11_wire_stream_t* stream) {
  DestroySharedHandle<a11::net::WireStream>(stream,
                                            &Counters().runtime_handles);
}

/* --- Transport servers composed via AcceptInto(service) ------------------ */

A11_C_API a11_status_t a11_websocket_wire_server_create(
    const a11_service_t* service, a11_string_view_t bind_address, uint16_t port,
    a11_string_view_t cert_pem_file, a11_string_view_t key_pem_file,
    a11_websocket_wire_server_t* out_server, uint16_t* out_bound_port) {
  if (service == nullptr || out_server == nullptr) {
    return WrapStatus(absl::InvalidArgumentError("invalid arguments"));
  }
#if defined(A11_C_API_HAS_HTTP)
  const auto& svc = RefSharedHandle<a11::service::Service>(service);
  if (svc == nullptr) {
    return WrapStatus(absl::FailedPreconditionError("service is empty"));
  }
  a11::net::WebSocketServerOptions opts;
  const std::string_view host_sv = ToStringView(bind_address);
  if (!host_sv.empty()) {
    opts.bind_address = std::string(host_sv);
  }
  opts.port = port;
  const std::string_view cert = ToStringView(cert_pem_file);
  const std::string_view key = ToStringView(key_pem_file);
  if (!cert.empty()) {
    opts.http2_options.tls.enabled = true;
    opts.http2_options.tls.certificate_pem_file = std::string(cert);
    opts.http2_options.tls.key_pem_file = std::string(key);
  }
  auto server = a11::net::WebSocketWireServer::Create(
      a11::service::AcceptInto<a11::net::WebSocketWireStream>(svc), opts);
  if (!server.ok()) {
    return WrapStatus(server.status());
  }
  if (out_bound_port != nullptr) {
    auto bound = (*server)->port();
    if (!bound.ok()) {
      (void)(*server)->Stop();
      return WrapStatus(bound.status());
    }
    *out_bound_port = *bound;
  }
  InitSharedHandle<a11::net::WebSocketWireServer>(
      out_server, std::move(*server), &Counters().runtime_handles);
  return A11_STATUS_OK_VALUE;
#else
  (void)bind_address;
  (void)port;
  (void)cert_pem_file;
  (void)key_pem_file;
  (void)out_bound_port;
  return WrapStatus(absl::UnimplementedError("WebSocket server not enabled"));
#endif
}

A11_C_API a11_status_t a11_websocket_wire_server_create_with_handler(
    a11_string_view_t bind_address, uint16_t port,
    a11_string_view_t cert_pem_file, a11_string_view_t key_pem_file,
    a11_on_stream_fn on_stream, void* user_ctx, a11_destroy_ctx_fn destroy_ctx,
    a11_websocket_wire_server_t* out_server, uint16_t* out_bound_port) {
  if (on_stream == nullptr || out_server == nullptr) {
    if (destroy_ctx != nullptr) {
      destroy_ctx(user_ctx);
    }
    return WrapStatus(absl::InvalidArgumentError("invalid arguments"));
  }
#if defined(A11_C_API_HAS_HTTP)
  a11::net::WebSocketServerOptions opts;
  const std::string_view host_sv = ToStringView(bind_address);
  if (!host_sv.empty()) {
    opts.bind_address = std::string(host_sv);
  }
  opts.port = port;
  const std::string_view cert = ToStringView(cert_pem_file);
  const std::string_view key = ToStringView(key_pem_file);
  if (!cert.empty()) {
    opts.http2_options.tls.enabled = true;
    opts.http2_options.tls.certificate_pem_file = std::string(cert);
    opts.http2_options.tls.key_pem_file = std::string(key);
  }
  auto server = a11::net::WebSocketWireServer::Create(
      WrapOnStream<a11::net::WebSocketWireStream>(on_stream, user_ctx,
                                                  destroy_ctx),
      opts);
  if (!server.ok()) {
    return WrapStatus(server.status());
  }
  if (out_bound_port != nullptr) {
    auto bound = (*server)->port();
    if (!bound.ok()) {
      (void)(*server)->Stop();
      return WrapStatus(bound.status());
    }
    *out_bound_port = *bound;
  }
  InitSharedHandle<a11::net::WebSocketWireServer>(
      out_server, std::move(*server), &Counters().runtime_handles);
  return A11_STATUS_OK_VALUE;
#else
  if (destroy_ctx != nullptr) {
    destroy_ctx(user_ctx);
  }
  (void)bind_address;
  (void)port;
  (void)cert_pem_file;
  (void)key_pem_file;
  (void)out_bound_port;
  return WrapStatus(absl::UnimplementedError("WebSocket server not enabled"));
#endif
}

A11_C_API a11_status_t
a11_websocket_wire_server_stop(a11_websocket_wire_server_t* server) {
  if (server == nullptr) {
    return WrapStatus(absl::InvalidArgumentError("server is null"));
  }
#if defined(A11_C_API_HAS_HTTP)
  auto& sp = RefSharedHandle<a11::net::WebSocketWireServer>(server);
  if (sp == nullptr) {
    return WrapStatus(absl::FailedPreconditionError("server is empty"));
  }
  return WrapStatus(sp->Stop());
#else
  return WrapStatus(absl::UnimplementedError("WebSocket server not enabled"));
#endif
}

A11_C_API void a11_websocket_wire_server_destroy(
    a11_websocket_wire_server_t* server) {
#if defined(A11_C_API_HAS_HTTP)
  DestroySharedHandle<a11::net::WebSocketWireServer>(
      server, &Counters().runtime_handles);
#else
  (void)server;
#endif
}

A11_C_API a11_status_t a11_http_sse_server_create(
    const a11_service_t* service, a11_string_view_t bind_address, uint16_t port,
    a11_string_view_t cert_pem_file, a11_string_view_t key_pem_file,
    a11_http_sse_server_t* out_server, uint16_t* out_bound_port) {
  if (service == nullptr || out_server == nullptr) {
    return WrapStatus(absl::InvalidArgumentError("invalid arguments"));
  }
#if defined(A11_C_API_HAS_HTTP)
  const auto& svc = RefSharedHandle<a11::service::Service>(service);
  if (svc == nullptr) {
    return WrapStatus(absl::FailedPreconditionError("service is empty"));
  }
  a11::net::HttpSseOptions opts;
  const std::string_view cert = ToStringView(cert_pem_file);
  const std::string_view key = ToStringView(key_pem_file);
  if (!cert.empty()) {
    opts.http2_options.tls.enabled = true;
    opts.http2_options.tls.certificate_pem_file = std::string(cert);
    opts.http2_options.tls.key_pem_file = std::string(key);
  }
  const std::string host = ToStringView(bind_address).empty()
                               ? std::string("127.0.0.1")
                               : std::string(ToStringView(bind_address));
  auto server = a11::net::HttpSseServer::Create(
      host, port,
      a11::service::AcceptInto<a11::net::HttpSseServerWireStream>(svc),
      std::move(opts));
  if (!server.ok()) {
    return WrapStatus(server.status());
  }
  if (out_bound_port != nullptr) {
    *out_bound_port = (*server)->port();
  }
  InitSharedHandle<a11::net::HttpSseServer>(out_server, std::move(*server),
                                            &Counters().runtime_handles);
  return A11_STATUS_OK_VALUE;
#else
  (void)bind_address;
  (void)port;
  (void)cert_pem_file;
  (void)key_pem_file;
  (void)out_bound_port;
  return WrapStatus(absl::UnimplementedError("HTTP SSE server not enabled"));
#endif
}

A11_C_API a11_status_t
a11_http_sse_server_stop(a11_http_sse_server_t* server) {
  if (server == nullptr) {
    return WrapStatus(absl::InvalidArgumentError("server is null"));
  }
#if defined(A11_C_API_HAS_HTTP)
  auto& sp = RefSharedHandle<a11::net::HttpSseServer>(server);
  if (sp == nullptr) {
    return WrapStatus(absl::FailedPreconditionError("server is empty"));
  }
  return WrapStatus(sp->Stop());
#else
  return WrapStatus(absl::UnimplementedError("HTTP SSE server not enabled"));
#endif
}

A11_C_API void a11_http_sse_server_destroy(a11_http_sse_server_t* server) {
#if defined(A11_C_API_HAS_HTTP)
  DestroySharedHandle<a11::net::HttpSseServer>(server,
                                               &Counters().runtime_handles);
#else
  (void)server;
#endif
}

A11_C_API a11_status_t a11_http_sse_server_create_with_handler(
    a11_string_view_t bind_address, uint16_t port,
    a11_string_view_t cert_pem_file, a11_string_view_t key_pem_file,
    a11_on_stream_fn on_stream, void* user_ctx, a11_destroy_ctx_fn destroy_ctx,
    a11_http_sse_server_t* out_server, uint16_t* out_bound_port) {
  if (on_stream == nullptr || out_server == nullptr) {
    if (destroy_ctx != nullptr) {
      destroy_ctx(user_ctx);
    }
    return WrapStatus(absl::InvalidArgumentError("invalid arguments"));
  }
#if defined(A11_C_API_HAS_HTTP)
  a11::net::HttpSseOptions opts;
  const std::string_view cert = ToStringView(cert_pem_file);
  const std::string_view key = ToStringView(key_pem_file);
  if (!cert.empty()) {
    opts.http2_options.tls.enabled = true;
    opts.http2_options.tls.certificate_pem_file = std::string(cert);
    opts.http2_options.tls.key_pem_file = std::string(key);
  }
  const std::string host = ToStringView(bind_address).empty()
                               ? std::string("127.0.0.1")
                               : std::string(ToStringView(bind_address));
  auto server = a11::net::HttpSseServer::Create(
      host, port,
      WrapOnStream<a11::net::HttpSseServerWireStream>(on_stream, user_ctx,
                                                      destroy_ctx),
      std::move(opts));
  if (!server.ok()) {
    return WrapStatus(server.status());
  }
  if (out_bound_port != nullptr) {
    *out_bound_port = (*server)->port();
  }
  InitSharedHandle<a11::net::HttpSseServer>(out_server, std::move(*server),
                                            &Counters().runtime_handles);
  return A11_STATUS_OK_VALUE;
#else
  if (destroy_ctx != nullptr) {
    destroy_ctx(user_ctx);
  }
  (void)bind_address;
  (void)port;
  (void)cert_pem_file;
  (void)key_pem_file;
  (void)out_bound_port;
  return WrapStatus(absl::UnimplementedError("HTTP SSE server not enabled"));
#endif
}

A11_C_API a11_status_t a11_tcp_wire_server_create(
    const a11_service_t* service, a11_string_view_t bind_address, uint16_t port,
    bool compact_envelopes, a11_tcp_wire_server_t* out_server,
    uint16_t* out_bound_port) {
  if (service == nullptr || out_server == nullptr) {
    return WrapStatus(absl::InvalidArgumentError("invalid arguments"));
  }
#if defined(A11_C_API_HAS_HTTP)
  const auto& svc = RefSharedHandle<a11::service::Service>(service);
  if (svc == nullptr) {
    return WrapStatus(absl::FailedPreconditionError("service is empty"));
  }
  a11::net::TcpServerOptions opts;
  const std::string_view host_sv = ToStringView(bind_address);
  if (!host_sv.empty()) {
    opts.bind_address = std::string(host_sv);
  }
  opts.port = port;
  opts.tcp_options.compact_envelopes = compact_envelopes;
  auto server = a11::net::TcpWireServer::Create(
      a11::service::AcceptInto<a11::net::TcpWireStream>(svc), opts);
  if (!server.ok()) {
    return WrapStatus(server.status());
  }
  if (out_bound_port != nullptr) {
    auto bound = (*server)->port();
    if (!bound.ok()) {
      (void)(*server)->Stop();
      return WrapStatus(bound.status());
    }
    *out_bound_port = *bound;
  }
  InitSharedHandle<a11::net::TcpWireServer>(out_server, std::move(*server),
                                            &Counters().runtime_handles);
  return A11_STATUS_OK_VALUE;
#else
  (void)bind_address;
  (void)port;
  (void)compact_envelopes;
  (void)out_bound_port;
  return WrapStatus(absl::UnimplementedError("TCP server not enabled"));
#endif
}

A11_C_API a11_status_t a11_tcp_wire_server_stop(a11_tcp_wire_server_t* server) {
  if (server == nullptr) {
    return WrapStatus(absl::InvalidArgumentError("server is null"));
  }
#if defined(A11_C_API_HAS_HTTP)
  auto& sp = RefSharedHandle<a11::net::TcpWireServer>(server);
  if (sp == nullptr) {
    return WrapStatus(absl::FailedPreconditionError("server is empty"));
  }
  return WrapStatus(sp->Stop());
#else
  return WrapStatus(absl::UnimplementedError("TCP server not enabled"));
#endif
}

A11_C_API void a11_tcp_wire_server_destroy(a11_tcp_wire_server_t* server) {
#if defined(A11_C_API_HAS_HTTP)
  DestroySharedHandle<a11::net::TcpWireServer>(server,
                                               &Counters().runtime_handles);
#else
  (void)server;
#endif
}

A11_C_API a11_status_t a11_tcp_wire_server_create_with_handler(
    a11_string_view_t bind_address, uint16_t port, bool compact_envelopes,
    a11_on_stream_fn on_stream, void* user_ctx, a11_destroy_ctx_fn destroy_ctx,
    a11_tcp_wire_server_t* out_server, uint16_t* out_bound_port) {
  if (on_stream == nullptr || out_server == nullptr) {
    if (destroy_ctx != nullptr) {
      destroy_ctx(user_ctx);
    }
    return WrapStatus(absl::InvalidArgumentError("invalid arguments"));
  }
#if defined(A11_C_API_HAS_HTTP)
  a11::net::TcpServerOptions opts;
  const std::string_view host_sv = ToStringView(bind_address);
  if (!host_sv.empty()) {
    opts.bind_address = std::string(host_sv);
  }
  opts.port = port;
  opts.tcp_options.compact_envelopes = compact_envelopes;
  auto server = a11::net::TcpWireServer::Create(
      WrapOnStream<a11::net::TcpWireStream>(on_stream, user_ctx, destroy_ctx),
      opts);
  if (!server.ok()) {
    return WrapStatus(server.status());
  }
  if (out_bound_port != nullptr) {
    auto bound = (*server)->port();
    if (!bound.ok()) {
      (void)(*server)->Stop();
      return WrapStatus(bound.status());
    }
    *out_bound_port = *bound;
  }
  InitSharedHandle<a11::net::TcpWireServer>(out_server, std::move(*server),
                                            &Counters().runtime_handles);
  return A11_STATUS_OK_VALUE;
#else
  if (destroy_ctx != nullptr) {
    destroy_ctx(user_ctx);
  }
  (void)bind_address;
  (void)port;
  (void)compact_envelopes;
  (void)out_bound_port;
  return WrapStatus(absl::UnimplementedError("TCP server not enabled"));
#endif
}

A11_C_API a11_status_t a11_udp_wire_server_create(
    const a11_service_t* service, a11_string_view_t bind_address, uint16_t port,
    bool reliable, bool compact_envelopes, a11_udp_wire_server_t* out_server,
    uint16_t* out_bound_port) {
  if (service == nullptr || out_server == nullptr) {
    return WrapStatus(absl::InvalidArgumentError("invalid arguments"));
  }
#if defined(A11_C_API_HAS_HTTP)
  const auto& svc = RefSharedHandle<a11::service::Service>(service);
  if (svc == nullptr) {
    return WrapStatus(absl::FailedPreconditionError("service is empty"));
  }
  const std::string_view host_sv = ToStringView(bind_address);
  const std::string_view bind = host_sv.empty() ? "127.0.0.1" : host_sv;
  a11::net::UdpWireOptions udp_opts;
  udp_opts.reliable = reliable;
  udp_opts.compact_envelopes = compact_envelopes;
  auto server = a11::net::UdpWireServer::Create(
      bind, port, a11::service::AcceptInto<a11::net::UdpWireStream>(svc), {},
      udp_opts);
  if (!server.ok()) {
    return WrapStatus(server.status());
  }
  if (out_bound_port != nullptr) {
    *out_bound_port = (*server)->port();
  }
  InitSharedHandle<a11::net::UdpWireServer>(out_server, std::move(*server),
                                            &Counters().runtime_handles);
  return A11_STATUS_OK_VALUE;
#else
  (void)bind_address;
  (void)port;
  (void)reliable;
  (void)compact_envelopes;
  (void)out_bound_port;
  return WrapStatus(absl::UnimplementedError("UDP server not enabled"));
#endif
}

A11_C_API a11_status_t a11_udp_wire_server_stop(a11_udp_wire_server_t* server) {
  if (server == nullptr) {
    return WrapStatus(absl::InvalidArgumentError("server is null"));
  }
#if defined(A11_C_API_HAS_HTTP)
  auto& sp = RefSharedHandle<a11::net::UdpWireServer>(server);
  if (sp == nullptr) {
    return WrapStatus(absl::FailedPreconditionError("server is empty"));
  }
  return WrapStatus(sp->Stop());
#else
  return WrapStatus(absl::UnimplementedError("UDP server not enabled"));
#endif
}

A11_C_API void a11_udp_wire_server_destroy(a11_udp_wire_server_t* server) {
#if defined(A11_C_API_HAS_HTTP)
  DestroySharedHandle<a11::net::UdpWireServer>(server,
                                               &Counters().runtime_handles);
#else
  (void)server;
#endif
}

A11_C_API a11_status_t a11_udp_wire_server_create_with_handler(
    a11_string_view_t bind_address, uint16_t port, bool reliable,
    bool compact_envelopes, a11_on_stream_fn on_stream, void* user_ctx,
    a11_destroy_ctx_fn destroy_ctx, a11_udp_wire_server_t* out_server,
    uint16_t* out_bound_port) {
  if (on_stream == nullptr || out_server == nullptr) {
    if (destroy_ctx != nullptr) {
      destroy_ctx(user_ctx);
    }
    return WrapStatus(absl::InvalidArgumentError("invalid arguments"));
  }
#if defined(A11_C_API_HAS_HTTP)
  const std::string_view host_sv = ToStringView(bind_address);
  const std::string_view bind = host_sv.empty() ? "127.0.0.1" : host_sv;
  a11::net::UdpWireOptions udp_opts;
  udp_opts.reliable = reliable;
  udp_opts.compact_envelopes = compact_envelopes;
  auto server = a11::net::UdpWireServer::Create(
      bind, port,
      WrapOnStream<a11::net::UdpWireStream>(on_stream, user_ctx, destroy_ctx),
      {}, udp_opts);
  if (!server.ok()) {
    return WrapStatus(server.status());
  }
  if (out_bound_port != nullptr) {
    *out_bound_port = (*server)->port();
  }
  InitSharedHandle<a11::net::UdpWireServer>(out_server, std::move(*server),
                                            &Counters().runtime_handles);
  return A11_STATUS_OK_VALUE;
#else
  if (destroy_ctx != nullptr) {
    destroy_ctx(user_ctx);
  }
  (void)bind_address;
  (void)port;
  (void)reliable;
  (void)compact_envelopes;
  (void)out_bound_port;
  return WrapStatus(absl::UnimplementedError("UDP server not enabled"));
#endif
}

/* --- Http2Client --------------------------------------------------------- */

A11_C_API a11_status_t a11_http2_client_connect_url(
    a11_string_view_t url, int32_t protocol_preference,
    a11_string_view_t ca_pem_file, bool verify_peer,
    a11_future_http2_client_t* out_future) {
  if (out_future == nullptr) {
    return WrapStatus(absl::InvalidArgumentError("out_future is null"));
  }
#if defined(A11_C_API_HAS_HTTP)
  a11::net::Http2Options opts;
  opts.tls.verify_peer = verify_peer;
  const std::string_view ca = ToStringView(ca_pem_file);
  if (!ca.empty()) {
    opts.tls.ca_certificate_pem_file = std::string(ca);
  }
  switch (protocol_preference) {
    case A11_HTTP_PROTO_H11:
      opts.client_preference =
          a11::net::Http2Options::ProtocolPreference::kHttp11;
      break;
    case A11_HTTP_PROTO_H2:
      opts.client_preference =
          a11::net::Http2Options::ProtocolPreference::kHttp2;
      break;
    case A11_HTTP_PROTO_H3:
      opts.client_preference =
          a11::net::Http2Options::ProtocolPreference::kHttp3;
      break;
    default:
      opts.client_preference =
          a11::net::Http2Options::ProtocolPreference::kAuto;
      break;
  }
  auto future =
      a11::net::Http2Client::ConnectUrl(std::string(ToStringView(url)), opts);
  InitFutureExact<std::shared_ptr<a11::net::Http2Client>>(out_future,
                                                          std::move(future));
  return A11_STATUS_OK_VALUE;
#else
  (void)url;
  (void)protocol_preference;
  (void)ca_pem_file;
  (void)verify_peer;
  return WrapStatus(absl::UnimplementedError("HTTP client not enabled"));
#endif
}

A11_C_API bool a11_future_http2_client_valid(
    const a11_future_http2_client_t* future) {
#if defined(A11_C_API_HAS_HTTP)
  if (future == nullptr || IsZeroed(future)) {
    return false;
  }
  return Place<a11::Future<std::shared_ptr<a11::net::Http2Client>>>(future)
      ->valid();
#else
  (void)future;
  return false;
#endif
}

A11_C_API bool a11_future_http2_client_is_ready(
    const a11_future_http2_client_t* future) {
#if defined(A11_C_API_HAS_HTTP)
  if (future == nullptr || IsZeroed(future)) {
    return false;
  }
  return Place<a11::Future<std::shared_ptr<a11::net::Http2Client>>>(future)
      ->IsReady();
#else
  (void)future;
  return false;
#endif
}

A11_C_API a11_status_t a11_future_http2_client_await(
    a11_future_http2_client_t* future, a11_time_t deadline,
    a11_http2_client_t* out_client) {
  if (future == nullptr || out_client == nullptr || IsZeroed(future)) {
    return WrapStatus(absl::InvalidArgumentError("invalid arguments"));
  }
#if defined(A11_C_API_HAS_HTTP)
  auto* fut =
      Place<a11::Future<std::shared_ptr<a11::net::Http2Client>>>(future);
  auto res = std::move(*fut).Await(ToAbslTime(deadline));
  if (!res.ok()) {
    return WrapStatus(res.status());
  }
  InitSharedHandle<a11::net::Http2Client>(out_client, std::move(*res),
                                          &Counters().runtime_handles);
  return A11_STATUS_OK_VALUE;
#else
  (void)deadline;
  return WrapStatus(absl::UnimplementedError("HTTP client not enabled"));
#endif
}

A11_C_API void a11_future_http2_client_on_ready(
    const a11_future_http2_client_t* future, a11_future_http2_client_cb cb,
    void* user_ctx) {
  if (cb == nullptr) {
    return;
  }
#if defined(A11_C_API_HAS_HTTP)
  if (future == nullptr || IsZeroed(future)) {
    cb(user_ctx, WrapStatus(absl::InvalidArgumentError("future is empty")),
       nullptr);
    return;
  }
  Place<a11::Future<std::shared_ptr<a11::net::Http2Client>>>(future)->OnReady(
      [cb, user_ctx](
          const absl::StatusOr<std::shared_ptr<a11::net::Http2Client>>& res) {
        if (!res.ok()) {
          cb(user_ctx, WrapStatus(res.status()), nullptr);
          return;
        }
        a11_http2_client_t c{};
        InitSharedHandle<a11::net::Http2Client>(&c, *res,
                                                &Counters().runtime_handles);
        cb(user_ctx, A11_STATUS_OK_VALUE, &c);
      });
#else
  (void)future;
  cb(user_ctx, WrapStatus(absl::UnimplementedError("HTTP client not enabled")),
     nullptr);
#endif
}

A11_C_API a11_status_t a11_future_http2_client_cancel(
    const a11_future_http2_client_t* future) {
#if defined(A11_C_API_HAS_HTTP)
  if (future == nullptr || IsZeroed(future)) {
    return WrapStatus(absl::InvalidArgumentError("future is empty"));
  }
  return WrapStatus(
      Place<a11::Future<std::shared_ptr<a11::net::Http2Client>>>(future)
          ->Cancel());
#else
  (void)future;
  return WrapStatus(absl::UnimplementedError("HTTP client not enabled"));
#endif
}

A11_C_API void a11_future_http2_client_destroy(
    a11_future_http2_client_t* future) {
#if defined(A11_C_API_HAS_HTTP)
  DestroyFuture<std::shared_ptr<a11::net::Http2Client>>(future);
#else
  (void)future;
#endif
}

A11_C_API a11_status_t a11_http2_client_protocol_copy(
    const a11_http2_client_t* client, char* dst, size_t cap, size_t* out_len) {
  if (client == nullptr) {
    return WrapStatus(absl::InvalidArgumentError("client is null"));
  }
#if defined(A11_C_API_HAS_HTTP)
  const auto& sp = RefSharedHandle<a11::net::Http2Client>(client);
  if (sp == nullptr) {
    return WrapStatus(absl::FailedPreconditionError("client is empty"));
  }
  return CopyStringToCaller(sp->protocol(), dst, cap, out_len);
#else
  (void)dst;
  (void)cap;
  (void)out_len;
  return WrapStatus(absl::UnimplementedError("HTTP client not enabled"));
#endif
}

A11_C_API a11_status_t a11_http2_client_request(
    a11_http2_client_t* client, a11_string_view_t method,
    a11_string_view_t path, const a11_kv_string_t* headers, size_t header_count,
    a11_bytes_view_t body, int64_t timeout_nanos,
    a11_http_response_t* out_response) {
  if (client == nullptr || out_response == nullptr) {
    return WrapStatus(absl::InvalidArgumentError("invalid arguments"));
  }
  std::memset(out_response, 0, sizeof(*out_response));
#if defined(A11_C_API_HAS_HTTP)
  auto& sp = RefSharedHandle<a11::net::Http2Client>(client);
  if (sp == nullptr) {
    return WrapStatus(absl::FailedPreconditionError("client is empty"));
  }
  a11::net::HttpHeaders hdrs;
  hdrs.reserve(header_count);
  for (size_t i = 0; i < header_count; ++i) {
    hdrs.emplace_back(std::string(ToStringView(headers[i].key)),
                      std::string(ToStringView(headers[i].value)));
  }
  std::string body_str;
  if (body.size > 0 && body.data != nullptr) {
    body_str.assign(reinterpret_cast<const char*>(body.data), body.size);
  }
  auto fut = sp->Request(std::string(ToStringView(method)),
                         std::string(ToStringView(path)), std::move(hdrs),
                         std::move(body_str));
  auto res =
      timeout_nanos > 0
          ? fut.Await(absl::Now() + absl::Nanoseconds(timeout_nanos))
          : fut.Await();
  if (!res.ok()) {
    return WrapStatus(res.status());
  }
  out_response->status_code = res->head.status;
  ConstructIn<a11::io::Buffer>(&out_response->body,
                               absl::Cord(std::move(res->body)));
  Counters().buffers.fetch_add(1, std::memory_order_relaxed);
  InitOwnedString(&out_response->protocol, sp->protocol());
  return A11_STATUS_OK_VALUE;
#else
  (void)method;
  (void)path;
  (void)headers;
  (void)header_count;
  (void)body;
  (void)timeout_nanos;
  return WrapStatus(absl::UnimplementedError("HTTP client not enabled"));
#endif
}

A11_C_API void a11_http_response_destroy(a11_http_response_t* response) {
  if (response == nullptr) {
    return;
  }
  a11_buffer_destroy(&response->body);
  a11_owned_string_destroy(&response->protocol);
  response->status_code = 0;
}

A11_C_API a11_status_t a11_http2_client_close(a11_http2_client_t* client) {
  if (client == nullptr) {
    return WrapStatus(absl::InvalidArgumentError("client is null"));
  }
#if defined(A11_C_API_HAS_HTTP)
  auto& sp = RefSharedHandle<a11::net::Http2Client>(client);
  if (sp == nullptr) {
    return WrapStatus(absl::FailedPreconditionError("client is empty"));
  }
  return WrapStatus(sp->Close());
#else
  return WrapStatus(absl::UnimplementedError("HTTP client not enabled"));
#endif
}

A11_C_API void a11_http2_client_destroy(a11_http2_client_t* client) {
#if defined(A11_C_API_HAS_HTTP)
  DestroySharedHandle<a11::net::Http2Client>(client,
                                             &Counters().runtime_handles);
#else
  (void)client;
#endif
}

/* --- WebRTC and Signalling ----------------------------------------------- */

A11_C_API a11_status_t
a11_signalling_service_init(a11_signalling_service_t* out_service) {
  if (out_service == nullptr) {
    return WrapStatus(absl::InvalidArgumentError("out_service is null"));
  }
#if defined(A11_C_API_HAS_WEBRTC)
  InitSharedHandle<a11::net::SignallingService>(
      out_service, a11::net::SignallingService::Create(),
      &Counters().runtime_handles);
  return A11_STATUS_OK_VALUE;
#else
  return WrapStatus(absl::UnimplementedError("WebRTC is not enabled"));
#endif
}

A11_C_API void a11_signalling_service_destroy(
    a11_signalling_service_t* service) {
#if defined(A11_C_API_HAS_WEBRTC)
  DestroySharedHandle<a11::net::SignallingService>(
      service, &Counters().runtime_handles);
#else
  (void)service;
#endif
}

A11_C_API a11_status_t a11_websocket_signalling_server_create(
    const a11_signalling_service_t* service, a11_string_view_t bind_address,
    uint16_t port, a11_websocket_signalling_server_t* out_server,
    uint16_t* out_bound_port) {
  if (service == nullptr || out_server == nullptr) {
    return WrapStatus(absl::InvalidArgumentError("invalid arguments"));
  }
#if defined(A11_C_API_HAS_WEBRTC) && defined(A11_C_API_HAS_HTTP)
  const auto& svc = RefSharedHandle<a11::net::SignallingService>(service);
  if (svc == nullptr) {
    return WrapStatus(absl::FailedPreconditionError("service is empty"));
  }
  a11::net::WebSocketSignallingServerOptions opts;
  if (!ToStringView(bind_address).empty()) {
    opts.bind_address = std::string(ToStringView(bind_address));
  }
  opts.port = port;
  auto server =
      a11::net::WebSocketSignallingServer::Create(svc, std::move(opts));
  if (!server.ok()) {
    return WrapStatus(server.status());
  }
  if (out_bound_port != nullptr) {
    *out_bound_port = (*server)->port();
  }
  InitSharedHandle<a11::net::WebSocketSignallingServer>(
      out_server, std::move(*server), &Counters().runtime_handles);
  return A11_STATUS_OK_VALUE;
#else
  (void)bind_address;
  (void)port;
  (void)out_bound_port;
  return WrapStatus(
      absl::UnimplementedError("WebSocket signalling is not enabled"));
#endif
}

A11_C_API a11_status_t a11_websocket_signalling_server_stop(
    a11_websocket_signalling_server_t* server) {
  if (server == nullptr) {
    return WrapStatus(absl::InvalidArgumentError("server is null"));
  }
#if defined(A11_C_API_HAS_WEBRTC) && defined(A11_C_API_HAS_HTTP)
  auto& sp = RefSharedHandle<a11::net::WebSocketSignallingServer>(server);
  if (sp == nullptr) {
    return WrapStatus(absl::FailedPreconditionError("server is empty"));
  }
  return WrapStatus(sp->Stop());
#else
  return WrapStatus(
      absl::UnimplementedError("WebSocket signalling is not enabled"));
#endif
}

A11_C_API void a11_websocket_signalling_server_destroy(
    a11_websocket_signalling_server_t* server) {
#if defined(A11_C_API_HAS_WEBRTC) && defined(A11_C_API_HAS_HTTP)
  DestroySharedHandle<a11::net::WebSocketSignallingServer>(
      server, &Counters().runtime_handles);
#else
  (void)server;
#endif
}

A11_C_API a11_status_t a11_webrtc_wire_server_create(
    a11_string_view_t identity, const a11_signalling_service_t* signalling,
    const a11_service_t* service, a11_webrtc_wire_server_t* out_server) {
  if (signalling == nullptr || service == nullptr || out_server == nullptr) {
    return WrapStatus(absl::InvalidArgumentError("invalid arguments"));
  }
#if defined(A11_C_API_HAS_WEBRTC)
  const auto& sig = RefSharedHandle<a11::net::SignallingService>(signalling);
  const auto& svc = RefSharedHandle<a11::service::Service>(service);
  if (sig == nullptr || svc == nullptr) {
    return WrapStatus(
        absl::FailedPreconditionError("signalling or service is empty"));
  }
  auto server = a11::net::WebRtcWireServer::Create(
      std::string(ToStringView(identity)), sig,
      a11::service::AcceptInto<a11::net::WebRtcWireStream>(svc));
  if (!server.ok()) {
    return WrapStatus(server.status());
  }
  InitSharedHandle<a11::net::WebRtcWireServer>(out_server, std::move(*server),
                                               &Counters().runtime_handles);
  return A11_STATUS_OK_VALUE;
#else
  (void)identity;
  return WrapStatus(absl::UnimplementedError("WebRTC is not enabled"));
#endif
}

A11_C_API a11_status_t
a11_webrtc_wire_server_stop(a11_webrtc_wire_server_t* server) {
  if (server == nullptr) {
    return WrapStatus(absl::InvalidArgumentError("server is null"));
  }
#if defined(A11_C_API_HAS_WEBRTC)
  auto& sp = RefSharedHandle<a11::net::WebRtcWireServer>(server);
  if (sp == nullptr) {
    return WrapStatus(absl::FailedPreconditionError("server is empty"));
  }
  return WrapStatus(sp->Stop());
#else
  return WrapStatus(absl::UnimplementedError("WebRTC is not enabled"));
#endif
}

A11_C_API void a11_webrtc_wire_server_destroy(
    a11_webrtc_wire_server_t* server) {
#if defined(A11_C_API_HAS_WEBRTC)
  DestroySharedHandle<a11::net::WebRtcWireServer>(server,
                                                  &Counters().runtime_handles);
#else
  (void)server;
#endif
}

A11_C_API a11_status_t a11_webrtc_wire_server_create_with_handler(
    a11_string_view_t identity, const a11_signalling_service_t* signalling,
    a11_on_stream_fn on_stream, void* user_ctx, a11_destroy_ctx_fn destroy_ctx,
    a11_webrtc_wire_server_t* out_server) {
  if (signalling == nullptr || on_stream == nullptr || out_server == nullptr) {
    if (destroy_ctx != nullptr) {
      destroy_ctx(user_ctx);
    }
    return WrapStatus(absl::InvalidArgumentError("invalid arguments"));
  }
#if defined(A11_C_API_HAS_WEBRTC)
  const auto& sig = RefSharedHandle<a11::net::SignallingService>(signalling);
  if (sig == nullptr) {
    if (destroy_ctx != nullptr) {
      destroy_ctx(user_ctx);
    }
    return WrapStatus(absl::FailedPreconditionError("signalling is empty"));
  }
  auto server = a11::net::WebRtcWireServer::Create(
      std::string(ToStringView(identity)), sig,
      WrapOnStream<a11::net::WebRtcWireStream>(on_stream, user_ctx,
                                               destroy_ctx));
  if (!server.ok()) {
    return WrapStatus(server.status());
  }
  InitSharedHandle<a11::net::WebRtcWireServer>(out_server, std::move(*server),
                                               &Counters().runtime_handles);
  return A11_STATUS_OK_VALUE;
#else
  if (destroy_ctx != nullptr) {
    destroy_ctx(user_ctx);
  }
  (void)identity;
  return WrapStatus(absl::UnimplementedError("WebRTC is not enabled"));
#endif
}

A11_C_API a11_status_t a11_webrtc_wire_stream_create_client(
    a11_string_view_t identity, a11_string_view_t peer_identity,
    const a11_signalling_service_t* signalling, a11_wire_stream_t* out_stream) {
  if (signalling == nullptr || out_stream == nullptr) {
    return WrapStatus(absl::InvalidArgumentError("invalid arguments"));
  }
#if defined(A11_C_API_HAS_WEBRTC)
  const auto& sig = RefSharedHandle<a11::net::SignallingService>(signalling);
  if (sig == nullptr) {
    return WrapStatus(absl::FailedPreconditionError("signalling is empty"));
  }
  auto stream = a11::net::WebRtcWireStream::CreateClient(
      std::string(ToStringView(identity)),
      std::string(ToStringView(peer_identity)), sig);
  if (!stream.ok()) {
    return WrapStatus(stream.status());
  }
  InitSharedHandle<a11::net::WireStream>(out_stream, std::move(*stream),
                                         &Counters().runtime_handles);
  return A11_STATUS_OK_VALUE;
#else
  (void)identity;
  (void)peer_identity;
  return WrapStatus(absl::UnimplementedError("WebRTC is not enabled"));
#endif
}

/* --- Platform TLS hook --------------------------------------------------- */

A11_C_API void a11_set_android_tls_verifier(a11_android_tls_verify_fn fn,
                                            void* user_ctx) {
#if defined(A11_C_API_HAS_HTTP) && defined(__ANDROID__)
  if (fn == nullptr) {
    a11::net::internal::SetAndroidTrustVerifier({});
    return;
  }
  a11::net::internal::SetAndroidTrustVerifier(
      [fn, user_ctx](const std::vector<std::string>& der_chain,
                     std::string_view hostname) -> absl::Status {
        std::vector<const uint8_t*> ptrs;
        std::vector<size_t> lens;
        ptrs.reserve(der_chain.size());
        lens.reserve(der_chain.size());
        for (const auto& cert : der_chain) {
          ptrs.push_back(reinterpret_cast<const uint8_t*>(cert.data()));
          lens.push_back(cert.size());
        }
        const int32_t ok = fn(ptrs.data(), lens.data(), ptrs.size(),
                              hostname.data(), hostname.size(), user_ctx);
        return ok == 0 ? absl::OkStatus()
                       : absl::PermissionDeniedError(
                             "Android X509TrustManagerExtensions rejected chain");
      });
#else
  (void)fn;
  (void)user_ctx;
#endif
}

}  // extern "C"
