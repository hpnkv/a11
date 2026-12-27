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
 * @brief HTTP/1.1 connection over the shared HttpTransport.
 *
 * Http1Connection speaks HTTP/1.1 with chunked transfer-encoding on top of the
 * same TCP/TLS/libuv pump as Http2Connection, and implements the same
 * HttpConnection control interface so the public stream facades (and the SSE /
 * WebSocket transports built on them) work unchanged. It models a connection as
 * a single in-flight exchange (HTTP/1.1 has no multiplexing); the stream ids it
 * exposes are synthetic per-request sequence numbers.
 *
 * The server role parses requests and dispatches them to an Http2RequestHandler
 * exactly as the HTTP/2 server does; a streaming response is emitted with
 * chunked framing, a buffered one with Content-Length. The client role issues a
 * single request and exposes the response as an Http2ResponseStream. The
 * RFC 6455 WebSocket upgrade path is layered on in a later phase.
 */

#ifndef A11_NET_INTERNAL_HTTP1_CONNECTION_H_
#define A11_NET_INTERNAL_HTTP1_CONNECTION_H_

#include <cstdint>
#include <memory>
#include <optional>
#include <string>

#include <absl/base/nullability.h>
#include <absl/status/status.h>
#include <absl/status/statusor.h>

#include "a11/factory.h"
#include "a11/net/http2.h"
#include "a11/net/internal/http1_codec.h"
#include "a11/net/internal/http_connection.h"
#include "a11/net/internal/http_transport.h"

namespace a11::net {

/**
 * @brief An HTTP/1.1 connection driving the shared stream facades.
 *
 * Created by the HTTP server accept path (when the peer negotiates HTTP/1.1)
 * and by Http2Client::Connect (when the client resolves to HTTP/1.1).
 */
class Http1Connection final : public internal::HttpTransport,
                              public HttpConnection,
                              public a11::Factory<Http1Connection> {
  friend class a11::Factory<Http1Connection>;

 public:
  ~Http1Connection() override = default;

  /// Down-casts the shared HttpTransport identity to this concrete type.
  std::shared_ptr<Http1Connection> Self();

  // Client role: issue a single request, returning the response stream.
  absl::StatusOr<std::shared_ptr<Http2ResponseStream>> SubmitRequest(
      std::string method, std::string scheme, std::string authority,
      std::string path, HttpHeaders headers, std::string body) override;
  absl::StatusOr<std::shared_ptr<Http2DuplexStream>> SubmitDuplex(
      std::string protocol, std::string scheme, std::string authority,
      std::string path, HttpHeaders headers) override;
  absl::StatusOr<std::shared_ptr<Http2DuplexStream>> SubmitStreamingRequest(
      std::string method, std::string scheme, std::string authority,
      std::string path, HttpHeaders headers) override;

  // --- HttpConnection interface. ---
  absl::Status WriteRequest(HttpStreamId stream_id, std::string data) override;
  absl::Status FinishRequest(HttpStreamId stream_id) override;
  absl::Status SendHeaders(HttpStreamId stream_id, int status,
                           HttpHeaders headers) override;
  absl::Status Write(HttpStreamId stream_id, std::string data) override;
  absl::Status Finish(HttpStreamId stream_id) override;
  absl::Status FinishWithTrailers(HttpStreamId stream_id,
                                  HttpHeaders trailers) override;
  absl::Status SendResponse(HttpStreamId stream_id, int status,
                            HttpHeaders headers, std::string body) override;
  absl::Status SendResponseBuffer(HttpStreamId stream_id, int status,
                                  HttpHeaders headers,
                                  io::Buffer body) override;
  absl::Status AbortResponse(HttpStreamId stream_id,
                             absl::Status status) override;
  absl::StatusOr<std::shared_ptr<Http2ResponseWriter>> SubmitPushPromise(
      HttpStreamId stream_id, std::string method, std::string path,
      HttpHeaders headers) override;
  absl::StatusOr<bool> ResponseHeadersSent(HttpStreamId stream_id) override;
  absl::StatusOr<bool> ResponseFinished(HttpStreamId stream_id) override;

  std::string_view protocol() const override { return "http/1.1"; }

  bool multiplexed() const override { return false; }

  [[nodiscard]] bool secure() const override { return ssl_context_ != nullptr; }

 protected:
  // --- HttpTransport seams. ---
  absl::Status OnInboundPlaintext(const char* absl_nonnull data,
                                  size_t size) override;
  absl::Status SendProtocolPreamble() override;
  void OnClose(const absl::Status& status) override;
  std::vector<unsigned char> ClientAlpnWire() const override;
  absl::Status OnAlpnNegotiated(std::string_view protocol) override;

 private:
  enum class ParseState {
    kHead,
    kBody,
    kStreamingBody,
    kAwaitingResponse,
    kRaw,
    kDone
  };

  Http1Connection(
      InitTag<Role::kClient>, std::shared_ptr<uvw::tcp_handle> tcp,
      Http2Options options, internal::SslContext tls_context = {},
      std::string tls_server_name = {},
      std::function<void(HttpTransport* absl_nonnull)> on_closed = {});

  Http1Connection(
      InitTag<Role::kServer>, std::shared_ptr<uvw::tcp_handle> tcp,
      Http2RequestHandler handler, Http2Options options,
      internal::SslContext tls_context = {},
      std::function<void(HttpTransport* absl_nonnull)> on_closed = {},
      std::string prebuffered = {});

  absl::Status Initialize(InitTag<Role::kClient>);
  absl::Status Initialize(InitTag<Role::kServer>);

  // Server parsing.
  absl::Status ServerParse();
  absl::Status DispatchRequest();
  // Client parsing.
  absl::Status ClientParse();

  // Response emission (server, on the loop thread).
  absl::Status SendHeadersOnLoop(HttpStreamId stream_id, int status,
                                 HttpHeaders headers);
  absl::Status WriteOnLoop(HttpStreamId stream_id, std::string data);
  absl::Status FinishOnLoop(HttpStreamId stream_id, HttpHeaders trailers = {});
  absl::Status SendResponseHeadOnLoop(int status, const HttpHeaders& headers,
                                      size_t body_size);
  absl::Status SendResponseOnLoop(HttpStreamId stream_id, int status,
                                  const HttpHeaders& headers,
                                  std::string_view body);
  absl::Status SendResponseBufferOnLoop(HttpStreamId stream_id, int status,
                                        const HttpHeaders& headers,
                                        const io::Buffer& body);
  absl::Status AbortResponseOnLoop(HttpStreamId stream_id, absl::Status status);
  void FinishResponseAndAdvance();

  const Http2RequestHandler handler_;
  std::string prebuffered_;

  // Accumulated inbound bytes not yet consumed by the parser.
  std::string inbuf_;
  // Reused outbound staging buffer for serialized response heads + small
  // bodies, avoiding per-response heap allocations on keep-alive connections.
  std::string outbuf_;
  bool in_server_parse_ = false;
  ParseState state_ = ParseState::kHead;

  // The current exchange's synthetic id and per-exchange state.
  HttpStreamId next_stream_id_ = 1;
  HttpStreamId stream_id_ = 0;

  // Server request being assembled.
  internal::Http1RequestHead request_head_;
  internal::BodyPlan request_body_plan_;
  std::string request_body_;
  internal::ChunkedDecoder request_chunk_decoder_;
  size_t request_body_remaining_ = 0;
  bool keep_alive_ = true;

  // Server response state.
  std::shared_ptr<Http2ResponseWriter::State> writer_state_;
  bool response_headers_sent_ = false;
  bool response_finished_ = false;
  bool response_chunked_ = false;

  // RFC 6455 WebSocket upgrade state. Once upgraded, the connection switches to
  // raw passthrough (kRaw): inbound bytes are pushed to the duplex body stream
  // and outbound Write bytes go straight to the socket, framed by the caller.
  bool ws_upgrade_ = false;    ///< This exchange is a WebSocket upgrade.
  std::string ws_key_;         ///< Client Sec-WebSocket-Key (server side).
  bool client_ws_ = false;     ///< Client-initiated WebSocket upgrade.
  std::string client_ws_key_;  ///< Key we sent (client side, for accept).
  std::shared_ptr<Http2RequestBodyStream::State> request_body_state_;

  /// Http2Options::stream_request_body accepted this exchange, so its body is
  /// decoded into request_body_state_ as it arrives and the handler already has
  /// it. Such an exchange owns the connection for its lifetime: the response
  /// may
  /// legitimately be written while body bytes are still coming, which leaves no
  /// point at which a following pipelined request could be told apart from the
  /// remainder of this one. FinishResponseAndAdvance closes instead of reusing.
  bool streaming_request_body_ = false;

  // Client response state.
  std::string client_method_;
  std::shared_ptr<Http2ResponseStream::State> response_state_;
  bool client_head_parsed_ = false;
  internal::BodyPlan response_body_plan_;
  internal::ChunkedDecoder response_chunk_decoder_;
  size_t response_body_remaining_ = 0;
  bool client_request_sent_ = false;
  /// This request's body is being streamed as a chunked body, so WriteRequest
  /// frames each write and FinishRequest sends the terminating chunk.
  bool client_request_chunked_ = false;
  bool client_request_finished_ = false;

  /// Builds and wires the client response state (cancellation, backpressure)
  /// for a request that is about to be sent. On the loop thread.
  void PrepareClientResponseState();
};

}  // namespace a11::net

#endif  // A11_NET_INTERNAL_HTTP1_CONNECTION_H_
