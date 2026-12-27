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

#ifndef A11_C_API_NET_H_
#define A11_C_API_NET_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "a11/c_api/concurrency.h"
#include "a11/c_api/core.h"
#include "a11/c_api/io.h"
#include "a11/c_api/service.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Inline 16-byte std::shared_ptr handles mirroring a11::net. */
typedef struct a11_wire_stream {
  uintptr_t _opaque[2];
} a11_wire_stream_t;

typedef struct a11_websocket_wire_server {
  uintptr_t _opaque[2];
} a11_websocket_wire_server_t;

typedef struct a11_http2_client {
  uintptr_t _opaque[2];
} a11_http2_client_t;

typedef struct a11_future_http2_client {
  A11_ALIGNAS(8) uint8_t _opaque[40];
} a11_future_http2_client_t;

typedef struct a11_http_sse_server {
  uintptr_t _opaque[2];
} a11_http_sse_server_t;

typedef struct a11_tcp_wire_server {
  uintptr_t _opaque[2];
} a11_tcp_wire_server_t;

typedef struct a11_udp_wire_server {
  uintptr_t _opaque[2];
} a11_udp_wire_server_t;

typedef struct a11_signalling_service {
  uintptr_t _opaque[2];
} a11_signalling_service_t;

typedef struct a11_websocket_signalling_server {
  uintptr_t _opaque[2];
} a11_websocket_signalling_server_t;

typedef struct a11_webrtc_wire_server {
  uintptr_t _opaque[2];
} a11_webrtc_wire_server_t;

typedef enum a11_compression_algorithm {
  A11_COMPRESS_NONE = 0,
  A11_COMPRESS_AUTO = 1,
  A11_COMPRESS_ZSTD = 2,
  A11_COMPRESS_GZIP = 3,
} a11_compression_algorithm_t;

typedef enum a11_http_protocol_preference {
  A11_HTTP_PROTO_AUTO = 0,
  A11_HTTP_PROTO_H11 = 1,
  A11_HTTP_PROTO_H2 = 2,
  A11_HTTP_PROTO_H3 = 3,
} a11_http_protocol_preference_t;

typedef struct a11_http_response {
  int32_t status_code;
  int32_t reserved;
  a11_buffer_t body;
  a11_owned_string_t protocol;
} a11_http_response_t;

typedef void (*a11_future_http2_client_cb)(
    void* A11_NULLABLE user_ctx, a11_status_t status,
    a11_http2_client_t* A11_NULLABLE client);

/*
 * Promise-settled callbacks mirroring WireStream::OnMessage / OnDone and
 * transport server OnStream hooks. Each callback receives owned handles
 * (message when has_message is true, stream, and promise) and must destroy
 * them after settling `promise`.
 */
typedef void (*a11_on_wire_message_fn)(
    void* A11_NULLABLE user_ctx, bool has_message,
    a11_wire_message_t* A11_NULLABLE message,
    a11_promise_unit_t* A11_NONNULL promise);
typedef void (*a11_on_done_fn)(void* A11_NULLABLE user_ctx,
                               a11_promise_unit_t* A11_NONNULL promise);
typedef void (*a11_on_stream_fn)(void* A11_NULLABLE user_ctx,
                                 a11_wire_stream_t* A11_NONNULL stream,
                                 a11_promise_unit_t* A11_NONNULL promise);

/* --- a11::net::WireStream factories -------------------------------------- */

A11_C_API a11_status_t a11_in_process_wire_stream_create_pair(
    a11_wire_stream_t* A11_NONNULL out_first,
    a11_wire_stream_t* A11_NONNULL out_second);
A11_C_API a11_status_t a11_websocket_wire_stream_create_client(
    a11_string_view_t url, a11_string_view_t ca_pem_file, bool verify_peer,
    a11_wire_stream_t* A11_NONNULL out_stream);
A11_C_API a11_status_t a11_tcp_wire_stream_create_client(
    a11_string_view_t host, uint16_t port, bool compact_envelopes,
    a11_wire_stream_t* A11_NONNULL out_stream);
A11_C_API a11_status_t a11_udp_wire_stream_create_client(
    a11_string_view_t host, uint16_t port, bool reliable,
    bool compact_envelopes, a11_wire_stream_t* A11_NONNULL out_stream);
A11_C_API a11_status_t a11_http_sse_client_wire_stream_create(
    a11_string_view_t url, a11_string_view_t ca_pem_file, bool verify_peer,
    bool streamed_outbound, a11_wire_stream_t* A11_NONNULL out_stream);
A11_C_API a11_status_t a11_compressing_wire_stream_create(
    const a11_wire_stream_t* A11_NONNULL inner, int32_t algorithm,
    bool streaming_mode, a11_wire_stream_t* A11_NONNULL out_stream);
A11_C_API a11_status_t a11_wire_stream_get_id_copy(
    const a11_wire_stream_t* A11_NONNULL stream, char* A11_NULLABLE dst,
    size_t cap, size_t* A11_NULLABLE out_len);
A11_C_API a11_status_t a11_wire_stream_send(
    a11_wire_stream_t* A11_NONNULL stream,
    const a11_wire_message_t* A11_NONNULL message);
A11_C_API a11_status_t a11_wire_stream_start(
    a11_wire_stream_t* A11_NONNULL stream,
    a11_on_wire_message_fn A11_NULLABLE on_message,
    void* A11_NULLABLE on_message_ctx,
    a11_destroy_ctx_fn A11_NULLABLE on_message_destroy,
    a11_on_done_fn A11_NULLABLE on_done, void* A11_NULLABLE on_done_ctx,
    a11_destroy_ctx_fn A11_NULLABLE on_done_destroy,
    a11_future_unit_t* A11_NONNULL out_future);
A11_C_API a11_status_t a11_wire_stream_accept(
    a11_wire_stream_t* A11_NONNULL stream,
    a11_on_wire_message_fn A11_NULLABLE on_message,
    void* A11_NULLABLE on_message_ctx,
    a11_destroy_ctx_fn A11_NULLABLE on_message_destroy,
    a11_on_done_fn A11_NULLABLE on_done, void* A11_NULLABLE on_done_ctx,
    a11_destroy_ctx_fn A11_NULLABLE on_done_destroy,
    a11_future_unit_t* A11_NONNULL out_future);
A11_C_API a11_status_t
a11_wire_stream_half_close(a11_wire_stream_t* A11_NONNULL stream);
A11_C_API a11_status_t a11_wire_stream_drain_outgoing(
    a11_wire_stream_t* A11_NONNULL stream,
    a11_future_unit_t* A11_NONNULL out_future);
A11_C_API a11_status_t a11_wire_stream_abort(
    a11_wire_stream_t* A11_NONNULL stream, a11_status_t status);
A11_C_API void a11_wire_stream_destroy(
    a11_wire_stream_t* A11_NULLABLE stream);

/* --- Transport servers composed with a11::service::Service --------------- */

A11_C_API a11_status_t a11_websocket_wire_server_create(
    const a11_service_t* A11_NONNULL service, a11_string_view_t bind_address,
    uint16_t port, a11_string_view_t cert_pem_file,
    a11_string_view_t key_pem_file,
    a11_websocket_wire_server_t* A11_NONNULL out_server,
    uint16_t* A11_NULLABLE out_bound_port);
A11_C_API a11_status_t a11_websocket_wire_server_create_with_handler(
    a11_string_view_t bind_address, uint16_t port,
    a11_string_view_t cert_pem_file, a11_string_view_t key_pem_file,
    a11_on_stream_fn A11_NONNULL on_stream, void* A11_NULLABLE user_ctx,
    a11_destroy_ctx_fn A11_NULLABLE destroy_ctx,
    a11_websocket_wire_server_t* A11_NONNULL out_server,
    uint16_t* A11_NULLABLE out_bound_port);
A11_C_API a11_status_t a11_websocket_wire_server_stop(
    a11_websocket_wire_server_t* A11_NONNULL server);
A11_C_API void a11_websocket_wire_server_destroy(
    a11_websocket_wire_server_t* A11_NULLABLE server);

A11_C_API a11_status_t a11_http_sse_server_create(
    const a11_service_t* A11_NONNULL service, a11_string_view_t bind_address,
    uint16_t port, a11_string_view_t cert_pem_file,
    a11_string_view_t key_pem_file,
    a11_http_sse_server_t* A11_NONNULL out_server,
    uint16_t* A11_NULLABLE out_bound_port);
A11_C_API a11_status_t a11_http_sse_server_create_with_handler(
    a11_string_view_t bind_address, uint16_t port,
    a11_string_view_t cert_pem_file, a11_string_view_t key_pem_file,
    a11_on_stream_fn A11_NONNULL on_stream, void* A11_NULLABLE user_ctx,
    a11_destroy_ctx_fn A11_NULLABLE destroy_ctx,
    a11_http_sse_server_t* A11_NONNULL out_server,
    uint16_t* A11_NULLABLE out_bound_port);
A11_C_API a11_status_t
a11_http_sse_server_stop(a11_http_sse_server_t* A11_NONNULL server);
A11_C_API void a11_http_sse_server_destroy(
    a11_http_sse_server_t* A11_NULLABLE server);

A11_C_API a11_status_t a11_tcp_wire_server_create(
    const a11_service_t* A11_NONNULL service, a11_string_view_t bind_address,
    uint16_t port, bool compact_envelopes,
    a11_tcp_wire_server_t* A11_NONNULL out_server,
    uint16_t* A11_NULLABLE out_bound_port);
A11_C_API a11_status_t a11_tcp_wire_server_create_with_handler(
    a11_string_view_t bind_address, uint16_t port, bool compact_envelopes,
    a11_on_stream_fn A11_NONNULL on_stream, void* A11_NULLABLE user_ctx,
    a11_destroy_ctx_fn A11_NULLABLE destroy_ctx,
    a11_tcp_wire_server_t* A11_NONNULL out_server,
    uint16_t* A11_NULLABLE out_bound_port);
A11_C_API a11_status_t
a11_tcp_wire_server_stop(a11_tcp_wire_server_t* A11_NONNULL server);
A11_C_API void a11_tcp_wire_server_destroy(
    a11_tcp_wire_server_t* A11_NULLABLE server);

A11_C_API a11_status_t a11_udp_wire_server_create(
    const a11_service_t* A11_NONNULL service, a11_string_view_t bind_address,
    uint16_t port, bool reliable, bool compact_envelopes,
    a11_udp_wire_server_t* A11_NONNULL out_server,
    uint16_t* A11_NULLABLE out_bound_port);
A11_C_API a11_status_t a11_udp_wire_server_create_with_handler(
    a11_string_view_t bind_address, uint16_t port, bool reliable,
    bool compact_envelopes, a11_on_stream_fn A11_NONNULL on_stream,
    void* A11_NULLABLE user_ctx, a11_destroy_ctx_fn A11_NULLABLE destroy_ctx,
    a11_udp_wire_server_t* A11_NONNULL out_server,
    uint16_t* A11_NULLABLE out_bound_port);
A11_C_API a11_status_t
a11_udp_wire_server_stop(a11_udp_wire_server_t* A11_NONNULL server);
A11_C_API void a11_udp_wire_server_destroy(
    a11_udp_wire_server_t* A11_NULLABLE server);

/* --- a11::net::Http2Client (HTTP/1.1, HTTP/2, HTTP/3) -------------------- */

A11_C_API a11_status_t a11_http2_client_connect_url(
    a11_string_view_t url, int32_t protocol_preference,
    a11_string_view_t ca_pem_file, bool verify_peer,
    a11_future_http2_client_t* A11_NONNULL out_future);
A11_C_API bool a11_future_http2_client_valid(
    const a11_future_http2_client_t* A11_NULLABLE future);
A11_C_API bool a11_future_http2_client_is_ready(
    const a11_future_http2_client_t* A11_NULLABLE future);
A11_C_API a11_status_t a11_future_http2_client_await(
    a11_future_http2_client_t* A11_NONNULL future, a11_time_t deadline,
    a11_http2_client_t* A11_NONNULL out_client);
A11_C_API void a11_future_http2_client_on_ready(
    const a11_future_http2_client_t* A11_NONNULL future,
    a11_future_http2_client_cb A11_NONNULL cb, void* A11_NULLABLE user_ctx);
A11_C_API a11_status_t a11_future_http2_client_cancel(
    const a11_future_http2_client_t* A11_NONNULL future);
A11_C_API void a11_future_http2_client_destroy(
    a11_future_http2_client_t* A11_NULLABLE future);

A11_C_API a11_status_t a11_http2_client_protocol_copy(
    const a11_http2_client_t* A11_NONNULL client, char* A11_NULLABLE dst,
    size_t cap, size_t* A11_NULLABLE out_len);
A11_C_API a11_status_t a11_http2_client_request(
    a11_http2_client_t* A11_NONNULL client, a11_string_view_t method,
    a11_string_view_t path, const a11_kv_string_t* A11_NULLABLE headers,
    size_t header_count, a11_bytes_view_t body, int64_t timeout_nanos,
    a11_http_response_t* A11_NONNULL out_response);
A11_C_API void a11_http_response_destroy(
    a11_http_response_t* A11_NULLABLE response);
A11_C_API a11_status_t
a11_http2_client_close(a11_http2_client_t* A11_NONNULL client);
A11_C_API void a11_http2_client_destroy(
    a11_http2_client_t* A11_NULLABLE client);

/* --- WebRTC and Signalling ----------------------------------------------- */

A11_C_API a11_status_t
a11_signalling_service_init(a11_signalling_service_t* A11_NONNULL out_service);
A11_C_API void a11_signalling_service_destroy(
    a11_signalling_service_t* A11_NULLABLE service);

A11_C_API a11_status_t a11_websocket_signalling_server_create(
    const a11_signalling_service_t* A11_NONNULL service,
    a11_string_view_t bind_address, uint16_t port,
    a11_websocket_signalling_server_t* A11_NONNULL out_server,
    uint16_t* A11_NULLABLE out_bound_port);
A11_C_API a11_status_t a11_websocket_signalling_server_stop(
    a11_websocket_signalling_server_t* A11_NONNULL server);
A11_C_API void a11_websocket_signalling_server_destroy(
    a11_websocket_signalling_server_t* A11_NULLABLE server);

A11_C_API a11_status_t a11_webrtc_wire_server_create(
    a11_string_view_t identity,
    const a11_signalling_service_t* A11_NONNULL signalling,
    const a11_service_t* A11_NONNULL service,
    a11_webrtc_wire_server_t* A11_NONNULL out_server);
A11_C_API a11_status_t a11_webrtc_wire_server_create_with_handler(
    a11_string_view_t identity,
    const a11_signalling_service_t* A11_NONNULL signalling,
    a11_on_stream_fn A11_NONNULL on_stream, void* A11_NULLABLE user_ctx,
    a11_destroy_ctx_fn A11_NULLABLE destroy_ctx,
    a11_webrtc_wire_server_t* A11_NONNULL out_server);
A11_C_API a11_status_t
a11_webrtc_wire_server_stop(a11_webrtc_wire_server_t* A11_NONNULL server);
A11_C_API void a11_webrtc_wire_server_destroy(
    a11_webrtc_wire_server_t* A11_NULLABLE server);

A11_C_API a11_status_t a11_webrtc_wire_stream_create_client(
    a11_string_view_t identity, a11_string_view_t peer_identity,
    const a11_signalling_service_t* A11_NONNULL signalling,
    a11_wire_stream_t* A11_NONNULL out_stream);

/* --- Platform TLS Hook --------------------------------------------------- */

typedef int32_t (*a11_android_tls_verify_fn)(
    const uint8_t* A11_NULLABLE const* A11_NULLABLE der_certs,
    const size_t* A11_NULLABLE der_lens, size_t cert_count,
    const char* A11_NULLABLE hostname, size_t hostname_len,
    void* A11_NULLABLE user_ctx);

A11_C_API void a11_set_android_tls_verifier(
    a11_android_tls_verify_fn A11_NULLABLE fn, void* A11_NULLABLE user_ctx);

#ifdef __cplusplus
}  // extern "C"
#endif

#endif  // A11_C_API_NET_H_
