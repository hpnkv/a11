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

#include "a11/net/websocket_signalling.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include <absl/base/thread_annotations.h>
#include <absl/container/flat_hash_map.h>
#include <absl/functional/any_invocable.h>
#include <absl/log/log.h>
#include <absl/status/status.h>
#include <absl/status/status_macros.h>
#include <absl/status/statusor.h>
#include <absl/strings/match.h>
#include <absl/strings/numbers.h>
#include <absl/strings/str_cat.h>
#include <absl/time/clock.h>

#include "a11/concurrency/executor.h"
#include "a11/concurrency/future.h"
#include "a11/concurrency/strand.h"
#include "a11/data/types.h"
#include "a11/factory.h"
#include "a11/net/http/url.h"
#include "a11/net/http2.h"
#include "a11/net/internal/binary_channel.h"
#include "a11/net/internal/exception_guarded_callbacks.h"
#include "a11/net/internal/http2_websocket_channel.h"
#include "a11/net/signalling.h"
#include "a11/status.h"
#include "thread/boost_primitives.h"

namespace a11::net {
namespace {

/// Answers a rejected upgrade with an HTTP status the peer can read.
///
/// A WebSocket that opens and immediately closes tells a client almost
/// nothing; a 401 with a message tells it what to fix.
a11::Task Reject(const std::shared_ptr<Http2ResponseWriter>& response,
                 const absl::Status& status) {
  const absl::Status sent =
      response->SendResponse(StatusCodeToHttp(status.code()),
                             {{"content-type", "text/plain; charset=utf-8"}},
                             std::string(status.message()));
  return sent.ok() ? a11::ReadyTask() : a11::FailedTask(sent);
}

/// Tells a sender that one of its messages went nowhere.
///
/// A refused or unroutable message is not a reason to close the sender's
/// connection -- it addressed a peer that is absent, or tripped a policy -- so
/// it gets an `error` message back and carries on.
void ReportUndeliverable(
    const std::weak_ptr<internal::BinaryChannel>& weak_channel,
    const SignallingMessage& original, const absl::Status& reason) {
  std::shared_ptr<internal::BinaryChannel> channel = weak_channel.lock();
  if (channel == nullptr) {
    return;
  }
  SignallingMessage report;
  report.type = SignallingMessageType::kError;
  report.sender = original.recipient;
  report.recipient = original.sender;
  report.error = reason;
  absl::StatusOr<std::string> encoded = report.ToJson();
  if (!encoded.ok()) {
    LOG(ERROR) << "Could not encode a signalling error report: "
               << encoded.status();
    return;
  }
  (void)channel->Send(std::move(*encoded));
}

absl::StatusOr<std::string> IdentityUrl(std::string url,
                                        std::string_view identity) {
  if (!absl::StartsWith(url, "ws://") && !absl::StartsWith(url, "wss://")) {
    return absl::InvalidArgumentError(
        "WebSocket signalling URL must start with ws:// or wss://");
  }
  if (const size_t marker = url.find("{id}"); marker != std::string::npos) {
    url.replace(marker, 4, identity);
    return url;
  }
  if (url.empty() || url.back() != '/') {
    url.push_back('/');
  }
  url.append(identity);
  return url;
}

/** Parses a `ws`/`wss` signalling URL, rejecting other schemes. */
absl::StatusOr<ParsedUrl> ParseWebSocketUrl(std::string_view url) {
  ABSL_ASSIGN_OR_RETURN(ParsedUrl parsed, ParseUrl(url));
  if (parsed.scheme != "ws" && parsed.scheme != "wss") {
    return absl::InvalidArgumentError(
        "WebSocket signalling URL must start with ws:// or wss://");
  }
  return parsed;
}

}  // namespace

absl::Status WebSocketSignallingClientOptions::Validate() const {
  if (deadline <= absl::InfinitePast()) {
    return absl::InvalidArgumentError("signalling deadline is invalid");
  }
  if (max_message_size == 0) {
    return absl::InvalidArgumentError(
        "signalling max_message_size must be positive");
  }
  if (max_pending_messages == 0 || max_pending_bytes == 0) {
    return absl::InvalidArgumentError(
        "signalling pending message and byte limits must be positive");
  }
  return http2_options.Validate();
}

struct WebSocketSignallingClient::State {
  State(std::string value_identity, size_t pending_messages,
        size_t pending_bytes)
      : identity(std::move(value_identity)),
        max_pending_messages(pending_messages),
        max_pending_bytes(pending_bytes),
        delivery_strand([](absl::AnyInvocable<void() &&> turn) {
          a11::Schedule(std::move(turn));
        }),
        startup(startup_promise.future()) {}

  ~State() {
    startup_promise.Abandon();
    delivery_strand.Close();
  }

  mutable thread::Mutex mu;
  const std::string identity;
  const size_t max_pending_messages;
  const size_t max_pending_bytes;
  a11::Strand delivery_strand;
  std::shared_ptr<internal::BinaryChannel> channel ABSL_GUARDED_BY(mu);
  std::shared_ptr<WebSocketSignallingClient> pending_client ABSL_GUARDED_BY(mu);
  OnSignallingMessage on_message ABSL_GUARDED_BY(mu);
  std::deque<std::pair<SignallingMessage, size_t>> incoming ABSL_GUARDED_BY(mu);
  size_t incoming_bytes ABSL_GUARDED_BY(mu) = 0;
  bool connected ABSL_GUARDED_BY(mu) = false;
  bool closed ABSL_GUARDED_BY(mu) = false;
  absl::Status status ABSL_GUARDED_BY(mu);
  const a11::SharedPromise<std::shared_ptr<WebSocketSignallingClient>>
      startup_promise;
  const a11::Future<std::shared_ptr<WebSocketSignallingClient>> startup;
};

a11::Future<std::shared_ptr<WebSocketSignallingClient>>
WebSocketSignallingClient::Connect(std::string url, std::string identity,
                                   OnSignallingMessage on_message,
                                   WebSocketSignallingClientOptions options) {
  absl::Status validation = data::ValidateName(identity);
  if (!validation.ok()) {
    return a11::FailedFuture<std::shared_ptr<WebSocketSignallingClient>>(
        validation);
  }
  validation = options.Validate();
  if (!validation.ok()) {
    return a11::FailedFuture<std::shared_ptr<WebSocketSignallingClient>>(
        validation);
  }
  absl::StatusOr<std::string> identity_url =
      IdentityUrl(std::move(url), identity);
  if (!identity_url.ok()) {
    return a11::FailedFuture<std::shared_ptr<WebSocketSignallingClient>>(
        identity_url.status());
  }
  absl::StatusOr<ParsedUrl> parsed = ParseWebSocketUrl(*identity_url);
  if (!parsed.ok()) {
    return a11::FailedFuture<std::shared_ptr<WebSocketSignallingClient>>(
        parsed.status());
  }
  if (options.deadline <= absl::Now()) {
    return a11::FailedFuture<std::shared_ptr<WebSocketSignallingClient>>(
        absl::DeadlineExceededError(
            "WebSocket signalling connect deadline exceeded"));
  }
  if (on_message) {
    on_message = internal::GuardOnSignallingMessage(std::move(on_message));
  }
  options.http2_options.tls.enabled = parsed->secure();
  internal::Http2WebSocketClientConfig config{
      .url = *identity_url,
      .host = std::move(parsed->host),
      .port = parsed->port,
      .path = parsed->target(),
      .headers = std::move(options.headers),
      .http2_options = options.http2_options,
      // The deadline bounds registering, not being registered.
      .handshake_deadline = options.deadline,
      .max_message_size = options.max_message_size,
  };
  absl::StatusOr<std::shared_ptr<internal::BinaryChannel>> channel =
      internal::MakeHttp2WebSocketClientChannel(std::move(config));
  if (!channel.ok()) {
    return a11::FailedFuture<std::shared_ptr<WebSocketSignallingClient>>(
        channel.status());
  }

  auto state =
      std::make_shared<State>(std::move(identity), options.max_pending_messages,
                              options.max_pending_bytes);
  {
    thread::MutexLock lock(&state->mu);
    state->channel = std::move(*channel);
    state->on_message = std::move(on_message);
  }
  absl::StatusOr<std::shared_ptr<WebSocketSignallingClient>> created =
      CreateShared(state);
  if (!created.ok()) {
    return a11::FailedFuture<std::shared_ptr<WebSocketSignallingClient>>(
        created.status());
  }
  std::shared_ptr<WebSocketSignallingClient> client = std::move(*created);
  std::shared_ptr<internal::BinaryChannel> active_channel;
  {
    thread::MutexLock lock(&state->mu);
    state->pending_client = client;
    active_channel = state->channel;
  }
  std::weak_ptr<State> weak = state;
  internal::BinaryChannelCallbacks callbacks{
      .on_open =
          [weak]() {
            std::shared_ptr<State> held_state = weak.lock();
            if (held_state == nullptr) {
              return;
            }
            std::shared_ptr<WebSocketSignallingClient> held_client;
            {
              thread::MutexLock lock(&held_state->mu);
              if (held_state->closed) {
                return;
              }
              held_state->connected = true;
              held_client = std::move(held_state->pending_client);
            }
            if (held_client != nullptr) {
              (void)held_state->startup_promise.SetValue(
                  std::move(held_client));
            }
          },
      .on_message =
          [weak](const std::string& raw) {
            std::shared_ptr<State> held_state = weak.lock();
            if (held_state == nullptr) {
              return;
            }
            absl::StatusOr<SignallingMessage> message =
                SignallingMessage::FromJson(raw);
            if (!message.ok()) {
              Fail(held_state, message.status());
              return;
            }
            bool start = false;
            bool wrong_recipient = false;
            bool queue_full = false;
            {
              thread::MutexLock lock(&held_state->mu);
              if (held_state->closed) {
                return;
              }
              if (!message->recipient.empty() &&
                  message->recipient != held_state->identity) {
                wrong_recipient = true;
              } else if (held_state->incoming.size() >=
                             held_state->max_pending_messages ||
                         raw.size() > held_state->max_pending_bytes -
                                          held_state->incoming_bytes) {
                queue_full = true;
              } else {
                const bool was_empty = held_state->incoming.empty();
                held_state->incoming.emplace_back(std::move(*message),
                                                  raw.size());
                held_state->incoming_bytes += raw.size();
                if (held_state->on_message && was_empty) {
                  start = true;
                }
              }
            }
            if (wrong_recipient) {
              Fail(held_state,
                   absl::PermissionDeniedError(
                       "Signalling message has the wrong recipient"));
              return;
            }
            if (queue_full) {
              Fail(held_state, absl::ResourceExhaustedError(
                                   "Signalling inbound queue limit exceeded"));
              return;
            }
            if (start) {
              (void)held_state->delivery_strand.PostTask([held_state]() {
                Pump(held_state);
                return absl::OkStatus();
              });
            }
          },
      .on_error =
          [weak](absl::Status status) {
            if (std::shared_ptr<State> held_state = weak.lock();
                held_state != nullptr) {
              Fail(held_state, std::move(status));
            }
          },
      .on_closed =
          [weak]() {
            if (std::shared_ptr<State> held_state = weak.lock();
                held_state != nullptr) {
              Fail(held_state,
                   absl::UnavailableError("Signalling WebSocket was closed"));
            }
          },
      .on_buffered_amount_low = []() {},
  };
  validation = active_channel->SetCallbacks(std::move(callbacks));
  if (!validation.ok()) {
    Fail(state, validation);
    return state->startup;
  }
  a11::Schedule([state, active_channel = std::move(active_channel)]() {
    absl::Status opened = active_channel->Open();
    if (!opened.ok()) {
      Fail(state, std::move(opened));
    }
  });
  return state->startup;
}

void WebSocketSignallingClient::Pump(const std::shared_ptr<State>& state) {
  state->delivery_strand.AssertOnStrand();
  while (true) {
    SignallingMessage message;
    OnSignallingMessage callback;
    {
      thread::MutexLock lock(&state->mu);
      if (state->closed || state->incoming.empty() || !state->on_message) {
        return;
      }
      state->incoming_bytes -= state->incoming.front().second;
      message = std::move(state->incoming.front().first);
      state->incoming.pop_front();
      callback = state->on_message;
    }
    absl::Status status = callback(std::move(message)).Await().status();
    if (!status.ok()) {
      Fail(state, std::move(status));
      return;
    }
  }
}

void WebSocketSignallingClient::Fail(const std::shared_ptr<State>& state,
                                     absl::Status status) {
  if (status.ok()) {
    status = absl::UnknownError("Signalling WebSocket failed");
  }
  std::shared_ptr<internal::BinaryChannel> channel;
  // Moved out rather than reset in place: `pending_client` is the only strong
  // reference to a client whose connect never completed, and ~Client calls
  // Close(), which takes this same mutex.
  std::shared_ptr<WebSocketSignallingClient> pending;
  {
    thread::MutexLock lock(&state->mu);
    if (state->closed) {
      return;
    }
    state->closed = true;
    state->connected = false;
    state->status = status;
    state->incoming.clear();
    state->incoming_bytes = 0;
    pending = std::move(state->pending_client);
    channel = state->channel;
  }
  pending.reset();
  state->delivery_strand.Close(status);
  (void)state->startup_promise.SetStatus(status);
  if (channel != nullptr) {
    (void)channel->ResetCallbacks();
    (void)channel->Close();
  }
}

WebSocketSignallingClient::~WebSocketSignallingClient() {
  (void)Close();
}

absl::Status WebSocketSignallingClient::Send(SignallingMessage message) {
  std::shared_ptr<internal::BinaryChannel> channel;
  {
    thread::MutexLock lock(&state_->mu);
    if (!state_->connected || state_->closed) {
      return state_->status.ok() ? absl::FailedPreconditionError(
                                       "Signalling WebSocket is not connected")
                                 : state_->status;
    }
    if (!message.sender.empty() && message.sender != state_->identity) {
      return absl::PermissionDeniedError(
          "A signalling client cannot impersonate another identity");
    }
    message.sender = state_->identity;
    channel = state_->channel;
  }
  ABSL_ASSIGN_OR_RETURN(std::string encoded, message.ToJson());
  return channel->Send(std::move(encoded));
}

absl::Status WebSocketSignallingClient::SetOnMessage(
    OnSignallingMessage on_message) {
  if (!on_message) {
    return absl::InvalidArgumentError(
        "Signalling on_message callback must be callable");
  }
  bool start = false;
  {
    thread::MutexLock lock(&state_->mu);
    if (state_->closed) {
      return state_->status;
    }
    // Guarded on the way in; see net/internal/exception_guarded_callbacks.h.
    state_->on_message =
        internal::GuardOnSignallingMessage(std::move(on_message));
    if (!state_->incoming.empty()) {
      start = true;
    }
  }
  if (start) {
    (void)state_->delivery_strand.PostTask([state = state_]() {
      Pump(state);
      return absl::OkStatus();
    });
  }
  return absl::OkStatus();
}

absl::Status WebSocketSignallingClient::Close() {
  std::shared_ptr<internal::BinaryChannel> channel;
  // The state holds a strong reference to this client until its connect
  // completes, so closing before that has to break the cycle and has to do it
  // outside the guard, since dropping the last reference runs ~Client, which.
  std::shared_ptr<WebSocketSignallingClient> pending;
  {
    thread::MutexLock lock(&state_->mu);
    if (state_->closed) {
      return absl::OkStatus();
    }
    state_->closed = true;
    state_->connected = false;
    state_->status = absl::CancelledError("Signalling WebSocket closed");
    state_->incoming.clear();
    state_->incoming_bytes = 0;
    pending = std::move(state_->pending_client);
    channel = state_->channel;
  }
  pending.reset();
  const absl::Status closed_status =
      absl::CancelledError("Signalling WebSocket closed");
  state_->delivery_strand.Close(closed_status);
  (void)state_->startup_promise.SetStatus(closed_status);
  if (channel == nullptr) {
    return absl::OkStatus();
  }
  (void)channel->ResetCallbacks();
  return channel->Close();
}

std::string WebSocketSignallingClient::identity() const {
  return state_->identity;
}

bool WebSocketSignallingClient::connected() const {
  thread::MutexLock lock(&state_->mu);
  return state_->connected && !state_->closed;
}

absl::Status WebSocketSignallingClient::GetStatus() const {
  thread::MutexLock lock(&state_->mu);
  return state_->status;
}

void* absl_nullable WebSocketSignallingClient::GetImpl() const {
  thread::MutexLock lock(&state_->mu);
  return state_->channel == nullptr ? nullptr : state_->channel->GetImpl();
}

absl::Status WebSocketSignallingServerOptions::Validate() const {
  if (path_prefix.empty() || path_prefix.front() != '/' ||
      path_prefix.back() != '/') {
    return absl::InvalidArgumentError(
        "WebSocket signalling path_prefix must start and end with '/'");
  }
  if (bind_address.empty()) {
    return absl::InvalidArgumentError("signalling bind_address is empty");
  }
  if (max_message_size == 0) {
    return absl::InvalidArgumentError(
        "signalling max_message_size must be positive");
  }
  return http2_options.Validate();
}

struct WebSocketSignallingServer::State final
    : public WebSocketSignallingServer,
      public a11::Factory<WebSocketSignallingServer::State> {
  friend class a11::Factory<WebSocketSignallingServer::State>;

  struct Connection {
    std::shared_ptr<internal::BinaryChannel> channel;
    std::shared_ptr<SignallingEndpoint> endpoint;
    std::optional<a11::SharedPromise<a11::Unit>> open_ready;
    std::uint64_t serial = 0;
  };

  ~State() { (void)Stop(); }

  std::shared_ptr<State> SharedSelf() {
    return std::static_pointer_cast<State>(shared_from_this());
  }

  mutable thread::Mutex mu;
  bool running ABSL_GUARDED_BY(mu) = true;
  const std::shared_ptr<SignallingService> service;
  const WebSocketSignallingServerOptions options;
  std::shared_ptr<Http2Server> server ABSL_GUARDED_BY(mu);
  absl::flat_hash_map<std::string, Connection> connections ABSL_GUARDED_BY(mu);
  std::uint64_t next_serial ABSL_GUARDED_BY(mu) = 1;

 private:
  State(std::shared_ptr<SignallingService> value_service,
        WebSocketSignallingServerOptions value_options)
      : service(std::move(value_service)), options(std::move(value_options)) {}

  absl::Status Initialize() {
    std::weak_ptr<State> weak = SharedSelf();
    ABSL_ASSIGN_OR_RETURN(
        std::shared_ptr<Http2Server> created_server,
        Http2Server::Create(
            options.bind_address, options.port,
            [weak](HttpRequest request,
                   std::shared_ptr<Http2ResponseWriter> response) -> a11::Task {
              std::shared_ptr<State> held_state = weak.lock();
              if (held_state == nullptr) {
                return a11::FailedTask(
                    absl::CancelledError("Signalling server stopped"));
              }
              if (request.method != "CONNECT" ||
                  request.protocol != "websocket" ||
                  !absl::StartsWith(request.path,
                                    held_state->options.path_prefix) ||
                  request.path.size() <=
                      held_state->options.path_prefix.size()) {
                absl::Status status = response->SendResponse(
                    404, {{"content-type", "text/plain; charset=utf-8"}},
                    "Signalling endpoint not found");
                return status.ok() ? a11::ReadyTask() : a11::FailedTask(status);
              }
              std::string identity =
                  request.path.substr(held_state->options.path_prefix.size());
              const size_t suffix = identity.find_first_of("?#");
              if (suffix != std::string::npos) {
                identity.erase(suffix);
              }
              absl::Status validation = data::ValidateName(identity);
              if (!validation.ok()) {
                return Reject(response, validation);
              }

              if (!held_state->options.on_admit) {
                return Register(held_state, std::move(identity),
                                std::move(request), std::move(response));
              }

              std::string query;
              if (const size_t mark = request.path.find('?');
                  mark != std::string::npos) {
                query = request.path.substr(mark + 1);
              }
              SignallingAdmission admission{
                  .identity = identity,
                  .path = request.path,
                  .query = std::move(query),
                  .headers = request.headers,
              };

              // Admission runs before the upgrade, so a rejected peer gets an
              // HTTP status it can read rather than a WebSocket that closes the
              // moment it opens.
              return a11::Then(
                  held_state->options.on_admit(std::move(admission)),
                  [held_state, identity = std::move(identity),
                   request = std::move(request),
                   response = std::move(response)](
                      const absl::StatusOr<a11::Unit>& admitted) mutable
                      -> absl::StatusOr<a11::Unit> {
                    if (!admitted.ok()) {
                      return Reject(response, admitted.status()).Await();
                    }
                    return Register(held_state, std::move(identity),
                                    std::move(request), std::move(response))
                        .Await();
                  });
            },
            options.http2_options));
    {
      thread::MutexLock lock(&mu);
      server = std::move(created_server);
    }
    return absl::OkStatus();
  }
};

WebSocketSignallingServer::State* absl_nonnull
WebSocketSignallingServer::state() {
  return static_cast<State*>(this);
}

const WebSocketSignallingServer::State* absl_nonnull
WebSocketSignallingServer::state() const {
  return static_cast<const State*>(this);
}

absl::StatusOr<std::shared_ptr<WebSocketSignallingServer>>
WebSocketSignallingServer::Create(std::shared_ptr<SignallingService> service,
                                  WebSocketSignallingServerOptions options) {
  if (service == nullptr) {
    return absl::InvalidArgumentError(
        "WebSocket signalling service must not be null");
  }
  ABSL_RETURN_IF_ERROR(options.Validate());
  ABSL_ASSIGN_OR_RETURN(
      std::shared_ptr<State> server,
      State::CreateShared(std::move(service), std::move(options)));
  return std::static_pointer_cast<WebSocketSignallingServer>(std::move(server));
}

a11::Task WebSocketSignallingServer::Register(
    const std::shared_ptr<State>& held_state, std::string identity,
    HttpRequest request, std::shared_ptr<Http2ResponseWriter> response) {
  if (held_state->options.replace_existing) {
    // The displaced connection goes first: SignallingService::Connect refuses
    // an identity that is already registered, and a host taking its own name
    // back after a crash would otherwise be locked out by the socket its dead.
    Remove(held_state, identity, /*only=*/0, /*report=*/false);
  }

  absl::StatusOr<std::shared_ptr<internal::BinaryChannel>> channel =
      internal::MakeHttp2WebSocketServerChannel(
          std::move(request), std::move(response),
          held_state->options.max_message_size);
  if (!channel.ok()) {
    return a11::FailedTask(channel.status());
  }
  std::weak_ptr<internal::BinaryChannel> weak_channel = *channel;
  a11::SharedPromise<a11::Unit> open_ready;
  // Await open completion on SignallingService::Pump before sending so early
  // messages delivered while Open() runs do not fail with "not open".
  const a11::Task open_gate = open_ready.future();
  absl::StatusOr<std::shared_ptr<SignallingEndpoint>> endpoint =
      held_state->service->Connect(
          identity,
          [weak_channel,
           open_gate](const SignallingMessage& message) -> a11::Task {
            const absl::Status ready_status = open_gate.Await().status();
            if (!ready_status.ok()) {
              return a11::FailedTask(ready_status);
            }
            std::shared_ptr<internal::BinaryChannel> held_channel =
                weak_channel.lock();
            if (held_channel == nullptr) {
              return a11::FailedTask(
                  absl::UnavailableError("Signalling WebSocket disconnected"));
            }
            absl::StatusOr<std::string> encoded = message.ToJson();
            if (!encoded.ok()) {
              return a11::FailedTask(encoded.status());
            }
            absl::Status sent = held_channel->Send(std::move(*encoded));
            return sent.ok() ? a11::ReadyTask() : a11::FailedTask(sent);
          });
  if (!endpoint.ok()) {
    open_ready.Abandon(endpoint.status());
    return a11::FailedTask(endpoint.status());
  }

  std::uint64_t serial = 0;
  {
    thread::MutexLock lock(&held_state->mu);
    serial = held_state->next_serial++;
  }

  std::weak_ptr<State> state_weak = held_state;
  const std::string pinned_identity = identity;
  std::weak_ptr<SignallingEndpoint> endpoint_weak = *endpoint;
  internal::BinaryChannelCallbacks callbacks{
      .on_open = []() {},
      .on_message =
          [state_weak, endpoint_weak, weak_channel, pinned_identity,
           serial](std::string raw) {
            std::shared_ptr<State> alive = state_weak.lock();
            std::shared_ptr<SignallingEndpoint> held_endpoint =
                endpoint_weak.lock();
            if (alive == nullptr || held_endpoint == nullptr) {
              return;
            }
            absl::StatusOr<SignallingMessage> message =
                SignallingMessage::FromJson(raw);
            // A malformed frame, or one claiming to come from somebody else,
            // is the connection misbehaving rather than one bad message.
            if (!message.ok() || (!message->sender.empty() &&
                                  message->sender != pinned_identity)) {
              Remove(alive, pinned_identity, serial);
              return;
            }
            message->sender = pinned_identity;

            if (alive->options.on_message) {
              const absl::Status filtered =
                  alive->options.on_message(&*message);
              if (!filtered.ok()) {
                ReportUndeliverable(weak_channel, *message, filtered);
                return;
              }
            }

            const absl::Status routed = held_endpoint->Send(*message);
            if (routed.ok()) {
              return;
            }
            if (absl::IsInvalidArgument(routed) ||
                absl::IsPermissionDenied(routed)) {
              Remove(alive, pinned_identity, serial);
              return;
            }
            absl::Status elsewhere = routed;
            if (absl::IsNotFound(routed)) {
              elsewhere = absl::NotFoundError(
                  absl::StrCat("Signalling recipient is not connected: ",
                               message->recipient));
              if (alive->options.on_unroutable) {
                elsewhere = alive->options.on_unroutable(*message);
              }
            }
            if (!elsewhere.ok()) {
              ReportUndeliverable(weak_channel, *message, elsewhere);
            }
          },
      .on_error =
          [state_weak, pinned_identity, serial](absl::Status status) {
            LOG(ERROR) << "Signalling WebSocket for " << pinned_identity
                       << " failed: " << status;
            if (std::shared_ptr<State> alive = state_weak.lock();
                alive != nullptr) {
              Remove(alive, pinned_identity, serial);
            }
          },
      .on_closed =
          [state_weak, pinned_identity, serial]() {
            if (std::shared_ptr<State> alive = state_weak.lock();
                alive != nullptr) {
              Remove(alive, pinned_identity, serial);
            }
          },
      .on_buffered_amount_low = []() {},
  };
  absl::Status validation = (*channel)->SetCallbacks(std::move(callbacks));
  if (!validation.ok()) {
    open_ready.SetStatus(validation).IgnoreError();
    (void)(*endpoint)->Close();
    return a11::FailedTask(validation);
  }
  bool server_stopped = false;
  State::Connection displaced;
  {
    thread::MutexLock lock(&held_state->mu);
    if (!held_state->running) {
      server_stopped = true;
    } else {
      const auto existing = held_state->connections.find(identity);
      if (existing != held_state->connections.end()) {
        displaced = std::move(existing->second);
        existing->second = State::Connection{.channel = *channel,
                                             .endpoint = *endpoint,
                                             .open_ready = open_ready,
                                             .serial = serial};
      } else {
        held_state->connections.emplace(
            identity, State::Connection{.channel = *channel,
                                        .endpoint = *endpoint,
                                        .open_ready = open_ready,
                                        .serial = serial});
      }
    }
  }
  if (server_stopped) {
    const absl::Status stopped =
        absl::CancelledError("Signalling server stopped");
    open_ready.SetStatus(stopped).IgnoreError();
    (void)(*channel)->ResetCallbacks();
    (void)(*channel)->Close();
    (void)(*endpoint)->Close();
    return a11::FailedTask(stopped);
  }
  if (displaced.open_ready.has_value()) {
    displaced.open_ready
        ->SetStatus(absl::CancelledError("Signalling WebSocket disconnected"))
        .IgnoreError();
  }
  if (displaced.channel != nullptr) {
    (void)displaced.channel->ResetCallbacks();
    (void)displaced.channel->Close();
  }
  if (displaced.endpoint != nullptr) {
    (void)displaced.endpoint->Close();
  }
  validation = (*channel)->Open();
  if (!validation.ok()) {
    open_ready.SetStatus(validation).IgnoreError();
    Remove(held_state, identity, serial);
    return a11::FailedTask(validation);
  }
  bool still_registered = false;
  {
    thread::MutexLock lock(&held_state->mu);
    const auto found = held_state->connections.find(identity);
    still_registered = held_state->running &&
                       found != held_state->connections.end() &&
                       found->second.serial == serial;
  }
  if (!still_registered) {
    const absl::Status disconnected =
        absl::CancelledError("Signalling WebSocket disconnected");
    open_ready.SetStatus(disconnected).IgnoreError();
    (void)(*channel)->ResetCallbacks();
    (void)(*channel)->Close();
    (void)(*endpoint)->Close();
    return a11::FailedTask(disconnected);
  }
  a11::ResolveTask(&open_ready, absl::OkStatus()).IgnoreError();
  return a11::ReadyTask();
}

absl::Status WebSocketSignallingServer::Disconnect(std::string_view identity) {
  const std::string name(identity);
  {
    thread::MutexLock lock(&state()->mu);
    if (state()->connections.find(name) == state()->connections.end()) {
      return absl::NotFoundError(
          absl::StrCat("No signalling connection for ", name));
    }
  }
  Remove(state()->SharedSelf(), name);
  return absl::OkStatus();
}

void WebSocketSignallingServer::Remove(const std::shared_ptr<State>& state,
                                       const std::string& identity,
                                       std::uint64_t only, bool report) {
  State::Connection connection;
  {
    thread::MutexLock lock(&state->mu);
    const auto found = state->connections.find(identity);
    if (found == state->connections.end()) {
      return;
    }
    if (only != 0 && found->second.serial != only) {
      return;
    }
    connection = std::move(found->second);
    state->connections.erase(found);
  }
  if (connection.open_ready.has_value()) {
    connection.open_ready
        ->SetStatus(absl::CancelledError("Signalling WebSocket disconnected"))
        .IgnoreError();
  }
  if (connection.channel != nullptr) {
    (void)connection.channel->ResetCallbacks();
    (void)connection.channel->Close();
  }
  if (connection.endpoint != nullptr) {
    (void)connection.endpoint->Close();
  }
  if (report && state->options.on_departed) {
    state->options.on_departed(identity);
  }
}

absl::Status WebSocketSignallingServer::Stop() {
  absl::flat_hash_map<std::string, State::Connection> connections;
  std::shared_ptr<Http2Server> server;
  {
    thread::MutexLock lock(&state()->mu);
    if (!state()->running) {
      return absl::OkStatus();
    }
    state()->running = false;
    connections.swap(state()->connections);
    server = std::move(state()->server);
  }
  for (auto& [identity, connection] : connections) {
    (void)identity;
    if (connection.open_ready.has_value()) {
      connection.open_ready
          ->SetStatus(absl::CancelledError("Signalling server stopped"))
          .IgnoreError();
    }
    if (connection.channel != nullptr) {
      (void)connection.channel->ResetCallbacks();
      (void)connection.channel->Close();
    }
    if (connection.endpoint != nullptr) {
      (void)connection.endpoint->Close();
    }
  }
  return server == nullptr ? absl::OkStatus() : server->Stop();
}

std::uint16_t WebSocketSignallingServer::port() const {
  thread::MutexLock lock(&state()->mu);
  return state()->server == nullptr ? 0 : state()->server->port();
}

bool WebSocketSignallingServer::running() const {
  thread::MutexLock lock(&state()->mu);
  return state()->running && state()->server != nullptr &&
         state()->server->running();
}

std::shared_ptr<SignallingService> WebSocketSignallingServer::service() const {
  return state()->service;
}

void* absl_nullable WebSocketSignallingServer::GetImpl() const {
  thread::MutexLock lock(&state()->mu);
  return state()->server == nullptr ? nullptr : state()->server->GetImpl();
}

}  // namespace a11::net
