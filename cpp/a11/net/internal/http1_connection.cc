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

#include "a11/net/internal/http1_connection.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <absl/base/nullability.h>
#include <absl/cleanup/cleanup.h>
#include <absl/functional/function_ref.h>
#include <absl/status/status.h>
#include <absl/status/status_macros.h>
#include <absl/strings/ascii.h>
#include <absl/strings/match.h>
#include <absl/strings/str_cat.h>

#include "a11/concurrency/executor.h"
#include "a11/io/bytes.h"
#include "a11/net/internal/exception_guarded_callbacks.h"
#include "a11/net/internal/http1_codec.h"
#include "a11/net/internal/http_alternatives.h"
#include "a11/net/internal/http_streams.h"
#include "a11/status.h"

namespace a11::net {
namespace {

using internal::BodyFraming;
using internal::ChunkedDecoder;
using internal::Http1RequestHead;
using internal::Http1ResponseHead;
using internal::HttpTransport;
using internal::RunOnUv;
using internal::RunStatusOnUv;

// Whether an HTTP/1.1 message signals connection close (Connection: close, or
// HTTP/1.0 without keep-alive).
bool WantsClose(std::string_view version, const HttpHeaders& headers) {
  const std::optional<std::string> connection =
      GetHttpHeader(headers, "connection");
  if (connection.has_value()) {
    std::string lowered = *connection;
    absl::AsciiStrToLower(&lowered);
    if (absl::StrContains(lowered, "close")) {
      return true;
    }
    if (absl::StrContains(lowered, "keep-alive")) {
      return false;
    }
  }
  return version == "HTTP/1.0";
}

// Small payloads coalesce with their HTTP/1.1 framing into one write call so
// TCP_NODELAY does not split them across segments; larger ones write directly
// to avoid allocating and copying the entire body.
constexpr size_t kInlineCoalesceThreshold = 16384;

bool ContainsCrLfOrNull(std::string_view sv) {
  for (char c : sv) {
    if (c == '\r' || c == '\n' || c == '\0') {
      return true;
    }
  }
  return false;
}

void AppendUintDecimal(std::string* absl_nonnull out, size_t value) {
  char buf[24];
  const auto [end, ec] = std::to_chars(buf, buf + sizeof(buf), value);
  if (ec == std::errc{}) {
    out->append(buf, static_cast<size_t>(end - buf));
  }
}

using WriteDataFn =
    absl::FunctionRef<absl::Status(const std::uint8_t* absl_nonnull, size_t)>;

absl::Status WriteHeadAndBody(std::string head, std::string_view body,
                              WriteDataFn write) {
  if (body.empty()) {
    return write(reinterpret_cast<const std::uint8_t*>(head.data()),
                 head.size());
  }
  if (body.size() <= kInlineCoalesceThreshold) {
    head.append(body);
    return write(reinterpret_cast<const std::uint8_t*>(head.data()),
                 head.size());
  }
  ABSL_RETURN_IF_ERROR(
      write(reinterpret_cast<const std::uint8_t*>(head.data()), head.size()));
  return write(reinterpret_cast<const std::uint8_t*>(body.data()), body.size());
}

absl::Status WriteChunkedData(std::string_view data, WriteDataFn write) {
  if (data.empty()) {
    return absl::OkStatus();
  }
  char prefix[24];
  const auto [end, ec] =
      std::to_chars(prefix, prefix + sizeof(prefix) - 2, data.size(), 16);
  if (ec != std::errc{}) {
    return absl::InternalError("Formatting HTTP/1.1 chunk size failed");
  }
  end[0] = '\r';
  end[1] = '\n';
  const size_t prefix_size = static_cast<size_t>((end + 2) - prefix);
  if (data.size() <= kInlineCoalesceThreshold) {
    std::array<char, 24 + kInlineCoalesceThreshold + 2> combined;
    std::memcpy(combined.data(), prefix, prefix_size);
    std::memcpy(combined.data() + prefix_size, data.data(), data.size());
    combined[prefix_size + data.size()] = '\r';
    combined[prefix_size + data.size() + 1] = '\n';
    return write(reinterpret_cast<const std::uint8_t*>(combined.data()),
                 prefix_size + data.size() + 2);
  }
  ABSL_RETURN_IF_ERROR(
      write(reinterpret_cast<const std::uint8_t*>(prefix), prefix_size));
  ABSL_RETURN_IF_ERROR(
      write(reinterpret_cast<const std::uint8_t*>(data.data()), data.size()));
  static constexpr std::uint8_t kCrlfBytes[2] = {'\r', '\n'};
  return write(kCrlfBytes, sizeof(kCrlfBytes));
}

}  // namespace

Http1Connection::Http1Connection(
    InitTag<Role::kClient> tag, std::shared_ptr<uvw::tcp_handle> tcp,
    Http2Options options, internal::SslContext tls_context,
    std::string tls_server_name,
    std::function<void(HttpTransport* absl_nonnull)> on_closed)
    : HttpTransport(tag, std::move(tcp), std::move(options),
                    std::move(tls_context), std::move(tls_server_name),
                    std::move(on_closed)) {}

Http1Connection::Http1Connection(
    InitTag<Role::kServer> tag, std::shared_ptr<uvw::tcp_handle> tcp,
    Http2RequestHandler handler, Http2Options options,
    internal::SslContext tls_context,
    std::function<void(HttpTransport* absl_nonnull)> on_closed,
    std::string prebuffered)
    : HttpTransport(tag, std::move(tcp), std::move(options),
                    std::move(tls_context), std::move(on_closed)),
      // The handler is the server owner's; guarded on the way in for the same
      // reason as in Http2Connection. See
      // net/internal/exception_guarded_callbacks.h.
      handler_(internal::GuardRequestHandler(std::move(handler))),
      prebuffered_(std::move(prebuffered)) {}

std::shared_ptr<Http1Connection> Http1Connection::Self() {
  return std::static_pointer_cast<Http1Connection>(shared_from_this());
}

absl::Status Http1Connection::Initialize(InitTag<Role::kClient> tag) {
  return InitializeTransport(tag);
}

absl::Status Http1Connection::Initialize(InitTag<Role::kServer> tag) {
  return InitializeTransport(tag, std::move(prebuffered_));
}

std::vector<unsigned char> Http1Connection::ClientAlpnWire() const {
  return {std::begin(internal::kHttp1Alpn), std::end(internal::kHttp1Alpn)};
}

absl::Status Http1Connection::OnAlpnNegotiated(std::string_view protocol) {
  // Cleartext connections do not negotiate ALPN; over TLS require http/1.1.
  if (!protocol.empty() && protocol != "http/1.1") {
    return absl::FailedPreconditionError(
        "TLS peer did not negotiate the http/1.1 ALPN protocol");
  }
  return absl::OkStatus();
}

absl::Status Http1Connection::SendProtocolPreamble() {
  return absl::OkStatus();  // HTTP/1.1 sends no connection preface.
}

absl::Status Http1Connection::OnInboundPlaintext(const char* absl_nonnull data,
                                                 size_t size) {
  inbuf_.append(data, size);
  return server() ? ServerParse() : ClientParse();
}

// --- Server request parsing and dispatch. ---

absl::Status Http1Connection::ServerParse() {
  if (in_server_parse_) {
    return absl::OkStatus();
  }
  in_server_parse_ = true;
  size_t offset = 0;
  const auto compact = absl::MakeCleanup([this, &offset] {
    in_server_parse_ = false;
    if (offset >= inbuf_.size()) {
      inbuf_.clear();
    } else if (offset > 0) {
      inbuf_.erase(0, offset);
    }
    io::DetachExcessCapacity(inbuf_);
  });
  const auto remaining = [&]() -> std::string_view {
    return std::string_view(inbuf_).substr(offset);
  };

  while (true) {
    if (state_ == ParseState::kHead) {
      const std::string_view view = remaining();
      const std::optional<size_t> head_end = internal::FindHeaderBlockEnd(view);
      if (head_end.has_value() &&
          *head_end > options().max_buffered_request_bytes) {
        return absl::ResourceExhaustedError("HTTP/1.1 request head too large");
      }
      if (!head_end.has_value()) {
        if (view.size() > options().max_buffered_request_bytes) {
          return absl::ResourceExhaustedError(
              "HTTP/1.1 request head too large");
        }
        return absl::OkStatus();  // Await the rest of the head.
      }
      absl::StatusOr<Http1RequestHead> head =
          internal::ParseRequestHead(view.substr(0, *head_end));
      offset += *head_end;
      if (!head.ok()) {
        return head.status();  // Malformed request: fail the connection.
      }
      request_head_ = std::move(*head);
      keep_alive_ = !WantsClose(request_head_.version, request_head_.headers);
      stream_id_ = next_stream_id_++;
      writer_state_ = std::make_shared<Http2ResponseWriter::State>(
          std::weak_ptr<HttpConnection>(Self()), stream_id_);
      response_headers_sent_ = false;
      response_finished_ = false;
      response_chunked_ = false;
      request_body_.clear();
      request_chunk_decoder_ = ChunkedDecoder();
      streaming_request_body_ = false;
      request_body_state_ = nullptr;

      // An RFC 6455 WebSocket upgrade: dispatch immediately with a request body
      // stream carrying the post-101 frame bytes, and remember the client key.
      const std::optional<std::string> upgrade =
          GetHttpHeader(request_head_.headers, "upgrade");
      const std::optional<std::string> ws_key =
          GetHttpHeader(request_head_.headers, "sec-websocket-key");
      ws_upgrade_ = upgrade.has_value() &&
                    absl::EqualsIgnoreCase(*upgrade, "websocket") &&
                    ws_key.has_value();
      if (ws_upgrade_) {
        ws_key_ = *ws_key;
        request_body_state_ = std::make_shared<Http2RequestBodyStream::State>(
            options().max_buffered_request_bytes);
        return DispatchRequest();
      }

      ABSL_ASSIGN_OR_RETURN(request_body_plan_,
                            internal::PlanRequestBody(request_head_.headers));
      if (request_body_plan_.framing == BodyFraming::kNone) {
        ABSL_RETURN_IF_ERROR(DispatchRequest());
        if (state_ == ParseState::kHead && !closed()) {
          continue;
        }
        return absl::OkStatus();
      }
      request_body_remaining_ = request_body_plan_.content_length;
      state_ = ParseState::kBody;

      // A body the owner asked to receive incrementally: dispatch now and
      // decode into the request body stream as bytes arrive, rather than
      // buffering the whole thing and dispatching at its end.
      if (options().stream_request_body != nullptr &&
          options().stream_request_body(request_head_.method,
                                        request_head_.target,
                                        request_head_.headers)) {
        streaming_request_body_ = true;
        request_body_state_ = std::make_shared<Http2RequestBodyStream::State>(
            options().max_buffered_request_bytes);
        ABSL_RETURN_IF_ERROR(DispatchRequest());
        state_ = ParseState::kStreamingBody;
        continue;
      }
    }

    if (state_ == ParseState::kStreamingBody) {
      const std::string_view view = remaining();
      if (view.empty()) {
        return absl::OkStatus();  // Await more body bytes.
      }
      std::string decoded;
      bool complete = false;
      if (request_body_plan_.framing == BodyFraming::kContentLength) {
        const size_t take = std::min(request_body_remaining_, view.size());
        if (offset == 0 && take == inbuf_.size()) {
          decoded = std::move(inbuf_);
          inbuf_.clear();
          io::DetachExcessCapacity(decoded);
        } else {
          decoded.assign(view.data(), take);
          offset += take;
        }
        request_body_remaining_ -= take;
        complete = request_body_remaining_ == 0;
      } else {  // Chunked.
        ABSL_RETURN_IF_ERROR(
            request_chunk_decoder_.Feed(view, &decoded, &complete));
        offset = inbuf_.size();
      }
      if (!decoded.empty() && request_body_state_ != nullptr) {
        // Push bounds itself by max_buffered_request_bytes, so a handler that
        // stops reading fails the connection rather than growing without limit.
        ABSL_RETURN_IF_ERROR(request_body_state_->Push(std::move(decoded)));
      }
      if (complete) {
        if (request_body_state_ != nullptr) {
          request_body_state_->Finish(absl::OkStatus());
        }
        state_ = ParseState::kAwaitingResponse;
      }
      return absl::OkStatus();
    }

    if (state_ == ParseState::kRaw) {
      // WebSocket frame bytes flow straight to the duplex body stream.
      const std::string_view view = remaining();
      if (request_body_state_ != nullptr && !view.empty()) {
        if (offset == 0) {
          std::string frame = std::move(inbuf_);
          inbuf_.clear();
          io::DetachExcessCapacity(frame);
          ABSL_RETURN_IF_ERROR(request_body_state_->Push(std::move(frame)));
        } else {
          std::string frame(view);
          offset = inbuf_.size();
          ABSL_RETURN_IF_ERROR(request_body_state_->Push(std::move(frame)));
        }
      } else {
        offset = inbuf_.size();
      }
      return absl::OkStatus();
    }

    if (state_ == ParseState::kBody) {
      const std::string_view view = remaining();
      if (request_body_plan_.framing == BodyFraming::kContentLength) {
        const size_t take = std::min(request_body_remaining_, view.size());
        if (request_body_.size() > options().max_request_body_size ||
            take > options().max_request_body_size - request_body_.size()) {
          return absl::OutOfRangeError("HTTP/1.1 request body too large");
        }
        request_body_.append(view.data(), take);
        offset += take;
        request_body_remaining_ -= take;
        if (request_body_remaining_ > 0) {
          return absl::OkStatus();  // Await more body bytes.
        }
      } else {  // Chunked.
        bool complete = false;
        ABSL_RETURN_IF_ERROR(request_chunk_decoder_.Feed(
            view, &request_body_, &complete, options().max_request_body_size));
        offset = inbuf_.size();
        if (!complete) {
          return absl::OkStatus();  // Await more chunks.
        }
      }
      ABSL_RETURN_IF_ERROR(DispatchRequest());
      if (state_ == ParseState::kHead && !closed()) {
        continue;
      }
      return absl::OkStatus();
    }

    // kAwaitingResponse / kRaw / kDone: nothing more to parse right now.
    return absl::OkStatus();
  }
}

absl::Status Http1Connection::DispatchRequest() {
  state_ = ParseState::kAwaitingResponse;

  HttpRequest request;
  request.scheme = secure() ? "https" : "http";
  request.authority = GetHttpHeader(request_head_.headers, "host").value_or("");
  request.path = std::move(request_head_.target);
  request.headers = std::move(request_head_.headers);
  if (ws_upgrade_) {
    // Present the upgrade as an extended CONNECT so the WebSocket server route
    // (which matches CONNECT + protocol "websocket") fires unchanged.
    request.method = "CONNECT";
    request.protocol = "websocket";
    request.body_stream = request_body_state_;
  } else {
    request.method = std::move(request_head_.method);
    if (streaming_request_body_) {
      request.body_stream = request_body_state_;
    } else {
      request.body = std::move(request_body_);
      request_body_.clear();
    }
  }

  std::shared_ptr<Http2ResponseWriter> writer = writer_state_;
  if (options().inline_request_dispatch && !ws_upgrade_ &&
      !streaming_request_body_) {
    const HttpStreamId dispatched_stream = stream_id_;
    a11::Task task = handler_(std::move(request), writer);
    if (const auto* ready = task.TryGetReady(); ready != nullptr) {
      if (!ready->ok()) {
        if (stream_id_ == dispatched_stream && !writer->headers_sent()) {
          (void)AbortResponseOnLoop(dispatched_stream, ready->status());
        }
      } else if (stream_id_ == dispatched_stream && !writer->headers_sent() &&
                 !writer->response_deferred()) {
        (void)SendResponseOnLoop(dispatched_stream, 204, {},
                                 std::string_view{});
      }
      return absl::OkStatus();
    }
    task.OnReady([writer = std::move(writer)](
                     const absl::StatusOr<a11::Unit>& result) {
      if (!result.ok()) {
        (void)writer->Abort(result.status());
      } else if (!writer->headers_sent() && !writer->response_deferred()) {
        (void)writer->SendResponse(204);
      }
    });
    return absl::OkStatus();
  }

  Http2RequestHandler handler = handler_;
  a11::Schedule([handler = std::move(handler), request = std::move(request),
                 writer = std::move(writer)]() mutable {
    // The handler was guarded when the connection adopted it; see the
    // Http2Connection constructor and
    // net/internal/exception_guarded_callbacks.h.
    const absl::Status status =
        handler(std::move(request), writer).Await().status();
    if (!status.ok()) {
      (void)writer->Abort(status);
    } else if (!writer->headers_sent() && !writer->response_deferred()) {
      (void)writer->SendResponse(204);
    }
  });
  return absl::OkStatus();
}

// --- Client response parsing. ---

absl::StatusOr<std::shared_ptr<Http2ResponseStream>>
Http1Connection::SubmitRequest(std::string method, std::string /*scheme*/,
                               std::string authority, std::string path,
                               HttpHeaders headers, std::string body) {
  std::shared_ptr<Http1Connection> self = Self();
  return RunOnUvForConnection<std::shared_ptr<Http2ResponseStream>>(
      [self = std::move(self), method = std::move(method),
       authority = std::move(authority), path = std::move(path),
       headers = std::move(headers), body = std::move(body)]() mutable
          -> absl::StatusOr<std::shared_ptr<Http2ResponseStream>> {
        if (self->closed() || !self->connected()) {
          return absl::UnavailableError("HTTP/1.1 connection is not connected");
        }
        if (self->client_request_sent_) {
          return absl::FailedPreconditionError(
              "HTTP/1.1 connections carry a single request; open another "
              "connection for concurrent requests");
        }
        absl::AsciiStrToUpper(&method);
        NormalizeHttpHeaders(&headers);
        ABSL_RETURN_IF_ERROR(ValidateHttpHeaders(headers));

        HttpHeaders wire = std::move(headers);
        if (GetHttpHeader(wire, "host") == std::nullopt && !authority.empty()) {
          SetHttpHeader(&wire, "host", authority);
        }
        if (!body.empty()) {
          SetHttpHeader(&wire, "content-length", std::to_string(body.size()));
        }
        std::string head = internal::SerializeRequest(method, path, wire);
        ABSL_RETURN_IF_ERROR(WriteHeadAndBody(
            std::move(head), body,
            [&self](const std::uint8_t* absl_nonnull bytes, size_t size) {
              return self->WriteApplicationData(bytes, size);
            }));

        self->client_request_sent_ = true;
        self->client_request_finished_ = true;
        self->client_method_ = method;
        self->PrepareClientResponseState();
        return std::static_pointer_cast<Http2ResponseStream>(
            self->response_state_);
      });
}

void Http1Connection::PrepareClientResponseState() {
  response_state_ = std::make_shared<Http2ResponseStream::State>(
      options().max_buffered_response_bytes);
  std::weak_ptr<Http1Connection> weak = Self();
  thread::MutexLock lock(&response_state_->mu);
  response_state_->cancel = [weak](absl::Status status) -> absl::Status {
    if (std::shared_ptr<Http1Connection> connection = weak.lock()) {
      return connection->Close(std::move(status));
    }
    return absl::OkStatus();
  };
  // Backpressure: a full response buffer stops the socket read rather than
  // failing the transfer.
  response_state_->set_read_paused = [weak](bool paused) {
    if (std::shared_ptr<Http1Connection> connection = weak.lock()) {
      connection->SetReadPaused(paused);
    }
  };
}

absl::StatusOr<std::shared_ptr<Http2DuplexStream>>
Http1Connection::SubmitStreamingRequest(std::string method,
                                        std::string /*scheme*/,
                                        std::string authority, std::string path,
                                        HttpHeaders headers) {
  std::shared_ptr<Http1Connection> self = Self();
  return RunOnUvForConnection<std::shared_ptr<Http2DuplexStream>>(
      [self = std::move(self), method = std::move(method),
       authority = std::move(authority), path = std::move(path),
       headers = std::move(headers)]() mutable
          -> absl::StatusOr<std::shared_ptr<Http2DuplexStream>> {
        if (self->closed() || !self->connected()) {
          return absl::UnavailableError("HTTP/1.1 connection is not connected");
        }
        if (self->client_request_sent_) {
          return absl::FailedPreconditionError(
              "HTTP/1.1 connections carry a single request; open another "
              "connection for concurrent requests");
        }
        absl::AsciiStrToUpper(&method);
        NormalizeHttpHeaders(&headers);
        ABSL_RETURN_IF_ERROR(ValidateHttpHeaders(headers));
        if (GetHttpHeader(headers, "content-length").has_value()) {
          return absl::InvalidArgumentError(
              "A streamed HTTP/1.1 request body is chunked and must not carry "
              "content-length");
        }

        HttpHeaders wire = std::move(headers);
        if (GetHttpHeader(wire, "host") == std::nullopt && !authority.empty()) {
          SetHttpHeader(&wire, "host", authority);
        }
        // Chunked is how HTTP/1.1 sends a body of unknown length: the head goes
        // out now and each Write() becomes a chunk.
        SetHttpHeader(&wire, "transfer-encoding", "chunked");
        const std::string request =
            internal::SerializeRequest(method, path, wire);
        ABSL_RETURN_IF_ERROR(self->WriteApplicationData(
            reinterpret_cast<const std::uint8_t*>(request.data()),
            request.size()));

        self->client_request_sent_ = true;
        self->client_request_chunked_ = true;
        self->client_method_ = method;
        self->PrepareClientResponseState();

        struct MakeDuplexEnabler final : Http2DuplexStream {
          MakeDuplexEnabler(std::weak_ptr<HttpConnection> connection,
                            std::shared_ptr<Http2ResponseStream> response)
              : Http2DuplexStream(std::move(connection), std::move(response)) {}
        };
        return std::static_pointer_cast<Http2DuplexStream>(
            std::make_shared<MakeDuplexEnabler>(
                std::weak_ptr<HttpConnection>(self), self->response_state_));
      });
}

absl::StatusOr<std::shared_ptr<Http2DuplexStream>>
Http1Connection::SubmitDuplex(std::string protocol, std::string /*scheme*/,
                              std::string authority, std::string path,
                              HttpHeaders headers) {
  if (protocol != "websocket") {
    return absl::InvalidArgumentError(
        "HTTP/1.1 only supports the WebSocket upgrade protocol");
  }
  std::shared_ptr<Http1Connection> self = Self();
  return RunOnUvForConnection<std::shared_ptr<Http2DuplexStream>>(
      [self = std::move(self), authority = std::move(authority),
       path = std::move(path), headers = std::move(headers)]() mutable
          -> absl::StatusOr<std::shared_ptr<Http2DuplexStream>> {
        if (self->closed() || !self->connected()) {
          return absl::UnavailableError("HTTP/1.1 connection is not connected");
        }
        if (self->client_request_sent_) {
          return absl::FailedPreconditionError(
              "HTTP/1.1 connections carry a single request");
        }
        NormalizeHttpHeaders(&headers);
        ABSL_RETURN_IF_ERROR(ValidateHttpHeaders(headers));
        self->client_ws_key_ = internal::GenerateWebSocketKey();
        HttpHeaders wire = std::move(headers);
        if (GetHttpHeader(wire, "host") == std::nullopt && !authority.empty()) {
          SetHttpHeader(&wire, "host", authority);
        }
        SetHttpHeader(&wire, "upgrade", "websocket");
        SetHttpHeader(&wire, "connection", "Upgrade");
        SetHttpHeader(&wire, "sec-websocket-key", self->client_ws_key_);
        SetHttpHeader(&wire, "sec-websocket-version", "13");
        const std::string request =
            internal::SerializeRequest("GET", path, wire);
        ABSL_RETURN_IF_ERROR(self->WriteApplicationData(
            reinterpret_cast<const std::uint8_t*>(request.data()),
            request.size()));

        self->client_request_sent_ = true;
        self->client_ws_ = true;
        self->client_method_ = "GET";
        self->response_state_ = std::make_shared<Http2ResponseStream::State>(
            self->options().max_buffered_response_bytes);
        {
          std::weak_ptr<Http1Connection> weak = self;
          thread::MutexLock lock(&self->response_state_->mu);
          self->response_state_->cancel =
              [weak](absl::Status status) -> absl::Status {
            if (std::shared_ptr<Http1Connection> connection = weak.lock()) {
              return connection->Close(std::move(status));
            }
            return absl::OkStatus();
          };
          // Backpressure: a full response buffer stops the socket read rather
          // than failing the transfer.
          self->response_state_->set_read_paused = [weak](bool paused) {
            if (std::shared_ptr<Http1Connection> connection = weak.lock()) {
              connection->SetReadPaused(paused);
            }
          };
        }

        struct MakeDuplexEnabler final : Http2DuplexStream {
          MakeDuplexEnabler(std::weak_ptr<HttpConnection> connection,
                            std::shared_ptr<Http2ResponseStream> response)
              : Http2DuplexStream(std::move(connection), std::move(response)) {}
        };
        return std::static_pointer_cast<Http2DuplexStream>(
            std::make_shared<MakeDuplexEnabler>(
                std::weak_ptr<HttpConnection>(self), self->response_state_));
      });
}

absl::Status Http1Connection::ClientParse() {
  if (response_state_ == nullptr) {
    return absl::OkStatus();  // No request in flight yet.
  }

  size_t offset = 0;
  const auto compact = absl::MakeCleanup([this, &offset] {
    if (offset >= inbuf_.size()) {
      inbuf_.clear();
    } else if (offset > 0) {
      inbuf_.erase(0, offset);
    }
    io::DetachExcessCapacity(inbuf_);
  });
  const auto remaining = [&]() -> std::string_view {
    return std::string_view(inbuf_).substr(offset);
  };

  // Client WebSocket: parse the 101 handshake, then flow raw frames through.
  if (client_ws_) {
    if (!client_head_parsed_) {
      const std::string_view view = remaining();
      const std::optional<size_t> head_end = internal::FindHeaderBlockEnd(view);
      if (!head_end.has_value()) {
        return absl::OkStatus();
      }
      absl::StatusOr<Http1ResponseHead> head =
          internal::ParseResponseHead(view.substr(0, *head_end));
      offset += *head_end;
      if (!head.ok()) {
        response_state_->Finish(head.status());
        return head.status();
      }
      if (head->status != 101) {
        const absl::Status status = absl::UnavailableError(
            absl::StrCat("HTTP/1.1 WebSocket upgrade returned ", head->status));
        response_state_->Finish(status);
        return status;
      }
      const std::optional<std::string> accept =
          GetHttpHeader(head->headers, "sec-websocket-accept");
      if (!accept.has_value() ||
          *accept != internal::ComputeWebSocketAccept(client_ws_key_)) {
        const absl::Status status = absl::UnauthenticatedError(
            "HTTP/1.1 WebSocket Sec-WebSocket-Accept mismatch");
        response_state_->Finish(status);
        return status;
      }
      client_head_parsed_ = true;
      state_ = ParseState::kRaw;
      // The channel checks for a 2xx status; present the successful upgrade as
      // 200 so the shared WebSocket channel proceeds unchanged.
      response_state_->SetHeaders(HttpResponseHead{.status = 200});
    }
    const std::string_view tail = remaining();
    if (!tail.empty()) {
      if (offset == 0) {
        std::string frame = std::move(inbuf_);
        inbuf_.clear();
        io::DetachExcessCapacity(frame);
        ABSL_RETURN_IF_ERROR(response_state_->Push(std::move(frame)));
      } else {
        std::string frame(tail);
        offset = inbuf_.size();
        ABSL_RETURN_IF_ERROR(response_state_->Push(std::move(frame)));
      }
    }
    return absl::OkStatus();
  }

  while (!client_head_parsed_) {
    const std::string_view view = remaining();
    const std::optional<size_t> head_end = internal::FindHeaderBlockEnd(view);
    if (head_end.has_value() &&
        *head_end > options().max_buffered_response_bytes) {
      return absl::ResourceExhaustedError("HTTP/1.1 response head too large");
    }
    if (!head_end.has_value()) {
      if (view.size() > options().max_buffered_response_bytes) {
        return absl::ResourceExhaustedError("HTTP/1.1 response head too large");
      }
      return absl::OkStatus();
    }
    absl::StatusOr<Http1ResponseHead> head =
        internal::ParseResponseHead(view.substr(0, *head_end));
    offset += *head_end;
    if (!head.ok()) {
      response_state_->Finish(head.status());
      return head.status();
    }
    // Informational 1xx responses precede the real response; skip them.
    if (head->status >= 100 && head->status < 200) {
      continue;
    }
    client_head_parsed_ = true;
    HttpResponseHead response_head;
    response_head.status = head->status;
    response_head.headers = head->headers;
    response_state_->SetHeaders(std::move(response_head));
    ABSL_ASSIGN_OR_RETURN(response_body_plan_,
                          internal::PlanResponseBody(
                              client_method_, head->status, head->headers));
    response_body_remaining_ = response_body_plan_.content_length;
    response_chunk_decoder_ = ChunkedDecoder();
    if (response_body_plan_.framing == BodyFraming::kNone) {
      response_state_->Finish(absl::OkStatus());
      state_ = ParseState::kDone;
      return absl::OkStatus();
    }
  }

  const std::string_view view = remaining();
  if (view.empty()) {
    return absl::OkStatus();
  }
  switch (response_body_plan_.framing) {
    case BodyFraming::kContentLength: {
      const size_t take = std::min(response_body_remaining_, view.size());
      if (offset == 0 && take == inbuf_.size()) {
        std::string chunk = std::move(inbuf_);
        inbuf_.clear();
        io::DetachExcessCapacity(chunk);
        ABSL_RETURN_IF_ERROR(response_state_->Push(std::move(chunk)));
      } else {
        ABSL_RETURN_IF_ERROR(
            response_state_->Push(std::string(view.substr(0, take))));
        offset += take;
      }
      response_body_remaining_ -= take;
      if (response_body_remaining_ == 0) {
        response_state_->Finish(absl::OkStatus());
        state_ = ParseState::kDone;
      }
      break;
    }
    case BodyFraming::kChunked: {
      std::string decoded;
      bool complete = false;
      ABSL_RETURN_IF_ERROR(
          response_chunk_decoder_.Feed(view, &decoded, &complete));
      offset = inbuf_.size();
      if (!decoded.empty()) {
        ABSL_RETURN_IF_ERROR(response_state_->Push(std::move(decoded)));
      }
      if (complete) {
        // Chunked is the only HTTP/1.1 framing that can carry a trailer
        // section, and it has to be set before Finish() publishes it.
        response_state_->SetTrailers(response_chunk_decoder_.trailers());
        response_state_->Finish(absl::OkStatus());
        state_ = ParseState::kDone;
      }
      break;
    }
    case BodyFraming::kUntilClose: {
      if (offset == 0) {
        std::string chunk = std::move(inbuf_);
        inbuf_.clear();
        io::DetachExcessCapacity(chunk);
        ABSL_RETURN_IF_ERROR(response_state_->Push(std::move(chunk)));
      } else {
        std::string chunk(view);
        offset = inbuf_.size();
        ABSL_RETURN_IF_ERROR(response_state_->Push(std::move(chunk)));
      }
      break;  // Completes when the connection closes (see OnClose).
    }
    case BodyFraming::kNone:
      break;
  }
  return absl::OkStatus();
}

// --- Response emission (server). ---

absl::Status Http1Connection::SendHeaders(HttpStreamId stream_id, int status,
                                          HttpHeaders headers) {
  std::shared_ptr<Http1Connection> self = Self();
  return RunStatusOnUvForConnection([self = std::move(self), stream_id, status,
                                     headers = std::move(headers)]() mutable {
    return self->SendHeadersOnLoop(stream_id, status, std::move(headers));
  });
}

absl::Status Http1Connection::SendHeadersOnLoop(HttpStreamId stream_id,
                                                int status,
                                                HttpHeaders headers) {
  if (server() == false) {
    return absl::FailedPreconditionError(
        "A client HTTP/1.1 connection cannot send response headers");
  }
  if (stream_id != stream_id_) {
    return absl::NotFoundError("HTTP/1.1 request stream is no longer active");
  }
  if (response_headers_sent_) {
    return absl::FailedPreconditionError(
        "HTTP/1.1 response headers have already been sent");
  }
  if (status < 100 || status > 599) {
    return absl::InvalidArgumentError("HTTP response status is invalid");
  }
  // A WebSocket upgrade: the handler's success (any status) becomes the RFC
  // 6455 101 handshake, after which the socket carries raw frames.
  if (ws_upgrade_) {
    HttpHeaders upgrade_headers{
        {"upgrade", "websocket"},
        {"connection", "Upgrade"},
        {"sec-websocket-accept", internal::ComputeWebSocketAccept(ws_key_)}};
    const std::string head = internal::SerializeResponse(101, upgrade_headers);
    ABSL_RETURN_IF_ERROR(WriteApplicationData(
        reinterpret_cast<const std::uint8_t*>(head.data()), head.size()));
    response_headers_sent_ = true;
    state_ = ParseState::kRaw;
    // Drain any frame bytes already buffered past the request head.
    if (request_body_state_ != nullptr && !inbuf_.empty()) {
      std::string frame = std::move(inbuf_);
      inbuf_.clear();
      io::DetachExcessCapacity(frame);
      ABSL_RETURN_IF_ERROR(request_body_state_->Push(std::move(frame)));
    }
    return absl::OkStatus();
  }
  internal::AdvertiseHttpAlternative(
      &headers, options_, static_cast<std::uint16_t>(tcp_->sock().port));
  NormalizeHttpHeaders(&headers);
  ABSL_RETURN_IF_ERROR(ValidateHttpHeaders(headers));
  // A streaming response (no Content-Length) uses chunked transfer-encoding.
  if (GetHttpHeader(headers, "content-length") == std::nullopt) {
    SetHttpHeader(&headers, "transfer-encoding", "chunked");
    response_chunked_ = true;
  }
  if (GetHttpHeader(headers, "connection") == std::nullopt) {
    SetHttpHeader(&headers, "connection", keep_alive_ ? "keep-alive" : "close");
  }
  const std::string head = internal::SerializeResponse(status, headers);
  ABSL_RETURN_IF_ERROR(WriteApplicationData(
      reinterpret_cast<const std::uint8_t*>(head.data()), head.size()));
  response_headers_sent_ = true;
  return absl::OkStatus();
}

absl::Status Http1Connection::Write(HttpStreamId stream_id, std::string data) {
  std::shared_ptr<Http1Connection> self = Self();
  const size_t bytes = data.size();
  return PostWrite(bytes, [self = std::move(self), stream_id,
                           data = std::move(data)]() mutable {
    return self->WriteOnLoop(stream_id, std::move(data));
  });
}

absl::Status Http1Connection::WriteOnLoop(HttpStreamId stream_id,
                                          std::string data) {
  if (data.empty()) {
    return absl::OkStatus();
  }
  if (stream_id != stream_id_) {
    return absl::NotFoundError("HTTP/1.1 request stream is no longer active");
  }
  if (!response_headers_sent_) {
    return absl::FailedPreconditionError(
        "SendHeaders must be called before writing an HTTP/1.1 response");
  }
  if (response_finished_) {
    return absl::FailedPreconditionError("HTTP/1.1 response has finished");
  }
  // In raw (WebSocket) mode or Content-Length responses, bytes go straight out.
  if (state_ == ParseState::kRaw || !response_chunked_) {
    return WriteApplicationData(
        reinterpret_cast<const std::uint8_t*>(data.data()), data.size());
  }
  return WriteChunkedData(
      data, [this](const std::uint8_t* absl_nonnull bytes, size_t size) {
        return WriteApplicationData(bytes, size);
      });
}

absl::Status Http1Connection::Finish(HttpStreamId stream_id) {
  std::shared_ptr<Http1Connection> self = Self();
  return RunStatusOnUvForConnection([self = std::move(self), stream_id]() {
    return self->FinishOnLoop(stream_id);
  });
}

absl::Status Http1Connection::FinishWithTrailers(HttpStreamId stream_id,
                                                 HttpHeaders trailers) {
  std::shared_ptr<Http1Connection> self = Self();
  return RunStatusOnUvForConnection([self = std::move(self), stream_id,
                                     trailers = std::move(trailers)]() mutable {
    return self->FinishOnLoop(stream_id, std::move(trailers));
  });
}

absl::Status Http1Connection::FinishOnLoop(HttpStreamId stream_id,
                                           HttpHeaders trailers) {
  if (stream_id != stream_id_ || response_finished_) {
    return absl::OkStatus();
  }
  if (!response_headers_sent_) {
    return absl::FailedPreconditionError(
        "SendHeaders must be called before finishing an HTTP/1.1 response");
  }
  // Only a chunked body has a place to put a trailer section. On a
  // content-length response there is nowhere for them to go, so they are
  // dropped rather than corrupting the framing.
  if (response_chunked_) {
    NormalizeHttpHeaders(&trailers);
    ABSL_RETURN_IF_ERROR(ValidateHttpHeaders(trailers));
    const std::string last = internal::EncodeLastChunk(trailers);
    ABSL_RETURN_IF_ERROR(WriteApplicationData(
        reinterpret_cast<const std::uint8_t*>(last.data()), last.size()));
  }
  response_finished_ = true;
  FinishResponseAndAdvance();
  return absl::OkStatus();
}

absl::Status Http1Connection::SendResponseHeadOnLoop(int status,
                                                     const HttpHeaders& headers,
                                                     size_t body_size) {
  outbuf_.clear();
  if (outbuf_.capacity() < 512) {
    outbuf_.reserve(512);
  }
  outbuf_.append("HTTP/1.1 ");
  AppendUintDecimal(&outbuf_, static_cast<size_t>(status));
  outbuf_.push_back(' ');
  const std::string_view phrase = internal::DefaultReasonPhrase(status);
  outbuf_.append(phrase.data(), phrase.size());
  outbuf_.append("\r\n");

  bool has_connection = false;
  for (const auto& [name, value] : headers) {
    if (name.empty() || name[0] == ':' || ContainsCrLfOrNull(name) ||
        ContainsCrLfOrNull(value)) {
      return absl::InvalidArgumentError("Invalid HTTP response header");
    }
    if (absl::EqualsIgnoreCase(name, "content-length")) {
      continue;
    }
    if (absl::EqualsIgnoreCase(name, "connection")) {
      has_connection = true;
    }
    for (char c : name) {
      const unsigned char uc = static_cast<unsigned char>(c);
      outbuf_.push_back((uc >= 'A' && uc <= 'Z')
                            ? static_cast<char>(uc - 'A' + 'a')
                            : c);
    }
    outbuf_.append(": ");
    outbuf_.append(value.data(), value.size());
    outbuf_.append("\r\n");
  }

  outbuf_.append("content-length: ");
  AppendUintDecimal(&outbuf_, body_size);
  outbuf_.append("\r\n");
  if (!has_connection) {
    outbuf_.append(keep_alive_ ? "connection: keep-alive\r\n"
                               : "connection: close\r\n");
  }
  outbuf_.append("\r\n");
  return absl::OkStatus();
}

absl::Status Http1Connection::SendResponseOnLoop(HttpStreamId stream_id,
                                                 int status,
                                                 const HttpHeaders& headers,
                                                 std::string_view body) {
  if (server() == false) {
    return absl::FailedPreconditionError(
        "A client HTTP/1.1 connection cannot send a response");
  }
  if (stream_id != stream_id_) {
    return absl::NotFoundError("HTTP/1.1 request stream is no longer active");
  }
  if (response_headers_sent_) {
    return absl::FailedPreconditionError(
        "HTTP/1.1 response headers have already been sent");
  }
  if (status < 100 || status > 599) {
    return absl::InvalidArgumentError("HTTP response status is invalid");
  }
  ABSL_RETURN_IF_ERROR(SendResponseHeadOnLoop(status, headers, body.size()));
  if (!body.empty() && body.size() <= kInlineCoalesceThreshold) {
    outbuf_.append(body.data(), body.size());
    ABSL_RETURN_IF_ERROR(WriteApplicationData(
        reinterpret_cast<const std::uint8_t*>(outbuf_.data()), outbuf_.size()));
  } else {
    ABSL_RETURN_IF_ERROR(WriteApplicationData(
        reinterpret_cast<const std::uint8_t*>(outbuf_.data()), outbuf_.size()));
    if (!body.empty()) {
      ABSL_RETURN_IF_ERROR(WriteApplicationData(
          reinterpret_cast<const std::uint8_t*>(body.data()), body.size()));
    }
  }
  response_headers_sent_ = true;
  response_finished_ = true;
  FinishResponseAndAdvance();
  return absl::OkStatus();
}

absl::Status Http1Connection::SendResponseBufferOnLoop(
    HttpStreamId stream_id, int status, const HttpHeaders& headers,
    const io::Buffer& body) {
  if (server() == false) {
    return absl::FailedPreconditionError(
        "A client HTTP/1.1 connection cannot send a response");
  }
  if (stream_id != stream_id_) {
    return absl::NotFoundError("HTTP/1.1 request stream is no longer active");
  }
  if (response_headers_sent_) {
    return absl::FailedPreconditionError(
        "HTTP/1.1 response headers have already been sent");
  }
  if (status < 100 || status > 599) {
    return absl::InvalidArgumentError("HTTP response status is invalid");
  }
  ABSL_RETURN_IF_ERROR(SendResponseHeadOnLoop(status, headers, body.size()));
  if (!body.empty() && body.size() <= kInlineCoalesceThreshold) {
    for (std::string_view chunk : body.Chunks()) {
      outbuf_.append(chunk.data(), chunk.size());
    }
    ABSL_RETURN_IF_ERROR(WriteApplicationData(
        reinterpret_cast<const std::uint8_t*>(outbuf_.data()), outbuf_.size()));
  } else {
    ABSL_RETURN_IF_ERROR(WriteApplicationData(
        reinterpret_cast<const std::uint8_t*>(outbuf_.data()), outbuf_.size()));
    for (std::string_view chunk : body.Chunks()) {
      if (!chunk.empty()) {
        ABSL_RETURN_IF_ERROR(WriteApplicationData(
            reinterpret_cast<const std::uint8_t*>(chunk.data()), chunk.size()));
      }
    }
  }
  response_headers_sent_ = true;
  response_finished_ = true;
  FinishResponseAndAdvance();
  return absl::OkStatus();
}

absl::Status Http1Connection::SendResponse(HttpStreamId stream_id, int status,
                                           HttpHeaders headers,
                                           std::string body) {
  if (status < 100 || status > 599) {
    return absl::InvalidArgumentError("HTTP response status is invalid");
  }
  if (internal::UvExecutor::Instance().IsLoopThread()) {
    return SendResponseOnLoop(stream_id, status, headers, body);
  }
  std::shared_ptr<Http1Connection> self = Self();
  const size_t bytes = body.size();
  return PostWrite(
      bytes,
      [self = std::move(self), stream_id, status, headers = std::move(headers),
       body = std::move(body)]() mutable -> absl::Status {
        return self->SendResponseOnLoop(stream_id, status, headers, body);
      });
}

absl::Status Http1Connection::SendResponseBuffer(HttpStreamId stream_id,
                                                 int status,
                                                 HttpHeaders headers,
                                                 io::Buffer body) {
  if (status < 100 || status > 599) {
    return absl::InvalidArgumentError("HTTP response status is invalid");
  }
  if (internal::UvExecutor::Instance().IsLoopThread()) {
    return SendResponseBufferOnLoop(stream_id, status, headers, body);
  }
  std::shared_ptr<Http1Connection> self = Self();
  const size_t bytes = body.size();
  return PostWrite(
      bytes,
      [self = std::move(self), stream_id, status, headers = std::move(headers),
       body = std::move(body)]() mutable -> absl::Status {
        return self->SendResponseBufferOnLoop(stream_id, status, headers, body);
      });
}

absl::StatusOr<std::shared_ptr<Http2ResponseWriter>>
Http1Connection::SubmitPushPromise(HttpStreamId /*stream_id*/,
                                   std::string /*method*/, std::string /*path*/,
                                   HttpHeaders /*headers*/) {
  // HTTP/1.1 has one response per request and no frame to promise another with.
  return absl::UnimplementedError("HTTP/1.1 does not support server push");
}

absl::Status Http1Connection::AbortResponseOnLoop(HttpStreamId stream_id,
                                                  absl::Status status) {
  if (stream_id != stream_id_) {
    return absl::OkStatus();
  }
  if (!response_headers_sent_) {
    HttpHeaders headers;
    headers.emplace_back("content-type", "text/plain; charset=utf-8");
    return SendResponseOnLoop(stream_id, StatusCodeToHttp(status.code()),
                              headers, status.message());
  }
  CloseOnLoop(status);
  return absl::OkStatus();
}

absl::Status Http1Connection::AbortResponse(HttpStreamId stream_id,
                                            absl::Status status) {
  if (status.ok()) {
    return absl::InvalidArgumentError("Response abort status must be non-OK");
  }
  if (internal::UvExecutor::Instance().IsLoopThread()) {
    return AbortResponseOnLoop(stream_id, std::move(status));
  }
  std::shared_ptr<Http1Connection> self = Self();
  return RunStatusOnUvForConnection(
      [self = std::move(self), stream_id,
       status = std::move(status)]() mutable -> absl::Status {
        return self->AbortResponseOnLoop(stream_id, std::move(status));
      });
}

void Http1Connection::FinishResponseAndAdvance() {
  if (writer_state_ != nullptr) {
    writer_state_->Finish(absl::OkStatus());
  }
  // A finished WebSocket (or a non-keep-alive response) ends the connection;
  // an upgraded socket cannot be reused for another HTTP request. Nor can one
  // whose request body was streamed -- see streaming_request_body_.
  if (!keep_alive_ || ws_upgrade_ || streaming_request_body_ ||
      state_ == ParseState::kRaw) {
    CloseOnLoop(absl::OkStatus());
    return;
  }
  // Reset per-exchange state and parse any pipelined bytes already buffered.
  writer_state_ = nullptr;
  state_ = ParseState::kHead;
  if (!in_server_parse_) {
    const absl::Status parsed = ServerParse();
    if (!parsed.ok()) {
      CloseOnLoop(parsed);
    }
  }
}

absl::StatusOr<bool> Http1Connection::ResponseHeadersSent(
    HttpStreamId stream_id) {
  std::shared_ptr<Http1Connection> self = Self();
  return RunOnUvForConnection<bool>(
      [self = std::move(self), stream_id]() -> absl::StatusOr<bool> {
        return stream_id == self->stream_id_ && self->response_headers_sent_;
      });
}

absl::StatusOr<bool> Http1Connection::ResponseFinished(HttpStreamId stream_id) {
  std::shared_ptr<Http1Connection> self = Self();
  return RunOnUvForConnection<bool>(
      [self = std::move(self), stream_id]() -> absl::StatusOr<bool> {
        return stream_id != self->stream_id_ || self->response_finished_;
      });
}

// Client WebSocket writes: the caller has already framed the bytes, so they go
// straight to the socket.
absl::Status Http1Connection::WriteRequest(HttpStreamId /*stream_id*/,
                                           std::string data) {
  if (data.empty()) {
    return absl::OkStatus();
  }
  std::shared_ptr<Http1Connection> self = Self();
  const size_t bytes = data.size();
  return PostWrite(
      bytes,
      [self = std::move(self), data = std::move(data)]() -> absl::Status {
        if (self->closed()) {
          return absl::UnavailableError("HTTP/1.1 connection is closed");
        }
        // Two kinds of duplex request write here. A WebSocket's bytes are
        // already framed by its caller and go out untouched; a streamed request
        // body is framed as a chunk on the way.
        if (self->client_request_chunked_) {
          if (self->client_request_finished_) {
            return absl::FailedPreconditionError(
                "HTTP/1.1 request body has already finished");
          }
          return WriteChunkedData(
              data,
              [&self](const std::uint8_t* absl_nonnull bytes, size_t size) {
                return self->WriteApplicationData(bytes, size);
              });
        }
        if (!self->client_ws_) {
          return absl::UnavailableError("HTTP/1.1 request is not writable");
        }
        return self->WriteApplicationData(
            reinterpret_cast<const std::uint8_t*>(data.data()), data.size());
      });
}

absl::Status Http1Connection::FinishRequest(HttpStreamId /*stream_id*/) {
  std::shared_ptr<Http1Connection> self = Self();
  return RunStatusOnUvForConnection([self = std::move(self)]() -> absl::Status {
    // A chunked request body ends with the terminating zero-length chunk, which
    // is HTTP/1.1's only request-side half-close. A WebSocket has none: its
    // close frame and the eventual TCP close end the exchange instead.
    if (!self->client_request_chunked_ || self->client_request_finished_) {
      return absl::OkStatus();
    }
    self->client_request_finished_ = true;
    if (self->closed()) {
      return absl::OkStatus();
    }
    const std::string last = internal::EncodeLastChunk();
    return self->WriteApplicationData(
        reinterpret_cast<const std::uint8_t*>(last.data()), last.size());
  });
}

void Http1Connection::OnClose(const absl::Status& status) {
  if (response_state_ != nullptr) {
    // A body delimited by connection close completes cleanly on EOF.
    const bool clean_eof = client_head_parsed_ && response_body_plan_.framing ==
                                                      BodyFraming::kUntilClose;
    response_state_->Finish(clean_eof ? absl::OkStatus() : status);
  }
  if (writer_state_ != nullptr) {
    writer_state_->Finish(status);
  }
  if (request_body_state_ != nullptr) {
    // A cleanly-closed WebSocket ends its inbound frame stream without error,
    // and so does a streamed request body the peer already ended.
    const bool clean_eof =
        state_ == ParseState::kRaw ||
        (streaming_request_body_ && state_ == ParseState::kAwaitingResponse);
    request_body_state_->Finish(clean_eof ? absl::OkStatus() : status);
  }
}

}  // namespace a11::net
