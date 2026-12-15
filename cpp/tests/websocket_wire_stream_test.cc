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

#include <atomic>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include <absl/cleanup/cleanup.h>
#include <absl/status/status.h>
#include <absl/time/clock.h>
#include <absl/time/time.h>
#include <gtest/gtest.h>

#include "a11/concurrency/future.h"
#include "a11/data/types.h"
#include "a11/net/internal/binary_channel.h"
#include "thread/concurrency.h"

namespace a11::net {
namespace {

struct BurstProbe {
  a11::Promise<a11::Unit> first_message;
  a11::Promise<a11::Unit> release;
  a11::Promise<a11::Unit> all_messages;
  a11::Promise<a11::Unit> client_done;
  std::atomic<int> received = 0;
};

void SlowConsumerBurst(bool abort, size_t message_budget = 2) {
  a11::Promise<std::shared_ptr<WebSocketWireStream>> accepted;
  const auto probe = std::make_shared<BurstProbe>();
  const auto gate = probe->release.future();
  WebSocketServerOptions options;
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
  auto client = WebSocketWireStream::CreateClient(
      "ws://127.0.0.1:" + std::to_string(*port) + "/a11");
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

TEST(WebSocketWireStreamTest,
     SlowConsumerRetainsBurstWithinSmallReceiveBudget) {
  SlowConsumerBurst(false);
}

TEST(WebSocketWireStreamTest, AbortReleasesAReaderWaitingForReceiveCapacity) {
  SlowConsumerBurst(true);
}

TEST(WebSocketWireStreamTest, SlowConsumerRetainsBurstWithinByteBudget) {
  SlowConsumerBurst(false, 128);
}

TEST(WebSocketWireStreamTest, ClientAndServerExchangeBinaryWireProtocol) {
  a11::Promise<std::shared_ptr<WebSocketWireStream>> accepted_promise;
  auto accepted_future = accepted_promise.future();
  a11::Promise<data::WireMessage> server_message_promise;
  auto server_message = server_message_promise.future();
  std::atomic<bool> server_done = false;

  WebSocketServerOptions server_options;
  server_options.port = 0;
  server_options.bind_address = "127.0.0.1";
  auto server = *WebSocketWireServer::Create(
      [&accepted_promise, &server_message_promise,
       &server_done](const std::shared_ptr<WebSocketWireStream>& stream) {
        const absl::Status published = accepted_promise.SetValue(stream);
        if (!published.ok()) {
          return a11::FailedTask(published);
        }
        return stream->Accept(
            [&server_message_promise](
                std::optional<data::WireMessage> message) {
              if (message.has_value()) {
                (void)server_message_promise.SetValue(std::move(*message));
              }
              return a11::ReadyTask();
            },
            [&server_done]() {
              server_done = true;
              return a11::ReadyTask();
            });
      },
      server_options);
  auto port = server->port();
  ASSERT_TRUE(port.ok()) << port.status();

  auto client = *WebSocketWireStream::CreateClient(
      "ws://127.0.0.1:" + std::to_string(*port) + "/a11");
  std::atomic<bool> client_done = false;
  ASSERT_TRUE(client
                  ->Start(
                      [](const std::optional<data::WireMessage>&) {
                        return a11::ReadyTask();
                      },
                      [&client_done]() {
                        client_done = true;
                        return a11::ReadyTask();
                      })
                  .Await(absl::Now() + absl::Seconds(5))
                  .ok());
  auto accepted = accepted_future.Await(absl::Now() + absl::Seconds(5));
  ASSERT_TRUE(accepted.ok()) << accepted.status();

  data::WireMessage message{
      .node_fragments = {{.id = "node",
                          .data = data::Chunk{.data = "websocket"},
                          .seq = 0,
                          .continued = false}}};
  ASSERT_TRUE(client->Send(message).ok());
  auto received = server_message.Await(absl::Now() + absl::Seconds(5));
  ASSERT_TRUE(received.ok()) << received.status();
  EXPECT_EQ(*received, message);

  ASSERT_TRUE(client->HalfClose().ok());
  ASSERT_TRUE((*accepted)->HalfClose().ok());
  ASSERT_TRUE(client->DrainOutgoingMessages()
                  .Await(absl::Now() + absl::Seconds(5))
                  .ok());
  ASSERT_TRUE((*accepted)
                  ->DrainOutgoingMessages()
                  .Await(absl::Now() + absl::Seconds(5))
                  .ok());
  const absl::Time done_limit = absl::Now() + absl::Seconds(5);
  while ((!client_done || !server_done) && absl::Now() < done_limit) {
    thread::SleepFor(absl::Milliseconds(1));
  }
  EXPECT_TRUE(client_done);
  EXPECT_TRUE(server_done);
  EXPECT_TRUE(server->Stop().ok());
}

// A reader installed after on_stream returns must still get the client's first
// message.
//
// Every other test here accepts inside on_stream. a11x's relay does not: it
// publishes the stream and a session task accepts a moment later. An accept
// path that opens the channel before that reader exists lets the client send
// into a socket nobody is reading, and the messages are consumed and dropped --
// which is a call that never gets an answer.
TEST(WebSocketWireStreamTest, ADeferredReaderStillGetsTheFirstMessage) {
  a11::Promise<std::shared_ptr<WebSocketWireStream>> accepted_promise;
  auto accepted_future = accepted_promise.future();
  a11::Promise<data::WireMessage> server_message_promise;
  auto server_message = server_message_promise.future();

  WebSocketServerOptions server_options;
  server_options.port = 0;
  server_options.bind_address = "127.0.0.1";
  auto server = *WebSocketWireServer::Create(
      [&accepted_promise](const std::shared_ptr<WebSocketWireStream>& stream) {
        const absl::Status published = accepted_promise.SetValue(stream);
        if (!published.ok()) {
          return a11::FailedTask(published);
        }
        return a11::ReadyTask();
      },
      server_options);
  auto port = server->port();
  ASSERT_TRUE(port.ok()) << port.status();

  // The accept the relay does from its session task, on another thread and
  // after on_stream has returned.
  std::thread accepter([&accepted_future, &server_message_promise] {
    auto accepted = accepted_future.Await(absl::Now() + absl::Seconds(5));
    if (!accepted.ok()) {
      return;
    }
    thread::SleepFor(absl::Milliseconds(100));
    (void)(*accepted)
        ->Accept(
            [&server_message_promise](
                std::optional<data::WireMessage> received) {
              if (received.has_value()) {
                (void)server_message_promise.SetValue(std::move(*received));
              }
              return a11::ReadyTask();
            },
            []() { return a11::ReadyTask(); })
        .Await(absl::Now() + absl::Seconds(5));
  });

  auto client = *WebSocketWireStream::CreateClient(
      "ws://127.0.0.1:" + std::to_string(*port) + "/a11");
  ASSERT_TRUE(client
                  ->Start(
                      [](const std::optional<data::WireMessage>&) {
                        return a11::ReadyTask();
                      },
                      []() { return a11::ReadyTask(); })
                  .Await(absl::Now() + absl::Seconds(5))
                  .ok());

  // Sends at the first moment the stream will take a message, which is what a
  // caller does. Sending earlier than the reader exists is the failure.
  const data::WireMessage message{
      .node_fragments = {{.id = "node",
                          .data = data::Chunk{.data = "first-message"},
                          .seq = 0,
                          .continued = false}}};
  const absl::Time send_limit = absl::Now() + absl::Seconds(5);
  absl::Status sent = absl::UnavailableError("not attempted");
  while (absl::Now() < send_limit) {
    sent = client->Send(message);
    if (sent.ok()) {
      break;
    }
    thread::SleepFor(absl::Milliseconds(5));
  }
  auto received = server_message.Await(absl::Now() + absl::Seconds(5));
  accepter.join();
  ASSERT_TRUE(sent.ok()) << sent;
  ASSERT_TRUE(received.ok()) << received.status();
  EXPECT_EQ(*received, message);

  EXPECT_TRUE(server->Stop().ok());
}

// Aborting an already half-closed stream must finish it, not silently succeed.
TEST(WebSocketWireStreamTest, AbortAfterHalfCloseFinishesTheStream) {
  a11::Promise<std::shared_ptr<WebSocketWireStream>> accepted_promise;
  auto accepted_future = accepted_promise.future();

  WebSocketServerOptions server_options;
  server_options.port = 0;
  server_options.bind_address = "127.0.0.1";
  auto server = *WebSocketWireServer::Create(
      [&accepted_promise](const std::shared_ptr<WebSocketWireStream>& stream) {
        const absl::Status published = accepted_promise.SetValue(stream);
        if (!published.ok()) {
          return a11::FailedTask(published);
        }
        // Accepts and then holds the stream open: no half-close from this side,
        // so the client cannot reach a clean bidirectional finish.
        return stream->Accept(
            [](const std::optional<data::WireMessage>&) {
              return a11::ReadyTask();
            },
            []() { return a11::ReadyTask(); });
      },
      server_options);
  auto port = server->port();
  ASSERT_TRUE(port.ok()) << port.status();

  auto client = *WebSocketWireStream::CreateClient(
      "ws://127.0.0.1:" + std::to_string(*port) + "/a11");
  std::atomic<bool> client_done = false;
  ASSERT_TRUE(client
                  ->Start(
                      [](const std::optional<data::WireMessage>&) {
                        return a11::ReadyTask();
                      },
                      [&client_done]() {
                        client_done = true;
                        return a11::ReadyTask();
                      })
                  .Await(absl::Now() + absl::Seconds(5))
                  .ok());
  auto accepted = accepted_future.Await(absl::Now() + absl::Seconds(5));
  ASSERT_TRUE(accepted.ok()) << accepted.status();

  ASSERT_TRUE(client->HalfClose().ok());
  ASSERT_TRUE(client->DrainOutgoingMessages()
                  .Await(absl::Now() + absl::Seconds(5))
                  .ok());
  // The peer has not half-closed, so the stream is still live here.
  EXPECT_FALSE(client_done);

  ASSERT_TRUE(client->Abort(absl::CancelledError("client left")).ok());
  const absl::Time limit = absl::Now() + absl::Seconds(5);
  while (!client_done && absl::Now() < limit) {
    thread::SleepFor(absl::Milliseconds(1));
  }
  EXPECT_TRUE(client_done)
      << "abort after half-close did not finish the stream";
  // And it reports the caller's reason rather than an invented one.
  EXPECT_EQ(client->GetStatus().code(), absl::StatusCode::kCancelled);
  EXPECT_TRUE(server->Stop().ok());
}

TEST(WebSocketWireStreamTest, ClientAndServerExchangeOverHttp1) {
  a11::Promise<std::shared_ptr<WebSocketWireStream>> accepted_promise;
  auto accepted_future = accepted_promise.future();
  a11::Promise<data::WireMessage> server_message_promise;
  auto server_message = server_message_promise.future();

  WebSocketServerOptions server_options;
  server_options.port = 0;
  server_options.bind_address = "127.0.0.1";
  auto server = *WebSocketWireServer::Create(
      [&accepted_promise, &server_message_promise](
          const std::shared_ptr<WebSocketWireStream>& stream) {
        const absl::Status published = accepted_promise.SetValue(stream);
        if (!published.ok()) {
          return a11::FailedTask(published);
        }
        return stream->Accept(
            [&server_message_promise](std::optional<data::WireMessage> msg) {
              if (msg.has_value()) {
                (void)server_message_promise.SetValue(std::move(*msg));
              }
              return a11::ReadyTask();
            },
            []() { return a11::ReadyTask(); });
      },
      server_options);
  auto port = server->port();
  ASSERT_TRUE(port.ok()) << port.status();

  // Force the client onto RFC 6455 over HTTP/1.1; the cleartext server sniffs
  // the upgrade request and accepts it over an Http1Connection.
  WebSocketClientOptions client_options;
  client_options.http2_options.client_preference =
      Http2Options::ProtocolPreference::kHttp11;
  auto client = WebSocketWireStream::CreateClient(
      "ws://127.0.0.1:" + std::to_string(*port) + "/a11", {}, client_options);
  ASSERT_TRUE(client.ok()) << client.status();
  ASSERT_TRUE((*client)
                  ->Start(
                      [](const std::optional<data::WireMessage>&) {
                        return a11::ReadyTask();
                      },
                      []() { return a11::ReadyTask(); })
                  .Await(absl::Now() + absl::Seconds(5))
                  .ok());
  auto accepted = accepted_future.Await(absl::Now() + absl::Seconds(5));
  ASSERT_TRUE(accepted.ok()) << accepted.status();

  data::WireMessage message{
      .node_fragments = {{.id = "node",
                          .data = data::Chunk{.data = "ws-over-http1"},
                          .seq = 0,
                          .continued = false}}};
  ASSERT_TRUE((*client)->Send(message).ok());
  auto received = server_message.Await(absl::Now() + absl::Seconds(5));
  ASSERT_TRUE(received.ok()) << received.status();
  EXPECT_EQ(*received, message);

  ASSERT_TRUE((*client)->HalfClose().ok());
  ASSERT_TRUE((*accepted)->HalfClose().ok());
  ASSERT_TRUE((*client)
                  ->DrainOutgoingMessages()
                  .Await(absl::Now() + absl::Seconds(5))
                  .ok());
  EXPECT_TRUE(server->Stop().ok());
}

// Each sender's messages arrive in the order that sender wrote them, whichever
// path carried them.
TEST(WebSocketWireStreamTest, PreservesEachSendersOrderUnderConcurrency) {
  constexpr int kSenders = 4;
  constexpr int kPerSender = 12;
  constexpr int kTotal = kSenders * kPerSender;

  thread::Mutex mu;
  thread::CondVar cv;
  std::vector<std::vector<int>> seen(kSenders);
  int total = 0;
  // Somebody has to own the accepted stream: the transport does not hold it for
  // the handler's sake, and letting it go closes the connection.
  std::shared_ptr<WebSocketWireStream> accepted;

  WebSocketServerOptions server_options;
  server_options.port = 0;
  server_options.bind_address = "127.0.0.1";
  auto server = WebSocketWireServer::Create(
      [&](const std::shared_ptr<WebSocketWireStream>& stream) {
        accepted = stream;
        return stream->Accept(
            [&](std::optional<data::WireMessage> message) {
              if (message.has_value()) {
                thread::MutexLock lock(&mu);
                for (const data::NodeFragment& fragment :
                     message->node_fragments) {
                  const std::uint32_t tag = fragment.seq.value_or(0);
                  seen[tag >> 24U].push_back(static_cast<int>(tag & 0xFFFFFFU));
                  ++total;
                }
                cv.SignalAll();
              }
              return a11::ReadyTask();
            },
            []() { return a11::ReadyTask(); });
      },
      server_options);
  ASSERT_TRUE(server.ok()) << server.status();
  auto port = (*server)->port();
  ASSERT_TRUE(port.ok()) << port.status();

  auto client = WebSocketWireStream::CreateClient(
      "ws://127.0.0.1:" + std::to_string(*port) + "/a11");
  ASSERT_TRUE(client.ok()) << client.status();
  ASSERT_TRUE((*client)
                  ->Start(
                      [](const std::optional<data::WireMessage>&) {
                        return a11::ReadyTask();
                      },
                      []() { return a11::ReadyTask(); })
                  .Await(absl::Now() + absl::Seconds(10))
                  .ok());

  const std::string payload(256, 'x');
  std::vector<std::thread> senders;
  senders.reserve(kSenders);
  for (int index = 0; index < kSenders; ++index) {
    senders.emplace_back([&, index] {
      for (int count = 0; count < kPerSender; ++count) {
        data::WireMessage message{
            .node_fragments = {{
                .id = "node",
                .data = data::Chunk{.data = payload},
                .seq = static_cast<std::uint32_t>((index << 24U) | count),
                .continued = true,
            }}};
        const absl::Status sent = (*client)->Send(std::move(message));
        ASSERT_TRUE(sent.ok()) << sent;
      }
    });
  }
  for (std::thread& sender : senders) {
    sender.join();
  }

  {
    thread::MutexLock lock(&mu);
    const absl::Time limit = absl::Now() + absl::Seconds(30);
    while (total < kTotal && absl::Now() < limit) {
      cv.WaitWithDeadline(&mu, limit);
    }
  }
  thread::MutexLock lock(&mu);
  ASSERT_EQ(total, kTotal);
  for (int index = 0; index < kSenders; ++index) {
    const std::vector<int>& from = seen[static_cast<size_t>(index)];
    ASSERT_EQ(from.size(), kPerSender) << index;
    for (int count = 0; count < kPerSender; ++count) {
      ASSERT_EQ(from[static_cast<size_t>(count)], count)
          << index << " at " << count;
    }
  }
}

TEST(WebSocketWireStreamTest, ReassemblesMultipleLargeChunkedMessagesInOrder) {
  a11::Promise<std::shared_ptr<WebSocketWireStream>> accepted_promise;
  a11::Future<std::shared_ptr<WebSocketWireStream>> accepted_future =
      accepted_promise.future();
  a11::Promise<std::vector<data::WireMessage>> messages_promise;
  a11::Future<std::vector<data::WireMessage>> messages_future =
      messages_promise.future();
  std::vector<data::WireMessage> messages;

  WebSocketServerOptions server_options;
  server_options.port = 0;
  server_options.bind_address = "127.0.0.1";
  server_options.framing.split_size = 1024;
  auto server = WebSocketWireServer::Create(
      [&accepted_promise, &messages_promise,
       &messages](const std::shared_ptr<WebSocketWireStream>& stream) {
        const absl::Status published = accepted_promise.SetValue(stream);
        if (!published.ok()) {
          return a11::FailedTask(published);
        }
        return stream->Accept(
            [&messages_promise,
             &messages](std::optional<data::WireMessage> message) {
              if (message.has_value()) {
                messages.push_back(std::move(*message));
                if (messages.size() == 2) {
                  (void)messages_promise.SetValue(std::move(messages));
                }
              }
              return a11::ReadyTask();
            },
            []() { return a11::ReadyTask(); });
      },
      server_options);
  ASSERT_TRUE(server.ok()) << server.status();
  auto port = (*server)->port();
  ASSERT_TRUE(port.ok()) << port.status();

  WebSocketClientOptions client_options;
  client_options.framing.split_size = 1024;
  auto client = WebSocketWireStream::CreateClient(
      "ws://127.0.0.1:" + std::to_string(*port) + "/a11", {}, client_options);
  ASSERT_TRUE(client.ok()) << client.status();
  ASSERT_TRUE((*client)
                  ->Start(
                      [](const std::optional<data::WireMessage>&) {
                        return a11::ReadyTask();
                      },
                      []() { return a11::ReadyTask(); })
                  .Await(absl::Now() + absl::Seconds(5))
                  .ok());
  auto accepted = accepted_future.Await(absl::Now() + absl::Seconds(5));
  ASSERT_TRUE(accepted.ok()) << accepted.status();

  const std::string first_payload(256 * 1024, 'a');
  const std::string second_payload(192 * 1024, 'b');
  data::WireMessage first{
      .node_fragments = {{.id = "first",
                          .data = data::Chunk{.data = first_payload},
                          .seq = 0,
                          .continued = false}}};
  data::WireMessage second{
      .node_fragments = {{.id = "second",
                          .data = data::Chunk{.data = second_payload},
                          .seq = 0,
                          .continued = false}}};
  ASSERT_TRUE((*client)->Send(std::move(first)).ok());
  ASSERT_TRUE((*client)->Send(std::move(second)).ok());

  auto received = messages_future.Await(absl::Now() + absl::Seconds(10));
  ASSERT_TRUE(received.ok()) << received.status();
  ASSERT_EQ(received->size(), 2);
  ASSERT_EQ((*received)[0].node_fragments.size(), 1);
  ASSERT_EQ((*received)[1].node_fragments.size(), 1);
  EXPECT_EQ(std::get<data::Chunk>((*received)[0].node_fragments[0].data).data,
            first_payload);
  EXPECT_EQ(std::get<data::Chunk>((*received)[1].node_fragments[0].data).data,
            second_payload);

  EXPECT_TRUE((*client)->HalfClose().ok());
  EXPECT_TRUE((*accepted)->HalfClose().ok());
  EXPECT_TRUE((*client)
                  ->DrainOutgoingMessages()
                  .Await(absl::Now() + absl::Seconds(5))
                  .ok());
  EXPECT_TRUE((*accepted)
                  ->DrainOutgoingMessages()
                  .Await(absl::Now() + absl::Seconds(5))
                  .ok());
  EXPECT_TRUE((*server)->Stop().ok());
}

}  // namespace
}  // namespace a11::net

// A deterministic transport boundary exercises the distinction between enqueue
// and local delivery without depending on operating-system socket capacities.
namespace a11::net {
namespace {
class HeldBinaryChannel final : public internal::BinaryChannel {
 public:
  absl::Status SetCallbacks(
      internal::BinaryChannelCallbacks callbacks) override {
    thread::MutexLock lock(&mutex_);
    callbacks_ = std::move(callbacks);
    return absl::OkStatus();
  }

  absl::Status ResetCallbacks() override {
    thread::MutexLock lock(&mutex_);
    callbacks_ = {};
    return absl::OkStatus();
  }

  absl::Status Open() override {
    std::function<void()> opened;
    {
      thread::MutexLock lock(&mutex_);
      opened = callbacks_.on_open;
    }
    if (opened) {
      opened();
    }
    return absl::OkStatus();
  }

  absl::Status Send(std::string bytes) override {
    thread::MutexLock lock(&mutex_);
    if (closed_) {
      return absl::FailedPreconditionError("Held channel closed");
    }
    if (holding_) {
      buffered_ += bytes.size();
    }
    return absl::OkStatus();
  }

  absl::StatusOr<size_t> BufferedAmount() const override {
    size_t buffered = 0;
    {
      thread::MutexLock lock(&mutex_);
      buffered = buffered_;
    }
    if (buffered != 0) {
      observed.SetValue(a11::Unit{}).IgnoreError();
    }
    return buffered;
  }

  absl::StatusOr<bool> IsOpen() const override {
    thread::MutexLock lock(&mutex_);
    return !closed_;
  }

  absl::Status Close() override {
    thread::MutexLock lock(&mutex_);
    closed_ = true;
    buffered_ = 0;
    return absl::OkStatus();
  }

  [[nodiscard]] bool Closed() const {
    thread::MutexLock lock(&mutex_);
    return closed_;
  }

  [[nodiscard]] void* absl_nullable GetImpl() const override { return nullptr; }

  void Release() {
    std::function<void()> low;
    {
      thread::MutexLock lock(&mutex_);
      buffered_ = 0;
      holding_ = false;
      low = callbacks_.on_buffered_amount_low;
    }
    if (low) {
      low();
    }
  }

  void Fail(absl::Status status) {
    std::function<void(absl::Status)> error;
    {
      thread::MutexLock lock(&mutex_);
      error = callbacks_.on_error;
    }
    if (error) {
      error(std::move(status));
    }
  }

  mutable a11::Promise<a11::Unit> observed;

 private:
  mutable thread::Mutex mutex_;
  size_t buffered_ ABSL_GUARDED_BY(mutex_) = 0;
  bool holding_ ABSL_GUARDED_BY(mutex_) = true;
  bool closed_ ABSL_GUARDED_BY(mutex_) = false;
  internal::BinaryChannelCallbacks callbacks_ ABSL_GUARDED_BY(mutex_);
};

class HeldWireStream final : public ChannelWireStream {
 public:
  static absl::StatusOr<std::shared_ptr<HeldWireStream>> Create(
      const std::shared_ptr<HeldBinaryChannel>& channel) {
    auto state =
        MakeState(channel, "held-flush", ChannelEndpointRole::kEither, {}, {});
    if (!state.ok()) {
      return state.status();
    }
    return std::shared_ptr<HeldWireStream>(
        new HeldWireStream(*std::move(state)));
  }

 private:
  explicit HeldWireStream(std::shared_ptr<State> state)
      : ChannelWireStream(std::move(state)) {}
};

data::WireMessage HeldMessage(std::string bytes) {
  return data::WireMessage{
      .node_fragments = {
          {.id = "probe", .data = data::Chunk{.data = std::move(bytes)}}}};
}

TEST(ChannelWireStreamFlush, WaitsForLocalBufferZeroWithoutHalfClosing) {
  auto channel = std::make_shared<HeldBinaryChannel>();
  auto stream = HeldWireStream::Create(channel);
  ASSERT_TRUE(stream.ok()) << stream.status();
  auto done = std::make_shared<a11::Promise<a11::Unit>>();
  ASSERT_TRUE((*stream)
                  ->Start([](auto) { return a11::ReadyTask(); },
                          [done] {
                            done->SetValue(a11::Unit{}).IgnoreError();
                            return a11::ReadyTask();
                          })
                  .Await()
                  .ok());
  auto message = HeldMessage("first");
  ASSERT_TRUE((*stream)->Send(std::move(message)).ok());
  auto flushed = (*stream)->FlushOutgoingMessages();
  ASSERT_TRUE(
      channel->observed.future().Await(absl::Now() + absl::Seconds(2)).ok());
  EXPECT_FALSE(flushed.IsReady());
  channel->Release();
  EXPECT_TRUE(flushed.Await(absl::Now() + absl::Seconds(2)).ok());
  // A local flush never closes the endpoint or blocks the next message.
  EXPECT_TRUE((*stream)->Send(HeldMessage("second")).ok());
  auto second = (*stream)->FlushOutgoingMessages();
  channel->Release();
  EXPECT_TRUE(second.Await(absl::Now() + absl::Seconds(2)).ok());
  EXPECT_TRUE((*stream)->Abort(absl::CancelledError("Test finished")).ok());
  EXPECT_TRUE(done->future().Await(absl::Now() + absl::Seconds(2)).ok());
}

TEST(ChannelWireStreamFlush,
     CancelledWaiterKeepsEndpointAndCloseWakesOtherWaiter) {
  auto channel = std::make_shared<HeldBinaryChannel>();
  auto stream = HeldWireStream::Create(channel);
  ASSERT_TRUE(stream.ok()) << stream.status();
  auto done = std::make_shared<a11::Promise<a11::Unit>>();
  ASSERT_TRUE((*stream)
                  ->Start([](auto) { return a11::ReadyTask(); },
                          [done] {
                            done->SetValue(a11::Unit{}).IgnoreError();
                            return a11::ReadyTask();
                          })
                  .Await()
                  .ok());
  ASSERT_TRUE((*stream)->Send(HeldMessage("held")).ok());
  auto cancelled = (*stream)->FlushOutgoingMessages();
  ASSERT_TRUE(
      channel->observed.future().Await(absl::Now() + absl::Seconds(2)).ok());
  EXPECT_TRUE(cancelled.Cancel().ok());
  EXPECT_EQ(cancelled.Await(absl::Now() + absl::Seconds(2)).status().code(),
            absl::StatusCode::kCancelled);
  EXPECT_TRUE((*stream)->GetStatus().ok());
  auto remaining = (*stream)->FlushOutgoingMessages();
  channel->Fail(absl::UnavailableError("Transport lost"));
  EXPECT_EQ(remaining.Await(absl::Now() + absl::Seconds(2)).status().code(),
            absl::StatusCode::kUnavailable);
  EXPECT_TRUE(done->future().Await(absl::Now() + absl::Seconds(2)).ok());
}
}  // namespace
}  // namespace a11::net

namespace a11::net {
namespace {
TEST(ChannelWireStreamFlush, LocalAbortClosesAHeldTransportAndWakesFlush) {
  auto channel = std::make_shared<HeldBinaryChannel>();
  auto stream = HeldWireStream::Create(channel);
  ASSERT_TRUE(stream.ok()) << stream.status();
  auto done = std::make_shared<a11::Promise<a11::Unit>>();
  ASSERT_TRUE((*stream)
                  ->Start([](const auto&) { return a11::ReadyTask(); },
                          [done] {
                            done->SetValue(a11::Unit{}).IgnoreError();
                            return a11::ReadyTask();
                          })
                  .Await()
                  .ok());
  ASSERT_TRUE((*stream)->Send(HeldMessage("held transport")).ok());
  auto flush = (*stream)->FlushOutgoingMessages();
  ASSERT_TRUE(
      channel->observed.future().Await(absl::Now() + absl::Seconds(2)).ok());
  ASSERT_TRUE((*stream)->Abort(absl::CancelledError("Owner closed")).ok());
  EXPECT_TRUE(
      (*stream)
          ->AbortLocal(absl::CancelledError("Owner forced physical close"))
          .ok());
  EXPECT_TRUE(done->future().Await(absl::Now() + absl::Seconds(2)).ok());
  EXPECT_EQ(flush.Await(absl::Now() + absl::Seconds(2)).status().code(),
            absl::StatusCode::kCancelled);
  EXPECT_TRUE(channel->Closed());
}
}  // namespace
}  // namespace a11::net
