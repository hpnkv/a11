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

#include "a11/net/udp_wire_stream.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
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
#include "thread/concurrency.h"

namespace a11::net {
namespace {

constexpr absl::Duration kTestTimeout = absl::Seconds(10);

data::WireMessage MakeNodeMessage(std::string id, std::string payload,
                                  std::uint32_t seq) {
  return data::WireMessage{
      .node_fragments = {{.id = std::move(id),
                          .data = data::Chunk{.data = std::move(payload)},
                          .seq = seq,
                          .continued = false}}};
}

void RunReliableUnaryRoundTrip(bool compact_envelopes) {
  a11::Promise<std::shared_ptr<UdpWireStream>> accepted_promise;
  a11::Future<std::shared_ptr<UdpWireStream>> accepted_future =
      accepted_promise.future();
  a11::Promise<data::WireMessage> server_received_promise;
  a11::Future<data::WireMessage> server_received =
      server_received_promise.future();
  a11::Promise<data::WireMessage> client_received_promise;
  a11::Future<data::WireMessage> client_received =
      client_received_promise.future();
  a11::Promise<a11::Unit> server_done_promise;
  a11::Promise<a11::Unit> client_done_promise;

  UdpWireOptions udp_options;
  udp_options.reliable = true;
  udp_options.compact_envelopes = compact_envelopes;

  absl::StatusOr<std::shared_ptr<UdpWireServer>> server = UdpWireServer::Create(
      "127.0.0.1", 0,
      [&accepted_promise, &server_received_promise,
       &server_done_promise](const std::shared_ptr<UdpWireStream>& stream) {
        (void)accepted_promise.SetValue(stream);
        return stream->Accept(
            [&server_received_promise](
                std::optional<data::WireMessage> message) {
              if (message.has_value()) {
                (void)server_received_promise.SetValue(std::move(*message));
              }
              return a11::ReadyTask();
            },
            [&server_done_promise]() {
              (void)server_done_promise.SetValue(a11::Unit{});
              return a11::ReadyTask();
            });
      },
      WireStreamOptions{}, udp_options);
  ASSERT_TRUE(server.ok()) << server.status();
  const absl::Cleanup stop_server = [&] {
    (void)(*server)->Stop();
  };
  ASSERT_TRUE((*server)->running());
  const std::uint16_t port = (*server)->port();
  ASSERT_GT(port, 0);

  absl::StatusOr<std::shared_ptr<UdpWireStream>> client =
      UdpWireStream::CreateClient("127.0.0.1", port, WireStreamOptions{},
                                  udp_options);
  ASSERT_TRUE(client.ok()) << client.status();
  ASSERT_TRUE((*client)
                  ->Start(
                      [&client_received_promise](
                          std::optional<data::WireMessage> message) {
                        if (message.has_value()) {
                          (void)client_received_promise.SetValue(
                              std::move(*message));
                        }
                        return a11::ReadyTask();
                      },
                      [&client_done_promise]() {
                        (void)client_done_promise.SetValue(a11::Unit{});
                        return a11::ReadyTask();
                      })
                  .Await(absl::Now() + kTestTimeout)
                  .ok());

  absl::StatusOr<std::shared_ptr<UdpWireStream>> server_stream =
      accepted_future.Await(absl::Now() + kTestTimeout);
  ASSERT_TRUE(server_stream.ok()) << server_stream.status();

  EXPECT_TRUE((*client)->reliable());
  EXPECT_EQ((*client)->compact_envelopes(), compact_envelopes);
  EXPECT_TRUE((*server_stream)->reliable());
  EXPECT_EQ((*server_stream)->compact_envelopes(), compact_envelopes);

  const data::WireMessage request =
      MakeNodeMessage("action-1#request", "hello-udp", 0);
  ASSERT_TRUE((*client)->Send(request).ok());
  absl::StatusOr<data::WireMessage> got_request =
      server_received.Await(absl::Now() + kTestTimeout);
  ASSERT_TRUE(got_request.ok()) << got_request.status();
  EXPECT_EQ(*got_request, request);

  const data::WireMessage reply =
      MakeNodeMessage("action-1#reply", "world-udp", 0);
  ASSERT_TRUE((*server_stream)->Send(reply).ok());
  absl::StatusOr<data::WireMessage> got_reply =
      client_received.Await(absl::Now() + kTestTimeout);
  ASSERT_TRUE(got_reply.ok()) << got_reply.status();
  EXPECT_EQ(*got_reply, reply);

  ASSERT_TRUE((*client)->HalfClose().ok());
  ASSERT_TRUE((*server_stream)->HalfClose().ok());
  ASSERT_TRUE((*client)
                  ->DrainOutgoingMessages()
                  .Await(absl::Now() + kTestTimeout)
                  .ok());
  ASSERT_TRUE((*server_stream)
                  ->DrainOutgoingMessages()
                  .Await(absl::Now() + kTestTimeout)
                  .ok());
  EXPECT_TRUE(
      client_done_promise.future().Await(absl::Now() + kTestTimeout).ok());
  EXPECT_TRUE(
      server_done_promise.future().Await(absl::Now() + kTestTimeout).ok());
  EXPECT_TRUE((*client)->GetStatus().ok()) << (*client)->GetStatus();
  EXPECT_TRUE((*server_stream)->GetStatus().ok())
      << (*server_stream)->GetStatus();
}

TEST(UdpWireStreamTest, OptionsValidation) {
  UdpWireOptions valid;
  EXPECT_TRUE(valid.Validate().ok());

  UdpWireOptions small_mtu;
  small_mtu.mtu_payload_bytes = 255;
  EXPECT_FALSE(small_mtu.Validate().ok());

  UdpWireOptions huge_mtu;
  huge_mtu.mtu_payload_bytes = 65001;
  EXPECT_FALSE(huge_mtu.Validate().ok());

  UdpWireOptions zero_window;
  zero_window.send_window_packets = 0;
  EXPECT_FALSE(zero_window.Validate().ok());

  UdpWireOptions bad_rto;
  bad_rto.retransmit_interval = absl::ZeroDuration();
  EXPECT_FALSE(bad_rto.Validate().ok());

  UdpWireOptions bad_connect;
  bad_connect.connect_timeout = absl::ZeroDuration();
  EXPECT_FALSE(bad_connect.Validate().ok());

  UdpWireOptions bad_idle;
  bad_idle.idle_timeout = absl::Milliseconds(-1);
  EXPECT_FALSE(bad_idle.Validate().ok());

  UdpWireOptions infinite_idle;
  infinite_idle.idle_timeout = absl::InfiniteDuration();
  EXPECT_TRUE(infinite_idle.Validate().ok());
}

TEST(UdpWireStreamTest, ReliableUnaryRoundTripCompactEnvelopes) {
  RunReliableUnaryRoundTrip(/*compact_envelopes=*/true);
}

TEST(UdpWireStreamTest, ReliableUnaryRoundTripPlainMsgpack) {
  RunReliableUnaryRoundTrip(/*compact_envelopes=*/false);
}

TEST(UdpWireStreamTest, LargeMultiMtuMessageRoundTrip) {
  constexpr size_t kLargePayloadBytes = 128 * 1024;
  std::string large_payload(kLargePayloadBytes, '\0');
  for (size_t i = 0; i < kLargePayloadBytes; ++i) {
    large_payload[i] = static_cast<char>((i * 31U + 17U) & 0xFFU);
  }

  a11::Promise<data::WireMessage> client_echo_promise;
  a11::Future<data::WireMessage> client_echo = client_echo_promise.future();

  UdpWireOptions udp_options;
  udp_options.mtu_payload_bytes = 1200;
  udp_options.reliable = true;
  udp_options.compact_envelopes = true;

  absl::StatusOr<std::shared_ptr<UdpWireServer>> server = UdpWireServer::Create(
      "127.0.0.1", 0,
      [](const std::shared_ptr<UdpWireStream>& stream) {
        return stream->Accept(
            [stream](std::optional<data::WireMessage> message) {
              if (!message.has_value()) {
                (void)stream->HalfClose();
                return a11::ReadyTask();
              }
              const absl::Status sent = stream->Send(std::move(*message));
              return sent.ok() ? a11::ReadyTask() : a11::FailedTask(sent);
            },
            []() { return a11::ReadyTask(); });
      },
      WireStreamOptions{}, udp_options);
  ASSERT_TRUE(server.ok()) << server.status();
  const absl::Cleanup stop_server = [&] {
    (void)(*server)->Stop();
  };

  absl::StatusOr<std::shared_ptr<UdpWireStream>> client =
      UdpWireStream::CreateClient("127.0.0.1", (*server)->port(),
                                  WireStreamOptions{}, udp_options);
  ASSERT_TRUE(client.ok()) << client.status();
  a11::Promise<a11::Unit> client_done;
  ASSERT_TRUE(
      (*client)
          ->Start(
              [&client_echo_promise](std::optional<data::WireMessage> message) {
                if (message.has_value()) {
                  (void)client_echo_promise.SetValue(std::move(*message));
                }
                return a11::ReadyTask();
              },
              [&client_done]() {
                (void)client_done.SetValue(a11::Unit{});
                return a11::ReadyTask();
              })
          .Await(absl::Now() + kTestTimeout)
          .ok());

  const data::WireMessage large_msg =
      MakeNodeMessage("large-node", large_payload, 0);
  ASSERT_TRUE((*client)->Send(large_msg).ok());
  absl::StatusOr<data::WireMessage> echoed =
      client_echo.Await(absl::Now() + kTestTimeout);
  ASSERT_TRUE(echoed.ok()) << echoed.status();
  EXPECT_EQ(*echoed, large_msg);

  ASSERT_TRUE((*client)->HalfClose().ok());
  ASSERT_TRUE((*client)
                  ->DrainOutgoingMessages()
                  .Await(absl::Now() + kTestTimeout)
                  .ok());
  EXPECT_TRUE(client_done.future().Await(absl::Now() + kTestTimeout).ok());
}

TEST(UdpWireStreamTest, HalfCloseWithTrailersAndDrainOutgoing) {
  a11::Promise<std::shared_ptr<UdpWireStream>> accepted_promise;
  a11::Promise<a11::Unit> server_eof;
  a11::Promise<a11::Unit> client_eof;
  a11::Promise<a11::Unit> server_done;
  a11::Promise<a11::Unit> client_done;

  absl::StatusOr<std::shared_ptr<UdpWireServer>> server = UdpWireServer::Create(
      "127.0.0.1", 0,
      [&accepted_promise, &server_eof,
       &server_done](const std::shared_ptr<UdpWireStream>& stream) {
        (void)accepted_promise.SetValue(stream);
        return stream->Accept(
            [&server_eof](std::optional<data::WireMessage> message) {
              if (!message.has_value()) {
                (void)server_eof.SetValue(a11::Unit{});
              }
              return a11::ReadyTask();
            },
            [&server_done]() {
              (void)server_done.SetValue(a11::Unit{});
              return a11::ReadyTask();
            });
      });
  ASSERT_TRUE(server.ok()) << server.status();
  const absl::Cleanup stop_server = [&] {
    (void)(*server)->Stop();
  };

  absl::StatusOr<std::shared_ptr<UdpWireStream>> client =
      UdpWireStream::CreateClient("127.0.0.1", (*server)->port());
  ASSERT_TRUE(client.ok()) << client.status();
  ASSERT_TRUE((*client)
                  ->Start(
                      [&client_eof](std::optional<data::WireMessage> message) {
                        if (!message.has_value()) {
                          (void)client_eof.SetValue(a11::Unit{});
                        }
                        return a11::ReadyTask();
                      },
                      [&client_done]() {
                        (void)client_done.SetValue(a11::Unit{});
                        return a11::ReadyTask();
                      })
                  .Await(absl::Now() + kTestTimeout)
                  .ok());

  absl::StatusOr<std::shared_ptr<UdpWireStream>> server_stream =
      accepted_promise.future().Await(absl::Now() + kTestTimeout);
  ASSERT_TRUE(server_stream.ok()) << server_stream.status();

  // Calling DrainOutgoingMessages before HalfClose must fail.
  EXPECT_EQ((*client)->DrainOutgoingMessages().Await().status().code(),
            absl::StatusCode::kFailedPrecondition);

  ASSERT_TRUE(
      (*client)->HalfClose(data::ByteMap{{"X-Client-Trailer", "done-c"}}).ok());
  ASSERT_TRUE((*client)
                  ->DrainOutgoingMessages()
                  .Await(absl::Now() + kTestTimeout)
                  .ok());
  ASSERT_TRUE(server_eof.future().Await(absl::Now() + kTestTimeout).ok());
  const std::optional<data::ByteMap> server_trailers =
      (*server_stream)->GetTrailers();
  ASSERT_TRUE(server_trailers.has_value());
  EXPECT_EQ(server_trailers->at("x-client-trailer"), "done-c");

  ASSERT_TRUE((*server_stream)
                  ->HalfClose(data::ByteMap{{"X-Server-Trailer", "done-s"}})
                  .ok());
  ASSERT_TRUE((*server_stream)
                  ->DrainOutgoingMessages()
                  .Await(absl::Now() + kTestTimeout)
                  .ok());
  ASSERT_TRUE(client_eof.future().Await(absl::Now() + kTestTimeout).ok());
  const std::optional<data::ByteMap> client_trailers = (*client)->GetTrailers();
  ASSERT_TRUE(client_trailers.has_value());
  EXPECT_EQ(client_trailers->at("x-server-trailer"), "done-s");

  EXPECT_TRUE(client_done.future().Await(absl::Now() + kTestTimeout).ok());
  EXPECT_TRUE(server_done.future().Await(absl::Now() + kTestTimeout).ok());
  EXPECT_TRUE((*client)->GetStatus().ok()) << (*client)->GetStatus();
  EXPECT_TRUE((*server_stream)->GetStatus().ok())
      << (*server_stream)->GetStatus();
}

TEST(UdpWireStreamTest, AbortPropagatesStatusToPeer) {
  a11::Promise<std::shared_ptr<UdpWireStream>> accepted_promise;
  a11::Promise<a11::Unit> server_done;
  a11::Promise<a11::Unit> client_done;

  absl::StatusOr<std::shared_ptr<UdpWireServer>> server = UdpWireServer::Create(
      "127.0.0.1", 0,
      [&accepted_promise,
       &server_done](const std::shared_ptr<UdpWireStream>& stream) {
        (void)accepted_promise.SetValue(stream);
        return stream->Accept(
            [](std::optional<data::WireMessage>) { return a11::ReadyTask(); },
            [&server_done]() {
              (void)server_done.SetValue(a11::Unit{});
              return a11::ReadyTask();
            });
      });
  ASSERT_TRUE(server.ok()) << server.status();
  const absl::Cleanup stop_server = [&] {
    (void)(*server)->Stop();
  };

  absl::StatusOr<std::shared_ptr<UdpWireStream>> client =
      UdpWireStream::CreateClient("127.0.0.1", (*server)->port());
  ASSERT_TRUE(client.ok()) << client.status();
  ASSERT_TRUE(
      (*client)
          ->Start(
              [](std::optional<data::WireMessage>) { return a11::ReadyTask(); },
              [&client_done]() {
                (void)client_done.SetValue(a11::Unit{});
                return a11::ReadyTask();
              })
          .Await(absl::Now() + kTestTimeout)
          .ok());

  absl::StatusOr<std::shared_ptr<UdpWireStream>> server_stream =
      accepted_promise.future().Await(absl::Now() + kTestTimeout);
  ASSERT_TRUE(server_stream.ok()) << server_stream.status();

  ASSERT_TRUE(
      (*client)->Abort(absl::PermissionDeniedError("udp abort test")).ok());
  EXPECT_TRUE(server_done.future().Await(absl::Now() + kTestTimeout).ok());
  EXPECT_TRUE(client_done.future().Await(absl::Now() + kTestTimeout).ok());
  EXPECT_EQ((*server_stream)->GetStatus().code(),
            absl::StatusCode::kPermissionDenied);
  EXPECT_FALSE((*client)->GetStatus().ok());
}

TEST(UdpWireStreamTest, MultiClientConcurrency) {
  constexpr size_t kClientCount = 4;
  constexpr size_t kMessagesPerClient = 16;

  absl::StatusOr<std::shared_ptr<UdpWireServer>> server = UdpWireServer::Create(
      "127.0.0.1", 0, [](const std::shared_ptr<UdpWireStream>& stream) {
        return stream->Accept(
            [stream](std::optional<data::WireMessage> message) {
              if (!message.has_value()) {
                (void)stream->HalfClose();
                return a11::ReadyTask();
              }
              const absl::Status sent = stream->Send(std::move(*message));
              return sent.ok() ? a11::ReadyTask() : a11::FailedTask(sent);
            },
            []() { return a11::ReadyTask(); });
      });
  ASSERT_TRUE(server.ok()) << server.status();
  const absl::Cleanup stop_server = [&] {
    (void)(*server)->Stop();
  };
  const std::uint16_t port = (*server)->port();

  std::vector<a11::Task> client_tasks;
  client_tasks.reserve(kClientCount);
  for (size_t client_idx = 0; client_idx < kClientCount; ++client_idx) {
    client_tasks.push_back(
        a11::SubmitTask([port, client_idx]() -> absl::Status {
          absl::StatusOr<std::shared_ptr<UdpWireStream>> client =
              UdpWireStream::CreateClient("127.0.0.1", port);
          if (!client.ok()) {
            return client.status();
          }
          auto received = std::make_shared<std::vector<data::WireMessage>>();
          auto all_received = std::make_shared<a11::Promise<a11::Unit>>();
          auto done = std::make_shared<a11::Promise<a11::Unit>>();
          const absl::Status started =
              (*client)
                  ->Start(
                      [received,
                       all_received](std::optional<data::WireMessage> message) {
                        if (message.has_value()) {
                          received->push_back(std::move(*message));
                          if (received->size() == kMessagesPerClient) {
                            (void)all_received->SetValue(a11::Unit{});
                          }
                        }
                        return a11::ReadyTask();
                      },
                      [done]() {
                        (void)done->SetValue(a11::Unit{});
                        return a11::ReadyTask();
                      })
                  .Await(absl::Now() + kTestTimeout)
                  .status();
          if (!started.ok()) {
            return started;
          }

          std::vector<data::WireMessage> expected;
          expected.reserve(kMessagesPerClient);
          for (size_t msg_idx = 0; msg_idx < kMessagesPerClient; ++msg_idx) {
            data::WireMessage msg = MakeNodeMessage(
                absl::StrCat("client-", client_idx),
                absl::StrCat("payload-", client_idx, "-", msg_idx),
                static_cast<std::uint32_t>(msg_idx));
            expected.push_back(msg);
            const absl::Status sent = (*client)->Send(std::move(msg));
            if (!sent.ok()) {
              return sent;
            }
          }
          const absl::Status got_all =
              all_received->future().Await(absl::Now() + kTestTimeout).status();
          if (!got_all.ok()) {
            return got_all;
          }
          if (*received != expected) {
            return absl::DataLossError("Echoed UDP messages did not match");
          }
          const absl::Status hc = (*client)->HalfClose();
          if (!hc.ok()) {
            return hc;
          }
          const absl::Status drained = (*client)
                                           ->DrainOutgoingMessages()
                                           .Await(absl::Now() + kTestTimeout)
                                           .status();
          if (!drained.ok()) {
            return drained;
          }
          return done->future().Await(absl::Now() + kTestTimeout).status();
        }));
  }

  for (a11::Task& task : client_tasks) {
    const absl::Status result = task.Await(absl::Now() + kTestTimeout).status();
    EXPECT_TRUE(result.ok()) << result;
  }
}

TEST(UdpWireStreamTest, SessionActionStreamingUnderBackpressure) {
  constexpr size_t kStreamMessages = 1000;

  actions::ActionSchema schema;
  schema.name = "stream_echo";
  schema.inputs.emplace(
      "input", actions::ActionPortSchema{.name = "input",
                                         .type = "application/octet-stream"});
  schema.outputs.emplace(
      "output", actions::ActionPortSchema{.name = "output",
                                          .type = "application/octet-stream"});

  auto registry = std::make_shared<actions::ActionRegistry>();
  ASSERT_TRUE(
      registry
          ->Register(
              schema.name, schema,
              [](std::shared_ptr<actions::Action> action) {
                return a11::SubmitTask(
                    [action = std::move(action)]() -> absl::Status {
                      absl::StatusOr<std::shared_ptr<nodes::AsyncNode>> input =
                          action->GetInput("input");
                      if (!input.ok()) {
                        return input.status();
                      }
                      absl::StatusOr<std::shared_ptr<nodes::AsyncNode>> output =
                          action->GetOutput("output");
                      if (!output.ok()) {
                        return output.status();
                      }
                      while (true) {
                        absl::StatusOr<std::optional<data::NodeFragment>> frag =
                            (*input)->NextFragment().Await();
                        if (!frag.ok()) {
                          return frag.status();
                        }
                        if (!frag->has_value()) {
                          break;
                        }
                        absl::StatusOr<const data::Chunk*> chunk =
                            (*frag)->GetChunk();
                        if (!chunk.ok()) {
                          return chunk.status();
                        }
                        const absl::Status put =
                            (*output)
                                ->PutChunk(**chunk, std::nullopt, false)
                                .Await()
                                .status();
                        if (!put.ok()) {
                          return put;
                        }
                      }
                      return (*output)
                          ->Finalize(nodes::FinalizeOptions{.wait = true})
                          .Await()
                          .status();
                    });
              })
          .ok());

  absl::StatusOr<std::shared_ptr<service::Service>> service =
      service::Service::CreateShared(registry);
  ASSERT_TRUE(service.ok()) << service.status();

  UdpWireOptions udp_options;
  udp_options.reliable = true;
  udp_options.compact_envelopes = true;
  udp_options.send_window_packets = 32;

  absl::StatusOr<std::shared_ptr<UdpWireServer>> server = UdpWireServer::Create(
      "127.0.0.1", 0,
      [svc = *service](const std::shared_ptr<UdpWireStream>& stream) {
        return svc->Serve(stream, service::StreamMode::kAccept);
      },
      WireStreamOptions{}, udp_options);
  ASSERT_TRUE(server.ok()) << server.status();
  const absl::Cleanup cleanup_server = [&] {
    (void)(*service)->Abort(absl::CancelledError("test complete"));
    (void)(*server)->Stop();
  };

  absl::StatusOr<std::shared_ptr<UdpWireStream>> client_stream =
      UdpWireStream::CreateClient("127.0.0.1", (*server)->port(),
                                  WireStreamOptions{}, udp_options);
  ASSERT_TRUE(client_stream.ok()) << client_stream.status();

  service::SessionOptions session_options;
  session_options.no_stream_timeout = absl::InfiniteDuration();
  absl::StatusOr<std::shared_ptr<service::Session>> client_session =
      service::Session::CreateShared("udp-client-session", {}, {}, {},
                                     session_options);
  ASSERT_TRUE(client_session.ok()) << client_session.status();
  const absl::Cleanup cleanup_client = [&] {
    (void)(*client_session)->Abort(absl::CancelledError("test complete"));
  };

  absl::StatusOr<a11::Task> added =
      (*client_session)->AddStream(*client_stream, service::StreamMode::kStart);
  ASSERT_TRUE(added.ok()) << added.status();
  ASSERT_TRUE(added->Await(absl::Now() + kTestTimeout).ok());

  absl::StatusOr<std::shared_ptr<actions::Action>> call =
      actions::Action::Create(schema);
  ASSERT_TRUE(call.ok()) << call.status();
  ASSERT_TRUE((*call)->BindNodeMap((*client_session)->GetNodeMap()).ok());
  ASSERT_TRUE((*call)->BindSession(*client_session).ok());
  ASSERT_TRUE((*call)->BindStream(*client_stream).ok());
  ASSERT_TRUE((*call)->Call().Await(absl::Now() + kTestTimeout).ok());

  absl::StatusOr<std::shared_ptr<nodes::AsyncNode>> input =
      (*call)->GetInput("input");
  ASSERT_TRUE(input.ok()) << input.status();
  absl::StatusOr<std::shared_ptr<nodes::AsyncNode>> output =
      (*call)->GetOutput("output");
  ASSERT_TRUE(output.ok()) << output.status();

  a11::Task producer = a11::SubmitTask([in_node = *input]() -> absl::Status {
    for (size_t i = 0; i < kStreamMessages; ++i) {
      data::Chunk chunk{
          .metadata =
              data::ChunkMetadata{.mimetype = "application/octet-stream"},
          .data = absl::StrCat("stream-msg-", i, "-", std::string(64, 'a'))};
      const absl::Status put =
          in_node->PutChunk(std::move(chunk), std::nullopt, false)
              .Await(absl::Now() + kTestTimeout)
              .status();
      if (!put.ok()) {
        return put;
      }
    }
    return in_node->Finalize(nodes::FinalizeOptions{.wait = true})
        .Await(absl::Now() + kTestTimeout)
        .status();
  });

  size_t received_count = 0;
  while (true) {
    absl::StatusOr<std::optional<data::Chunk>> reply =
        (*output)->NextChunk().Await(absl::Now() + absl::Seconds(20));
    ASSERT_TRUE(reply.ok())
        << "at msg " << received_count << ": " << reply.status();
    if (!reply->has_value()) {
      break;
    }
    EXPECT_EQ((*reply)->data, absl::StrCat("stream-msg-", received_count, "-",
                                           std::string(64, 'a')));
    ++received_count;
  }
  EXPECT_EQ(received_count, kStreamMessages);
  EXPECT_TRUE(producer.Await(absl::Now() + kTestTimeout).ok());
  EXPECT_TRUE((*call)->Wait().Await(absl::Now() + kTestTimeout).ok());
}

TEST(UdpWireStreamTest, UnreliableDatagramModeRoundTrip) {
  a11::Promise<std::shared_ptr<UdpWireStream>> accepted_promise;
  a11::Promise<data::WireMessage> small_received;
  a11::Promise<data::WireMessage> multi_chunk_received;
  std::atomic<int> received_index{0};

  UdpWireOptions udp_options;
  udp_options.reliable = false;
  // Compact envelopes must automatically fall back to stateless MessagePack.
  udp_options.compact_envelopes = true;
  udp_options.mtu_payload_bytes = 1200;

  absl::StatusOr<std::shared_ptr<UdpWireServer>> server = UdpWireServer::Create(
      "127.0.0.1", 0,
      [&accepted_promise, &small_received, &multi_chunk_received,
       &received_index](const std::shared_ptr<UdpWireStream>& stream) {
        (void)accepted_promise.SetValue(stream);
        return stream->Accept(
            [&small_received, &multi_chunk_received,
             &received_index](std::optional<data::WireMessage> message) {
              if (!message.has_value()) {
                return a11::ReadyTask();
              }
              const int idx = received_index.fetch_add(1);
              if (idx == 0) {
                (void)small_received.SetValue(std::move(*message));
              } else if (idx == 1) {
                (void)multi_chunk_received.SetValue(std::move(*message));
              }
              return a11::ReadyTask();
            },
            []() { return a11::ReadyTask(); });
      },
      WireStreamOptions{}, udp_options);
  ASSERT_TRUE(server.ok()) << server.status();
  const absl::Cleanup stop_server = [&] {
    (void)(*server)->Stop();
  };

  absl::StatusOr<std::shared_ptr<UdpWireStream>> client =
      UdpWireStream::CreateClient("127.0.0.1", (*server)->port(),
                                  WireStreamOptions{}, udp_options);
  ASSERT_TRUE(client.ok()) << client.status();
  ASSERT_TRUE(
      (*client)
          ->Start(
              [](std::optional<data::WireMessage>) { return a11::ReadyTask(); },
              []() { return a11::ReadyTask(); })
          .Await(absl::Now() + kTestTimeout)
          .ok());

  absl::StatusOr<std::shared_ptr<UdpWireStream>> server_stream =
      accepted_promise.future().Await(absl::Now() + kTestTimeout);
  ASSERT_TRUE(server_stream.ok()) << server_stream.status();

  EXPECT_FALSE((*client)->reliable());
  EXPECT_FALSE((*client)->compact_envelopes());
  EXPECT_FALSE((*server_stream)->reliable());
  EXPECT_FALSE((*server_stream)->compact_envelopes());

  const data::WireMessage small_msg =
      MakeNodeMessage("unreliable-small", "fire-and-forget", 0);
  ASSERT_TRUE((*client)->Send(small_msg).ok());
  absl::StatusOr<data::WireMessage> got_small =
      small_received.future().Await(absl::Now() + kTestTimeout);
  ASSERT_TRUE(got_small.ok()) << got_small.status();
  EXPECT_EQ(*got_small, small_msg);

  // Exercise ByteChunking splitting + ByteReassembler across >1 MTU datagrams.
  const data::WireMessage chunked_msg =
      MakeNodeMessage("unreliable-chunked", std::string(4096, 'u'), 1);
  ASSERT_TRUE((*client)->Send(chunked_msg).ok());
  absl::StatusOr<data::WireMessage> got_chunked =
      multi_chunk_received.future().Await(absl::Now() + kTestTimeout);
  ASSERT_TRUE(got_chunked.ok()) << got_chunked.status();
  EXPECT_EQ(*got_chunked, chunked_msg);

  ASSERT_TRUE((*client)->HalfClose().ok());
  ASSERT_TRUE((*client)
                  ->DrainOutgoingMessages()
                  .Await(absl::Now() + kTestTimeout)
                  .ok());
}

TEST(UdpWireStreamTest, CleanServerStopIdleAndActiveIdempotent) {
  // 1. Idle server Stop() + idempotence.
  {
    absl::StatusOr<std::shared_ptr<UdpWireServer>> idle_server =
        UdpWireServer::Create("127.0.0.1", 0,
                              [](const std::shared_ptr<UdpWireStream>&) {
                                return a11::ReadyTask();
                              });
    ASSERT_TRUE(idle_server.ok()) << idle_server.status();
    EXPECT_TRUE((*idle_server)->running());
    EXPECT_GT((*idle_server)->port(), 0);
    EXPECT_TRUE((*idle_server)->Stop().ok());
    EXPECT_FALSE((*idle_server)->running());
    EXPECT_EQ((*idle_server)->port(), 0);
    EXPECT_TRUE((*idle_server)->Stop().ok());
  }

  // 2. Server Stop() with active clients tears down cleanly and is idempotent.
  std::atomic<int> accepted_count{0};
  thread::Mutex accepted_mu;
  std::vector<std::shared_ptr<UdpWireStream>> accepted_streams;
  absl::StatusOr<std::shared_ptr<UdpWireServer>> server = UdpWireServer::Create(
      "127.0.0.1", 0,
      [&accepted_count, &accepted_mu,
       &accepted_streams](const std::shared_ptr<UdpWireStream>& stream) {
        {
          thread::MutexLock lock(&accepted_mu);
          accepted_streams.push_back(stream);
        }
        accepted_count.fetch_add(1);
        return stream->Accept(
            [](std::optional<data::WireMessage>) { return a11::ReadyTask(); },
            []() { return a11::ReadyTask(); });
      });
  ASSERT_TRUE(server.ok()) << server.status();
  const std::uint16_t port = (*server)->port();

  a11::Promise<a11::Unit> client1_done;
  a11::Promise<a11::Unit> client2_done;
  absl::StatusOr<std::shared_ptr<UdpWireStream>> client1 =
      UdpWireStream::CreateClient("127.0.0.1", port);
  absl::StatusOr<std::shared_ptr<UdpWireStream>> client2 =
      UdpWireStream::CreateClient("127.0.0.1", port);
  ASSERT_TRUE(client1.ok()) << client1.status();
  ASSERT_TRUE(client2.ok()) << client2.status();

  ASSERT_TRUE(
      (*client1)
          ->Start(
              [](std::optional<data::WireMessage>) { return a11::ReadyTask(); },
              [&client1_done]() {
                (void)client1_done.SetValue(a11::Unit{});
                return a11::ReadyTask();
              })
          .Await(absl::Now() + kTestTimeout)
          .ok());
  ASSERT_TRUE(
      (*client2)
          ->Start(
              [](std::optional<data::WireMessage>) { return a11::ReadyTask(); },
              [&client2_done]() {
                (void)client2_done.SetValue(a11::Unit{});
                return a11::ReadyTask();
              })
          .Await(absl::Now() + kTestTimeout)
          .ok());

  ASSERT_TRUE((*client1)->Send(MakeNodeMessage("active", "ping", 0)).ok());
  ASSERT_TRUE((*client1)
                  ->FlushOutgoingMessages()
                  .Await(absl::Now() + kTestTimeout)
                  .ok());

  const absl::Time wait_limit = absl::Now() + kTestTimeout;
  while (accepted_count.load() < 2 && absl::Now() < wait_limit) {
    thread::SleepFor(absl::Milliseconds(1));
  }
  EXPECT_EQ(accepted_count.load(), 2);

  EXPECT_TRUE((*server)->Stop().ok());
  EXPECT_FALSE((*server)->running());
  EXPECT_EQ((*server)->port(), 0);
  // Second Stop() must be an idempotent no-op.
  EXPECT_TRUE((*server)->Stop().ok());

  EXPECT_TRUE(client1_done.future().Await(absl::Now() + kTestTimeout).ok());
  EXPECT_TRUE(client2_done.future().Await(absl::Now() + kTestTimeout).ok());
  EXPECT_FALSE((*client1)->GetStatus().ok());
  EXPECT_FALSE((*client2)->GetStatus().ok());
}

}  // namespace
}  // namespace a11::net
