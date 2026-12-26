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

#include "a11/net/wire_stream_with_recv.h"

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
#include <absl/strings/str_cat.h>
#include <absl/strings/str_format.h>
#include <absl/time/clock.h>
#include <absl/time/time.h>
#include <gtest/gtest.h>

#include "a11/concurrency/executor.h"
#include "a11/concurrency/future.h"
#include "a11/data/msgpack.h"
#include "a11/data/types.h"
#include "a11/net/channel_wire_stream.h"
#include "a11/net/in_process_wire_stream.h"
#include "a11/net/tcp_wire_stream.h"
#include "a11/net/websocket_wire_stream.h"
#include "a11/net/wire_compact.h"
#include "thread/boost_primitives.h"
#include "thread/concurrency.h"

namespace a11::net {
namespace {

TEST(WireStreamWithRecvTest, PullsDataAndRemoteHalfCloseExactlyOnce) {
  auto pair = *InProcessWireStream::CreatePair();
  auto receiver = *WireStreamWithRecv::CreateShared(pair.second);
  ASSERT_TRUE(pair.first
                  ->Start(
                      [](const std::optional<data::WireMessage>&) {
                        return a11::ReadyTask();
                      },
                      [] { return a11::ReadyTask(); })
                  .Await()
                  .ok());
  ASSERT_TRUE(receiver->Accept().Await().ok());

  data::WireMessage message{.node_fragments = {{
                                .id = "node",
                                .data = data::Chunk{.data = "payload"},
                                .seq = 0,
                                .continued = false,
                            }}};
  ASSERT_TRUE(pair.first->Send(message).ok());
  ASSERT_TRUE(pair.first->HalfClose().ok());

  auto received = receiver->Receive().Await(absl::Now() + absl::Seconds(5));
  ASSERT_TRUE(received.ok()) << received.status();
  ASSERT_TRUE(received->has_value());
  EXPECT_EQ(**received, message);
  auto eof = receiver->Receive().Await(absl::Now() + absl::Seconds(5));
  ASSERT_TRUE(eof.ok()) << eof.status();
  EXPECT_FALSE(eof->has_value());
  EXPECT_EQ(receiver->Receive().Await().status().code(),
            absl::StatusCode::kFailedPrecondition);
}

TEST(WireStreamWithRecvTest, TimeoutIsLocalAndAbortBeatsBufferedData) {
  auto pair = *InProcessWireStream::CreatePair();
  auto receiver = *WireStreamWithRecv::CreateShared(pair.second);
  ASSERT_TRUE(pair.first
                  ->Start(
                      [](const std::optional<data::WireMessage>&) {
                        return a11::ReadyTask();
                      },
                      [] { return a11::ReadyTask(); })
                  .Await()
                  .ok());
  ASSERT_TRUE(receiver->Accept().Await().ok());
  EXPECT_EQ(receiver->Receive(absl::Milliseconds(2)).Await().status().code(),
            absl::StatusCode::kDeadlineExceeded);
  EXPECT_TRUE(receiver->GetStatus().ok());

  ASSERT_TRUE(pair.first
                  ->Send(data::WireMessage{
                      .node_fragments = {{.id = "n",
                                          .data = data::Chunk{.data = "x"}}}})
                  .ok());
  const absl::Time buffered_limit = absl::Now() + absl::Seconds(5);
  while (absl::Now() < buffered_limit) {
    // A zero-time receive would consume the item, so use the transport's
    // activity boundary as a short grace period before the local abort.
    thread::SleepFor(absl::Milliseconds(1));
    break;
  }
  ASSERT_TRUE(receiver->Abort(absl::DataLossError("stop")).ok());
  EXPECT_EQ(receiver->Receive().Await().status().code(),
            absl::StatusCode::kAborted);
}

TEST(WireStreamWithRecvTest, CancelledReceiveDoesNotConsumeNextMessage) {
  auto pair = *InProcessWireStream::CreatePair();
  auto receiver = *WireStreamWithRecv::CreateShared(pair.second);
  ASSERT_TRUE(pair.first
                  ->Start(
                      [](const std::optional<data::WireMessage>&) {
                        return a11::ReadyTask();
                      },
                      [] { return a11::ReadyTask(); })
                  .Await()
                  .ok());
  ASSERT_TRUE(receiver->Accept().Await().ok());

  auto cancelled = receiver->Receive();
  ASSERT_TRUE(cancelled.Cancel().ok());
  EXPECT_EQ(cancelled.Await().status().code(), absl::StatusCode::kCancelled);

  data::WireMessage message{.node_fragments = {{
                                .id = "after-cancel",
                                .data = data::Chunk{.data = "payload"},
                            }}};
  ASSERT_TRUE(pair.first->Send(message).ok());
  auto received = receiver->Receive(absl::Seconds(5)).Await();
  ASSERT_TRUE(received.ok()) << received.status();
  ASSERT_TRUE(received->has_value());
  EXPECT_EQ(**received, message);
}

// --- CompactWireCodec tests ---

std::string MakeFakeUuid(size_t index) {
  return absl::StrFormat("550e8400-e29b-41d4-a716-%012zu", index);
}

data::WireMessage MakeSayHelloRequest(std::string_view uuid,
                                      std::string_view payload) {
  data::ActionMessage action{
      .id = std::string(uuid),
      .name = "say_hello",
      .inputs = {{.name = "request", .id = absl::StrCat(uuid, "#request")}},
      .outputs = {{.name = "reply", .id = absl::StrCat(uuid, "#reply")},
                  {.name = "__status__",
                   .id = absl::StrCat(uuid, "#__status__")},
                  {.name = "__dispatch_status__",
                   .id = absl::StrCat(uuid, "#__dispatch_status__")}},
      .headers = {},
  };
  data::NodeFragment request_fragment{
      .id = absl::StrCat(uuid, "#request"),
      .data =
          data::Chunk{
              .metadata =
                  data::ChunkMetadata{
                      .mimetype = "application/x-msgpack;type=HelloRequest"},
              .data = std::string(payload)},
      .seq = 0,
      .continued = false,
  };
  return data::WireMessage{.node_fragments = {std::move(request_fragment)},
                           .actions = {std::move(action)}};
}

data::WireMessage MakeSayHelloResponse(std::string_view uuid,
                                       std::string_view payload) {
  auto ok_chunk = data::MakeStatusChunk(absl::OkStatus(), /*closing=*/false);
  auto close_chunk = data::MakeStatusChunk(absl::OkStatus(), /*closing=*/true);
  data::NodeFragment dispatch_frag{
      .id = absl::StrCat(uuid, "#__dispatch_status__"),
      .data = *ok_chunk,
      .seq = 0,
      .continued = false,
  };
  data::NodeFragment reply_frag{
      .id = absl::StrCat(uuid, "#reply"),
      .data = data::Chunk{.metadata =
                              data::ChunkMetadata{
                                  .mimetype =
                                      "application/x-msgpack;type=HelloReply"},
                          .data = std::string(payload)},
      .seq = 0,
      .continued = false,
  };
  data::NodeFragment status_frag{
      .id = absl::StrCat(uuid, "#__status__"),
      .data = *close_chunk,
      .seq = 0,
      .continued = false,
  };
  return data::WireMessage{.node_fragments = {std::move(dispatch_frag),
                                              std::move(reply_frag),
                                              std::move(status_frag)}};
}

TEST(CompactWireCodecTest, UnaryRpcRoundTripAndWireSizeReduction) {
  CompactWireCodec client_codec;
  CompactWireCodec server_codec;
  const std::string payload(20, 'h');

  size_t total_msgpack_req = 0;
  size_t total_compact_req = 0;
  size_t total_msgpack_resp = 0;
  size_t total_compact_resp = 0;

  for (size_t i = 0; i < 32; ++i) {
    const std::string uuid = MakeFakeUuid(i);
    const data::WireMessage req = MakeSayHelloRequest(uuid, payload);
    auto msgpack_req = req.ToMsgpack();
    ASSERT_TRUE(msgpack_req.ok()) << msgpack_req.status();
    auto compact_req = client_codec.Encode(req);
    ASSERT_TRUE(compact_req.ok()) << compact_req.status();
    auto decoded_req = server_codec.Decode(*compact_req);
    ASSERT_TRUE(decoded_req.ok()) << decoded_req.status();
    EXPECT_EQ(*decoded_req, req);

    const data::WireMessage resp = MakeSayHelloResponse(uuid, payload);
    auto msgpack_resp = resp.ToMsgpack();
    ASSERT_TRUE(msgpack_resp.ok()) << msgpack_resp.status();
    auto compact_resp = server_codec.Encode(resp);
    ASSERT_TRUE(compact_resp.ok()) << compact_resp.status();
    auto decoded_resp = client_codec.Decode(*compact_resp);
    ASSERT_TRUE(decoded_resp.ok()) << decoded_resp.status();
    EXPECT_EQ(*decoded_resp, resp);

    // Measure steady-state frames after warmup (i >= 1).
    if (i >= 1) {
      total_msgpack_req += msgpack_req->size();
      total_compact_req += compact_req->size();
      total_msgpack_resp += msgpack_resp->size();
      total_compact_resp += compact_resp->size();
    }
  }

  // Require at least 50% reduction on both unary request and response frames.
  EXPECT_LE(total_compact_req * 2, total_msgpack_req)
      << "compact_req=" << total_compact_req
      << " msgpack_req=" << total_msgpack_req;
  EXPECT_LE(total_compact_resp * 2, total_msgpack_resp)
      << "compact_resp=" << total_compact_resp
      << " msgpack_resp=" << total_msgpack_resp;
}

TEST(CompactWireCodecTest, MultiFragmentLargePayloadAndAllFieldTypesRoundTrip) {
  CompactWireEncoder encoder;
  CompactWireDecoder decoder;

  std::string large_binary(256 * 1024, '\0');
  for (size_t i = 0; i < large_binary.size(); ++i) {
    large_binary[i] = static_cast<char>((i * 131 + 17) & 0xFFU);
  }

  data::StorageCredentials root_creds{.scheme = "bearer",
                                      .fields = {{"token", "secret-root"}}};
  data::StorageCredentials svc_creds{
      .scheme = "hmac", .fields = {{"key_id", "k1"}, {"sig", "v1"}}};
  data::StorageIdentity storage{
      .id = "primary_store",
      .credentials = root_creds,
      .services = {{.role = "blob",
                    .endpoint = "https://blob.example/v1",
                    .credentials = svc_creds}},
  };

  data::WireMessage rich{
      .node_fragments =
          {
              data::NodeFragment{
                  .id = "act1#chunk_no_meta",
                  .data = data::Chunk{.data = "raw-bytes"},
                  .seq = std::nullopt,
                  .continued = true,
              },
              data::NodeFragment{
                  .id = "act1#empty_meta",
                  .data = data::Chunk{.metadata = data::ChunkMetadata{},
                                      .data = ""},
                  .seq = 0,
                  .continued = false,
              },
              data::NodeFragment{
                  .id = "plain_node_id",
                  .data =
                      data::Chunk{
                          .metadata =
                              data::ChunkMetadata{
                                  .mimetype = "application/octet-stream",
                                  .timestamp = absl::FromUnixMicros(-123456789),
                                  .attributes = {{"k_one", "v1"},
                                                 {"a11-close", "1"}},
                              },
                          .data = large_binary},
                  .seq = 42,
                  .continued = true,
              },
              data::NodeFragment{
                  .id = "",
                  .data = data::Chunk{.ref = "act1#other_port"},
                  .seq = 999999,
                  .continued = false,
              },
              data::NodeFragment{
                  .id = "act1#ref_frag",
                  .data = data::NodeRef{.id = "act1#target",
                                        .offset = 7,
                                        .length = 4096,
                                        .storage = storage},
                  .seq = 1,
                  .continued = false,
              },
          },
      .actions =
          {
              data::ActionMessage{
                  .id = "act1",
                  .name = "complex_action",
                  .inputs = {{.name = "request", .id = "act1#request"},
                             {.name = "custom", .id = "external_node"}},
                  .outputs = {{.name = "reply", .id = "act1#reply"}},
                  .headers = {{"x-trace-id", "abc123"}},
              },
          },
      .headers = {{"x-envelope-hdr", "hdr-value"}},
  };

  auto encoded = encoder.Encode(rich);
  ASSERT_TRUE(encoded.ok()) << encoded.status();
  auto decoded = decoder.Decode(*encoded);
  ASSERT_TRUE(decoded.ok()) << decoded.status();
  EXPECT_EQ(*decoded, rich);

  // Half-close with empty and non-empty trailers.
  const data::WireMessage empty_hc = data::MakeHalfCloseMessage();
  auto hc_bytes = encoder.Encode(empty_hc);
  ASSERT_TRUE(hc_bytes.ok()) << hc_bytes.status();
  EXPECT_EQ(hc_bytes->size(), 2U);
  auto hc_decoded = decoder.Decode(*hc_bytes);
  ASSERT_TRUE(hc_decoded.ok()) << hc_decoded.status();
  EXPECT_EQ(*hc_decoded, empty_hc);

  const data::WireMessage trailers_hc =
      data::MakeHalfCloseMessage({{"x-trailer", "done"}});
  auto thc_bytes = encoder.Encode(trailers_hc);
  ASSERT_TRUE(thc_bytes.ok()) << thc_bytes.status();
  auto thc_decoded = decoder.Decode(*thc_bytes);
  ASSERT_TRUE(thc_decoded.ok()) << thc_decoded.status();
  EXPECT_EQ(*thc_decoded, trailers_hc);
}

TEST(CompactWireCodecTest, DictionaryWrapAroundOver500DistinctUuids) {
  CompactWireEncoder encoder;
  CompactWireDecoder decoder;

  // Send 600 distinct action UUIDs and 300 distinct MIME types (wrapping both
  // 256-entry ring tables more than twice), then revisit recent and evicted
  // entries to confirm lockstep synchronization.
  for (size_t i = 0; i < 600; ++i) {
    const std::string uuid = MakeFakeUuid(i);
    const std::string mime =
        absl::StrCat("application/x-msgpack;type=Type", i % 300);
    data::WireMessage msg = MakeSayHelloRequest(uuid, absl::StrCat("msg-", i));
    auto* chunk = std::get_if<data::Chunk>(&msg.node_fragments.front().data);
    ASSERT_NE(chunk, nullptr);
    chunk->metadata->mimetype = mime;

    auto encoded = encoder.Encode(msg);
    ASSERT_TRUE(encoded.ok()) << encoded.status();
    auto decoded = decoder.Decode(*encoded);
    ASSERT_TRUE(decoded.ok()) << decoded.status();
    EXPECT_EQ(*decoded, msg) << "mismatch at iteration " << i;
  }

  for (const size_t revisit : {size_t{0}, size_t{127}, size_t{255}, size_t{256},
                               size_t{500}, size_t{599}}) {
    const std::string uuid = MakeFakeUuid(revisit);
    const data::WireMessage resp =
        MakeSayHelloResponse(uuid, absl::StrCat("revisit-", revisit));
    auto encoded = encoder.Encode(resp);
    ASSERT_TRUE(encoded.ok()) << encoded.status();
    auto decoded = decoder.Decode(*encoded);
    ASSERT_TRUE(decoded.ok()) << decoded.status();
    EXPECT_EQ(*decoded, resp) << "mismatch on revisit " << revisit;
  }
}

TEST(CompactWireCodecTest, RejectsMalformedInputs) {
  CompactWireDecoder decoder;
  EXPECT_FALSE(decoder.Decode("").ok());
  EXPECT_FALSE(decoder.Decode(std::string("\x01\x00", 2)).ok());
  EXPECT_FALSE(decoder.Decode(std::string("\xC1", 1)).ok());
  // Valid empty message followed by trailing byte.
  EXPECT_FALSE(decoder.Decode(std::string("\xC1\x00\xFF", 3)).ok());
  // Reserved flag bits set.
  EXPECT_FALSE(decoder.Decode(std::string("\xC1\x80", 2)).ok());
}

TEST(ChannelFramingOptionsTest, CompactEnvelopesDefaultsToFalseAndWorksOptIn) {
  ChannelFramingOptions defaults;
  EXPECT_FALSE(defaults.compact_envelopes);

  a11::Promise<std::shared_ptr<WebSocketWireStream>> accepted;
  WebSocketServerOptions server_opts;
  server_opts.port = 0;
  server_opts.bind_address = "127.0.0.1";
  server_opts.framing.compact_envelopes = true;
  auto server = WebSocketWireServer::Create(
      [&accepted](std::shared_ptr<WebSocketWireStream> stream) {
        (void)accepted.SetValue(stream);
        return stream->Accept(
            [stream](std::optional<data::WireMessage> msg) {
              if (!msg.has_value()) {
                return stream->HalfClose().ok()
                           ? a11::ReadyTask()
                           : a11::FailedTask(
                                 absl::InternalError("half-close failed"));
              }
              absl::Status sent = stream->Send(std::move(*msg));
              return sent.ok() ? a11::ReadyTask() : a11::FailedTask(sent);
            },
            [] { return a11::ReadyTask(); });
      },
      server_opts);
  ASSERT_TRUE(server.ok()) << server.status();
  const absl::Cleanup stop_server = [&] {
    (void)(*server)->Stop();
  };
  auto port = (*server)->port();
  ASSERT_TRUE(port.ok()) << port.status();

  WebSocketClientOptions client_opts;
  client_opts.framing.compact_envelopes = true;
  auto client = WebSocketWireStream::CreateClient(
      absl::StrCat("ws://127.0.0.1:", *port, "/a11"), {}, client_opts);
  ASSERT_TRUE(client.ok()) << client.status();
  auto receiver = *WireStreamWithRecv::CreateShared(*client);
  ASSERT_TRUE(receiver->Start().Await(absl::Now() + absl::Seconds(5)).ok());

  const data::WireMessage req =
      MakeSayHelloRequest(MakeFakeUuid(7), "opt-in-compact");
  ASSERT_TRUE(receiver->Send(req).ok());
  ASSERT_TRUE(receiver->HalfClose().ok());
  auto echoed = receiver->Receive(absl::Seconds(5)).Await();
  ASSERT_TRUE(echoed.ok()) << echoed.status();
  ASSERT_TRUE(echoed->has_value());
  EXPECT_EQ(**echoed, req);
  auto eof = receiver->Receive(absl::Seconds(5)).Await();
  ASSERT_TRUE(eof.ok()) << eof.status();
  EXPECT_FALSE(eof->has_value());
}

// --- TcpWireStream & TcpWireServer tests ---

TEST(TcpWireStreamTest, UnaryRoundTripCompactAndPlainMsgpackAndMixed) {
  for (const bool server_compact : {true, false}) {
    for (const bool client_compact : {true, false}) {
      TcpServerOptions server_opts;
      server_opts.bind_address = "127.0.0.1";
      server_opts.port = 0;
      server_opts.tcp_options.compact_envelopes = server_compact;

      auto server = TcpWireServer::Create(
          [](std::shared_ptr<TcpWireStream> stream) {
            return stream->Accept(
                [stream](std::optional<data::WireMessage> msg) {
                  if (!msg.has_value()) {
                    const absl::Status hc = stream->HalfClose();
                    return hc.ok() ? a11::ReadyTask() : a11::FailedTask(hc);
                  }
                  const absl::Status sent = stream->Send(std::move(*msg));
                  return sent.ok() ? a11::ReadyTask() : a11::FailedTask(sent);
                },
                [] { return a11::ReadyTask(); });
          },
          server_opts);
      ASSERT_TRUE(server.ok()) << server.status();
      const absl::Cleanup stop_server = [&] {
        (void)(*server)->Stop();
      };
      EXPECT_TRUE((*server)->running());
      EXPECT_EQ((*server)->active_io_loops(), 1U);
      auto port = (*server)->port();
      ASSERT_TRUE(port.ok()) << port.status();
      EXPECT_GT(*port, 0U);

      TcpWireOptions client_tcp_opts;
      client_tcp_opts.compact_envelopes = client_compact;
      auto client =
          TcpWireStream::CreateClient("127.0.0.1", *port, {}, client_tcp_opts);
      ASSERT_TRUE(client.ok()) << client.status();
      EXPECT_EQ((*client)->compact_envelopes(), client_compact);

      auto receiver = *WireStreamWithRecv::CreateShared(*client);
      ASSERT_TRUE(receiver->Start().Await(absl::Now() + absl::Seconds(5)).ok());

      for (size_t i = 0; i < 8; ++i) {
        const data::WireMessage req =
            MakeSayHelloRequest(MakeFakeUuid(i), absl::StrCat("hello-", i));
        ASSERT_TRUE(receiver->Send(req).ok());
        auto reply = receiver->Receive(absl::Seconds(5)).Await();
        ASSERT_TRUE(reply.ok()) << reply.status();
        ASSERT_TRUE(reply->has_value());
        EXPECT_EQ(**reply, req);
      }

      ASSERT_TRUE(receiver->HalfClose().ok());
      ASSERT_TRUE(receiver->DrainOutgoingMessages()
                      .Await(absl::Now() + absl::Seconds(5))
                      .ok());
      auto eof = receiver->Receive(absl::Seconds(5)).Await();
      ASSERT_TRUE(eof.ok()) << eof.status();
      EXPECT_FALSE(eof->has_value());
      EXPECT_TRUE(receiver->GetStatus().ok()) << receiver->GetStatus();
    }
  }
}

TEST(TcpWireStreamTest, HalfCloseWithTrailersAndCleanBidirectionalCompletion) {
  a11::Promise<std::optional<data::ByteMap>> server_trailers_promise;
  a11::Promise<a11::Unit> server_done;
  a11::Promise<a11::Unit> client_done;

  auto server = TcpWireServer::Create(
      [&](std::shared_ptr<TcpWireStream> stream) {
        return stream->Accept(
            [&, stream](std::optional<data::WireMessage> msg) {
              if (!msg.has_value()) {
                (void)server_trailers_promise.SetValue(stream->GetTrailers());
                const absl::Status hc =
                    stream->HalfClose({{"x-server-trailer", "sval"}});
                return hc.ok() ? a11::ReadyTask() : a11::FailedTask(hc);
              }
              const absl::Status sent = stream->Send(std::move(*msg));
              return sent.ok() ? a11::ReadyTask() : a11::FailedTask(sent);
            },
            [&server_done] {
              (void)server_done.SetValue(a11::Unit{});
              return a11::ReadyTask();
            });
      },
      TcpServerOptions{.bind_address = "127.0.0.1", .port = 0});
  ASSERT_TRUE(server.ok()) << server.status();
  const absl::Cleanup stop_server = [&] {
    (void)(*server)->Stop();
  };
  auto port = (*server)->port();
  ASSERT_TRUE(port.ok()) << port.status();

  auto client = TcpWireStream::CreateClient("127.0.0.1", *port);
  ASSERT_TRUE(client.ok()) << client.status();
  a11::Promise<data::WireMessage> echoed_promise;
  a11::Promise<a11::Unit> client_eof;
  ASSERT_TRUE((*client)
                  ->Start(
                      [&](std::optional<data::WireMessage> msg) {
                        if (!msg.has_value()) {
                          (void)client_eof.SetValue(a11::Unit{});
                          return a11::ReadyTask();
                        }
                        (void)echoed_promise.SetValue(std::move(*msg));
                        return a11::ReadyTask();
                      },
                      [&client_done] {
                        (void)client_done.SetValue(a11::Unit{});
                        return a11::ReadyTask();
                      })
                  .Await(absl::Now() + absl::Seconds(5))
                  .ok());

  const data::WireMessage payload{
      .node_fragments = {{.id = "t#p",
                          .data = data::Chunk{.data = "body"},
                          .seq = 0,
                          .continued = false}}};
  ASSERT_TRUE((*client)->Send(payload).ok());
  ASSERT_TRUE((*client)->HalfClose({{"X-Client-Trailer", "cval"}}).ok());
  ASSERT_TRUE((*client)
                  ->DrainOutgoingMessages()
                  .Await(absl::Now() + absl::Seconds(5))
                  .ok());

  auto echoed = echoed_promise.future().Await(absl::Now() + absl::Seconds(5));
  ASSERT_TRUE(echoed.ok()) << echoed.status();
  EXPECT_EQ(*echoed, payload);

  ASSERT_TRUE(client_eof.future().Await(absl::Now() + absl::Seconds(5)).ok());
  ASSERT_TRUE(client_done.future().Await(absl::Now() + absl::Seconds(5)).ok());
  ASSERT_TRUE(server_done.future().Await(absl::Now() + absl::Seconds(5)).ok());

  auto server_trailers =
      server_trailers_promise.future().Await(absl::Now() + absl::Seconds(5));
  ASSERT_TRUE(server_trailers.ok());
  ASSERT_TRUE(server_trailers->has_value());
  EXPECT_EQ(server_trailers->value().at("x-client-trailer"), "cval");

  const std::optional<data::ByteMap> client_trailers = (*client)->GetTrailers();
  ASSERT_TRUE(client_trailers.has_value());
  EXPECT_EQ(client_trailers->at("x-server-trailer"), "sval");
  EXPECT_TRUE((*client)->GetStatus().ok()) << (*client)->GetStatus();
}

TEST(TcpWireStreamTest, AbortPropagatesStatusToPeer) {
  a11::Promise<absl::Status> server_status_promise;

  auto server = TcpWireServer::Create(
      [&](std::shared_ptr<TcpWireStream> stream) {
        return stream->Accept(
            [](std::optional<data::WireMessage>) { return a11::ReadyTask(); },
            [&server_status_promise, stream] {
              (void)server_status_promise.SetValue(stream->GetStatus());
              return a11::ReadyTask();
            });
      },
      TcpServerOptions{.bind_address = "127.0.0.1", .port = 0});
  ASSERT_TRUE(server.ok()) << server.status();
  const absl::Cleanup stop_server = [&] {
    (void)(*server)->Stop();
  };
  auto port = (*server)->port();
  ASSERT_TRUE(port.ok()) << port.status();

  auto client = TcpWireStream::CreateClient("127.0.0.1", *port);
  ASSERT_TRUE(client.ok()) << client.status();
  a11::Promise<a11::Unit> client_done;
  ASSERT_TRUE(
      (*client)
          ->Start(
              [](std::optional<data::WireMessage>) { return a11::ReadyTask(); },
              [&client_done] {
                (void)client_done.SetValue(a11::Unit{});
                return a11::ReadyTask();
              })
          .Await(absl::Now() + absl::Seconds(5))
          .ok());

  ASSERT_TRUE(
      (*client)->Abort(absl::PermissionDeniedError("not allowed")).ok());
  auto remote_status =
      server_status_promise.future().Await(absl::Now() + absl::Seconds(5));
  ASSERT_TRUE(remote_status.ok()) << remote_status.status();
  EXPECT_EQ(remote_status->code(), absl::StatusCode::kPermissionDenied);
  ASSERT_TRUE(client_done.future().Await(absl::Now() + absl::Seconds(5)).ok());
}

TEST(TcpWireStreamTest, BackpressureUnderSixteenConcurrentFullDuplexStreams) {
  constexpr size_t kNumStreams = 16;
  constexpr size_t kMessagesPerStream = 64;
  constexpr size_t kPayloadBytes = 8 * 1024;

  TcpServerOptions server_opts;
  server_opts.bind_address = "127.0.0.1";
  server_opts.port = 0;
  server_opts.io_threads = 4;
  // Tight inbound and outbound watermarks to force TCP read-pause and write
  // backpressure across all 16 concurrent full-duplex streams without aborting.
  server_opts.stream_options.max_buffered_incoming_messages = 4;
  server_opts.stream_options.max_buffered_incoming_bytes = 32 * 1024;
  server_opts.tcp_options.write_high_water_bytes = 64 * 1024;
  server_opts.tcp_options.write_low_water_bytes = 16 * 1024;

  auto server = TcpWireServer::Create(
      [](std::shared_ptr<TcpWireStream> stream) {
        auto seen = std::make_shared<std::atomic<size_t>>(0);
        return stream->Accept(
            [stream, seen](std::optional<data::WireMessage> msg) {
              if (!msg.has_value()) {
                const absl::Status hc = stream->HalfClose();
                return hc.ok() ? a11::ReadyTask() : a11::FailedTask(hc);
              }
              if (seen->fetch_add(1) == 0) {
                // Brief initial stall so inbound frames hit the watermark and
                // exercise uv_read_stop / uv_read_start backpressure.
                thread::SleepFor(absl::Milliseconds(10));
              }
              const absl::Status sent = stream->Send(std::move(*msg));
              return sent.ok() ? a11::ReadyTask() : a11::FailedTask(sent);
            },
            [] { return a11::ReadyTask(); });
      },
      server_opts);
  ASSERT_TRUE(server.ok()) << server.status();
  const absl::Cleanup stop_server = [&] {
    (void)(*server)->Stop();
  };
  auto port = (*server)->port();
  ASSERT_TRUE(port.ok()) << port.status();

  std::vector<a11::Task> workers;
  workers.reserve(kNumStreams);
  for (size_t s = 0; s < kNumStreams; ++s) {
    workers.push_back(a11::SubmitTask([s,
                                       listen_port = *port]() -> absl::Status {
      WireStreamOptions stream_opts;
      stream_opts.max_buffered_incoming_messages = 4;
      stream_opts.max_buffered_incoming_bytes = 32 * 1024;
      TcpWireOptions tcp_opts;
      tcp_opts.write_high_water_bytes = 64 * 1024;
      tcp_opts.write_low_water_bytes = 16 * 1024;

      auto client = TcpWireStream::CreateClient("127.0.0.1", listen_port,
                                                stream_opts, tcp_opts);
      if (!client.ok()) {
        return client.status();
      }
      auto received_count = std::make_shared<std::atomic<size_t>>(0);
      auto mismatch = std::make_shared<std::atomic<bool>>(false);
      auto all_done = std::make_shared<a11::Promise<a11::Unit>>();
      const std::string payload(kPayloadBytes,
                                static_cast<char>('a' + (s % 26)));

      const absl::Status started =
          (*client)
              ->Start(
                  [received_count, mismatch,
                   payload](std::optional<data::WireMessage> msg) {
                    if (!msg.has_value()) {
                      return a11::ReadyTask();
                    }
                    for (const data::NodeFragment& frag : msg->node_fragments) {
                      const size_t expected_seq = received_count->fetch_add(1);
                      if (!frag.seq.has_value() ||
                          *frag.seq !=
                              static_cast<std::uint32_t>(expected_seq)) {
                        mismatch->store(true);
                      }
                      const auto chunk = frag.GetChunk();
                      if (!chunk.ok() || (*chunk)->data != payload) {
                        mismatch->store(true);
                      }
                    }
                    return a11::ReadyTask();
                  },
                  [all_done] {
                    (void)all_done->SetValue(a11::Unit{});
                    return a11::ReadyTask();
                  })
              .Await(absl::Now() + absl::Seconds(10))
              .status();
      if (!started.ok()) {
        return started;
      }

      const std::string node_id = absl::StrCat(MakeFakeUuid(s), "#request");
      for (size_t i = 0; i < kMessagesPerStream; ++i) {
        data::WireMessage msg{
            .node_fragments = {
                {.id = node_id,
                 .data = data::Chunk{.metadata =
                                         data::ChunkMetadata{
                                             .mimetype =
                                                 "application/octet-stream"},
                                     .data = payload},
                 .seq = static_cast<std::uint32_t>(i),
                 .continued = i + 1 < kMessagesPerStream}}};
        const absl::Status sent = (*client)->Send(std::move(msg));
        if (!sent.ok()) {
          return sent;
        }
      }
      const absl::Status hc = (*client)->HalfClose();
      if (!hc.ok()) {
        return hc;
      }
      const absl::Status drained = (*client)
                                       ->DrainOutgoingMessages()
                                       .Await(absl::Now() + absl::Seconds(20))
                                       .status();
      if (!drained.ok()) {
        return drained;
      }
      const absl::Status finished =
          all_done->future().Await(absl::Now() + absl::Seconds(20)).status();
      if (!finished.ok()) {
        return finished;
      }
      if (!(*client)->GetStatus().ok()) {
        return (*client)->GetStatus();
      }
      if (mismatch->load()) {
        return absl::DataLossError("Payload or sequence mismatch on stream");
      }
      if (received_count->load() != kMessagesPerStream) {
        return absl::DataLossError(absl::StrCat("Expected ", kMessagesPerStream,
                                                " messages, got ",
                                                received_count->load()));
      }
      return absl::OkStatus();
    }));
  }

  for (size_t s = 0; s < kNumStreams; ++s) {
    auto outcome = workers[s].Await(absl::Now() + absl::Seconds(30));
    EXPECT_TRUE(outcome.ok())
        << "stream " << s << " error: " << outcome.status();
  }

#if !defined(_WIN32)
  EXPECT_EQ((*server)->active_io_loops(), 4U);
#endif
  EXPECT_TRUE((*server)->Stop().ok());
  EXPECT_FALSE((*server)->running());
  // Idempotent Stop().
  EXPECT_TRUE((*server)->Stop().ok());
}

TEST(TcpWireStreamTest, ServerCleanShutdownWithActiveIdleConnection) {
  a11::Promise<a11::Unit> accepted;
  auto server = TcpWireServer::Create(
      [&accepted](std::shared_ptr<TcpWireStream> stream) {
        (void)accepted.SetValue(a11::Unit{});
        return stream->Accept(
            [](std::optional<data::WireMessage>) { return a11::ReadyTask(); },
            [] { return a11::ReadyTask(); });
      },
      TcpServerOptions{.bind_address = "127.0.0.1", .port = 0});
  ASSERT_TRUE(server.ok()) << server.status();
  auto port = (*server)->port();
  ASSERT_TRUE(port.ok()) << port.status();

  auto client = TcpWireStream::CreateClient("127.0.0.1", *port);
  ASSERT_TRUE(client.ok()) << client.status();
  a11::Promise<a11::Unit> client_done;
  ASSERT_TRUE(
      (*client)
          ->Start(
              [](std::optional<data::WireMessage>) { return a11::ReadyTask(); },
              [&client_done] {
                (void)client_done.SetValue(a11::Unit{});
                return a11::ReadyTask();
              })
          .Await(absl::Now() + absl::Seconds(5))
          .ok());
  ASSERT_TRUE(accepted.future().Await(absl::Now() + absl::Seconds(5)).ok());

  // Stop server while connection is idle: must return cleanly without hanging
  // and close the client side promptly.
  ASSERT_TRUE((*server)->Stop().ok());
  EXPECT_FALSE((*server)->running());
  ASSERT_TRUE(client_done.future().Await(absl::Now() + absl::Seconds(5)).ok());
  EXPECT_FALSE((*client)->GetStatus().ok());
}

}  // namespace
}  // namespace a11::net
