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

#include "a11/net/websocket_wire_stream.h"

#include <algorithm>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include <absl/base/thread_annotations.h>
#include <absl/status/status.h>
#include <absl/status/status_macros.h>
#include <absl/status/statusor.h>
#include <absl/strings/match.h>
#include <absl/strings/numbers.h>
#include <absl/strings/str_cat.h>
#include <absl/strings/str_format.h>

#include "a11/concurrency/future.h"
#include "a11/net/channel_wire_stream.h"
#include "a11/net/http/url.h"
#include "a11/net/http2.h"
#include "a11/net/internal/binary_channel.h"
#include "a11/net/internal/exception_guarded_callbacks.h"
#include "a11/net/internal/http2_websocket_channel.h"
#include "a11/net/wire_stream.h"
#include "a11/uuid.h"
#include "thread/boost_primitives.h"

namespace a11::net {
namespace {

std::string NewWebSocketId() {
  return NewStreamId("ws-");
}

/**
 * Parses a `ws`/`wss` URL, rejecting the schemes this transport cannot dial.
 */
absl::StatusOr<ParsedUrl> ParseWebSocketUrl(std::string_view url) {
  ABSL_ASSIGN_OR_RETURN(ParsedUrl parsed, ParseUrl(url));
  if (parsed.scheme != "ws" && parsed.scheme != "wss") {
    return absl::InvalidArgumentError(
        "WebSocket URL must start with ws:// or wss://");
  }
  return parsed;
}

/**
 * Whether @p path addresses this server's WebSocket endpoint.
 *
 * The exact path is matched as it always was, query string and all, so a
 * server that names one endpoint behaves exactly as before. A prefix matches
 * anything strictly beneath it, with the query ignored -- an identity in the
 * path is part of the route, and `?trace=1` is not.
 */
bool MatchesEndpoint(std::string_view path,
                     const WebSocketServerOptions& options) {
  if (path == options.path) {
    return true;
  }
  if (options.path_prefix.empty()) {
    return false;
  }
  const size_t query = path.find_first_of("?#");
  const std::string_view route =
      query == std::string_view::npos ? path : path.substr(0, query);
  return absl::StartsWith(route, options.path_prefix) &&
         route.size() > options.path_prefix.size();
}

}  // namespace

absl::Status WebSocketClientOptions::Validate() const {
  ABSL_RETURN_IF_ERROR(http2_options.Validate());
  ABSL_RETURN_IF_ERROR(ValidateHttpHeaders(headers));
  return framing.Validate();
}

absl::StatusOr<std::shared_ptr<WebSocketWireStream>>
WebSocketWireStream::CreateClient(std::string_view url,
                                  WireStreamOptions options,
                                  WebSocketClientOptions websocket_options) {
  ABSL_RETURN_IF_ERROR(options.Validate());
  ABSL_ASSIGN_OR_RETURN(ParsedUrl parsed, ParseWebSocketUrl(url));
  websocket_options.http2_options.tls.enabled = parsed.secure();
  websocket_options.http2_options.deadline =
      std::min(websocket_options.http2_options.deadline, options.deadline);
  ABSL_RETURN_IF_ERROR(websocket_options.Validate());
  internal::Http2WebSocketClientConfig config{
      .url = std::string(url),
      // target(), not path: a pathless URL must still request "/", and any
      // query belongs in the request line.
      .host = std::move(parsed.host),
      .port = parsed.port,
      .path = parsed.target(),
      .headers = std::move(websocket_options.headers),
      .http2_options = websocket_options.http2_options,
      .handshake_deadline = websocket_options.handshake_deadline,
      .max_message_size = options.max_single_message_size,
  };
  ABSL_ASSIGN_OR_RETURN(
      std::shared_ptr<internal::BinaryChannel> channel,
      internal::MakeHttp2WebSocketClientChannel(std::move(config)));
  ABSL_ASSIGN_OR_RETURN(std::shared_ptr<State> state,
                        MakeState(std::move(channel), NewWebSocketId(),
                                  ChannelEndpointRole::kClient, {}, options,
                                  websocket_options.framing));
  return CreateShared(std::move(state));
}

absl::StatusOr<std::shared_ptr<WebSocketWireStream>>
WebSocketWireStream::CreateAccepted(
    HttpRequest request, std::shared_ptr<Http2ResponseWriter> response,
    WireStreamOptions options, ChannelFramingOptions framing) {
  // Copied out before the request is moved into the channel: what was asked
  // for is the only thing distinguishing two streams on a prefix-served port.
  std::string request_path = request.path;
  HttpHeaders request_headers = request.headers;
  // The stream returned here owns the response, and an application may accept
  // it from another task; without this the dispatch fallback answers the
  // upgrade with 204 first and the accept then fails.
  response->DeferResponse();
  ABSL_ASSIGN_OR_RETURN(std::shared_ptr<internal::BinaryChannel> channel,
                        internal::MakeHttp2WebSocketServerChannel(
                            std::move(request), std::move(response),
                            options.max_single_message_size));
  ABSL_ASSIGN_OR_RETURN(
      std::shared_ptr<State> state,
      MakeState(std::move(channel), NewWebSocketId(),
                ChannelEndpointRole::kServer, {}, options, framing));
  return CreateShared(std::move(state), std::move(request_path),
                      std::move(request_headers));
}

absl::Status WebSocketServerOptions::Validate() const {
  if (path.empty() || path.front() != '/') {
    return absl::InvalidArgumentError(
        "WebSocket server path must start with '/'");
  }
  if (!path_prefix.empty() &&
      (path_prefix.front() != '/' || path_prefix.back() != '/')) {
    return absl::InvalidArgumentError(
        "WebSocket server path_prefix must start and end with '/'");
  }
  if (bind_address.empty()) {
    return absl::InvalidArgumentError(
        "WebSocket bind_address must not be empty");
  }
  ABSL_RETURN_IF_ERROR(stream_options.Validate());
  ABSL_RETURN_IF_ERROR(framing.Validate());
  return http2_options.Validate();
}

struct WebSocketWireServer::State final
    : public WebSocketWireServer,
      public a11::Factory<WebSocketWireServer::State> {
  friend class a11::Factory<WebSocketWireServer::State>;

  ~State() { (void)Stop(); }

  std::shared_ptr<State> SharedSelf() {
    return std::static_pointer_cast<State>(shared_from_this());
  }

  mutable thread::Mutex mu;
  const OnWebSocketStream on_stream;
  const WebSocketServerOptions options;
  std::shared_ptr<Http2Server> server ABSL_GUARDED_BY(mu);

 private:
  State(OnWebSocketStream stream_callback, WebSocketServerOptions value_options)
      : on_stream(std::move(stream_callback)),
        options(std::move(value_options)) {}

  absl::Status Initialize() {
    std::weak_ptr<State> weak = SharedSelf();
    ABSL_ASSIGN_OR_RETURN(
        std::shared_ptr<Http2Server> created_server,
        Http2Server::Create(
            options.bind_address, options.port,
            [weak](HttpRequest request,
                   std::shared_ptr<Http2ResponseWriter> response) -> a11::Task {
              std::shared_ptr<State> active = weak.lock();
              if (active == nullptr) {
                return a11::FailedTask(absl::CancelledError(
                    "WebSocket server is no longer available"));
              }
              if (request.method != "CONNECT" ||
                  request.protocol != "websocket" ||
                  !MatchesEndpoint(request.path, active->options)) {
                // A cross-origin preflight, for the routes below. A page that
                // cannot preflight cannot read the answer either.
                if (IsPreflight(active->options.headers.cors, request.method)) {
                  HttpHeaders preflight;
                  ApplyServerHeaders(active->options.headers,
                                     CachePolicy::kUnset, &preflight);
                  absl::Status status =
                      response->SendResponse(204, std::move(preflight));
                  return status.ok() ? a11::ReadyTask()
                                     : a11::FailedTask(status);
                }
                // Discovery over plain HTTP, before the 404: whoever has the
                // port number can ask what is on it without speaking A11 first.
                HttpHeaders described;
                ApplyServerHeaders(active->options.headers,
                                   CachePolicy::kVolatile, &described);
                if (std::optional<a11::Task> answered =
                        TryDescribeOverHttp(active->options.describe, request,
                                            response, std::move(described));
                    answered.has_value()) {
                  return std::move(*answered);
                }
                HttpHeaders headers{
                    {"content-type", "text/plain; charset=utf-8"}};
                ApplyServerHeaders(active->options.headers, CachePolicy::kUnset,
                                   &headers);
                absl::Status status = response->SendResponse(
                    404, std::move(headers), "WebSocket endpoint not found");
                return status.ok() ? a11::ReadyTask() : a11::FailedTask(status);
              }
              absl::StatusOr<std::shared_ptr<WebSocketWireStream>> stream =
                  WebSocketWireStream::CreateAccepted(
                      std::move(request), std::move(response),
                      active->options.stream_options, active->options.framing);
              if (!stream.ok()) {
                return a11::FailedTask(stream.status());
              }
              // Guarded where the server adopted it; see
              // WebSocketWireServer::Create.
              return active->on_stream(std::move(*stream));
            },
            options.http2_options));
    {
      thread::MutexLock lock(&mu);
      server = std::move(created_server);
    }
    return absl::OkStatus();
  }
};

WebSocketWireServer::State* absl_nonnull WebSocketWireServer::state() {
  return static_cast<State*>(this);
}

const WebSocketWireServer::State* absl_nonnull WebSocketWireServer::state()
    const {
  return static_cast<const State*>(this);
}

absl::StatusOr<std::shared_ptr<WebSocketWireServer>>
WebSocketWireServer::Create(OnWebSocketStream on_stream,
                            WebSocketServerOptions options) {
  if (!on_stream) {
    return absl::InvalidArgumentError("on_stream must be callable");
  }
  ABSL_RETURN_IF_ERROR(options.Validate());
  // on_stream is the caller's, and every invocation happens on a connection
  // fiber of A11's, so it is guarded once here. See
  // net/internal/exception_guarded_callbacks.h.
  ABSL_ASSIGN_OR_RETURN(std::shared_ptr<State> server,
                        State::CreateShared(internal::GuardOnWebSocketStream(
                                                std::move(on_stream)),
                                            std::move(options)));
  return std::static_pointer_cast<WebSocketWireServer>(std::move(server));
}

absl::Status WebSocketWireServer::Stop() {
  std::shared_ptr<Http2Server> server;
  {
    thread::MutexLock lock(&state()->mu);
    server = std::move(state()->server);
  }
  return server == nullptr ? absl::OkStatus() : server->Stop();
}

absl::StatusOr<std::uint16_t> WebSocketWireServer::port() const {
  thread::MutexLock lock(&state()->mu);
  if (state()->server == nullptr) {
    return absl::FailedPreconditionError("WebSocket server is stopped");
  }
  return state()->server->port();
}

bool WebSocketWireServer::running() const {
  thread::MutexLock lock(&state()->mu);
  return state()->server != nullptr && state()->server->running();
}

void* absl_nullable WebSocketWireServer::GetImpl() const {
  thread::MutexLock lock(&state()->mu);
  return state()->server == nullptr ? nullptr : state()->server->GetImpl();
}

}  // namespace a11::net
