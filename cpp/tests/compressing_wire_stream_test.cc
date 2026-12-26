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

#include "a11/net/compressing_wire_stream.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <absl/base/nullability.h>
#include <absl/base/thread_annotations.h>
#include <absl/cleanup/cleanup.h>
#include <absl/status/status.h>
#include <absl/status/statusor.h>
#include <absl/strings/str_cat.h>
#include <absl/time/clock.h>
#include <absl/time/time.h>
#include <gtest/gtest.h>

#define ZLIB_CONST
#include <zlib.h>
#if defined(A11_HAS_ZSTD)
#include <zstd.h>
#endif

#include "a11/actions/action.h"
#include "a11/actions/registry.h"
#include "a11/actions/schema.h"
#include "a11/concurrency/executor.h"
#include "a11/concurrency/future.h"
#include "a11/data/types.h"
#include "a11/net/in_process_wire_stream.h"
#include "a11/net/wire_stream.h"
#include "a11/net/wire_stream_with_recv.h"
#include "a11/nodes/async_node.h"
#include "a11/service/session.h"
#include "thread/boost_primitives.h"

namespace a11::net {
namespace {

// Spy wrapper that records every WireMessage sent through it while delegating
// all operations to an underlying WireStream.
class RecordingWireStream final : public WireStream {
 public:
  explicit RecordingWireStream(std::shared_ptr<WireStream> inner)
      : inner_(std::move(inner)) {}

  [[nodiscard]] bool PreservesObjects() const override {
    return inner_->PreservesObjects();
  }

  absl::Status Send(data::WireMessage message) override {
    {
      thread::MutexLock lock(&mu_);
      sent_.push_back(message);
    }
    return inner_->Send(std::move(message));
  }

  a11::Task Start(OnMessage on_message, OnDone on_done) override {
    return inner_->Start(std::move(on_message), std::move(on_done));
  }

  a11::Task Accept(OnMessage on_message, OnDone on_done) override {
    return inner_->Accept(std::move(on_message), std::move(on_done));
  }

  absl::Status HalfClose(data::ByteMap trailers) override {
    return inner_->HalfClose(std::move(trailers));
  }

  a11::Task DrainOutgoingMessages() override {
    return inner_->DrainOutgoingMessages();
  }

  absl::Status Abort(absl::Status status) override {
    return inner_->Abort(std::move(status));
  }

  absl::Status SetDeadline(absl::Time deadline) override {
    return inner_->SetDeadline(deadline);
  }

  [[nodiscard]] absl::Time deadline() const override {
    return inner_->deadline();
  }

  [[nodiscard]] absl::Status GetStatus() const override {
    return inner_->GetStatus();
  }

  [[nodiscard]] std::optional<data::ByteMap> GetTrailers() const override {
    return inner_->GetTrailers();
  }

  [[nodiscard]] std::string GetId() const override { return inner_->GetId(); }

  [[nodiscard]] void* absl_nullable GetImpl() const override {
    return inner_->GetImpl();
  }

  [[nodiscard]] std::vector<data::WireMessage> SentMessages() const {
    thread::MutexLock lock(&mu_);
    return sent_;
  }

 private:
  std::shared_ptr<WireStream> inner_;
  mutable thread::Mutex mu_;
  std::vector<data::WireMessage> sent_ ABSL_GUARDED_BY(mu_);
};

data::WireMessage MakeStructuredMessage(uint32_t index) {
  std::string body = absl::StrCat(
      R"({"document_uri":"file:///workspace/src/editor/syntax_tree.cc",)",
      R"("session_uuid":"550e8400-e29b-41d4-a716-446655440000",)",
      R"("mimetype":"application/vnd.a11.ast.delta+json",)", R"("revision":)",
      index,
      R"(,"edits":[{"line":42,"col":12,"text":"absl::StatusOr<data::WireMessage>"},)",
      R"json({"line":43,"col":12,"text":"CompressingWireStream::Send(data::WireMessage)"},)json",
      R"({"line":44,"col":12,"text":"application/octet-stream application/json"}]})");
  data::Chunk chunk{
      .metadata =
          data::ChunkMetadata{
              .mimetype = "application/json",
              .attributes = {{"x-doc", "syntax_tree"},
                             {"x-trace",
                              "550e8400-e29b-41d4-a716-446655440000"}},
          },
      .data = std::move(body),
  };
  data::WireMessage message;
  message.node_fragments.push_back(data::NodeFragment{
      .id = "editor_ast_updates",
      .data = std::move(chunk),
      .seq = index,
      .continued = true,
  });
  message.headers.emplace("x-request-seq", absl::StrCat(index));
  return message;
}

absl::StatusOr<std::string> CompressGzipFrame(std::string_view input) {
  z_stream stream{};
  const int init_ret = deflateInit2(&stream, Z_BEST_COMPRESSION, Z_DEFLATED,
                                    15 + 16, 8, Z_DEFAULT_STRATEGY);
  if (init_ret != Z_OK) {
    return absl::InternalError("deflateInit2 failed in test helper");
  }
  absl::Cleanup cleanup = [&stream] {
    deflateEnd(&stream);
  };

  stream.next_in = reinterpret_cast<const Bytef*>(input.data());
  stream.avail_in = static_cast<uInt>(input.size());
  std::string output;
  std::array<char, 4096> buffer{};
  for (;;) {
    stream.next_out = reinterpret_cast<Bytef*>(buffer.data());
    stream.avail_out = static_cast<uInt>(buffer.size());
    const int ret = deflate(&stream, Z_FINISH);
    const size_t produced =
        buffer.size() - static_cast<size_t>(stream.avail_out);
    output.append(buffer.data(), produced);
    if (ret == Z_STREAM_END) {
      break;
    }
    if (ret != Z_OK) {
      return absl::InternalError("deflate failed in test helper");
    }
  }
  return output;
}

#if defined(A11_HAS_ZSTD)
absl::StatusOr<std::string> CompressZstdFrame(std::string_view input) {
  const size_t bound = ZSTD_compressBound(input.size());
  std::string output(bound, '\0');
  const size_t written = ZSTD_compress(output.data(), output.size(),
                                       input.data(), input.size(), 3);
  if (ZSTD_isError(written) != 0) {
    return absl::InternalError(ZSTD_getErrorName(written));
  }
  output.resize(written);
  return output;
}
#endif

data::WireMessage MakeCarrier(std::string encoding, std::string mode,
                              uint64_t seq, std::string payload) {
  data::Chunk chunk{
      .metadata = data::ChunkMetadata{.mimetype = "application/octet-stream"},
      .data = std::move(payload),
  };
  data::WireMessage carrier;
  carrier.node_fragments.push_back(data::NodeFragment{
      .id = std::string(kCompressedNodeId),
      .data = std::move(chunk),
      .seq = static_cast<std::uint32_t>(seq),
      .continued = false,
  });
  carrier.headers.emplace(std::string(kCompressedPayloadHeader),
                          std::move(encoding));
  carrier.headers.emplace(std::string(kCompressedModeHeader), std::move(mode));
  carrier.headers.emplace(std::string(kCompressedSequenceHeader),
                          absl::StrCat(seq));
  return carrier;
}

TEST(CompressingWireStreamTest, HeaderNegotiationRules) {
  EXPECT_TRUE(
      CompressingWireStream::SupportsAlgorithm(CompressionAlgorithm::kNone));
  EXPECT_TRUE(
      CompressingWireStream::SupportsAlgorithm(CompressionAlgorithm::kAuto));
  EXPECT_TRUE(
      CompressingWireStream::SupportsAlgorithm(CompressionAlgorithm::kGzip));
#if defined(A11_HAS_ZSTD)
  EXPECT_TRUE(
      CompressingWireStream::SupportsAlgorithm(CompressionAlgorithm::kZstd));
#else
  EXPECT_FALSE(
      CompressingWireStream::SupportsAlgorithm(CompressionAlgorithm::kZstd));
#endif

  CompressingWireStreamOptions defaults;
  EXPECT_EQ(CompressingWireStream::NegotiateFromHeaders({}, defaults),
            CompressionAlgorithm::kNone);
  EXPECT_EQ(CompressingWireStream::NegotiateFromHeaders(
                {{std::string(kCompressionHeader), "gzip"}}, defaults),
            CompressionAlgorithm::kGzip);
  EXPECT_EQ(CompressingWireStream::NegotiateFromHeaders(
                {{"X-A11-Compression", "GZIP"}}, defaults),
            CompressionAlgorithm::kGzip);
  EXPECT_EQ(CompressingWireStream::NegotiateFromHeaders(
                {{std::string(kCompressionHeader), "none"},
                 {"accept-encoding", "zstd, gzip"}},
                defaults),
            CompressionAlgorithm::kNone);
  EXPECT_EQ(CompressingWireStream::NegotiateFromHeaders(
                {{"content-encoding", "gzip"}}, defaults),
            CompressionAlgorithm::kGzip);
  EXPECT_EQ(CompressingWireStream::NegotiateFromHeaders(
                {{"accept-encoding", "zstd;q=0, gzip;q=0.8"}}, defaults),
            CompressionAlgorithm::kGzip);

  const CompressionAlgorithm expected_auto =
      CompressingWireStream::SupportsAlgorithm(CompressionAlgorithm::kZstd)
          ? CompressionAlgorithm::kZstd
          : CompressionAlgorithm::kGzip;
  EXPECT_EQ(CompressingWireStream::NegotiateFromHeaders(
                {{"accept-encoding", "zstd, gzip"}}, defaults),
            expected_auto);

  CompressingWireStreamOptions prefer_gzip;
  prefer_gzip.preferred = CompressionAlgorithm::kGzip;
  EXPECT_EQ(CompressingWireStream::NegotiateFromHeaders(
                {{"accept-encoding", "zstd, gzip"}}, prefer_gzip),
            CompressionAlgorithm::kGzip);

  CompressingWireStreamOptions disabled;
  disabled.preferred = CompressionAlgorithm::kNone;
  EXPECT_EQ(CompressingWireStream::NegotiateFromHeaders(
                {{std::string(kCompressionHeader), "gzip"}}, disabled),
            CompressionAlgorithm::kNone);
}

TEST(CompressingWireStreamTest, ValidationRejectsInvalidInputs) {
  auto pair = *InProcessWireStream::CreatePair();
  EXPECT_EQ(CompressingWireStream::CreateShared(nullptr).status().code(),
            absl::StatusCode::kInvalidArgument);

  CompressingWireStreamOptions bad_cap;
  bad_cap.max_decompressed_message_size = 0;
  EXPECT_EQ(
      CompressingWireStream::CreateShared(pair.first, bad_cap).status().code(),
      absl::StatusCode::kInvalidArgument);

  CompressingWireStreamOptions bad_level;
  bad_level.level = 0;
  EXPECT_EQ(CompressingWireStream::CreateShared(pair.first, bad_level)
                .status()
                .code(),
            absl::StatusCode::kInvalidArgument);
}

TEST(CompressingWireStreamTest, PassThroughWithoutCompressionHeaders) {
  auto pair = *InProcessWireStream::CreatePair();
  auto spy = std::make_shared<RecordingWireStream>(pair.first);

  CompressingWireStreamOptions options;
  options.compress_in_process = true;
  auto sender = *CompressingWireStream::CreateShared(spy, options);
  auto receiver = *CompressingWireStream::CreateShared(pair.second, options);
  auto recv = *WireStreamWithRecv::CreateShared(receiver);

  EXPECT_FALSE(sender->IsCompressionActive());
  EXPECT_EQ(sender->active_algorithm(), CompressionAlgorithm::kNone);

  ASSERT_TRUE(sender
                  ->Start([](auto) { return a11::ReadyTask(); },
                          [] { return a11::ReadyTask(); })
                  .Await()
                  .ok());
  ASSERT_TRUE(recv->Accept().Await().ok());

  const data::WireMessage original = MakeStructuredMessage(7);
  ASSERT_TRUE(sender->Send(original).ok());
  ASSERT_TRUE(sender->HalfClose().ok());

  const auto received = recv->Receive(absl::Seconds(5)).Await();
  ASSERT_TRUE(received.ok()) << received.status();
  ASSERT_TRUE(received->has_value());
  EXPECT_EQ(**received, original);

  const auto eof = recv->Receive(absl::Seconds(5)).Await();
  ASSERT_TRUE(eof.ok()) << eof.status();
  EXPECT_FALSE(eof->has_value());
  ASSERT_TRUE(recv->HalfClose().ok());
  EXPECT_TRUE(sender->Done().Await(absl::Now() + absl::Seconds(5)).ok());

  const std::vector<data::WireMessage> on_wire = spy->SentMessages();
  ASSERT_EQ(on_wire.size(), 1u);
  EXPECT_EQ(on_wire[0], original);
  EXPECT_FALSE(on_wire[0].headers.contains(kCompressedPayloadHeader));

  const CompressionStats stats = sender->GetStats();
  EXPECT_EQ(stats.messages_compressed, 0u);
  EXPECT_EQ(stats.messages_passthrough, 1u);
  EXPECT_EQ(stats.active_algorithm, CompressionAlgorithm::kNone);
}

TEST(CompressingWireStreamTest, InProcessPreservesObjectsUnlessOptedIn) {
  auto pair = *InProcessWireStream::CreatePair();
  auto spy = std::make_shared<RecordingWireStream>(pair.first);

  CompressingWireStreamOptions options;
  options.activation_headers.emplace(std::string(kCompressionHeader), "gzip");
  options.compress_in_process = false;

  auto sender = *CompressingWireStream::CreateShared(spy, options);
  auto receiver = *CompressingWireStream::CreateShared(pair.second, options);
  auto recv = *WireStreamWithRecv::CreateShared(receiver);

  EXPECT_TRUE(sender->PreservesObjects());
  EXPECT_FALSE(sender->IsCompressionActive());

  ASSERT_TRUE(sender
                  ->Start([](auto) { return a11::ReadyTask(); },
                          [] { return a11::ReadyTask(); })
                  .Await()
                  .ok());
  ASSERT_TRUE(recv->Accept().Await().ok());

  const data::WireMessage message = MakeStructuredMessage(1);
  ASSERT_TRUE(sender->Send(message).ok());
  ASSERT_TRUE(sender->HalfClose().ok());

  const auto received = recv->Receive(absl::Seconds(5)).Await();
  ASSERT_TRUE(received.ok()) << received.status();
  ASSERT_TRUE(received->has_value());
  EXPECT_EQ(**received, message);

  const std::vector<data::WireMessage> on_wire = spy->SentMessages();
  ASSERT_EQ(on_wire.size(), 1u);
  EXPECT_FALSE(on_wire[0].headers.contains(kCompressedPayloadHeader));

  ASSERT_TRUE(recv->HalfClose().ok());
  EXPECT_TRUE(sender->Done().Await(absl::Now() + absl::Seconds(5)).ok());
}

TEST(CompressingWireStreamTest, StreamingGzipContinuityAndTrailers) {
  auto pair = *InProcessWireStream::CreatePair();
  auto spy = std::make_shared<RecordingWireStream>(pair.first);

  CompressingWireStreamOptions sender_options;
  sender_options.activation_headers.emplace(std::string(kCompressionHeader),
                                            "gzip");
  sender_options.mode = CompressionMode::kStreaming;
  sender_options.compress_in_process = true;

  CompressingWireStreamOptions receiver_options;
  receiver_options.compress_in_process = true;

  auto sender = *CompressingWireStream::CreateShared(spy, sender_options);
  auto receiver =
      *CompressingWireStream::CreateShared(pair.second, receiver_options);
  auto recv = *WireStreamWithRecv::CreateShared(receiver);

  EXPECT_TRUE(sender->IsCompressionActive());
  EXPECT_EQ(sender->active_algorithm(), CompressionAlgorithm::kGzip);
  EXPECT_FALSE(sender->PreservesObjects());

  ASSERT_TRUE(sender
                  ->Start([](auto) { return a11::ReadyTask(); },
                          [] { return a11::ReadyTask(); })
                  .Await()
                  .ok());
  ASSERT_TRUE(recv->Accept().Await().ok());

  constexpr uint32_t kMessageCount = 20;
  std::vector<data::WireMessage> expected;
  expected.reserve(kMessageCount);
  for (uint32_t i = 0; i < kMessageCount; ++i) {
    data::WireMessage message = MakeStructuredMessage(i);
    expected.push_back(message);
    ASSERT_TRUE(sender->Send(std::move(message)).ok());
  }

  // Also send a tiny message below min_compress_bytes to verify mixed
  // passthrough + streaming continuity works cleanly.
  data::WireMessage tiny;
  tiny.node_fragments.push_back(data::NodeFragment{
      .id = "k",
      .data = data::Chunk{.data = "hi"},
      .seq = 0,
  });
  ASSERT_TRUE(sender->Send(tiny).ok());

  ASSERT_TRUE(sender->HalfClose({{"x-trailer", "complete"}}).ok());
  ASSERT_TRUE(sender->DrainOutgoingMessages()
                  .Await(absl::Now() + absl::Seconds(5))
                  .ok());

  for (uint32_t i = 0; i < kMessageCount; ++i) {
    const auto received = recv->Receive(absl::Seconds(5)).Await();
    ASSERT_TRUE(received.ok()) << received.status();
    ASSERT_TRUE(received->has_value());
    EXPECT_EQ(**received, expected[i]);
  }
  {
    const auto received_tiny = recv->Receive(absl::Seconds(5)).Await();
    ASSERT_TRUE(received_tiny.ok()) << received_tiny.status();
    ASSERT_TRUE(received_tiny->has_value());
    EXPECT_EQ(**received_tiny, tiny);
  }
  {
    const auto eof = recv->Receive(absl::Seconds(5)).Await();
    ASSERT_TRUE(eof.ok()) << eof.status();
    EXPECT_FALSE(eof->has_value());
  }

  const std::optional<data::ByteMap> trailers = receiver->GetTrailers();
  ASSERT_TRUE(trailers.has_value());
  ASSERT_TRUE(trailers->contains("x-trailer"));
  EXPECT_EQ(trailers->at("x-trailer"), "complete");

  ASSERT_TRUE(recv->HalfClose().ok());
  EXPECT_TRUE(sender->Done().Await(absl::Now() + absl::Seconds(5)).ok());
  EXPECT_TRUE(receiver->Done().Await(absl::Now() + absl::Seconds(5)).ok());

  const CompressionStats stats = sender->GetStats();
  EXPECT_EQ(stats.messages_compressed, kMessageCount);
  EXPECT_EQ(stats.messages_passthrough, 1u);
  EXPECT_GT(stats.bytes_before_compression, 0u);
  EXPECT_LT(stats.bytes_after_compression, stats.bytes_before_compression / 3);

  // Verify carrier shape on the inner wire.
  const std::vector<data::WireMessage> on_wire = spy->SentMessages();
  ASSERT_EQ(on_wire.size(), kMessageCount + 1u);
  for (size_t i = 0; i < kMessageCount; ++i) {
    EXPECT_TRUE(on_wire[i].Validate().ok());
    EXPECT_FALSE(data::IsHalfCloseMessage(on_wire[i]));
    ASSERT_EQ(on_wire[i].node_fragments.size(), 1u);
    EXPECT_EQ(on_wire[i].node_fragments[0].id, kCompressedNodeId);
    EXPECT_EQ(on_wire[i].headers.at(kCompressedPayloadHeader), "gzip");
    EXPECT_EQ(on_wire[i].headers.at(kCompressedSequenceHeader),
              absl::StrCat(i));
    EXPECT_EQ(on_wire[i].headers.at(kCompressedModeHeader), "stream");
  }
  EXPECT_FALSE(
      on_wire[kMessageCount].headers.contains(kCompressedPayloadHeader));
}

TEST(CompressingWireStreamTest, AcceptEncodingHeaderAndDynamicPeerActivation) {
  auto pair = *InProcessWireStream::CreatePair();
  auto client_spy = std::make_shared<RecordingWireStream>(pair.first);
  auto server_spy = std::make_shared<RecordingWireStream>(pair.second);

  CompressingWireStreamOptions client_options;
  client_options.activation_headers.emplace("accept-encoding", "zstd, gzip");
  client_options.compress_in_process = true;

  CompressingWireStreamOptions server_options;
  server_options.compress_in_process = true;
  server_options.allow_dynamic_peer_activation = true;

  auto client =
      *CompressingWireStream::CreateShared(client_spy, client_options);
  auto server =
      *CompressingWireStream::CreateShared(server_spy, server_options);
  auto client_recv = *WireStreamWithRecv::CreateShared(client);
  auto server_recv = *WireStreamWithRecv::CreateShared(server);

  const CompressionAlgorithm expected_alg =
      CompressingWireStream::SupportsAlgorithm(CompressionAlgorithm::kZstd)
          ? CompressionAlgorithm::kZstd
          : CompressionAlgorithm::kGzip;
  EXPECT_EQ(client->active_algorithm(), expected_alg);
  EXPECT_EQ(server->active_algorithm(), CompressionAlgorithm::kNone);

  ASSERT_TRUE(client_recv->Start().Await().ok());
  ASSERT_TRUE(server_recv->Accept().Await().ok());

  const data::WireMessage request = MakeStructuredMessage(10);
  ASSERT_TRUE(client->Send(request).ok());
  const auto got_request = server_recv->Receive(absl::Seconds(5)).Await();
  ASSERT_TRUE(got_request.ok()) << got_request.status();
  ASSERT_TRUE(got_request->has_value());
  EXPECT_EQ(**got_request, request);

  // Server should have dynamically activated matching outbound compression.
  EXPECT_EQ(server->active_algorithm(), expected_alg);

  const data::WireMessage reply = MakeStructuredMessage(11);
  ASSERT_TRUE(server->Send(reply).ok());
  const auto got_reply = client_recv->Receive(absl::Seconds(5)).Await();
  ASSERT_TRUE(got_reply.ok()) << got_reply.status();
  ASSERT_TRUE(got_reply->has_value());
  EXPECT_EQ(**got_reply, reply);

  EXPECT_EQ(server->GetStats().messages_compressed, 1u);
  ASSERT_TRUE(client->HalfClose().ok());
  ASSERT_TRUE(server->HalfClose().ok());
  EXPECT_TRUE(client->Done().Await(absl::Now() + absl::Seconds(5)).ok());
  EXPECT_TRUE(server->Done().Await(absl::Now() + absl::Seconds(5)).ok());
}

#if defined(A11_HAS_ZSTD)
TEST(CompressingWireStreamTest, StreamingZstdContinuityAndHighRatio) {
  auto pair = *InProcessWireStream::CreatePair();
  auto spy = std::make_shared<RecordingWireStream>(pair.first);

  CompressingWireStreamOptions sender_options;
  sender_options.activation_headers.emplace(std::string(kCompressionHeader),
                                            "zstd");
  sender_options.mode = CompressionMode::kStreaming;
  sender_options.compress_in_process = true;

  CompressingWireStreamOptions receiver_options;
  receiver_options.compress_in_process = true;

  auto sender = *CompressingWireStream::CreateShared(spy, sender_options);
  auto receiver =
      *CompressingWireStream::CreateShared(pair.second, receiver_options);
  auto recv = *WireStreamWithRecv::CreateShared(receiver);

  EXPECT_EQ(sender->active_algorithm(), CompressionAlgorithm::kZstd);

  ASSERT_TRUE(sender
                  ->Start([](auto) { return a11::ReadyTask(); },
                          [] { return a11::ReadyTask(); })
                  .Await()
                  .ok());
  ASSERT_TRUE(recv->Accept().Await().ok());

  constexpr uint32_t kMessageCount = 20;
  std::vector<data::WireMessage> expected;
  expected.reserve(kMessageCount);
  for (uint32_t i = 0; i < kMessageCount; ++i) {
    data::WireMessage message = MakeStructuredMessage(i);
    expected.push_back(message);
    ASSERT_TRUE(sender->Send(std::move(message)).ok());
  }
  ASSERT_TRUE(sender->HalfClose().ok());

  for (uint32_t i = 0; i < kMessageCount; ++i) {
    const auto received = recv->Receive(absl::Seconds(5)).Await();
    ASSERT_TRUE(received.ok()) << received.status();
    ASSERT_TRUE(received->has_value());
    EXPECT_EQ(**received, expected[i]);
  }
  ASSERT_TRUE(recv->HalfClose().ok());
  EXPECT_TRUE(sender->Done().Await(absl::Now() + absl::Seconds(5)).ok());

  const CompressionStats stats = sender->GetStats();
  EXPECT_EQ(stats.messages_compressed, kMessageCount);
  EXPECT_LT(stats.bytes_after_compression, stats.bytes_before_compression / 3);
  const std::vector<data::WireMessage> on_wire = spy->SentMessages();
  ASSERT_EQ(on_wire.size(), kMessageCount);
  EXPECT_EQ(on_wire[0].headers.at(kCompressedPayloadHeader), "zstd");
}
#endif

TEST(CompressingWireStreamTest, PerMessageModeToleratesReorderedFrames) {
  auto capture_pair = *InProcessWireStream::CreatePair();
  auto spy = std::make_shared<RecordingWireStream>(capture_pair.first);

  CompressingWireStreamOptions sender_options;
  sender_options.activation_headers.emplace(std::string(kCompressionHeader),
                                            "gzip");
  sender_options.mode = CompressionMode::kPerMessage;
  sender_options.compress_in_process = true;

  auto sender = *CompressingWireStream::CreateShared(spy, sender_options);
  ASSERT_TRUE(sender
                  ->Start([](auto) { return a11::ReadyTask(); },
                          [] { return a11::ReadyTask(); })
                  .Await()
                  .ok());
  ASSERT_TRUE(capture_pair.second
                  ->Accept([](auto) { return a11::ReadyTask(); },
                           [] { return a11::ReadyTask(); })
                  .Await()
                  .ok());

  std::vector<data::WireMessage> originals;
  for (uint32_t i = 0; i < 6; ++i) {
    data::WireMessage message = MakeStructuredMessage(i);
    originals.push_back(message);
    ASSERT_TRUE(sender->Send(std::move(message)).ok());
  }
  ASSERT_TRUE(sender->HalfClose().ok());
  ASSERT_TRUE(capture_pair.second->HalfClose().ok());
  EXPECT_TRUE(sender->Done().Await(absl::Now() + absl::Seconds(5)).ok());

  std::vector<data::WireMessage> carriers = spy->SentMessages();
  ASSERT_EQ(carriers.size(), originals.size());

  // Deliver captured carriers in reverse order to a fresh receiver.
  auto delivery_pair = *InProcessWireStream::CreatePair();
  CompressingWireStreamOptions receiver_options;
  receiver_options.mode = CompressionMode::kPerMessage;
  receiver_options.compress_in_process = true;
  auto receiver = *CompressingWireStream::CreateShared(delivery_pair.second,
                                                       receiver_options);
  auto recv = *WireStreamWithRecv::CreateShared(receiver);

  ASSERT_TRUE(delivery_pair.first
                  ->Start([](auto) { return a11::ReadyTask(); },
                          [] { return a11::ReadyTask(); })
                  .Await()
                  .ok());
  ASSERT_TRUE(recv->Accept().Await().ok());

  for (size_t i = carriers.size(); i > 0; --i) {
    ASSERT_TRUE(delivery_pair.first->Send(carriers[i - 1]).ok());
  }
  ASSERT_TRUE(delivery_pair.first->HalfClose().ok());

  for (size_t i = originals.size(); i > 0; --i) {
    const auto received = recv->Receive(absl::Seconds(5)).Await();
    ASSERT_TRUE(received.ok()) << received.status();
    ASSERT_TRUE(received->has_value());
    EXPECT_EQ(**received, originals[i - 1]);
  }
  ASSERT_TRUE(recv->HalfClose().ok());
  EXPECT_TRUE(receiver->Done().Await(absl::Now() + absl::Seconds(5)).ok());
}

TEST(CompressingWireStreamTest, DecompressionBombRejectedWithoutOom) {
  auto pair = *InProcessWireStream::CreatePair();

  CompressingWireStreamOptions receiver_options;
  receiver_options.max_decompressed_message_size = 16 * 1024;
  receiver_options.compress_in_process = true;
  auto receiver =
      *CompressingWireStream::CreateShared(pair.second, receiver_options);

  std::atomic<bool> delivered_any{false};
  ASSERT_TRUE(pair.first
                  ->Start([](auto) { return a11::ReadyTask(); },
                          [] { return a11::ReadyTask(); })
                  .Await()
                  .ok());
  ASSERT_TRUE(receiver
                  ->Accept(
                      [&delivered_any](std::optional<data::WireMessage> msg) {
                        if (msg.has_value()) {
                          delivered_any.store(true, std::memory_order_relaxed);
                        }
                        return a11::ReadyTask();
                      },
                      [] { return a11::ReadyTask(); })
                  .Await()
                  .ok());

  // 256 KiB of zeros compresses to a few hundred bytes, well under the wire
  // limit, but far above the 16 KiB max_decompressed_message_size ceiling.
  const std::string bomb_zeros(256 * 1024, '\0');
  const absl::StatusOr<std::string> compressed_bomb =
      CompressGzipFrame(bomb_zeros);
  ASSERT_TRUE(compressed_bomb.ok()) << compressed_bomb.status();
  ASSERT_LT(compressed_bomb->size(), 4096u);

  data::WireMessage carrier = MakeCarrier("gzip", "frame", 0, *compressed_bomb);
  ASSERT_TRUE(pair.first->Send(std::move(carrier)).ok());

  EXPECT_TRUE(receiver->Done().Await(absl::Now() + absl::Seconds(5)).ok());
  EXPECT_FALSE(delivered_any.load(std::memory_order_relaxed));
  EXPECT_EQ(receiver->GetStatus().code(), absl::StatusCode::kResourceExhausted);
}

#if defined(A11_HAS_ZSTD)
TEST(CompressingWireStreamTest, ZstdDecompressionBombRejectedWithoutOom) {
  auto pair = *InProcessWireStream::CreatePair();

  CompressingWireStreamOptions receiver_options;
  receiver_options.max_decompressed_message_size = 16 * 1024;
  receiver_options.compress_in_process = true;
  auto receiver =
      *CompressingWireStream::CreateShared(pair.second, receiver_options);

  std::atomic<bool> delivered_any{false};
  ASSERT_TRUE(pair.first
                  ->Start([](auto) { return a11::ReadyTask(); },
                          [] { return a11::ReadyTask(); })
                  .Await()
                  .ok());
  ASSERT_TRUE(receiver
                  ->Accept(
                      [&delivered_any](std::optional<data::WireMessage> msg) {
                        if (msg.has_value()) {
                          delivered_any.store(true, std::memory_order_relaxed);
                        }
                        return a11::ReadyTask();
                      },
                      [] { return a11::ReadyTask(); })
                  .Await()
                  .ok());

  const std::string bomb_zeros(256 * 1024, '\0');
  const absl::StatusOr<std::string> compressed_bomb =
      CompressZstdFrame(bomb_zeros);
  ASSERT_TRUE(compressed_bomb.ok()) << compressed_bomb.status();
  ASSERT_LT(compressed_bomb->size(), 4096u);

  data::WireMessage carrier = MakeCarrier("zstd", "frame", 0, *compressed_bomb);
  ASSERT_TRUE(pair.first->Send(std::move(carrier)).ok());

  EXPECT_TRUE(receiver->Done().Await(absl::Now() + absl::Seconds(5)).ok());
  EXPECT_FALSE(delivered_any.load(std::memory_order_relaxed));
  EXPECT_EQ(receiver->GetStatus().code(), absl::StatusCode::kResourceExhausted);
}
#endif

TEST(CompressingWireStreamTest, CorruptPayloadFailsCleanly) {
  auto pair = *InProcessWireStream::CreatePair();
  CompressingWireStreamOptions receiver_options;
  receiver_options.compress_in_process = true;
  auto receiver =
      *CompressingWireStream::CreateShared(pair.second, receiver_options);

  ASSERT_TRUE(pair.first
                  ->Start([](auto) { return a11::ReadyTask(); },
                          [] { return a11::ReadyTask(); })
                  .Await()
                  .ok());
  ASSERT_TRUE(receiver
                  ->Accept([](auto) { return a11::ReadyTask(); },
                           [] { return a11::ReadyTask(); })
                  .Await()
                  .ok());

  data::WireMessage corrupt =
      MakeCarrier("gzip", "stream", 0, "this-is-not-valid-gzip-bytes");
  ASSERT_TRUE(pair.first->Send(std::move(corrupt)).ok());

  EXPECT_TRUE(receiver->Done().Await(absl::Now() + absl::Seconds(5)).ok());
  EXPECT_EQ(receiver->GetStatus().code(), absl::StatusCode::kDataLoss);
}

TEST(CompressingWireStreamTest, SequenceMismatchInStreamingModeFailsCleanly) {
  auto pair = *InProcessWireStream::CreatePair();
  CompressingWireStreamOptions receiver_options;
  receiver_options.mode = CompressionMode::kStreaming;
  receiver_options.compress_in_process = true;
  auto receiver =
      *CompressingWireStream::CreateShared(pair.second, receiver_options);

  ASSERT_TRUE(pair.first
                  ->Start([](auto) { return a11::ReadyTask(); },
                          [] { return a11::ReadyTask(); })
                  .Await()
                  .ok());
  ASSERT_TRUE(receiver
                  ->Accept([](auto) { return a11::ReadyTask(); },
                           [] { return a11::ReadyTask(); })
                  .Await()
                  .ok());

  const absl::StatusOr<data::Bytes> encoded =
      MakeStructuredMessage(0).ToMsgpack();
  ASSERT_TRUE(encoded.ok());
  const absl::StatusOr<std::string> compressed = CompressGzipFrame(*encoded);
  ASSERT_TRUE(compressed.ok());

  // Sequence 3 instead of expected initial sequence 0 must be rejected.
  data::WireMessage bad_seq = MakeCarrier("gzip", "stream", 3, *compressed);
  ASSERT_TRUE(pair.first->Send(std::move(bad_seq)).ok());

  EXPECT_TRUE(receiver->Done().Await(absl::Now() + absl::Seconds(5)).ok());
  EXPECT_EQ(receiver->GetStatus().code(), absl::StatusCode::kDataLoss);
}

TEST(CompressingWireStreamTest, MalformedCarrierFailsCleanly) {
  auto pair = *InProcessWireStream::CreatePair();
  CompressingWireStreamOptions receiver_options;
  receiver_options.compress_in_process = true;
  auto receiver =
      *CompressingWireStream::CreateShared(pair.second, receiver_options);

  ASSERT_TRUE(pair.first
                  ->Start([](auto) { return a11::ReadyTask(); },
                          [] { return a11::ReadyTask(); })
                  .Await()
                  .ok());
  ASSERT_TRUE(receiver
                  ->Accept([](auto) { return a11::ReadyTask(); },
                           [] { return a11::ReadyTask(); })
                  .Await()
                  .ok());

  // Carrier header present but fragment id is wrong.
  data::WireMessage bad_carrier;
  bad_carrier.node_fragments.push_back(data::NodeFragment{
      .id = "wrong_node_id",
      .data = data::Chunk{.data = "payload"},
      .seq = 0,
  });
  bad_carrier.headers.emplace(std::string(kCompressedPayloadHeader), "gzip");
  bad_carrier.headers.emplace(std::string(kCompressedSequenceHeader), "0");
  ASSERT_TRUE(pair.first->Send(std::move(bad_carrier)).ok());

  EXPECT_TRUE(receiver->Done().Await(absl::Now() + absl::Seconds(5)).ok());
  EXPECT_EQ(receiver->GetStatus().code(), absl::StatusCode::kInvalidArgument);
}

TEST(CompressingWireStreamTest, EndToEndSessionAndActionRoundTrip) {
  actions::ActionSchema schema{
      .name = "echo_compressed",
      .inputs = {{"input",
                  actions::ActionPortSchema{
                      .name = "input", .type = "application/octet-stream"}}},
      .outputs = {{"output",
                   actions::ActionPortSchema{
                       .name = "output", .type = "application/octet-stream"}}},
  };

  auto server_registry = std::make_shared<actions::ActionRegistry>();
  ASSERT_TRUE(
      server_registry
          ->Register(schema.name, schema,
                     [](std::shared_ptr<actions::Action> action) {
                       return a11::SubmitTask([action = std::move(
                                                   action)]() -> absl::Status {
                         auto input = action->GetInput("input");
                         if (!input.ok()) {
                           return input.status();
                         }
                         auto chunk = (*input)->NextChunk().Await();
                         if (!chunk.ok()) {
                           return chunk.status();
                         }
                         if (!chunk->has_value()) {
                           return absl::FailedPreconditionError(
                               "echo input ended early");
                         }
                         auto output = action->GetOutput("output");
                         if (!output.ok()) {
                           return output.status();
                         }
                         return (*output)
                             ->PutChunk(std::move(**chunk), std::nullopt, true)
                             .Await()
                             .status();
                       });
                     })
          .ok());

  service::SessionOptions session_options;
  session_options.no_stream_timeout = absl::InfiniteDuration();
  auto client_session = *service::Session::CreateShared(
      "compressed-client", {}, {}, {}, session_options);
  auto server_session = *service::Session::CreateShared(
      "compressed-server", {}, {}, {}, session_options, nullptr,
      server_registry);

  auto raw_pair = *InProcessWireStream::CreatePair();
  CompressingWireStreamOptions wire_options;
  wire_options.activation_headers.emplace(std::string(kCompressionHeader),
                                          "gzip");
  wire_options.compress_in_process = true;

  auto client_stream =
      *CompressingWireStream::CreateShared(raw_pair.first, wire_options);
  auto server_stream =
      *CompressingWireStream::CreateShared(raw_pair.second, wire_options);

  absl::Cleanup cleanup = [&] {
    client_session->Abort(absl::CancelledError("Test finished")).IgnoreError();
    server_session->Abort(absl::CancelledError("Test finished")).IgnoreError();
  };

  ASSERT_TRUE(
      client_session->AddStream(client_stream, service::StreamMode::kStart)
          ->Await()
          .ok());
  ASSERT_TRUE(
      server_session->AddStream(server_stream, service::StreamMode::kAccept)
          ->Await()
          .ok());

  auto caller_registry = std::make_shared<actions::ActionRegistry>();
  ASSERT_TRUE(caller_registry->Register(schema.name, schema).ok());
  auto call = *caller_registry->MakeAction(
      schema.name, "call-compressed-1", nullptr, client_stream, client_session);
  ASSERT_TRUE(call->Call().Await().ok());

  std::string payload;
  for (int i = 0; i < 64; ++i) {
    absl::StrAppend(&payload,
                    "repetitive-a11-wire-payload-line-for-compression-test-");
  }
  auto input = *call->GetInput("input");
  ASSERT_TRUE(input->PutChunk(data::Chunk{.data = payload}, std::nullopt, true)
                  .Await()
                  .ok());

  ASSERT_TRUE(call->WaitForDispatch(absl::Seconds(5)).Await().ok());
  const auto completion = call->Wait(absl::Seconds(5)).Await();
  ASSERT_TRUE(completion.ok()) << completion.status();

  auto output = *call->GetOutput("output", false);
  const auto received =
      output->NextChunk().Await(absl::Now() + absl::Seconds(5));
  ASSERT_TRUE(received.ok()) << received.status();
  ASSERT_TRUE(received->has_value());
  EXPECT_EQ(received->value().data, payload);

  const CompressionStats client_stats = client_stream->GetStats();
  const CompressionStats server_stats = server_stream->GetStats();
  EXPECT_GT(client_stats.messages_compressed, 0u);
  EXPECT_GT(server_stats.messages_compressed, 0u);
  EXPECT_LT(client_stats.bytes_after_compression,
            client_stats.bytes_before_compression);
  EXPECT_LT(server_stats.bytes_after_compression,
            server_stats.bytes_before_compression);

  ASSERT_TRUE(client_session->HalfClose().ok());
  ASSERT_TRUE(server_session->HalfClose().ok());
  EXPECT_TRUE(
      client_session->Done().Await(absl::Now() + absl::Seconds(5)).ok());
  EXPECT_TRUE(
      server_session->Done().Await(absl::Now() + absl::Seconds(5)).ok());
}

}  // namespace
}  // namespace a11::net
