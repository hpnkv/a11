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

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include <absl/time/time.h>
#include <gtest/gtest.h>

#include "a11/data/msgpack.h"
#include "a11/data/types.h"

namespace a11::data {
namespace {

TEST(DataTypesTest, WireMessageRoundTrips) {
  WireMessage message{
      .node_fragments = {{.id = "node",
                          .data = Chunk{.metadata =
                                            ChunkMetadata{
                                                .mimetype = "text/plain",
                                                .attributes = {{"lang", "en"}}},
                                        .data = "hello"},
                          .seq = 0,
                          .continued = false}},
      .actions = {{.id = "action", .name = "echo"}},
      .headers = {{"trace", "abc"}},
  };
  const absl::StatusOr<Bytes> encoded = message.ToMsgpack();
  ASSERT_TRUE(encoded.ok()) << encoded.status();
  const absl::StatusOr<WireMessage> decoded =
      WireMessage::FromMsgpack(*encoded);
  ASSERT_TRUE(decoded.ok()) << decoded.status();
  EXPECT_EQ(*decoded, message);
}

TEST(DataTypesTest, DecoderRejectsTrailingData) {
  absl::StatusOr<Bytes> encoded = WireMessage{}.ToMsgpack();
  ASSERT_TRUE(encoded.ok());
  encoded->push_back(static_cast<char>(0xc0));
  EXPECT_EQ(WireMessage::FromMsgpack(*encoded).status().code(),
            absl::StatusCode::kInvalidArgument);
}

TEST(DataTypesTest, NodeReferenceChecksBounds) {
  EXPECT_TRUE(
      (NodeRef{.id = "node", .offset = 4, .length = 8}).Validate().ok());
  EXPECT_EQ((NodeRef{.id = "node", .offset = 4, .length = 1ULL << 32U})
                .Validate()
                .code(),
            absl::StatusCode::kInvalidArgument);
}

TEST(DataTypesTest, StorageQualifiedNodeReferencesRoundTrip) {
  StorageIdentity identity{
      .id = "shared",
      .services = {StorageService{
          .role = "stream",
          .endpoint = "https://storage.example",
          .credentials = StorageCredentials{
              .scheme = "bearer", .fields = {{"token", "test-token"}}}}}};
  NodeRef original{
      .id = "node", .offset = 17, .length = 3, .storage = identity};
  auto encoded = original.ToMsgpack();
  ASSERT_TRUE(encoded.ok()) << encoded.status();
  auto decoded = NodeRef::FromMsgpack(*encoded);
  ASSERT_TRUE(decoded.ok()) << decoded.status();
  EXPECT_EQ(*decoded, original);
  EXPECT_EQ(decoded->offset, 17);
  EXPECT_EQ(decoded->length, 3);
  EXPECT_EQ(original.DebugString().find("test-token"), std::string::npos);
  original.storage.reset();
  auto local_bytes = original.ToMsgpack();
  ASSERT_TRUE(local_bytes.ok());
  EXPECT_EQ(*NodeRef::FromMsgpack(*local_bytes), original);
}

TEST(DataTypesTest, NodeReferenceCredentialsRemainTypedAndOptional) {
  const NodeRef local{.id = "local"};
  auto local_bytes = local.ToMsgpack();
  ASSERT_TRUE(local_bytes.ok()) << local_bytes.status();
  auto decoded_local = NodeRef::FromMsgpack(*local_bytes);
  ASSERT_TRUE(decoded_local.ok()) << decoded_local.status();
  EXPECT_FALSE(decoded_local->storage.has_value());
  EXPECT_EQ(local.WithCredentials(StorageCredentials{.scheme = "bearer"})
                .status()
                .code(),
            absl::StatusCode::kFailedPrecondition);

  const NodeRef qualified{
      .id = "remote",
      .storage = StorageIdentity{
          .id = "shared",
          .services = {StorageService{.role = "payload",
                                      .endpoint = "https://storage.example"}}}};
  auto with_namespace = qualified.WithCredentials(
      StorageCredentials{.scheme = "bearer", .fields = {{"token", "secret"}}});
  ASSERT_TRUE(with_namespace.ok()) << with_namespace.status();
  EXPECT_FALSE(qualified.storage->credentials.has_value());
  EXPECT_EQ(with_namespace->storage->credentials->fields.at("token"), "secret");
  auto with_service = with_namespace->WithCredentials(
      StorageCredentials{.scheme = "bearer", .fields = {{"token", "other"}}},
      "payload");
  ASSERT_TRUE(with_service.ok()) << with_service.status();
  auto encoded = with_service->ToMsgpack();
  ASSERT_TRUE(encoded.ok()) << encoded.status();
  EXPECT_EQ(*NodeRef::FromMsgpack(*encoded), *with_service);
  EXPECT_EQ(with_service->DebugString().find("secret"), std::string::npos);
  EXPECT_EQ(with_service->DebugString().find("other"), std::string::npos);
}

TEST(DataTypesTest, TypedDecodersRoundTripRichFieldsAndLargeMaps) {
  ByteMap many_headers;
  for (int i = 0; i < 12; ++i) {
    many_headers.emplace("header_" + std::to_string(i),
                         "val_" + std::to_string(i));
  }
  WireMessage message{
      .node_fragments =
          {
              {.id = "node_a",
               .data = Chunk{.metadata =
                                 ChunkMetadata{
                                     .mimetype = "application/octet-stream",
                                     .timestamp =
                                         absl::FromUnixMicros(-123456789LL),
                                     .attributes = many_headers},
                             .data = "payload"},
               .seq = 42,
               .continued = true},
              {.id = "node_b",
               .data = Chunk{.ref = "other_node"},
               .seq = std::nullopt,
               .continued = false},
              {.id = "node_c",
               .data = NodeRef{.id = "target", .offset = 10, .length = 20},
               .seq = 7,
               .continued = false},
          },
      .actions = {{.id = "act_1",
                   .name = "transform",
                   .inputs = {{.name = "in", .id = "node_a"}},
                   .outputs = {{.name = "out", .id = "node_b"}},
                   .headers = many_headers}},
      .headers = many_headers,
  };
  const auto encoded = message.ToMsgpack();
  ASSERT_TRUE(encoded.ok()) << encoded.status();
  const auto decoded = WireMessage::FromMsgpack(*encoded);
  ASSERT_TRUE(decoded.ok()) << decoded.status();
  EXPECT_EQ(*decoded, message);
}

TEST(DataTypesTest, TypedDecodersRejectMalformedAndAdversarialPayloads) {
  // Truncated WireMessage at every prefix fails cleanly.
  const auto valid =
      WireMessage{
          .node_fragments = {{.id = "n", .data = Chunk{.data = "hi"}}},
          .actions = {{.id = "a", .name = "echo", .inputs = {{.name = "i"}}}},
          .headers = {{"k", "v"}},
      }
          .ToMsgpack();
  ASSERT_TRUE(valid.ok());
  for (size_t prefix = 0; prefix < valid->size(); ++prefix) {
    EXPECT_FALSE(
        WireMessage::FromMsgpack(std::string_view(*valid).substr(0, prefix))
            .ok())
        << "prefix " << prefix;
  }

  // Adversarial huge array/map counts never OOM and fail with InvalidArgument.
  const std::string huge_fragments("\x01\xdd\xff\xff\xff\xff", 6);
  EXPECT_TRUE(absl::IsInvalidArgument(
      WireMessage::FromMsgpack(huge_fragments).status()));

  // Repeated map key keeps the last value, matching JSON decoding.
  auto dup_meta = MsgpackWriter::Create();
  ASSERT_TRUE(dup_meta.ok());
  ASSERT_TRUE(dup_meta->PackString("text/plain").ok());
  dup_meta->PackNil();
  ASSERT_TRUE(dup_meta->PackMapHeader(2).ok());
  ASSERT_TRUE(dup_meta->PackString("key").ok());
  ASSERT_TRUE(dup_meta->PackBinary("first").ok());
  ASSERT_TRUE(dup_meta->PackString("key").ok());
  ASSERT_TRUE(dup_meta->PackBinary("second").ok());
  const auto meta = ChunkMetadata::FromMsgpack(dup_meta->bytes());
  ASSERT_TRUE(meta.ok()) << meta.status();
  EXPECT_EQ(meta->attributes.at("key"), "second");
}

TEST(DataTypesTest, EncodedMsgpackSizeMatchesExactWireLengthAcrossBoundaries) {
  EXPECT_EQ(WireMessage{}.EncodedMsgpackSize(), EmptyWireMessageSize());
  {
    const auto empty = WireMessage{}.ToMsgpack();
    ASSERT_TRUE(empty.ok()) << empty.status();
    EXPECT_EQ(WireMessage{}.EncodedMsgpackSize(), empty->size());
  }

  // ChunkMetadata across string, binary, integer, and map boundaries.
  for (const size_t attr_count : {size_t{0}, size_t{15}, size_t{16}}) {
    ByteMap attrs;
    for (size_t index = 0; index < attr_count; ++index) {
      attrs.emplace("attr_" + std::to_string(index),
                    std::string(index == 0 ? 256 : 1, 'v'));
    }
    const ChunkMetadata metadata{
        .mimetype = std::string(attr_count == 16 ? 300 : 10, 'm'),
        .timestamp = attr_count == 0 ? std::nullopt
                                     : std::optional<absl::Time>(
                                           absl::FromUnixMicros(-123456789LL)),
        .attributes = std::move(attrs),
    };
    const auto encoded = metadata.ToMsgpack();
    ASSERT_TRUE(encoded.ok()) << encoded.status();
    EXPECT_EQ(metadata.EncodedMsgpackSize(), encoded->size())
        << "attr_count " << attr_count;
    const auto decoded = ChunkMetadata::FromMsgpack(*encoded);
    ASSERT_TRUE(decoded.ok()) << decoded.status();
    EXPECT_EQ(*decoded, metadata);
  }

  // Chunk and NodeFragment across bin8/bin16/bin32 boundaries.
  for (const size_t payload_size :
       {size_t{0}, size_t{1}, size_t{255}, size_t{256}, size_t{65535},
        size_t{65536}}) {
    const Chunk chunk{
        .metadata = ChunkMetadata{.mimetype = "application/octet-stream",
                                  .attributes = {{"k", "v"}}},
        .data = std::string(payload_size, 'x'),
    };
    const auto chunk_bytes = chunk.ToMsgpack();
    ASSERT_TRUE(chunk_bytes.ok()) << chunk_bytes.status();
    EXPECT_EQ(chunk.EncodedMsgpackSize(), chunk_bytes->size())
        << "payload_size " << payload_size;
    const auto decoded_chunk = Chunk::FromMsgpack(*chunk_bytes);
    ASSERT_TRUE(decoded_chunk.ok()) << decoded_chunk.status();
    EXPECT_EQ(*decoded_chunk, chunk);

    const NodeFragment fragment{
        .id = "node_boundary",
        .data = chunk,
        .seq = static_cast<std::uint32_t>(payload_size),
        .continued = payload_size > 255,
    };
    const auto fragment_bytes = fragment.ToMsgpack();
    ASSERT_TRUE(fragment_bytes.ok()) << fragment_bytes.status();
    EXPECT_EQ(fragment.EncodedMsgpackSize(), fragment_bytes->size())
        << "payload_size " << payload_size;
    const auto decoded_fragment = NodeFragment::FromMsgpack(*fragment_bytes);
    ASSERT_TRUE(decoded_fragment.ok()) << decoded_fragment.status();
    EXPECT_EQ(*decoded_fragment, fragment);

    const WireMessage wire{.node_fragments = {fragment}};
    const auto wire_bytes = wire.ToMsgpack();
    ASSERT_TRUE(wire_bytes.ok()) << wire_bytes.status();
    EXPECT_EQ(wire.EncodedMsgpackSize(), wire_bytes->size())
        << "payload_size " << payload_size;
    const auto decoded_wire = WireMessage::FromMsgpack(*wire_bytes);
    ASSERT_TRUE(decoded_wire.ok()) << decoded_wire.status();
    EXPECT_EQ(*decoded_wire, wire);
  }

  // NodeRef with and without StorageIdentity, credentials, and services.
  const std::vector<NodeRef> refs = {
      NodeRef{.id = "local_ref"},
      NodeRef{.id = "sliced_ref", .offset = 70000, .length = 1ULL << 31U},
      NodeRef{.id = "storage_only", .storage = StorageIdentity{.id = "ns"}},
      NodeRef{
          .id = "storage_full",
          .offset = 17,
          .length = 3,
          .storage =
              StorageIdentity{
                  .id = "shared",
                  .credentials =
                      StorageCredentials{
                          .scheme = "bearer",
                          .fields = {{"token", "t1"}, {"region", "us"}}},
                  .services =
                      {
                          StorageService{
                              .role = "stream",
                              .endpoint = "https://storage.example/stream",
                              .credentials =
                                  StorageCredentials{
                                      .scheme = "sig",
                                      .fields = {{"key", "k1"}}}},
                          StorageService{
                              .role = "bulk",
                              .endpoint = "https://storage.example/bulk"},
                      },
              },
      },
  };
  for (const NodeRef& ref : refs) {
    const auto encoded = ref.ToMsgpack();
    ASSERT_TRUE(encoded.ok()) << encoded.status();
    EXPECT_EQ(ref.EncodedMsgpackSize(), encoded->size()) << ref.id;
    const auto decoded = NodeRef::FromMsgpack(*encoded);
    ASSERT_TRUE(decoded.ok()) << decoded.status();
    EXPECT_EQ(*decoded, ref);

    const NodeFragment fragment{.id = "ref_node", .data = ref, .seq = 9};
    const auto fragment_bytes = fragment.ToMsgpack();
    ASSERT_TRUE(fragment_bytes.ok()) << fragment_bytes.status();
    EXPECT_EQ(fragment.EncodedMsgpackSize(), fragment_bytes->size()) << ref.id;
    EXPECT_EQ(*NodeFragment::FromMsgpack(*fragment_bytes), fragment);
  }

  // Port and ActionMessage across fixarray/array16 and fixmap/map16 boundaries.
  ActionMessage action{.id = "act_boundary", .name = "compute"};
  for (size_t index = 0; index < 17; ++index) {
    const Port port{.name = "in_" + std::to_string(index),
                    .id = "node_" + std::to_string(index)};
    const auto port_bytes = port.ToMsgpack();
    ASSERT_TRUE(port_bytes.ok()) << port_bytes.status();
    EXPECT_EQ(port.EncodedMsgpackSize(), port_bytes->size());
    action.inputs.push_back(port);
    action.outputs.push_back(Port{.name = "out_" + std::to_string(index),
                                  .id = "out_node_" + std::to_string(index)});
    action.headers.emplace("h_" + std::to_string(index),
                           std::string(index * 20, 'h'));
  }
  const auto action_bytes = action.ToMsgpack();
  ASSERT_TRUE(action_bytes.ok()) << action_bytes.status();
  EXPECT_EQ(action.EncodedMsgpackSize(), action_bytes->size());
  const auto decoded_action = ActionMessage::FromMsgpack(*action_bytes);
  ASSERT_TRUE(decoded_action.ok()) << decoded_action.status();
  EXPECT_EQ(*decoded_action, action);

  // Full WireMessage combining fragments, actions, and headers.
  const WireMessage full{
      .node_fragments =
          {
              {.id = "f0",
               .data =
                   Chunk{.metadata = ChunkMetadata{.mimetype = "text/plain"},
                         .data = std::string(70000, 'a')},
               .seq = 0,
               .continued = true},
              {.id = "f1", .data = refs.back(), .seq = 1, .continued = false},
          },
      .actions = {action},
      .headers = action.headers,
  };
  const auto full_bytes = full.ToMsgpack();
  ASSERT_TRUE(full_bytes.ok()) << full_bytes.status();
  EXPECT_EQ(full.EncodedMsgpackSize(), full_bytes->size());
  const auto decoded_full = WireMessage::FromMsgpack(*full_bytes);
  ASSERT_TRUE(decoded_full.ok()) << decoded_full.status();
  EXPECT_EQ(*decoded_full, full);
}

}  // namespace
}  // namespace a11::data
