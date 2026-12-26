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

#include "a11/net/shm_wire_stream.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <absl/cleanup/cleanup.h>
#include <absl/status/status.h>
#include <absl/status/statusor.h>
#include <absl/strings/str_cat.h>
#include <absl/time/clock.h>
#include <absl/time/time.h>
#include <gtest/gtest.h>

#include "a11/actions/action.h"
#include "a11/actions/registry.h"
#include "a11/actions/schema.h"
#include "a11/concurrency/executor.h"
#include "a11/concurrency/future.h"
#include "a11/data/types.h"
#include "a11/nodes/async_node.h"
#include "a11/service/service.h"
#include "a11/service/session.h"
#include "thread/boost_primitives.h"
#include "thread/fiber.h"

#if !defined(__EMSCRIPTEN__) && !defined(_WIN32)
#include <unistd.h>
#endif

namespace a11::net {
namespace {

#if !defined(__EMSCRIPTEN__) && !defined(_WIN32)

class TempSocketPath {
 public:
  TempSocketPath() {
    static std::atomic<std::uint64_t> counter{0};
    const std::uint64_t seq = counter.fetch_add(1, std::memory_order_relaxed);
    // Keep path short so it always fits inside sockaddr_un::sun_path (104B on
    // macOS, 108B on Linux).
    path_ = absl::StrCat("/tmp/a11-shm-", static_cast<long>(::getpid()), "-",
                         seq, ".sock");
    (void)::unlink(path_.c_str());
  }

  ~TempSocketPath() { (void)::unlink(path_.c_str()); }

  TempSocketPath(const TempSocketPath&) = delete;
  TempSocketPath& operator=(const TempSocketPath&) = delete;

  [[nodiscard]] const std::string& path() const { return path_; }

 private:
  std::string path_;
};

std::string MakePatternPayload(size_t length, std::uint32_t seed) {
  std::string out(length, '\0');
  std::uint32_t state = seed * 2654435761U + 17U;
  for (size_t i = 0; i < length; ++i) {
    state = state * 1664525U + 1013904223U;
    out[i] = static_cast<char>((state >> 24U) & 0xFFU);
  }
  return out;
}

data::WireMessage MakeChunkMessage(std::string node_id, std::string payload,
                                   std::uint32_t seq) {
  return data::WireMessage{
      .node_fragments = {{.id = std::move(node_id),
                          .data = data::Chunk{.data = std::move(payload)},
                          .seq = seq,
                          .continued = false}}};
}

TEST(ShmWireStreamTest, OptionsValidationAndRounding) {
  ShmWireOptions bad_small;
  bad_small.ring_bytes = kMinShmRingBytes - 1;
  EXPECT_TRUE(absl::IsInvalidArgument(bad_small.Validate()));

  ShmWireOptions bad_large;
  bad_large.ring_bytes = kMaxShmRingBytes + 1;
  EXPECT_TRUE(absl::IsInvalidArgument(bad_large.Validate()));

  ShmWireOptions bad_timeout;
  bad_timeout.connect_timeout = absl::ZeroDuration();
  EXPECT_TRUE(absl::IsInvalidArgument(bad_timeout.Validate()));

  ShmWireOptions bad_threads;
  bad_threads.io_threads = 65;
  EXPECT_TRUE(absl::IsInvalidArgument(bad_threads.Validate()));

  EXPECT_TRUE(
      absl::IsInvalidArgument(ShmWireStream::CreateClient("").status()));
  EXPECT_TRUE(absl::IsInvalidArgument(
      ShmWireStream::CreateClient(std::string(200, 'a')).status()));

  // Non-power-of-two in [64 KiB, 64 MiB] rounds up to next power of two.
  ShmWireOptions rounded;
  rounded.ring_bytes = 100 * 1024;
  ASSERT_TRUE(rounded.Validate().ok());
  auto pair = ShmWireStream::CreatePair({}, rounded);
  ASSERT_TRUE(pair.ok()) << pair.status();
  EXPECT_EQ(pair->first->ring_capacity(), 128U * 1024U);
  EXPECT_EQ(pair->second->ring_capacity(), 128U * 1024U);
  (void)pair->first->Abort(absl::CancelledError("done"));
  (void)pair->second->Abort(absl::CancelledError("done"));
}

TEST(ShmWireStreamTest, CreatePairUnaryRoundTripCompactAndMsgpack) {
  for (const bool compact : {true, false}) {
    SCOPED_TRACE(compact ? "compact" : "msgpack");
    ShmWireOptions shm_opts;
    shm_opts.ring_bytes = 128 * 1024;
    shm_opts.compact_envelopes = compact;
    auto created = ShmWireStream::CreatePair({}, shm_opts);
    ASSERT_TRUE(created.ok()) << created.status();
    auto [a, b] = std::move(*created);
    EXPECT_EQ(a->compact_envelopes(), compact);
    EXPECT_EQ(b->compact_envelopes(), compact);

    a11::Promise<data::WireMessage> a_received;
    a11::Promise<data::WireMessage> b_received;
    a11::Promise<a11::Unit> a_done;
    a11::Promise<a11::Unit> b_done;

    ASSERT_TRUE(a->Start(
                     [&a_received](std::optional<data::WireMessage> msg) {
                       if (msg.has_value()) {
                         (void)a_received.SetValue(std::move(*msg));
                       }
                       return a11::ReadyTask();
                     },
                     [&a_done]() {
                       (void)a_done.SetValue(a11::Unit{});
                       return a11::ReadyTask();
                     })
                    .Await(absl::Now() + absl::Seconds(5))
                    .ok());
    ASSERT_TRUE(b->Accept(
                     [&b_received](std::optional<data::WireMessage> msg) {
                       if (msg.has_value()) {
                         (void)b_received.SetValue(std::move(*msg));
                       }
                       return a11::ReadyTask();
                     },
                     [&b_done]() {
                       (void)b_done.SetValue(a11::Unit{});
                       return a11::ReadyTask();
                     })
                    .Await(absl::Now() + absl::Seconds(5))
                    .ok());

    const data::WireMessage ping =
        MakeChunkMessage("node-a", "hello-shm-pair", 0);
    const data::WireMessage pong =
        MakeChunkMessage("node-b", "reply-shm-pair", 1);
    ASSERT_TRUE(a->Send(ping).ok());
    ASSERT_TRUE(b->Send(pong).ok());
    ASSERT_TRUE(
        a->FlushOutgoingMessages().Await(absl::Now() + absl::Seconds(5)).ok());
    ASSERT_TRUE(
        b->FlushOutgoingMessages().Await(absl::Now() + absl::Seconds(5)).ok());

    auto got_b = b_received.future().Await(absl::Now() + absl::Seconds(5));
    ASSERT_TRUE(got_b.ok()) << got_b.status();
    EXPECT_EQ(*got_b, ping);

    auto got_a = a_received.future().Await(absl::Now() + absl::Seconds(5));
    ASSERT_TRUE(got_a.ok()) << got_a.status();
    EXPECT_EQ(*got_a, pong);

    ASSERT_TRUE(a->HalfClose({{"x-from", "peer-a"}}).ok());
    ASSERT_TRUE(b->HalfClose({{"x-from", "peer-b"}}).ok());
    ASSERT_TRUE(
        a->DrainOutgoingMessages().Await(absl::Now() + absl::Seconds(5)).ok());
    ASSERT_TRUE(
        b->DrainOutgoingMessages().Await(absl::Now() + absl::Seconds(5)).ok());
    ASSERT_TRUE(a_done.future().Await(absl::Now() + absl::Seconds(5)).ok());
    ASSERT_TRUE(b_done.future().Await(absl::Now() + absl::Seconds(5)).ok());

    EXPECT_TRUE(a->GetStatus().ok()) << a->GetStatus();
    EXPECT_TRUE(b->GetStatus().ok()) << b->GetStatus();
    ASSERT_TRUE(a->GetTrailers().has_value());
    ASSERT_TRUE(b->GetTrailers().has_value());
    EXPECT_EQ(a->GetTrailers()->at("x-from"), "peer-b");
    EXPECT_EQ(b->GetTrailers()->at("x-from"), "peer-a");
  }
}

TEST(ShmWireStreamTest, ServerAndClientUnaryRoundTripAndNegotiation) {
  struct Case {
    bool server_compact;
    bool client_compact;
    bool expected_compact;
  };

  const std::vector<Case> cases = {
      {.server_compact = true,
       .client_compact = true,
       .expected_compact = true},
      {.server_compact = false,
       .client_compact = false,
       .expected_compact = false},
      {.server_compact = true,
       .client_compact = false,
       .expected_compact = false},
      {.server_compact = false,
       .client_compact = true,
       .expected_compact = false},
  };

  for (const Case& tc : cases) {
    TempSocketPath sock;
    a11::Promise<std::shared_ptr<ShmWireStream>> accepted_promise;
    a11::Promise<data::WireMessage> server_received;
    a11::Promise<data::WireMessage> client_received;
    a11::Promise<a11::Unit> server_done;
    a11::Promise<a11::Unit> client_done;

    ShmWireOptions server_shm;
    server_shm.compact_envelopes = tc.server_compact;
    server_shm.ring_bytes = 256 * 1024;
    auto server = ShmWireServer::Create(
        sock.path(),
        [&accepted_promise, &server_received,
         &server_done](std::shared_ptr<ShmWireStream> stream) {
          (void)accepted_promise.SetValue(stream);
          return stream->Accept(
              [&server_received](std::optional<data::WireMessage> msg) {
                if (msg.has_value()) {
                  (void)server_received.SetValue(std::move(*msg));
                }
                return a11::ReadyTask();
              },
              [&server_done]() {
                (void)server_done.SetValue(a11::Unit{});
                return a11::ReadyTask();
              });
        },
        {}, server_shm);
    ASSERT_TRUE(server.ok()) << server.status();
    const absl::Cleanup stop_server = [&] {
      (void)(*server)->Stop();
    };

    ShmWireOptions client_shm;
    client_shm.compact_envelopes = tc.client_compact;
    client_shm.ring_bytes = 128 * 1024;
    auto client = ShmWireStream::CreateClient(sock.path(), {}, client_shm);
    ASSERT_TRUE(client.ok()) << client.status();

    ASSERT_TRUE(
        (*client)
            ->Start(
                [&client_received](std::optional<data::WireMessage> msg) {
                  if (msg.has_value()) {
                    (void)client_received.SetValue(std::move(*msg));
                  }
                  return a11::ReadyTask();
                },
                [&client_done]() {
                  (void)client_done.SetValue(a11::Unit{});
                  return a11::ReadyTask();
                })
            .Await(absl::Now() + absl::Seconds(5))
            .ok());
    auto server_stream =
        accepted_promise.future().Await(absl::Now() + absl::Seconds(5));
    ASSERT_TRUE(server_stream.ok()) << server_stream.status();

    EXPECT_EQ((*client)->compact_envelopes(), tc.expected_compact);
    EXPECT_EQ((*server_stream)->compact_envelopes(), tc.expected_compact);
    // Negotiated ring capacity takes min(server, client).
    EXPECT_EQ((*client)->ring_capacity(), 128U * 1024U);
    EXPECT_EQ((*server_stream)->ring_capacity(), 128U * 1024U);

    const data::WireMessage req =
        MakeChunkMessage("req-node", "client-to-server-payload", 0);
    const data::WireMessage rep =
        MakeChunkMessage("rep-node", "server-to-client-payload", 0);
    ASSERT_TRUE((*client)->Send(req).ok());
    auto got_req =
        server_received.future().Await(absl::Now() + absl::Seconds(5));
    ASSERT_TRUE(got_req.ok()) << got_req.status();
    EXPECT_EQ(*got_req, req);

    ASSERT_TRUE((*server_stream)->Send(rep).ok());
    auto got_rep =
        client_received.future().Await(absl::Now() + absl::Seconds(5));
    ASSERT_TRUE(got_rep.ok()) << got_rep.status();
    EXPECT_EQ(*got_rep, rep);

    ASSERT_TRUE((*client)->HalfClose({{"x-client", "ok"}}).ok());
    ASSERT_TRUE((*server_stream)->HalfClose({{"x-server", "ok"}}).ok());
    ASSERT_TRUE((*client)
                    ->DrainOutgoingMessages()
                    .Await(absl::Now() + absl::Seconds(5))
                    .ok());
    ASSERT_TRUE((*server_stream)
                    ->DrainOutgoingMessages()
                    .Await(absl::Now() + absl::Seconds(5))
                    .ok());
    ASSERT_TRUE(
        client_done.future().Await(absl::Now() + absl::Seconds(5)).ok());
    ASSERT_TRUE(
        server_done.future().Await(absl::Now() + absl::Seconds(5)).ok());
    EXPECT_TRUE((*client)->GetStatus().ok()) << (*client)->GetStatus();
    EXPECT_TRUE((*server_stream)->GetStatus().ok())
        << (*server_stream)->GetStatus();
  }
}

TEST(ShmWireStreamTest, DeferredAcceptStillReceivesFirstMessage) {
  TempSocketPath sock;
  a11::Promise<std::shared_ptr<ShmWireStream>> accepted_promise;
  auto server = ShmWireServer::Create(
      sock.path(), [&accepted_promise](std::shared_ptr<ShmWireStream> stream) {
        (void)accepted_promise.SetValue(std::move(stream));
        return a11::ReadyTask();
      });
  ASSERT_TRUE(server.ok()) << server.status();
  const absl::Cleanup stop_server = [&] {
    (void)(*server)->Stop();
  };

  auto client = ShmWireStream::CreateClient(sock.path());
  ASSERT_TRUE(client.ok()) << client.status();
  a11::Promise<a11::Unit> client_done;
  ASSERT_TRUE(
      (*client)
          ->Start(
              [](std::optional<data::WireMessage>) { return a11::ReadyTask(); },
              [&client_done]() {
                (void)client_done.SetValue(a11::Unit{});
                return a11::ReadyTask();
              })
          .Await(absl::Now() + absl::Seconds(5))
          .ok());

  // Send BEFORE server calls Accept().
  const data::WireMessage first =
      MakeChunkMessage("early", "arrived-before-accept", 0);
  ASSERT_TRUE((*client)->Send(first).ok());
  ASSERT_TRUE((*client)->HalfClose().ok());

  auto server_stream =
      accepted_promise.future().Await(absl::Now() + absl::Seconds(5));
  ASSERT_TRUE(server_stream.ok()) << server_stream.status();

  a11::Promise<data::WireMessage> got_first;
  a11::Promise<a11::Unit> server_done;
  ASSERT_TRUE((*server_stream)
                  ->Accept(
                      [&got_first](std::optional<data::WireMessage> msg) {
                        if (msg.has_value()) {
                          (void)got_first.SetValue(std::move(*msg));
                        }
                        return a11::ReadyTask();
                      },
                      [&server_done]() {
                        (void)server_done.SetValue(a11::Unit{});
                        return a11::ReadyTask();
                      })
                  .Await(absl::Now() + absl::Seconds(5))
                  .ok());

  auto received = got_first.future().Await(absl::Now() + absl::Seconds(5));
  ASSERT_TRUE(received.ok()) << received.status();
  EXPECT_EQ(*received, first);
  ASSERT_TRUE((*server_stream)->HalfClose().ok());
  ASSERT_TRUE(client_done.future().Await(absl::Now() + absl::Seconds(5)).ok());
  ASSERT_TRUE(server_done.future().Await(absl::Now() + absl::Seconds(5)).ok());
}

TEST(ShmWireStreamTest, OversizedMessageChunkingAndReassembly) {
  for (const bool compact : {true, false}) {
    SCOPED_TRACE(compact ? "compact" : "msgpack");
    TempSocketPath sock;
    ShmWireOptions shm_opts;
    shm_opts.ring_bytes = 128 * 1024;  // 128 KiB ring
    shm_opts.compact_envelopes = compact;

    a11::Promise<std::shared_ptr<ShmWireStream>> accepted;
    a11::Promise<data::WireMessage> server_got;
    a11::Promise<data::WireMessage> client_got;
    a11::Promise<a11::Unit> server_done;
    a11::Promise<a11::Unit> client_done;

    auto server = ShmWireServer::Create(
        sock.path(),
        [&accepted, &server_got,
         &server_done](std::shared_ptr<ShmWireStream> stream) {
          (void)accepted.SetValue(stream);
          return stream->Accept(
              [&server_got](std::optional<data::WireMessage> msg) {
                if (msg.has_value()) {
                  (void)server_got.SetValue(std::move(*msg));
                }
                return a11::ReadyTask();
              },
              [&server_done]() {
                (void)server_done.SetValue(a11::Unit{});
                return a11::ReadyTask();
              });
        },
        {}, shm_opts);
    ASSERT_TRUE(server.ok()) << server.status();
    const absl::Cleanup stop_server = [&] {
      (void)(*server)->Stop();
    };

    auto client = ShmWireStream::CreateClient(sock.path(), {}, shm_opts);
    ASSERT_TRUE(client.ok()) << client.status();
    ASSERT_TRUE((*client)
                    ->Start(
                        [&client_got](std::optional<data::WireMessage> msg) {
                          if (msg.has_value()) {
                            (void)client_got.SetValue(std::move(*msg));
                          }
                          return a11::ReadyTask();
                        },
                        [&client_done]() {
                          (void)client_done.SetValue(a11::Unit{});
                          return a11::ReadyTask();
                        })
                    .Await(absl::Now() + absl::Seconds(5))
                    .ok());
    auto srv_stream = accepted.future().Await(absl::Now() + absl::Seconds(5));
    ASSERT_TRUE(srv_stream.ok()) << srv_stream.status();

    // 512 KiB payload over a 128 KiB ring (> 4x ring size, ~16 chunks!).
    const std::string big_a = MakePatternPayload(512 * 1024 + 137, 101);
    const std::string big_b = MakePatternPayload(640 * 1024 + 29, 202);
    const data::WireMessage msg_a = MakeChunkMessage("big-a", big_a, 0);
    const data::WireMessage msg_b = MakeChunkMessage("big-b", big_b, 1);

    ASSERT_TRUE((*client)->Send(msg_a).ok());
    ASSERT_TRUE((*srv_stream)->Send(msg_b).ok());

    auto got_a = server_got.future().Await(absl::Now() + absl::Seconds(10));
    ASSERT_TRUE(got_a.ok()) << got_a.status();
    EXPECT_EQ(*got_a, msg_a);

    auto got_b = client_got.future().Await(absl::Now() + absl::Seconds(10));
    ASSERT_TRUE(got_b.ok()) << got_b.status();
    EXPECT_EQ(*got_b, msg_b);

    ASSERT_TRUE((*client)->HalfClose().ok());
    ASSERT_TRUE((*srv_stream)->HalfClose().ok());
    ASSERT_TRUE(
        client_done.future().Await(absl::Now() + absl::Seconds(5)).ok());
    ASSERT_TRUE(
        server_done.future().Await(absl::Now() + absl::Seconds(5)).ok());
  }
}

TEST(ShmWireStreamTest, RingWrapAroundStressTest) {
  ShmWireOptions shm_opts;
  shm_opts.ring_bytes = kMinShmRingBytes;  // 64 KiB ring
  shm_opts.compact_envelopes = true;
  auto pair = ShmWireStream::CreatePair({}, shm_opts);
  ASSERT_TRUE(pair.ok()) << pair.status();
  auto [sender, receiver] = std::move(*pair);

  constexpr int kTotalMessages = 2500;
  std::atomic<int> received_count{0};
  a11::Promise<a11::Unit> all_received;
  a11::Promise<a11::Unit> sender_done;
  a11::Promise<a11::Unit> receiver_done;

  ASSERT_TRUE(
      receiver
          ->Accept(
              [&](std::optional<data::WireMessage> msg) {
                if (!msg.has_value()) {
                  return a11::ReadyTask();
                }
                const int idx =
                    received_count.fetch_add(1, std::memory_order_relaxed);
                EXPECT_EQ(msg->node_fragments.size(), 1U);
                if (msg->node_fragments.size() == 1U) {
                  const data::NodeFragment& frag = msg->node_fragments.front();
                  EXPECT_EQ(frag.seq, static_cast<std::uint32_t>(idx));
                  const auto chunk = frag.GetChunk();
                  EXPECT_TRUE(chunk.ok()) << chunk.status();
                  if (chunk.ok()) {
                    const size_t expected_len =
                        37U + static_cast<size_t>((idx * 521) % 3997);
                    EXPECT_EQ(
                        (*chunk)->data,
                        MakePatternPayload(expected_len,
                                           static_cast<std::uint32_t>(idx)));
                  }
                }
                if (idx + 1 == kTotalMessages) {
                  (void)all_received.SetValue(a11::Unit{});
                }
                return a11::ReadyTask();
              },
              [&receiver_done]() {
                (void)receiver_done.SetValue(a11::Unit{});
                return a11::ReadyTask();
              })
          .Await(absl::Now() + absl::Seconds(5))
          .ok());

  ASSERT_TRUE(
      sender
          ->Start(
              [](std::optional<data::WireMessage>) { return a11::ReadyTask(); },
              [&sender_done]() {
                (void)sender_done.SetValue(a11::Unit{});
                return a11::ReadyTask();
              })
          .Await(absl::Now() + absl::Seconds(5))
          .ok());

  // Total payload ~5 MiB across a 64 KiB ring (> 75x wrap-arounds).
  for (int i = 0; i < kTotalMessages; ++i) {
    const size_t len = 37U + static_cast<size_t>((i * 521) % 3997);
    ASSERT_TRUE(
        sender
            ->Send(MakeChunkMessage(
                "wrap", MakePatternPayload(len, static_cast<std::uint32_t>(i)),
                static_cast<std::uint32_t>(i)))
            .ok());
  }

  ASSERT_TRUE(
      all_received.future().Await(absl::Now() + absl::Seconds(15)).ok());
  EXPECT_EQ(received_count.load(), kTotalMessages);

  ASSERT_TRUE(sender->HalfClose().ok());
  ASSERT_TRUE(receiver->HalfClose().ok());
  ASSERT_TRUE(sender->DrainOutgoingMessages()
                  .Await(absl::Now() + absl::Seconds(5))
                  .ok());
  ASSERT_TRUE(sender_done.future().Await(absl::Now() + absl::Seconds(5)).ok());
  ASSERT_TRUE(
      receiver_done.future().Await(absl::Now() + absl::Seconds(5)).ok());
  EXPECT_TRUE(sender->GetStatus().ok()) << sender->GetStatus();
  EXPECT_TRUE(receiver->GetStatus().ok()) << receiver->GetStatus();
}

TEST(ShmWireStreamTest, AbortPropagatesStatusAndUnblocksBackpressure) {
  // Part 1: Direct Abort() status propagation.
  {
    auto pair = ShmWireStream::CreatePair();
    ASSERT_TRUE(pair.ok()) << pair.status();
    auto [a, b] = std::move(*pair);
    a11::Promise<a11::Unit> a_done;
    a11::Promise<a11::Unit> b_done;
    ASSERT_TRUE(
        a->Start(
             [](std::optional<data::WireMessage>) { return a11::ReadyTask(); },
             [&a_done]() {
               (void)a_done.SetValue(a11::Unit{});
               return a11::ReadyTask();
             })
            .Await(absl::Now() + absl::Seconds(5))
            .ok());
    ASSERT_TRUE(
        b->Accept(
             [](std::optional<data::WireMessage>) { return a11::ReadyTask(); },
             [&b_done]() {
               (void)b_done.SetValue(a11::Unit{});
               return a11::ReadyTask();
             })
            .Await(absl::Now() + absl::Seconds(5))
            .ok());

    ASSERT_TRUE(a->Abort(absl::DataLossError("corrupt shm payload")).ok());
    ASSERT_TRUE(a_done.future().Await(absl::Now() + absl::Seconds(5)).ok());
    ASSERT_TRUE(b_done.future().Await(absl::Now() + absl::Seconds(5)).ok());
    EXPECT_EQ(b->GetStatus().code(), absl::StatusCode::kDataLoss);
    EXPECT_EQ(b->GetStatus().message(), "corrupt shm payload");
  }

  // Part 2: Abort while consumer is blocked and ring is full.
  {
    ShmWireOptions shm_opts;
    shm_opts.ring_bytes = kMinShmRingBytes;  // 64 KiB ring
    auto pair = ShmWireStream::CreatePair({}, shm_opts);
    ASSERT_TRUE(pair.ok()) << pair.status();
    auto [client, server] = std::move(*pair);

    a11::Promise<a11::Unit> first_arrived;
    a11::Promise<a11::Unit> release_consumer;
    a11::Promise<a11::Unit> client_done;
    a11::Promise<a11::Unit> server_done;
    const auto gate = release_consumer.future();
    std::atomic<int> received{0};

    ASSERT_TRUE(server
                    ->Accept(
                        [&](std::optional<data::WireMessage> msg) -> a11::Task {
                          if (!msg.has_value()) {
                            return a11::ReadyTask();
                          }
                          if (received.fetch_add(1) == 0) {
                            (void)first_arrived.SetValue(a11::Unit{});
                            return gate;
                          }
                          return a11::ReadyTask();
                        },
                        [&server_done]() {
                          (void)server_done.SetValue(a11::Unit{});
                          return a11::ReadyTask();
                        })
                    .Await(absl::Now() + absl::Seconds(5))
                    .ok());

    ASSERT_TRUE(client
                    ->Start(
                        [](std::optional<data::WireMessage>) {
                          return a11::ReadyTask();
                        },
                        [&client_done]() {
                          (void)client_done.SetValue(a11::Unit{});
                          return a11::ReadyTask();
                        })
                    .Await(absl::Now() + absl::Seconds(5))
                    .ok());

    // Flood 64 * 4 KiB = 256 KiB into a 64 KiB ring while consumer is stalled.
    for (int i = 0; i < 64; ++i) {
      ASSERT_TRUE(client
                      ->Send(MakeChunkMessage("bp", std::string(4096, 'b'),
                                              static_cast<std::uint32_t>(i)))
                      .ok());
      if (i == 0) {
        ASSERT_TRUE(
            first_arrived.future().Await(absl::Now() + absl::Seconds(5)).ok());
      }
    }
    thread::SleepFor(absl::Milliseconds(50));
    EXPECT_EQ(received.load(), 1);

    ASSERT_TRUE(server->Abort(absl::CancelledError("reader aborted")).ok());
    (void)release_consumer.SetValue(a11::Unit{});
    ASSERT_TRUE(
        client_done.future().Await(absl::Now() + absl::Seconds(5)).ok());
    ASSERT_TRUE(
        server_done.future().Await(absl::Now() + absl::Seconds(5)).ok());
    EXPECT_EQ(client->GetStatus().code(), absl::StatusCode::kCancelled);
  }
}

TEST(ShmWireStreamTest, MultiClientConcurrency) {
  TempSocketPath sock;
  ShmWireOptions server_shm;
  server_shm.io_threads = 2;
  server_shm.ring_bytes = 128 * 1024;

  auto server = ShmWireServer::Create(
      sock.path(),
      [](std::shared_ptr<ShmWireStream> stream) {
        return stream->Accept(
            [stream](std::optional<data::WireMessage> msg) {
              if (!msg.has_value()) {
                (void)stream->HalfClose();
                return a11::ReadyTask();
              }
              const absl::Status sent = stream->Send(std::move(*msg));
              return sent.ok() ? a11::ReadyTask() : a11::FailedTask(sent);
            },
            []() { return a11::ReadyTask(); });
      },
      {}, server_shm);
  ASSERT_TRUE(server.ok()) << server.status();
  const absl::Cleanup stop_server = [&] {
    (void)(*server)->Stop();
  };

  constexpr int kClients = 4;
  constexpr int kMessagesPerClient = 100;
  std::vector<a11::Task> tasks;
  tasks.reserve(kClients);

  for (int c = 0; c < kClients; ++c) {
    tasks.push_back(a11::SubmitTask([&sock, c]() -> absl::Status {
      ABSL_ASSIGN_OR_RETURN(std::shared_ptr<ShmWireStream> client,
                            ShmWireStream::CreateClient(sock.path()));
      auto done = std::make_shared<a11::Promise<a11::Unit>>();
      auto received = std::make_shared<std::atomic<int>>(0);
      auto all_echoed = std::make_shared<a11::Promise<a11::Unit>>();

      ABSL_RETURN_IF_ERROR(
          client
              ->Start(
                  [c, received, all_echoed](
                      std::optional<data::WireMessage> msg) -> a11::Task {
                    if (!msg.has_value()) {
                      return a11::ReadyTask();
                    }
                    const int idx =
                        received->fetch_add(1, std::memory_order_relaxed);
                    if (msg->node_fragments.size() != 1U) {
                      return a11::FailedTask(
                          absl::DataLossError("unexpected fragment count"));
                    }
                    const auto chunk = msg->node_fragments.front().GetChunk();
                    if (!chunk.ok()) {
                      return a11::FailedTask(chunk.status());
                    }
                    const std::string expected =
                        absl::StrCat("client-", c, "-msg-", idx);
                    if ((*chunk)->data != expected) {
                      return a11::FailedTask(
                          absl::DataLossError("echo payload mismatch"));
                    }
                    if (idx + 1 == kMessagesPerClient) {
                      (void)all_echoed->SetValue(a11::Unit{});
                    }
                    return a11::ReadyTask();
                  },
                  [done]() {
                    (void)done->SetValue(a11::Unit{});
                    return a11::ReadyTask();
                  })
              .Await(absl::Now() + absl::Seconds(5))
              .status());

      for (int i = 0; i < kMessagesPerClient; ++i) {
        ABSL_RETURN_IF_ERROR(client->Send(MakeChunkMessage(
            absl::StrCat("c", c), absl::StrCat("client-", c, "-msg-", i),
            static_cast<std::uint32_t>(i))));
      }
      ABSL_RETURN_IF_ERROR(
          all_echoed->future().Await(absl::Now() + absl::Seconds(10)).status());
      ABSL_RETURN_IF_ERROR(client->HalfClose());
      ABSL_RETURN_IF_ERROR(client->DrainOutgoingMessages()
                               .Await(absl::Now() + absl::Seconds(5))
                               .status());
      ABSL_RETURN_IF_ERROR(
          done->future().Await(absl::Now() + absl::Seconds(5)).status());
      return client->GetStatus();
    }));
  }

  for (a11::Task& task : tasks) {
    const absl::Status status =
        task.Await(absl::Now() + absl::Seconds(15)).status();
    EXPECT_TRUE(status.ok()) << status;
  }
  EXPECT_GE((*server)->active_io_loops(), 2U);
}

TEST(ShmWireStreamTest, EndToEndSessionActionRpcAndTenThousandMessageFlood) {
  TempSocketPath sock;

  auto registry = std::make_shared<actions::ActionRegistry>();

  actions::ActionSchema echo_schema{
      .name = "echo",
      .inputs = {{"in",
                  actions::ActionPortSchema{
                      .name = "in", .type = "application/octet-stream"}}},
      .outputs = {{"out",
                   actions::ActionPortSchema{
                       .name = "out", .type = "application/octet-stream"}}},
  };
  ASSERT_TRUE(
      registry
          ->Register(
              "echo", echo_schema,
              [](std::shared_ptr<actions::Action> action) {
                return a11::SubmitTask([action = std::move(
                                            action)]() -> absl::Status {
                  ABSL_ASSIGN_OR_RETURN(auto input, action->GetInput("in"));
                  ABSL_ASSIGN_OR_RETURN(auto output, action->GetOutput("out"));
                  ABSL_ASSIGN_OR_RETURN(
                      std::optional<data::Chunk> chunk,
                      input->NextChunk().Await(absl::Now() + absl::Seconds(5)));
                  if (!chunk.has_value()) {
                    return absl::FailedPreconditionError("echo missing input");
                  }
                  return output
                      ->PutChunk(std::move(*chunk), std::nullopt,
                                 /*final=*/true)
                      .Await(absl::Now() + absl::Seconds(5))
                      .status();
                });
              })
          .ok());

  actions::ActionSchema flood_schema{
      .name = "flood",
      .inputs = {{"stream",
                  actions::ActionPortSchema{
                      .name = "stream", .type = "application/octet-stream"}}},
      .outputs = {{"summary",
                   actions::ActionPortSchema{
                       .name = "summary", .type = "application/octet-stream"}}},
  };
  ASSERT_TRUE(
      registry
          ->Register("flood", flood_schema,
                     [](std::shared_ptr<actions::Action> action) {
                       return a11::SubmitTask(
                           [action = std::move(action)]() -> absl::Status {
                             ABSL_ASSIGN_OR_RETURN(auto input,
                                                   action->GetInput("stream"));
                             ABSL_ASSIGN_OR_RETURN(
                                 auto output, action->GetOutput("summary"));
                             std::uint64_t count = 0;
                             std::uint64_t total_bytes = 0;
                             for (;;) {
                               ABSL_ASSIGN_OR_RETURN(
                                   std::optional<data::Chunk> chunk,
                                   input->NextChunk().Await(absl::Now() +
                                                            absl::Seconds(20)));
                               if (!chunk.has_value()) {
                                 break;
                               }
                               ++count;
                               total_bytes += chunk->data.size();
                             }
                             data::Chunk summary{
                                 .data = absl::StrCat(count, ":", total_bytes)};
                             return output
                                 ->PutChunk(std::move(summary), std::nullopt,
                                            /*final=*/true)
                                 .Await(absl::Now() + absl::Seconds(5))
                                 .status();
                           });
                     })
          .ok());

  auto service = service::Service::CreateShared(registry);
  ASSERT_TRUE(service.ok()) << service.status();

  // Tight 64 KiB SHM ring to force sustained ring backpressure across 10,000
  // streamed chunks!
  a11::Promise<std::shared_ptr<service::Session>> server_session_promise;
  ShmWireOptions shm_opts;
  shm_opts.ring_bytes = kMinShmRingBytes;
  shm_opts.compact_envelopes = true;
  auto server = ShmWireServer::Create(
      sock.path(),
      [service = *service,
       &server_session_promise](std::shared_ptr<ShmWireStream> stream) {
        const auto started = service->StartStreamHandler(std::move(stream));
        if (!started.ok()) {
          return a11::FailedTask(started.status());
        }
        (void)server_session_promise.SetValue(*started);
        return a11::ReadyTask();
      },
      {}, shm_opts);
  ASSERT_TRUE(server.ok()) << server.status();
  const absl::Cleanup cleanup = [&] {
    (void)(*service)->Abort(absl::CancelledError("test cleanup"));
    (void)(*server)->Stop();
  };

  service::SessionOptions session_opts;
  session_opts.no_stream_timeout = absl::InfiniteDuration();
  auto client_session =
      service::Session::CreateShared("shm-client", {}, {}, {}, session_opts);
  ASSERT_TRUE(client_session.ok()) << client_session.status();

  auto client_stream = ShmWireStream::CreateClient(sock.path(), {}, shm_opts);
  ASSERT_TRUE(client_stream.ok()) << client_stream.status();
  auto attached =
      (*client_session)->AddStream(*client_stream, service::StreamMode::kStart);
  ASSERT_TRUE(attached.ok()) << attached.status();
  ASSERT_TRUE(attached->Await(absl::Now() + absl::Seconds(5)).ok());

  // 1. Unary Action RPC over ShmWireStream.
  {
    auto action = actions::Action::Create(echo_schema, "echo-1", {},
                                          (*client_session)->GetNodeMap(),
                                          *client_stream, *client_session);
    ASSERT_TRUE(action.ok()) << action.status();
    ASSERT_TRUE((*action)->Call().Await(absl::Now() + absl::Seconds(5)).ok());
    auto in = (*action)->GetInput("in");
    ASSERT_TRUE(in.ok()) << in.status();
    auto out = (*action)->GetOutput("out");
    ASSERT_TRUE(out.ok()) << out.status();
    ASSERT_TRUE((*in)
                    ->Finalize(data::Chunk{.data = "rpc-over-shm"},
                               nodes::FinalizeOptions{.wait = true})
                    .Await(absl::Now() + absl::Seconds(5))
                    .ok());
    auto reply = (*out)->NextChunk().Await(absl::Now() + absl::Seconds(5));
    ASSERT_TRUE(reply.ok()) << reply.status();
    ASSERT_TRUE(reply->has_value());
    EXPECT_EQ((*reply)->data, "rpc-over-shm");
    ASSERT_TRUE((*action)->Wait(absl::Seconds(5)).Await().ok());
  }

  // 2. 10,000-message streaming flood under tight 64 KiB ring backpressure.
  {
    constexpr int kFloodMessages = 10000;
    constexpr size_t kChunkBytes = 64;
    auto action = actions::Action::Create(flood_schema, "flood-1", {},
                                          (*client_session)->GetNodeMap(),
                                          *client_stream, *client_session);
    ASSERT_TRUE(action.ok()) << action.status();
    ASSERT_TRUE((*action)->Call().Await(absl::Now() + absl::Seconds(5)).ok());
    auto in = (*action)->GetInput("stream");
    ASSERT_TRUE(in.ok()) << in.status();
    auto out = (*action)->GetOutput("summary");
    ASSERT_TRUE(out.ok()) << out.status();

    const std::string payload(kChunkBytes, 'F');
    for (int i = 0; i < kFloodMessages - 1; ++i) {
      ASSERT_TRUE((*in)
                      ->PutChunk(data::Chunk{.data = payload})
                      .Await(absl::Now() + absl::Seconds(20))
                      .ok());
    }
    ASSERT_TRUE((*in)
                    ->Finalize(data::Chunk{.data = payload},
                               nodes::FinalizeOptions{.wait = true})
                    .Await(absl::Now() + absl::Seconds(20))
                    .ok());

    auto summary = (*out)->NextChunk().Await(absl::Now() + absl::Seconds(20));
    ASSERT_TRUE(summary.ok()) << summary.status();
    ASSERT_TRUE(summary->has_value());
    EXPECT_EQ(
        (*summary)->data,
        absl::StrCat(kFloodMessages, ":",
                     static_cast<std::uint64_t>(kFloodMessages) * kChunkBytes));
    ASSERT_TRUE((*action)->Wait(absl::Seconds(10)).Await().ok());
  }

  ASSERT_TRUE((*client_session)->HalfClose().ok());
  auto server_session =
      server_session_promise.future().Await(absl::Now() + absl::Seconds(5));
  ASSERT_TRUE(server_session.ok()) << server_session.status();
  ASSERT_TRUE((*server_session)->HalfClose().ok());
  EXPECT_TRUE(
      (*client_session)->Done().Await(absl::Now() + absl::Seconds(5)).ok());
  EXPECT_TRUE(
      (*server_session)->Done().Await(absl::Now() + absl::Seconds(5)).ok());
  EXPECT_TRUE((*client_session)->GetStatus().ok())
      << (*client_session)->GetStatus();
  EXPECT_TRUE((*server_session)->GetStatus().ok())
      << (*server_session)->GetStatus();
}

TEST(ShmWireStreamTest, ServerStopUnlinksSocketAndWakesActiveStreams) {
  TempSocketPath sock;
  a11::Promise<std::shared_ptr<ShmWireStream>> accepted;
  a11::Promise<a11::Unit> server_stream_done;

  auto server = ShmWireServer::Create(
      sock.path(),
      [&accepted, &server_stream_done](std::shared_ptr<ShmWireStream> stream) {
        (void)accepted.SetValue(stream);
        return stream->Accept(
            [](std::optional<data::WireMessage>) { return a11::ReadyTask(); },
            [&server_stream_done]() {
              (void)server_stream_done.SetValue(a11::Unit{});
              return a11::ReadyTask();
            });
      });
  ASSERT_TRUE(server.ok()) << server.status();
  EXPECT_TRUE((*server)->running());
  EXPECT_EQ((*server)->socket_path(), sock.path());
  EXPECT_TRUE(std::filesystem::exists(sock.path()));

  auto client = ShmWireStream::CreateClient(sock.path());
  ASSERT_TRUE(client.ok()) << client.status();
  a11::Promise<a11::Unit> client_done;
  ASSERT_TRUE(
      (*client)
          ->Start(
              [](std::optional<data::WireMessage>) { return a11::ReadyTask(); },
              [&client_done]() {
                (void)client_done.SetValue(a11::Unit{});
                return a11::ReadyTask();
              })
          .Await(absl::Now() + absl::Seconds(5))
          .ok());
  ASSERT_TRUE(accepted.future().Await(absl::Now() + absl::Seconds(5)).ok());

  ASSERT_TRUE((*server)->Stop().ok());
  EXPECT_FALSE((*server)->running());
  EXPECT_FALSE(std::filesystem::exists(sock.path()));
  // Idempotent second Stop().
  EXPECT_TRUE((*server)->Stop().ok());

  ASSERT_TRUE(client_done.future().Await(absl::Now() + absl::Seconds(5)).ok());
  ASSERT_TRUE(
      server_stream_done.future().Await(absl::Now() + absl::Seconds(5)).ok());
  EXPECT_FALSE((*client)->GetStatus().ok());
}

#endif  // !defined(__EMSCRIPTEN__) && !defined(_WIN32)

}  // namespace
}  // namespace a11::net
