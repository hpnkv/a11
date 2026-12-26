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

#include <memory>
#include <string>

#include <absl/strings/cord.h>
#include <absl/strings/str_cat.h>
#include <absl/time/time.h>
#include <gtest/gtest.h>

#include "a11/actions/registry.h"
#include "a11/data/msgpack.h"
#include "a11/data/status_value.h"
#include "a11/json_codec.h"
#include "a11/nodes/async_node.h"
#include "a11/stores/local_chunk_store.h"

namespace a11 {
namespace {
TEST(ExclusiveConsumptionTest, OriginalLogsSurviveReadingButCannotBeReplayed) {
  auto store = stores::LocalChunkStore::CreateShared("exclusive-log");
  ASSERT_TRUE(store.ok());
  stores::ChunkStoreReaderOptions options;
  options.pop_chunks = true;
  options.follow_node_refs = false;
  options.preserve_popped_metadata = false;
  options.num_chunks_to_buffer = 2;
  auto node = nodes::AsyncNode::CreateShared(*store, nullptr, options);
  ASSERT_TRUE(node.ok());
  for (std::uint32_t index = 0; index < 1000; ++index) {
    data::Chunk chunk;
    chunk.metadata = data::ChunkMetadata{
        .mimetype = "text/plain", .timestamp = absl::FromUnixMillis(index)};
    chunk.data = "message";
    ASSERT_TRUE((*node)->PutChunk(std::move(chunk)).Await().ok());
    auto value = (*node)->NextChunk().Await();
    ASSERT_TRUE(value.ok()) << value.status();
    ASSERT_TRUE(value->has_value());
    EXPECT_EQ((**value).metadata->timestamp, absl::FromUnixMillis(index));
    EXPECT_EQ((**value).data, "message");
  }
  EXPECT_TRUE(absl::IsFailedPrecondition(
      (*store)->Get(0, absl::InfiniteFuture()).Await().status()));
  EXPECT_TRUE(absl::IsFailedPrecondition(
      (*store)->GetByArrivalOrder(0, absl::InfiniteFuture()).Await().status()));
  EXPECT_TRUE(absl::IsFailedPrecondition(
      (*store)
          ->Put(data::NodeFragment{.id = "exclusive-log",
                                   .data = data::Chunk{.data = "rewrite"},
                                   .seq = 0})
          .Await()
          .status()));
  ASSERT_TRUE((*node)->Finalize().Await().ok());
  auto end = (*node)->NextChunk().Await();
  ASSERT_TRUE(end.ok());
  EXPECT_FALSE(end->has_value());
}

TEST(StatusValueTest, TypedDataKeepsAllPayloadsAndExplicitOkIsNotControl) {
  auto codecs = std::make_shared<data::SerializationRegistry>(true);
  ASSERT_TRUE(data::RegisterSerializable<StatusValue>(*codecs).ok());
  auto error = absl::DataLossError("payload");
  error.SetPayload("example/binary", absl::Cord(std::string("\0\xff", 2)));
  error.SetPayload(kStatusDetailsPayloadUrl, absl::Cord("not JSON"));
  for (const auto& status : {absl::OkStatus(), error}) {
    auto chunk = codecs->ToChunk(StatusValue{status}, data::kMsgpackMimetype);
    ASSERT_TRUE(chunk.ok()) << chunk.status();
    ASSERT_TRUE(chunk->Materialize().ok());
    EXPECT_FALSE(data::IsStatusChunk(*chunk));
    auto decoded = codecs->FromChunk<StatusValue>(*chunk);
    ASSERT_TRUE(decoded.ok()) << decoded.status();
    EXPECT_EQ(decoded->status, status);
  }
}

TEST(StatusValueTest, JsonAndTerminalRecordsShareDetailsWithoutDuplication) {
  const auto application =
      nlohmann::json::array({{{"reason", "invalid source"}}});
  auto status =
      MakeStatus(absl::StatusCode::kInvalidArgument, "source", application);
  status.SetPayload("example/binary", absl::Cord(std::string("\0\xff", 2)));
  status.SetPayload("example/empty", absl::Cord(""));
  const auto encoded = StatusToJson(status);
  ASSERT_TRUE(encoded.ok()) << encoded.status();
  EXPECT_EQ(encoded->size(), 3);
  ASSERT_EQ((*encoded)["details"].size(), 3);
  EXPECT_EQ((*encoded)["details"][0], application[0]);
  EXPECT_EQ((*encoded)["details"][1],
            (nlohmann::json{{"type", kStatusPayloadDetailType},
                            {"type_url", "example/binary"},
                            {"value", "AP8="}}));
  auto decoded = StatusFromJson(*encoded);
  ASSERT_TRUE(decoded.ok()) << decoded.status();
  EXPECT_EQ(*decoded, status);
  auto packed = data::PackStatus(status);
  ASSERT_TRUE(packed.ok()) << packed.status();
  auto terminal = data::UnpackStatus(*packed);
  ASSERT_TRUE(terminal.ok()) << terminal.status();
  EXPECT_EQ(*terminal, status);
  EXPECT_EQ(StatusDetails(*terminal), (*encoded)["details"]);
  EXPECT_TRUE(
      MakeStatus(absl::StatusCode::kOk, "", StatusDetails(status)).ok());
}

TEST(StatusValueTest, ConflictingDetailsAndMalformedPayloadsAreRejected) {
  const auto attachment = nlohmann::json{{"type", kStatusPayloadDetailType},
                                         {"type_url", "example/binary"},
                                         {"value", "AP8="}};
  auto encoded = *StatusToJson(absl::DataLossError("payload"));
  for (const auto& malformed :
       {nlohmann::json{{"type", kStatusPayloadDetailType}},
        nlohmann::json{{"type", kStatusPayloadDetailType},
                       {"type_url", ""},
                       {"value", ""}},
        nlohmann::json{{"type", kStatusPayloadDetailType},
                       {"type_url", "example/binary"},
                       {"value", "%%%"}},
        nlohmann::json{{"type", kStatusPayloadDetailType},
                       {"type_url", "example/binary"},
                       {"value", "AB=="}}}) {
    encoded["details"] = nlohmann::json::array({malformed});
    EXPECT_FALSE(StatusFromJson(encoded).ok());
  }
  encoded["details"] = nlohmann::json::array({attachment, attachment});
  EXPECT_FALSE(StatusFromJson(encoded).ok());
  encoded["details"] =
      nlohmann::json::array({{{"reason", "source"}},
                             {{"type", kStatusPayloadDetailType},
                              {"type_url", kStatusDetailsPayloadUrl},
                              {"value", "eA=="}}});
  EXPECT_FALSE(StatusFromJson(encoded).ok());
  encoded["details"] = nlohmann::json::array({attachment});
  encoded["code"] = 0;
  EXPECT_FALSE(StatusFromJson(encoded).ok());
  encoded["code"] = 3;
  auto packed = PackMsgpack(3, "test status");
  ASSERT_TRUE(packed.ok());
  auto message = PackMsgpack("bad", "test status");
  auto details = PackMsgpack(nlohmann::json::array({attachment, attachment}),
                             "test status");
  ASSERT_TRUE(message.ok());
  ASSERT_TRUE(details.ok());
  EXPECT_FALSE(data::UnpackStatus(*packed + *message + *details).ok());
}

TEST(StatusValueTest, OutboundPayloadBudgetsMatchTheDecoder) {
  auto status = absl::DataLossError("payload");
  status.SetPayload("example/large", absl::Cord(std::string(786432, 'x')));
  auto encoded = StatusToJson(status);
  ASSERT_TRUE(encoded.ok()) << encoded.status();
  auto decoded = StatusFromJson(*encoded);
  ASSERT_TRUE(decoded.ok()) << decoded.status();
  EXPECT_EQ(*decoded, status);
  status.SetPayload("example/large", absl::Cord(std::string(786433, 'x')));
  EXPECT_TRUE(absl::IsResourceExhausted(StatusToJson(status).status()));
  EXPECT_TRUE(absl::IsResourceExhausted(data::PackStatus(status).status()));
  status.SetPayload(kStatusDetailsPayloadUrl,
                    absl::Cord(R"([{"reason":"kept"}])"));
  EXPECT_EQ(StatusDetails(status),
            nlohmann::json::array({{{"reason", "kept"}}}));

  status = absl::DataLossError("payload");
  for (int index = 0; index < 64; ++index) {
    status.SetPayload(absl::StrCat("example/", index),
                      absl::Cord(std::string(16384, 'x')));
  }
  encoded = StatusToJson(status);
  ASSERT_TRUE(encoded.ok()) << encoded.status();
  EXPECT_TRUE(StatusFromJson(*encoded).ok());
  status.SetPayload("example/64", absl::Cord("x"));
  EXPECT_TRUE(absl::IsResourceExhausted(StatusToJson(status).status()));
  status.ErasePayload("example/64");
  status.SetPayload("example/0", absl::Cord(std::string(16385, 'x')));
  EXPECT_TRUE(absl::IsResourceExhausted(StatusToJson(status).status()));

  status = absl::DataLossError("payload");
  status.SetPayload(std::string(1024, 'u'), absl::Cord("x"));
  encoded = StatusToJson(status);
  ASSERT_TRUE(encoded.ok()) << encoded.status();
  EXPECT_TRUE(StatusFromJson(*encoded).ok());
  status.SetPayload(std::string(1025, 'u'), absl::Cord("x"));
  EXPECT_TRUE(absl::IsResourceExhausted(StatusToJson(status).status()));
}

TEST(ActionInputPresenceTest,
     LocalPresenceFreezesBeforeHandlerMaterialization) {
  actions::ActionSchema schema;
  schema.name = "presence";
  schema.inputs.emplace(
      "omitted", actions::ActionPortSchema{.name = "omitted", .type = "any"});
  schema.inputs.emplace(
      "waiting", actions::ActionPortSchema{.name = "waiting", .type = "any"});
  auto action = actions::Action::Create(schema);
  ASSERT_TRUE(action.ok());
  ASSERT_TRUE((*action)->GetInput("waiting").ok());
  ASSERT_TRUE(
      (*action)
          ->BindHandler(
              actions::MakeAsyncActionHandler([](const auto& running) {
                const auto omitted = running->InputWasSupplied("omitted");
                const auto waiting = running->InputWasSupplied("waiting");
                if (!omitted.ok() || !waiting.ok() || *omitted || !*waiting) {
                  return absl::InternalError("Input presence changed");
                }
                auto input = running->GetInput("omitted");
                if (!input.ok()) {
                  return input.status();
                }
                auto after = running->InputWasSupplied("omitted");
                return after.ok() && !*after
                           ? absl::OkStatus()
                           : absl::InternalError(
                                 "Handler materialization supplied input");
              }))
          .ok());
  ASSERT_TRUE((*action)->Run().ok());
  EXPECT_TRUE((*action)->Wait(absl::Seconds(2)).Await().ok());
}

TEST(ActionInputPresenceTest, RemoteMessagePreservesOmittedAndWaitingBindings) {
  actions::ActionSchema schema;
  schema.name = "presence";
  schema.inputs.emplace(
      "omitted", actions::ActionPortSchema{.name = "omitted", .type = "any"});
  schema.inputs.emplace(
      "waiting", actions::ActionPortSchema{.name = "waiting", .type = "any"});
  auto action = actions::Action::Create(schema);
  ASSERT_TRUE(action.ok());
  data::ActionMessage message{.id = (*action)->GetId(),
                              .name = "presence",
                              .inputs = {{"waiting", "peer-node"}}};
  ASSERT_TRUE((*action)->MapPortsFromMessage(message).ok());
  ASSERT_TRUE((*action)->InputWasSupplied("waiting").ok());
  EXPECT_TRUE(*(*action)->InputWasSupplied("waiting"));
  EXPECT_FALSE(*(*action)->InputWasSupplied("omitted"));
  EXPECT_EQ((*action)->GetActionMessage().inputs.size(), 1);
}
}  // namespace
}  // namespace a11
