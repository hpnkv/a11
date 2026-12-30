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

#include <atomic>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <thread>

#include <absl/cleanup/cleanup.h>
#include <absl/status/status_macros.h>
#include <absl/strings/numbers.h>
#include <absl/time/clock.h>
#include <gtest/gtest.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>

#include "a11/concurrency/executor.h"
#include "a11/net/http.h"
#include "a11/net/http_sse_wire_stream.h"
#include "a11/net/internal/http_alternatives.h"
#if defined(A11_TEST_WEBRTC)
#include "a11/net/websocket_signalling.h"
#endif
#include "a11/net/websocket_wire_stream.h"
#include "a11/net/wire_stream_with_recv.h"
#include "thread/concurrency.h"
#include "test_root.h"

namespace a11::net {
namespace {
Http2Options Http3Options(bool server) {
  Http2Options options;
  options.enable_h3 = true;
  options.client_preference = Http2Options::ProtocolPreference::kHttp3;
  options.http3_connect_timeout = absl::Seconds(5);
  options.deadline = absl::Now() + absl::Seconds(15);
  options.tls.enabled = true;
  std::filesystem::path path = a11::tests::CppSourceRoot() / "tests/testdata";
  if (server) {
    options.tls.certificate_pem_file = (path / "localhost-cert.pem").string();
    options.tls.key_pem_file = (path / "localhost-key.pem").string();
  } else {
    options.tls.ca_certificate_pem_file =
        (path / "localhost-cert.pem").string();
  }
  return options;
}

struct SseRecorder {
  thread::Mutex mu;
  std::vector<data::WireMessage> messages;
  bool half_closed = false;
  a11::Promise<a11::Unit> done_promise;
};

OnMessage RecordMessages(const std::shared_ptr<SseRecorder>& recorder) {
  return [recorder](std::optional<data::WireMessage> message) {
    thread::MutexLock lock(&recorder->mu);
    if (message.has_value()) {
      recorder->messages.push_back(std::move(*message));
    } else {
      recorder->half_closed = true;
    }
    return a11::ReadyTask();
  };
}

OnDone RecordDone(const std::shared_ptr<SseRecorder>& recorder) {
  return [recorder]() {
    (void)recorder->done_promise.SetValue(a11::Unit{});
    return a11::ReadyTask();
  };
}

HttpOptions AutomaticOptions() {
  auto options = Http3Options(false);
  options.enable_h3 = false;
  options.client_preference = HttpOptions::ProtocolPreference::kAuto;
  return options;
}

#if defined(A11_TEST_WEBRTC)
TEST(Http3Test, QuicOnlySignallingServerRoutesMessages) {
  auto service = SignallingService::Create();
  WebSocketSignallingServerOptions options;
  options.http2_options = Http3Options(true);
  options.http2_options.enable_h2 = false;
  options.http2_options.enable_http1 = false;
  auto server = WebSocketSignallingServer::Create(service, options);
  ASSERT_TRUE(server.ok()) << server.status();
  const absl::Cleanup stop = [&] {
    (*server)->Stop().IgnoreError();
  };
  auto delivered = std::make_shared<Promise<SignallingMessage>>();
  auto receiver =
      service->Connect("receiver", [delivered](SignallingMessage message) {
        delivered->SetValue(std::move(message)).IgnoreError();
        return ReadyTask();
      });
  ASSERT_TRUE(receiver.ok()) << receiver.status();
  WebSocketSignallingClientOptions client_options;
  client_options.http2_options = AutomaticOptions();
  client_options.deadline = absl::Now() + absl::Seconds(5);
  auto client = WebSocketSignallingClient::Connect(
                    "wss://127.0.0.1:" + std::to_string((*server)->port()),
                    "client", {}, client_options)
                    .Await(client_options.deadline);
  ASSERT_TRUE(client.ok()) << client.status();
  ASSERT_TRUE(
      (*client)
          ->Send(SignallingMessage{
              .type = SignallingMessageType::kCandidate,
              .recipient = "receiver",
              .candidate = "candidate:1 1 UDP 1 127.0.0.1 1234 typ host",
              .mid = "0"})
          .ok());
  auto message = delivered->future().Await(client_options.deadline);
  ASSERT_TRUE(message.ok()) << message.status();
  EXPECT_EQ(message->sender, "client");
  EXPECT_EQ(message->recipient, "receiver");
  EXPECT_EQ(message->mid, "0");
  EXPECT_TRUE((*client)->Close().ok());
}
#endif

TEST(Http3Test, UrlDiscoversQuicAndPreservesOriginAuthority) {
  auto quic_options = Http3Options(true);
  quic_options.enable_h2 = false;
  quic_options.enable_http1 = false;
  auto quic = HttpServer::Create(
      "127.0.0.1", 0,
      [](HttpRequest request, auto response) {
        auto status = response->SendResponse(
            200, {},
            request.authority + "|" +
                GetHttpHeader(request.headers, "alt-used").value_or(""));
        return status.ok() ? ReadyTask() : FailedTask(status);
      },
      quic_options);
  ASSERT_TRUE(quic.ok()) << quic.status();
  auto tcp_options = Http3Options(true);
  tcp_options.enable_h3 = false;
  tcp_options.client_preference = HttpOptions::ProtocolPreference::kAuto;
  auto tcp = HttpServer::Create(
      "127.0.0.1", 0,
      [port = (*quic)->port()](HttpRequest, auto response) {
        auto status = response->SendResponse(
            200, {{"alt-svc", "h3=\":" + std::to_string(port) + "\"; ma=60"}},
            "tcp");
        return status.ok() ? ReadyTask() : FailedTask(status);
      },
      tcp_options);
  ASSERT_TRUE(tcp.ok()) << tcp.status();
  const absl::Cleanup stop = [&] {
    (*tcp)->Stop().IgnoreError();
    (*quic)->Stop().IgnoreError();
  };
  const auto origin = "127.0.0.1:" + std::to_string((*tcp)->port());
  auto options = AutomaticOptions();
  auto first = HttpClient::ConnectUrl("https://" + origin, options)
                   .Await(options.deadline);
  ASSERT_TRUE(first.ok()) << first.status();
  EXPECT_EQ((*first)->protocol(), "h2");
  ASSERT_TRUE(
      (*first)->Request("GET", "/discover").Await(options.deadline).ok());
  (*first)->Close().IgnoreError();
  auto second = HttpClient::ConnectUrl("wss://" + origin + "/wire", options)
                    .Await(options.deadline);
  ASSERT_TRUE(second.ok()) << second.status();
  EXPECT_EQ((*second)->protocol(), "h3");
  EXPECT_EQ((*second)->port(), (*tcp)->port());
  auto result = (*second)->Request("GET", "/origin").Await(options.deadline);
  ASSERT_TRUE(result.ok()) << result.status();
  EXPECT_EQ(result->body,
            origin + "|127.0.0.1:" + std::to_string((*quic)->port()));
  (*second)->Close().IgnoreError();
  options.discover_http3 = false;
  auto pinned = HttpClient::ConnectUrl("https://" + origin, options)
                    .Await(options.deadline);
  ASSERT_TRUE(pinned.ok()) << pinned.status();
  EXPECT_EQ((*pinned)->protocol(), "h2");
  (*pinned)->Close().IgnoreError();
}

TEST(Http3Test, ServerAdvertisesQuicAndUrlUsesIt) {
  auto server = HttpServer::Create(
      "127.0.0.1", 0,
      [](HttpRequest, auto response) {
        auto status = response->SendResponse(200, {}, "automatic");
        return status.ok() ? ReadyTask() : FailedTask(status);
      },
      Http3Options(true));
  ASSERT_TRUE(server.ok()) << server.status();
  const absl::Cleanup stop = [&] {
    (*server)->Stop().IgnoreError();
  };
  auto options = AutomaticOptions();
  auto url = "https://127.0.0.1:" + std::to_string((*server)->port());
  auto first = HttpClient::ConnectUrl(url, options).Await(options.deadline);
  ASSERT_TRUE(first.ok()) << first.status();
  auto reply = (*first)->Request("GET", "/").Await(options.deadline);
  ASSERT_TRUE(reply.ok()) << reply.status();
  EXPECT_TRUE(GetHttpHeader(reply->head.headers, "alt-svc").has_value());
  (*first)->Close().IgnoreError();
  auto second = HttpClient::ConnectUrl(url, options).Await(options.deadline);
  ASSERT_TRUE(second.ok()) << second.status();
  EXPECT_EQ((*second)->protocol(), "h3");
  (*second)->Close().IgnoreError();
}

TEST(Http3Test, AlternativeCacheHonorsTlsExpiryClearAndBackoff) {
  auto options = AutomaticOptions();
  const std::string host = "cache-test.invalid";
  internal::RememberHttpAlternative(host, 443, options,
                                    {{"alt-svc", "h3=\":8443\"; ma=60"}});
  EXPECT_EQ(internal::FindHttpAlternative(host, 443, options), 8443);
  auto insecure = options;
  insecure.tls.verify_peer = false;
  EXPECT_FALSE(internal::FindHttpAlternative(host, 443, insecure));
  internal::ForgetHttpAlternative(host, 443, options);
  EXPECT_FALSE(internal::FindHttpAlternative(host, 443, options));
  internal::RememberHttpAlternative(host, 443, options,
                                    {{"alt-svc", "h3=\":8443\"; ma=60"}});
  EXPECT_FALSE(internal::FindHttpAlternative(host, 443, options));
  internal::RememberHttpAlternative(host, 443, options, {{"alt-svc", "clear"}});
  EXPECT_FALSE(internal::FindHttpAlternative(host, 443, options));
  internal::RememberHttpAlternative(
      host, 443, options, {{"alt-svc", "h3=\":8443\"; ma=10"}, {"age", "20"}});
  EXPECT_FALSE(internal::FindHttpAlternative(host, 443, options));
  internal::RememberHttpAlternative(
      host, 443, options, {{"alt-svc", "h3=\"other.invalid:8443\"; ma=60"}});
  EXPECT_FALSE(internal::FindHttpAlternative(host, 443, options));
  auto plain = options;
  plain.tls.enabled = false;
  internal::RememberHttpAlternative(host, 443, plain,
                                    {{"alt-svc", "h3=\":8443\"; ma=60"}});
  EXPECT_FALSE(internal::FindHttpAlternative(host, 443, options));
}

TEST(Http3Test, ResponseCallbacksCanOpenAndCloseStreams) {
  auto server = HttpServer::Create(
      "127.0.0.1", 0,
      [](HttpRequest, auto writer) {
        auto status = writer->SendResponse(200, {}, "callback");
        return status.ok() ? ReadyTask() : FailedTask(status);
      },
      Http3Options(true));
  ASSERT_TRUE(server.ok()) << server.status();
  const absl::Cleanup stop = [&] {
    (*server)->Stop().IgnoreError();
  };
  auto options = Http3Options(false);
  auto client = HttpClient::Connect("127.0.0.1", (*server)->port(), options)
                    .Await(options.deadline);
  ASSERT_TRUE(client.ok()) << client.status();
  auto first = (*client)->RequestStream("GET", "/first");
  ASSERT_TRUE(first.ok()) << first.status();
  auto next = std::make_shared<Promise<std::shared_ptr<HttpResponseStream>>>();
  (*first)->Headers().OnReady([client = *client, next](const auto& headers) {
    if (!headers.ok()) {
      next->SetStatus(headers.status()).IgnoreError();
    } else {
      next->SetResult(client->RequestStream("GET", "/nested")).IgnoreError();
    }
  });
  auto second = next->future().Await(options.deadline);
  ASSERT_TRUE(second.ok()) << second.status();
  ASSERT_TRUE((*second)->Headers().Await(options.deadline).ok());
  ASSERT_TRUE((*second)->Done().Await(options.deadline).ok());
  auto third = (*client)->RequestStream("GET", "/close");
  ASSERT_TRUE(third.ok()) << third.status();
  (*third)->Headers().OnReady(
      [client = *client](const auto&) { client->Close().IgnoreError(); });
  const auto completed = (*third)->Done().Await(options.deadline);
  EXPECT_FALSE(absl::IsDeadlineExceeded(completed.status()));
  EXPECT_FALSE((*client)->connected());
}

TEST(Http3Test, MultipleConnectionsShareTheQuicListener) {
  auto server = HttpServer::Create(
      "127.0.0.1", 0,
      [](HttpRequest request, auto writer) {
        auto status = writer->SendResponse(200, {}, request.body);
        return status.ok() ? ReadyTask() : FailedTask(status);
      },
      Http3Options(true));
  ASSERT_TRUE(server.ok()) << server.status();
  const absl::Cleanup stop = [&] {
    (*server)->Stop().IgnoreError();
  };
  auto options = Http3Options(false);
  std::vector<Future<std::shared_ptr<HttpClient>>> connections;
  for (int i = 0; i < 8; ++i) {
    connections.push_back(
        HttpClient::Connect("127.0.0.1", (*server)->port(), options));
  }
  std::vector<std::shared_ptr<HttpClient>> clients;
  std::vector<Future<HttpResponse>> responses;
  for (auto& connecting : connections) {
    auto client = connecting.Await(options.deadline);
    ASSERT_TRUE(client.ok()) << client.status();
    clients.push_back(*client);
    responses.push_back(
        (*client)->Request("POST", "/echo", {}, std::string(131072, 'x')));
  }
  for (auto& response : responses) {
    auto result = response.Await(options.deadline);
    ASSERT_TRUE(result.ok()) << result.status();
    EXPECT_EQ(result->body, std::string(131072, 'x'));
  }
  for (auto& client : clients) {
    client->Close().IgnoreError();
  }
}

TEST(Http3Test, FailedDiscoveredAlternativeFallsBackWithoutReplayingPosts) {
  auto server_options = Http3Options(true);
  server_options.enable_h3 = false;
  server_options.client_preference = HttpOptions::ProtocolPreference::kAuto;
  std::atomic<int> requests{0};
  auto server = HttpServer::Create(
      "127.0.0.1", 0,
      [&requests](HttpRequest, auto response) {
        ++requests;
        auto status = response->SendResponse(
            200, {{"alt-svc", "h3=\":1\"; ma=60"}}, "once");
        return status.ok() ? ReadyTask() : FailedTask(status);
      },
      server_options);
  ASSERT_TRUE(server.ok()) << server.status();
  const absl::Cleanup stop = [&] {
    (*server)->Stop().IgnoreError();
  };
  auto options = AutomaticOptions();
  options.http3_connect_timeout = absl::Milliseconds(30);
  internal::RememberHttpAlternative("127.0.0.1", (*server)->port(), options,
                                    {{"alt-svc", "h3=\":1\"; ma=60"}});
  for (int i = 0; i < 2; ++i) {
    auto client =
        HttpClient::ConnectUrl(
            "https://127.0.0.1:" + std::to_string((*server)->port()), options)
            .Await(options.deadline);
    ASSERT_TRUE(client.ok()) << client.status();
    EXPECT_EQ((*client)->protocol(), "h2");
    auto response = (*client)
                        ->Request("POST", "/once", {}, "action")
                        .Await(options.deadline);
    ASSERT_TRUE(response.ok()) << response.status();
    EXPECT_EQ(response->body, "once");
    EXPECT_FALSE(
        internal::FindHttpAlternative("127.0.0.1", (*server)->port(), options));
    (*client)->Close().IgnoreError();
  }
  EXPECT_EQ(requests.load(), 2);
}

TEST(Http3Test, RequestBodyCancellationWakesReaders) {
  auto server_options = Http3Options(true);
  server_options.stream_request_body = [](auto, auto, const auto&) {
    return true;
  };
  auto cancelled = std::make_shared<Promise<Unit>>();
  auto server = HttpServer::Create(
      "127.0.0.1", 0,
      [cancelled](HttpRequest request, auto response) {
        if (request.path == "/ok") {
          auto status = response->SendResponse(200, {}, "alive");
          return status.ok() ? ReadyTask() : FailedTask(status);
        }
        response->DeferResponse();
        auto reading = request.body_stream->Read();
        auto status = request.body_stream->Cancel(
            absl::CancelledError("test cancellation"));
        if (!status.ok()) {
          return FailedTask(status);
        }
        const auto result = reading.Await(absl::Now() + absl::Seconds(2));
        if (!absl::IsCancelled(result.status())) {
          return FailedTask(
              absl::InternalError("Body cancellation did not wake reader"));
        }
        cancelled->SetValue(Unit{}).IgnoreError();
        return ReadyTask();
      },
      server_options);
  ASSERT_TRUE(server.ok()) << server.status();
  const absl::Cleanup stop = [&] {
    (*server)->Stop().IgnoreError();
  };
  auto options = Http3Options(false);
  auto client = HttpClient::Connect("127.0.0.1", (*server)->port(), options)
                    .Await(options.deadline);
  ASSERT_TRUE(client.ok()) << client.status();
  auto stream = (*client)->RequestStreamingBody("POST", "/cancel");
  ASSERT_TRUE(stream.ok()) << stream.status();
  ASSERT_TRUE(cancelled->future().Await(options.deadline).ok());
  auto reply = (*client)->Request("GET", "/ok").Await(options.deadline);
  ASSERT_TRUE(reply.ok()) << reply.status();
  EXPECT_EQ(reply->body, "alive");
  (*client)->Close().IgnoreError();
}

TEST(Http3Test, QuicOnlyServer) {
  auto options = Http3Options(true);
  options.enable_h2 = false;
  options.enable_h2c = false;
  options.enable_http1 = false;
  auto server = HttpServer::Create(
      "127.0.0.1", 0,
      [](HttpRequest, std::shared_ptr<HttpResponseWriter> response) {
        auto status = response->SendResponse(200, {}, "quic only");
        return status.ok() ? ReadyTask() : FailedTask(status);
      },
      options);
  ASSERT_TRUE(server.ok()) << server.status();
  ASSERT_NE((*server)->port(), 0);
  auto client_options = Http3Options(false);
  auto client =
      HttpClient::Connect("127.0.0.1", (*server)->port(), client_options)
          .Await(client_options.deadline);
  ASSERT_TRUE(client.ok()) << client.status();
  auto response = (*client)->Request("GET", "/").Await(client_options.deadline);
  ASSERT_TRUE(response.ok()) << response.status();
  EXPECT_EQ(response->body, "quic only");
  (*client)->Close().IgnoreError();
  (*server)->Stop().IgnoreError();
}

TEST(Http3Test, PendingWritesAndBufferedBodiesAreBounded) {
  auto server = HttpServer::Create(
      "127.0.0.1", 0,
      [](HttpRequest, std::shared_ptr<HttpResponseWriter> response) {
        response->DeferResponse();
        return ReadyTask();
      },
      Http3Options(true));
  ASSERT_TRUE(server.ok()) << server.status();
  auto options = Http3Options(false);
  options.http3_max_pending_write_bytes = 1024;
  auto client = HttpClient::Connect("127.0.0.1", (*server)->port(), options)
                    .Await(options.deadline);
  ASSERT_TRUE(client.ok()) << client.status();
  const absl::Cleanup stop = [&] {
    (*client)->Close().IgnoreError();
    (*server)->Stop().IgnoreError();
  };
  auto response = (*client)->RequestStream("POST", "/too-large", {},
                                           std::string(1025, 'x'));
  EXPECT_FALSE(response.ok());
  auto streaming = (*client)->RequestStreamingBody("POST", "/stream");
  ASSERT_TRUE(streaming.ok()) << streaming.status();
  EXPECT_TRUE(
      absl::IsResourceExhausted((*streaming)->Write(std::string(1025, 'x'))));
  EXPECT_TRUE((*streaming)->Abort().ok());
}

TEST(Http3Test, VerifiedBufferedRequest) {
  auto server = Http2Server::Create(
      "127.0.0.1", 0,
      [](HttpRequest request, std::shared_ptr<Http2ResponseWriter> response) {
        auto status = response->SendResponse(200, {{"x-protocol", "h3"}},
                                             request.body + request.path);
        return status.ok() ? a11::ReadyTask() : a11::FailedTask(status);
      },
      Http3Options(true));
  ASSERT_TRUE(server.ok()) << server.status();
  auto options = Http3Options(false);
  auto client = Http2Client::Connect("127.0.0.1", (*server)->port(), options)
                    .Await(options.deadline);
  ASSERT_TRUE(client.ok()) << client.status();
  EXPECT_TRUE((*client)->secure());
  EXPECT_TRUE((*client)->multiplexed());
  auto response =
      (*client)->Request("POST", "/echo", {}, "hello").Await(options.deadline);
  ASSERT_TRUE(response.ok()) << response.status();
  EXPECT_EQ(response->head.status, 200);
  EXPECT_EQ(response->body, "hello/echo");
  EXPECT_TRUE((*client)->Close().ok());
  EXPECT_TRUE((*server)->Stop().ok());
}

TEST(Http3Test, MultiplexesDuplexAndTrailers) {
  auto options = Http3Options(true);
  options.stream_request_body = [](auto, auto, const auto&) {
    return true;
  };
  auto server = HttpServer::Create(
      "127.0.0.1", 0,
      [](HttpRequest request, std::shared_ptr<HttpResponseWriter> response) {
        return SubmitTask([request, response]() -> absl::Status {
          ABSL_RETURN_IF_ERROR(response->SendHeaders(200));
          while (true) {
            ABSL_ASSIGN_OR_RETURN(auto chunk,
                                  request.body_stream->Read().Await());
            if (!chunk) {
              break;
            }
            ABSL_RETURN_IF_ERROR(response->Write(std::move(*chunk)));
          }
          return response->FinishWithTrailers({{"x-complete", "yes"}});
        });
      },
      options);
  ASSERT_TRUE(server.ok()) << server.status();
  auto client_options = Http3Options(false);
  auto client =
      HttpClient::Connect("127.0.0.1", (*server)->port(), client_options)
          .Await(client_options.deadline);
  ASSERT_TRUE(client.ok()) << client.status();
  const absl::Cleanup stop = [&] {
    (*client)->Close().IgnoreError();
    (*server)->Stop().IgnoreError();
  };
  std::vector<std::shared_ptr<HttpDuplexStream>> streams;
  for (int i = 0; i < 16; ++i) {
    auto stream = (*client)->RequestStreamingBody("POST", "/echo");
    ASSERT_TRUE(stream.ok()) << stream.status();
    streams.push_back(*stream);
    ASSERT_TRUE((*stream)->Write("first").ok());
  }
  for (auto& stream : streams) {
    auto head = stream->Headers().Await(client_options.deadline);
    ASSERT_TRUE(head.ok()) << head.status();
    auto chunk = stream->Read().Await(client_options.deadline);
    ASSERT_TRUE(chunk.ok()) << chunk.status();
    ASSERT_TRUE(chunk->has_value());
    EXPECT_EQ(**chunk, "first");
    ASSERT_TRUE(stream->Write("second").ok());
    ASSERT_TRUE(stream->Finish().ok());
    std::string rest;
    while (true) {
      auto next = stream->Read().Await(client_options.deadline);
      ASSERT_TRUE(next.ok()) << next.status();
      if (!*next) {
        break;
      }
      rest += **next;
    }
    EXPECT_EQ(rest, "second");
    auto trailers =
        stream->response()->Trailers().Await(client_options.deadline);
    ASSERT_TRUE(trailers.ok()) << trailers.status();
    EXPECT_EQ(GetHttpHeader(*trailers, "x-complete"), "yes");
  }
}

TEST(Http3Test, SlowReaderDoesNotBlockOtherStream) {
  auto server = HttpServer::Create(
      "127.0.0.1", 0,
      [](HttpRequest, std::shared_ptr<HttpResponseWriter> response) {
        auto status =
            response->SendResponse(200, {}, std::string(256 * 1024, 'x'));
        return status.ok() ? ReadyTask() : FailedTask(status);
      },
      Http3Options(true));
  ASSERT_TRUE(server.ok()) << server.status();
  auto options = Http3Options(false);
  options.max_buffered_response_bytes = 4096;
  auto client = HttpClient::Connect("127.0.0.1", (*server)->port(), options)
                    .Await(options.deadline);
  ASSERT_TRUE(client.ok()) << client.status();
  const absl::Cleanup stop = [&] {
    (*client)->Close().IgnoreError();
    (*server)->Stop().IgnoreError();
  };
  auto slow = (*client)->RequestStream("GET", "/slow");
  ASSERT_TRUE(slow.ok()) << slow.status();
  ASSERT_TRUE((*slow)->Headers().Await(options.deadline).ok());
  auto fast = (*client)->Request("GET", "/fast").Await(options.deadline);
  ASSERT_TRUE(fast.ok()) << fast.status();
  EXPECT_EQ(fast->body.size(), 256 * 1024);
  EXPECT_TRUE((*slow)->Cancel().ok());
  EXPECT_TRUE(
      (*client)->Request("GET", "/after-cancel").Await(options.deadline).ok());
}

TEST(Http3Test, FallsBackBeforeSubmittingApplicationRequest) {
  auto server_options = Http3Options(true);
  server_options.enable_h3 = false;
  server_options.client_preference = HttpOptions::ProtocolPreference::kAuto;
  std::atomic<int> calls{0};
  auto server = HttpServer::Create(
      "127.0.0.1", 0,
      [&calls](HttpRequest, std::shared_ptr<HttpResponseWriter> response) {
        ++calls;
        auto status = response->SendResponse(200, {}, "tcp");
        return status.ok() ? ReadyTask() : FailedTask(status);
      },
      server_options);
  ASSERT_TRUE(server.ok()) << server.status();
  auto options = Http3Options(false);
  options.client_preference = HttpOptions::ProtocolPreference::kAuto;
  options.http3_connect_timeout = absl::Milliseconds(50);
  auto client = HttpClient::Connect("127.0.0.1", (*server)->port(), options)
                    .Await(options.deadline);
  ASSERT_TRUE(client.ok()) << client.status();
  auto response =
      (*client)->Request("POST", "/once", {}, "action").Await(options.deadline);
  ASSERT_TRUE(response.ok()) << response.status();
  EXPECT_EQ(response->body, "tcp");
  EXPECT_EQ(calls.load(), 1);
  (*client)->Close().IgnoreError();
  (*server)->Stop().IgnoreError();
}

TEST(Http3Test, RejectsUntrustedCertificateAndInvalidOptions) {
  auto server = HttpServer::Create(
      "127.0.0.1", 0,
      [](HttpRequest, std::shared_ptr<HttpResponseWriter>) {
        return ReadyTask();
      },
      Http3Options(true));
  ASSERT_TRUE(server.ok()) << server.status();
  auto options = Http3Options(false);
  options.tls.ca_certificate_pem_file.clear();
  EXPECT_FALSE(HttpClient::Connect("127.0.0.1", (*server)->port(), options)
                   .Await(options.deadline)
                   .ok());
  (*server)->Stop().IgnoreError();
  options.tls.enabled = false;
  EXPECT_FALSE(options.Validate().ok());
  options = Http3Options(false);
  options.enable_h3 = false;
  EXPECT_FALSE(options.Validate().ok());
}

TEST(Http3Test, StopWakesPendingReads) {
  auto server = HttpServer::Create(
      "127.0.0.1", 0,
      [](HttpRequest, std::shared_ptr<HttpResponseWriter> response) {
        response->DeferResponse();
        return ReadyTask();
      },
      Http3Options(true));
  ASSERT_TRUE(server.ok()) << server.status();
  auto options = Http3Options(false);
  auto client = HttpClient::Connect("127.0.0.1", (*server)->port(), options)
                    .Await(options.deadline);
  ASSERT_TRUE(client.ok()) << client.status();
  auto stream = (*client)->RequestStream("GET", "/pending");
  ASSERT_TRUE(stream.ok()) << stream.status();
  auto read = (*stream)->Read();
  EXPECT_TRUE((*server)->Stop().ok());
  EXPECT_FALSE(read.Await(options.deadline).ok());
  (*client)->Close().IgnoreError();
}

void ExerciseSseTls(bool automatic) {
  HttpSseOptions server_options;
  server_options.http2_options = Http3Options(true);
  if (automatic) {
    server_options.http2_options.enable_h2 = false;
    server_options.http2_options.enable_http1 = false;
  }
  server_options.http2_options.tls.enabled = true;
  server_options.http2_options.tls.certificate_pem_file =
      Http3Options(true).tls.certificate_pem_file;
  server_options.http2_options.tls.key_pem_file =
      Http3Options(true).tls.key_pem_file;
  auto server = HttpSseServer::Create("127.0.0.1", 0, {}, server_options);
  ASSERT_TRUE(server.ok()) << server.status();

  HttpSseOptions client_options;
  client_options.http2_options =
      automatic ? AutomaticOptions() : Http3Options(false);
  client_options.http2_options.tls.enabled = true;
  client_options.http2_options.tls.ca_certificate_pem_file =
      Http3Options(true).tls.certificate_pem_file;
  auto raw_client = HttpSseClientWireStream::CreateShared(
      "https://127.0.0.1:" + std::to_string((*server)->port()), client_options);
  ASSERT_TRUE(raw_client.ok()) << raw_client.status();
  auto client = WireStreamWithRecv::CreateShared(*raw_client);
  ASSERT_TRUE(client.ok()) << client.status();

  a11::Task client_started = (*client)->Start();
  auto raw_accepted =
      (*server)->WaitForStream().Await(absl::Now() + absl::Seconds(5));
  ASSERT_TRUE(raw_accepted.ok()) << raw_accepted.status();
  auto accepted = WireStreamWithRecv::CreateShared(*raw_accepted);
  ASSERT_TRUE(accepted.ok()) << accepted.status();
  ASSERT_TRUE((*accepted)->Accept().Await(absl::Now() + absl::Seconds(5)).ok());
  ASSERT_TRUE(client_started.Await(absl::Now() + absl::Seconds(5)).ok());

  ASSERT_TRUE((*client)->HalfClose().ok());
  ASSERT_TRUE((*accepted)->HalfClose().ok());
  ASSERT_TRUE((*client)
                  ->DrainOutgoingMessages()
                  .Await(absl::Now() + absl::Seconds(5))
                  .ok());
  ASSERT_TRUE((*accepted)
                  ->DrainOutgoingMessages()
                  .Await(absl::Now() + absl::Seconds(5))
                  .ok());
  auto server_eof =
      (*accepted)->Receive().Await(absl::Now() + absl::Seconds(5));
  ASSERT_TRUE(server_eof.ok()) << server_eof.status();
  EXPECT_FALSE(server_eof->has_value());
  auto client_eof = (*client)->Receive().Await(absl::Now() + absl::Seconds(5));
  ASSERT_TRUE(client_eof.ok()) << client_eof.status();
  EXPECT_FALSE(client_eof->has_value());
  EXPECT_TRUE((*client)->GetStatus().ok()) << (*client)->GetStatus();
  EXPECT_TRUE((*accepted)->GetStatus().ok()) << (*accepted)->GetStatus();
  EXPECT_TRUE((*server)->Stop().ok());
}

TEST(Http3Test, SseTerminalMessagesAndHalfClose) {
  ExerciseSseTls(false);
}

TEST(Http3Test, SseSelectsQuicOnlyServerAutomatically) {
  ExerciseSseTls(true);
}

struct BurstProbe {
  a11::Promise<a11::Unit> first_message;
  a11::Promise<a11::Unit> release;
  a11::Promise<a11::Unit> all_messages;
  a11::Promise<a11::Unit> client_done;
  std::atomic<int> received = 0;
};

void QuicSlowConsumerBurst(bool abort, size_t message_budget = 2,
                           bool automatic = false) {
  a11::Promise<std::shared_ptr<WebSocketWireStream>> accepted;
  const auto probe = std::make_shared<BurstProbe>();
  const auto gate = probe->release.future();
  WebSocketServerOptions options;
  options.http2_options = Http3Options(true);
  if (automatic) {
    options.http2_options.enable_h2 = false;
    options.http2_options.enable_http1 = false;
  }
  options.port = 0;
  options.bind_address = "127.0.0.1";
  options.stream_options.max_buffered_incoming_messages = message_budget;
  options.stream_options.max_buffered_incoming_bytes = 12 * 1024;
  auto server = WebSocketWireServer::Create(
      [&accepted, probe,
       gate](const std::shared_ptr<WebSocketWireStream>& stream) {
        (void)accepted.SetValue(stream);
        return stream->Accept(
            [probe, gate](std::optional<data::WireMessage> message) {
              if (!message) {
                return a11::ReadyTask();
              }
              const auto count = probe->received.fetch_add(1);
              EXPECT_EQ(message->node_fragments.size(), 1);
              if (message->node_fragments.size() == 1) {
                const auto& fragment = message->node_fragments.front();
                EXPECT_EQ(fragment.seq, static_cast<std::uint32_t>(count));
                const auto chunk = fragment.GetChunk();
                EXPECT_TRUE(chunk.ok()) << chunk.status();
                if (chunk.ok()) {
                  EXPECT_EQ((*chunk)->data, std::string(4096, 'x'));
                }
              }
              if (count == 0) {
                (void)probe->first_message.SetValue(a11::Unit{});
                return gate;
              }
              if (count == 127) {
                (void)probe->all_messages.SetValue(a11::Unit{});
              }
              return a11::ReadyTask();
            },
            [] { return a11::ReadyTask(); });
      },
      options);
  ASSERT_TRUE(server.ok()) << server.status();
  const absl::Cleanup cleanup = [&] {
    (void)probe->release.SetValue(a11::Unit{});
    (void)(*server)->Stop();
  };
  const auto port = (*server)->port();
  ASSERT_TRUE(port.ok()) << port.status();
  WebSocketClientOptions client_options;
  client_options.http2_options =
      automatic ? AutomaticOptions() : Http3Options(false);
  auto client = WebSocketWireStream::CreateClient(
      "wss://127.0.0.1:" + std::to_string(*port) + "/a11", {}, client_options);
  ASSERT_TRUE(client.ok()) << client.status();
  const absl::Cleanup disconnect = [&] {
    (void)(*client)->Abort(absl::CancelledError("Test complete"));
  };
  ASSERT_TRUE(
      (*client)
          ->Start(
              [](std::optional<data::WireMessage>) { return a11::ReadyTask(); },
              [probe] {
                (void)probe->client_done.SetValue(a11::Unit{});
                return a11::ReadyTask();
              })
          .Await(absl::Now() + absl::Seconds(5))
          .ok());
  const auto peer = accepted.future().Await(absl::Now() + absl::Seconds(5));
  ASSERT_TRUE(peer.ok()) << peer.status();
  for (int i = 0; i < 128; ++i) {
    data::WireMessage message{
        .node_fragments = {{.id = "burst",
                            .data = data::Chunk{.data = std::string(4096, 'x')},
                            .seq = static_cast<std::uint32_t>(i),
                            .continued = false}}};
    ASSERT_TRUE((*client)->Send(std::move(message)).ok());
    if (i == 0) {
      ASSERT_TRUE(probe->first_message.future()
                      .Await(absl::Now() + absl::Seconds(5))
                      .ok());
    }
  }
  ASSERT_TRUE(
      probe->first_message.future().Await(absl::Now() + absl::Seconds(5)).ok());
  // The first callback remains blocked while the transport receives the burst.
  thread::SleepFor(absl::Milliseconds(100));
  EXPECT_EQ(probe->received.load(), 1);
  if (abort) {
    ASSERT_TRUE((*peer)->Abort(absl::CancelledError("Reader closed")).ok());
    (void)probe->release.SetValue(a11::Unit{});
    const auto done =
        probe->client_done.future().Await(absl::Now() + absl::Seconds(5));
    EXPECT_TRUE(done.ok()) << done.status();
    EXPECT_FALSE((*client)->GetStatus().ok());
    return;
  }
  EXPECT_TRUE((*peer)->GetStatus().ok()) << (*peer)->GetStatus();
  (void)probe->release.SetValue(a11::Unit{});
  const auto complete =
      probe->all_messages.future().Await(absl::Now() + absl::Seconds(5));
  EXPECT_TRUE(complete.ok()) << complete.status();
  EXPECT_EQ(probe->received.load(), 128);
}

TEST(Http3Test, WebSocketSelectsQuicOnlyServerAutomatically) {
  QuicSlowConsumerBurst(false, 2, true);
}

TEST(Http3Test, WebSocketSlowConsumerBurst) {
  QuicSlowConsumerBurst(false);
}

TEST(Http3Test, WebSocketAbortWakesBlockedConsumer) {
  QuicSlowConsumerBurst(true);
}

class Http3OutboundDeliveryTest
    : public testing::TestWithParam<SseOutboundDelivery> {};

TEST_P(Http3OutboundDeliveryTest, DeliversEveryMessageBeforeTheHalfClose) {
  constexpr int kMessages = 64;
  HttpSseOptions client_options;
  client_options.http2_options = Http3Options(false);
  client_options.outbound = GetParam();
  client_options.max_concurrent_posts = 8;

  HttpSseOptions server_options;
  server_options.http2_options = Http3Options(true);
  auto server = HttpSseServer::Create("127.0.0.1", 0, {}, server_options);
  ASSERT_TRUE(server.ok()) << server.status();
  auto client = HttpSseClientWireStream::CreateShared(
      "https://127.0.0.1:" + std::to_string((*server)->port()), client_options,
      nullptr, HttpHeaders{{"X-Client", "native"}});
  ASSERT_TRUE(client.ok()) << client.status();

  auto client_recorder = std::make_shared<SseRecorder>();
  a11::Task client_started = (*client)->Start(RecordMessages(client_recorder),
                                              RecordDone(client_recorder));
  auto accepted =
      (*server)->WaitForStream().Await(absl::Now() + absl::Seconds(5));
  ASSERT_TRUE(accepted.ok()) << accepted.status();
  auto server_recorder = std::make_shared<SseRecorder>();
  a11::Task server_started = (*accepted)->Accept(
      RecordMessages(server_recorder), RecordDone(server_recorder));
  ASSERT_TRUE(server_started.Await(absl::Now() + absl::Seconds(10)).ok());
  ASSERT_TRUE(client_started.Await(absl::Now() + absl::Seconds(10)).ok());
  EXPECT_EQ((*client)->outbound_delivery(), GetParam());

  for (int index = 0; index < kMessages; ++index) {
    data::WireMessage message;
    message.node_fragments.push_back(data::NodeFragment{
        .id = std::to_string(index), .data = data::Chunk{.data = "payload"}});
    ASSERT_TRUE((*client)->Send(message).ok()) << index;
  }
  ASSERT_TRUE((*client)->HalfClose({{"client-trailer", "done"}}).ok());
  ASSERT_TRUE((*accepted)->HalfClose({{"server-trailer", "done"}}).ok());
  ASSERT_TRUE((*client)
                  ->DrainOutgoingMessages()
                  .Await(absl::Now() + absl::Seconds(20))
                  .ok());
  ASSERT_TRUE((*accepted)
                  ->DrainOutgoingMessages()
                  .Await(absl::Now() + absl::Seconds(20))
                  .ok());
  ASSERT_TRUE(server_recorder->done_promise.future()
                  .Await(absl::Now() + absl::Seconds(20))
                  .ok());

  thread::MutexLock lock(&server_recorder->mu);
  // Not "in order": WireMessages carry none, and concurrent POSTs are free to
  // land in any order.
  size_t fragments = 0;
  std::vector<bool> seen(kMessages, false);
  for (const data::WireMessage& message : server_recorder->messages) {
    fragments += message.node_fragments.size();
    for (const data::NodeFragment& fragment : message.node_fragments) {
      int index = -1;
      ASSERT_TRUE(absl::SimpleAtoi(fragment.id, &index)) << fragment.id;
      ASSERT_GE(index, 0);
      ASSERT_LT(index, kMessages);
      const auto at = static_cast<size_t>(index);
      EXPECT_FALSE(seen[at]) << "message " << index << " arrived twice";
      seen[at] = true;
    }
    // The request headers reach every message, whether they were sent once per
    // POST or once for the whole stream.
    EXPECT_EQ(message.headers.at("x-a11-http-x-client"), "native");
  }
  EXPECT_EQ(fragments, kMessages);
  EXPECT_TRUE(server_recorder->half_closed);
  EXPECT_EQ((*accepted)->GetTrailers()->at("client-trailer"), "done");
  EXPECT_TRUE((*server)->Stop().ok());
}

INSTANTIATE_TEST_SUITE_P(
    Delivery, Http3OutboundDeliveryTest,
    testing::Values(SseOutboundDelivery::kPost, SseOutboundDelivery::kStream),
    [](const testing::TestParamInfo<SseOutboundDelivery>& param) {
      return param.param == SseOutboundDelivery::kPost ? "ConcurrentPosts"
                                                       : "StreamedBody";
    });

// Streamed delivery over HTTP/1.1, where the body is a chunked one and the
// connect request already owns its connection -- so the upload has to get one
// of its own.
bool WriteSelfSignedCertAndKey(const std::filesystem::path& cert_path,
                               const std::filesystem::path& key_path,
                               long serial_number, const char* common_name) {
  std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> pkey(
      EVP_EC_gen("P-256"), &EVP_PKEY_free);
  if (pkey == nullptr) {
    return false;
  }
  std::unique_ptr<X509, decltype(&X509_free)> x509(X509_new(), &X509_free);
  if (x509 == nullptr) {
    return false;
  }
  if (X509_set_version(x509.get(), 2) != 1 ||
      ASN1_INTEGER_set(X509_get_serialNumber(x509.get()), serial_number) != 1 ||
      X509_gmtime_adj(X509_getm_notBefore(x509.get()), -60) == nullptr ||
      X509_gmtime_adj(X509_getm_notAfter(x509.get()), 3600) == nullptr ||
      X509_set_pubkey(x509.get(), pkey.get()) != 1) {
    return false;
  }
  X509_NAME* name = X509_get_subject_name(x509.get());
  if (name == nullptr ||
      X509_NAME_add_entry_by_txt(
          name, "CN", MBSTRING_ASC,
          reinterpret_cast<const unsigned char*>(common_name), -1, -1, 0) !=
          1 ||
      X509_set_issuer_name(x509.get(), name) != 1) {
    return false;
  }
  X509V3_CTX ctx;
  X509V3_set_ctx_nodb(&ctx);
  X509V3_set_ctx(&ctx, x509.get(), x509.get(), nullptr, nullptr, 0);
  auto add_ext = [&](int nid, const char* value) -> bool {
    std::unique_ptr<X509_EXTENSION, decltype(&X509_EXTENSION_free)> ext(
        X509V3_EXT_conf_nid(nullptr, &ctx, nid, value), &X509_EXTENSION_free);
    return ext != nullptr && X509_add_ext(x509.get(), ext.get(), -1) == 1;
  };
  if (!add_ext(NID_basic_constraints, "critical,CA:TRUE") ||
      !add_ext(NID_subject_alt_name, "DNS:localhost,IP:127.0.0.1")) {
    return false;
  }
  if (X509_sign(x509.get(), pkey.get(), EVP_sha256()) == 0) {
    return false;
  }

  std::unique_ptr<FILE, decltype(&std::fclose)> cert_fp(
      std::fopen(cert_path.string().c_str(), "wb"), &std::fclose);
  std::unique_ptr<FILE, decltype(&std::fclose)> key_fp(
      std::fopen(key_path.string().c_str(), "wb"), &std::fclose);
  if (cert_fp == nullptr || key_fp == nullptr) {
    return false;
  }
  return PEM_write_X509(cert_fp.get(), x509.get()) == 1 &&
         PEM_write_PrivateKey(key_fp.get(), pkey.get(), nullptr, nullptr, 0,
                              nullptr, nullptr) == 1;
}

TEST(Http3Test, ReloadTlsSwapsCertificatesLiveForHttp2AndHttp3) {
  std::error_code ec;
  const std::filesystem::path tmp_dir =
      std::filesystem::temp_directory_path(ec) /
      ("a11_tls_reload_test_" +
       std::to_string(absl::ToUnixNanos(absl::Now())));
  ASSERT_FALSE(ec);
  ASSERT_TRUE(std::filesystem::create_directories(tmp_dir, ec)) << ec.message();
  const absl::Cleanup remove_tmp = [&] {
    std::error_code rm_ec;
    std::filesystem::remove_all(tmp_dir, rm_ec);
  };

  const std::filesystem::path cert_a = tmp_dir / "cert_a.pem";
  const std::filesystem::path key_a = tmp_dir / "key_a.pem";
  const std::filesystem::path cert_b = tmp_dir / "cert_b.pem";
  const std::filesystem::path key_b = tmp_dir / "key_b.pem";
  const std::filesystem::path corrupt = tmp_dir / "corrupt.pem";

  ASSERT_TRUE(WriteSelfSignedCertAndKey(cert_a, key_a, 1001, "cert-a"));
  ASSERT_TRUE(WriteSelfSignedCertAndKey(cert_b, key_b, 2002, "cert-b"));
  {
    std::ofstream out(corrupt, std::ios::binary);
    out << "-----BEGIN CERTIFICATE-----\nnot-valid-pem\n";
  }

  Http2Options server_opts;
  server_opts.enable_h2 = true;
  server_opts.enable_h3 = true;
  server_opts.enable_http1 = true;
  server_opts.io_threads = 2;
  server_opts.tls.enabled = true;
  server_opts.tls.certificate_pem_file = cert_a.string();
  server_opts.tls.key_pem_file = key_a.string();

  auto server = HttpServer::Create(
      "127.0.0.1", 0,
      [](HttpRequest request, std::shared_ptr<HttpResponseWriter> response) {
        auto status = response->SendResponse(200, {}, "ok:" + request.path);
        return status.ok() ? ReadyTask() : FailedTask(status);
      },
      server_opts);
  ASSERT_TRUE(server.ok()) << server.status();
  const absl::Cleanup stop_server = [&] {
    (*server)->Stop().IgnoreError();
  };
  const std::uint16_t port = (*server)->port();

  auto make_client_opts = [](const std::filesystem::path& ca_path,
                             bool use_h3) {
    Http2Options opts;
    opts.tls.enabled = true;
    opts.tls.verify_peer = true;
    opts.tls.ca_certificate_pem_file = ca_path.string();
    opts.enable_h2 = !use_h3;
    opts.enable_h3 = use_h3;
    opts.enable_http1 = false;
    opts.client_allow_downgrade = false;
    opts.client_preference = use_h3
                                 ? Http2Options::ProtocolPreference::kHttp3
                                 : Http2Options::ProtocolPreference::kHttp2;
    opts.http3_connect_timeout = absl::Seconds(3);
    opts.deadline = absl::Now() + absl::Seconds(10);
    return opts;
  };

  // Before reload: both H2 and H3 succeed with cert A and reject cert B.
  auto h2_a = HttpClient::Connect("127.0.0.1", port,
                                  make_client_opts(cert_a, /*use_h3=*/false))
                  .Await(absl::Now() + absl::Seconds(10));
  ASSERT_TRUE(h2_a.ok()) << h2_a.status();
  EXPECT_EQ((*h2_a)->protocol(), "h2");
  auto r_h2_a = (*h2_a)->Request("GET", "/h2-before").Await();
  ASSERT_TRUE(r_h2_a.ok()) << r_h2_a.status();
  EXPECT_EQ(r_h2_a->body, "ok:/h2-before");

  auto h3_a = HttpClient::Connect("127.0.0.1", port,
                                  make_client_opts(cert_a, /*use_h3=*/true))
                  .Await(absl::Now() + absl::Seconds(10));
  ASSERT_TRUE(h3_a.ok()) << h3_a.status();
  EXPECT_EQ((*h3_a)->protocol(), "h3");
  auto r_h3_a = (*h3_a)->Request("GET", "/h3-before").Await();
  ASSERT_TRUE(r_h3_a.ok()) << r_h3_a.status();
  EXPECT_EQ(r_h3_a->body, "ok:/h3-before");

  const absl::Cleanup close_existing = [&] {
    (*h2_a)->Close().IgnoreError();
    (*h3_a)->Close().IgnoreError();
  };

  EXPECT_FALSE(HttpClient::Connect("127.0.0.1", port,
                                   make_client_opts(cert_b, /*use_h3=*/false))
                   .Await(absl::Now() + absl::Seconds(5))
                   .ok());
  EXPECT_FALSE(HttpClient::Connect("127.0.0.1", port,
                                   make_client_opts(cert_b, /*use_h3=*/true))
                   .Await(absl::Now() + absl::Seconds(5))
                   .ok());

  // Live reload to cert B while existing H2 and H3 connections stay open.
  ASSERT_TRUE((*server)->ReloadTls(cert_b.string(), key_b.string()).ok());

  // Existing open connections keep working cleanly.
  auto r_h2_still_open = (*h2_a)->Request("GET", "/h2-existing").Await();
  ASSERT_TRUE(r_h2_still_open.ok()) << r_h2_still_open.status();
  EXPECT_EQ(r_h2_still_open->body, "ok:/h2-existing");

  auto r_h3_still_open = (*h3_a)->Request("GET", "/h3-existing").Await();
  ASSERT_TRUE(r_h3_still_open.ok()) << r_h3_still_open.status();
  EXPECT_EQ(r_h3_still_open->body, "ok:/h3-existing");

  // New H2 and H3 connections succeed with cert B.
  for (int i = 0; i < 4; ++i) {
    auto h2_b = HttpClient::Connect("127.0.0.1", port,
                                    make_client_opts(cert_b, /*use_h3=*/false))
                    .Await(absl::Now() + absl::Seconds(10));
    ASSERT_TRUE(h2_b.ok()) << "H2 iter " << i << ": " << h2_b.status();
    EXPECT_EQ((*h2_b)->protocol(), "h2");
    auto resp = (*h2_b)->Request("GET", "/h2-after").Await();
    ASSERT_TRUE(resp.ok()) << resp.status();
    EXPECT_EQ(resp->body, "ok:/h2-after");
    (*h2_b)->Close().IgnoreError();
  }

  auto h3_b = HttpClient::Connect("127.0.0.1", port,
                                  make_client_opts(cert_b, /*use_h3=*/true))
                  .Await(absl::Now() + absl::Seconds(10));
  ASSERT_TRUE(h3_b.ok()) << h3_b.status();
  EXPECT_EQ((*h3_b)->protocol(), "h3");
  auto r_h3_b = (*h3_b)->Request("GET", "/h3-after").Await();
  ASSERT_TRUE(r_h3_b.ok()) << r_h3_b.status();
  EXPECT_EQ(r_h3_b->body, "ok:/h3-after");
  (*h3_b)->Close().IgnoreError();

  // New H2 and H3 connections trusting only cert A now fail verification.
  EXPECT_FALSE(HttpClient::Connect("127.0.0.1", port,
                                   make_client_opts(cert_a, /*use_h3=*/false))
                   .Await(absl::Now() + absl::Seconds(5))
                   .ok());
  EXPECT_FALSE(HttpClient::Connect("127.0.0.1", port,
                                   make_client_opts(cert_a, /*use_h3=*/true))
                   .Await(absl::Now() + absl::Seconds(5))
                   .ok());

  // Bad reloads (mismatched key, missing file, corrupt PEM) fail cleanly
  // without disrupting cert B serving.
  EXPECT_FALSE((*server)->ReloadTls(cert_a.string(), key_b.string()).ok());
  EXPECT_FALSE((*server)
                   ->ReloadTls((tmp_dir / "missing.pem").string(),
                               key_b.string())
                   .ok());
  EXPECT_FALSE((*server)->ReloadTls(corrupt.string(), key_b.string()).ok());

  auto h2_after_bad =
      HttpClient::Connect("127.0.0.1", port,
                          make_client_opts(cert_b, /*use_h3=*/false))
          .Await(absl::Now() + absl::Seconds(10));
  ASSERT_TRUE(h2_after_bad.ok()) << h2_after_bad.status();
  EXPECT_TRUE((*h2_after_bad)->Request("GET", "/still-b").Await().ok());
  (*h2_after_bad)->Close().IgnoreError();

  auto h3_after_bad =
      HttpClient::Connect("127.0.0.1", port,
                          make_client_opts(cert_b, /*use_h3=*/true))
          .Await(absl::Now() + absl::Seconds(10));
  ASSERT_TRUE(h3_after_bad.ok()) << h3_after_bad.status();
  EXPECT_TRUE((*h3_after_bad)->Request("GET", "/still-b-h3").Await().ok());
  (*h3_after_bad)->Close().IgnoreError();

  // Cleartext server rejects ReloadTls cleanly.
  auto plain_server = HttpServer::Create(
      "127.0.0.1", 0,
      [](HttpRequest, std::shared_ptr<HttpResponseWriter> response) {
        auto status = response->SendResponse(200, {}, "plain");
        return status.ok() ? ReadyTask() : FailedTask(status);
      });
  ASSERT_TRUE(plain_server.ok()) << plain_server.status();
  EXPECT_TRUE(absl::IsFailedPrecondition(
      (*plain_server)->ReloadTls(cert_b.string(), key_b.string())));
  (*plain_server)->Stop().IgnoreError();
}

}  // namespace
}  // namespace a11::net
