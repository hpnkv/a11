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

#include <cstdint>
#include <string>

#include <absl/time/time.h>
#include <gtest/gtest.h>

#include "a11/data/json.h"
#include "a11/data/types.h"
#include "a11/json_codec.h"

namespace a11::data {
namespace {

TEST(DataJsonTest, StrictConfigurationRejectsDecodedDuplicateKeys) {
  for (const std::string_view source :
       {R"({"key":1,"key":2})", R"({"key":1,"\u006bey":2})",
        R"({"nested":[{"key":1,"key":2}]})"}) {
    EXPECT_TRUE(ParseJson(source, "permissive").ok());
    EXPECT_TRUE(
        absl::IsInvalidArgument(ParseJsonStrict(source, "strict").status()));
  }
  EXPECT_TRUE(ParseJsonStrict(R"({"one":{"key":1},"two":{"key":2}})",
                              "separate objects")
                  .ok());
}

TEST(DataJsonTest, StrictConfigurationBoundsNestingWithoutRestrictingScalars) {
  EXPECT_TRUE(ParseJsonStrict("1", "scalar", 1).ok());
  EXPECT_TRUE(ParseJsonStrict("[1]", "one container", 1).ok());
  EXPECT_TRUE(absl::IsInvalidArgument(
      ParseJsonStrict("[[1]]", "two containers", 1).status()));
  EXPECT_TRUE(ParseJsonStrict("[[1]]", "two containers", 2).ok());
  EXPECT_TRUE(
      absl::IsInvalidArgument(ParseJsonStrict("[]", "bad limit", 0).status()));
  EXPECT_TRUE(absl::IsInvalidArgument(
      ParseJsonStrict("[]", "bad limit", 257).status()));
}

TEST(DataJsonTest, RoundTripsPythonSseRepresentation) {
  WireMessage message;
  message.headers.emplace("wire", std::string("\0\xff", 2));
  message.node_fragments.push_back(NodeFragment{
      .id = "node",
      .data =
          Chunk{.metadata =
                    ChunkMetadata{
                        .mimetype = "application/octet-stream",
                        .timestamp = absl::FromUnixMicros(1234567),
                        .attributes = {{"attribute", std::string("\1\2", 2)}}},
                .ref = "",
                .data = std::string("payload\0", 8)},
      .seq = 4,
      .continued = true});
  message.node_fragments.push_back(
      NodeFragment{.id = "reference",
                   .data = NodeRef{.id = "node", .offset = 2, .length = 3},
                   .seq = 0,
                   .continued = false});
  message.actions.push_back(
      ActionMessage{.id = "action",
                    .name = "echo",
                    .inputs = {Port{.name = "input", .id = "node"}},
                    .outputs = {Port{.name = "output", .id = "result"}},
                    .headers = {{"binary", std::string("\0", 1)}}});

  auto encoded = WireMessageToJson(message);
  ASSERT_TRUE(encoded.ok()) << encoded.status();
  EXPECT_NE(encoded->find("cGF5bG9hZAA="), std::string::npos);
  EXPECT_NE(encoded->find("1970-01-01T00:00:01.234567+00:00"),
            std::string::npos);

  auto decoded = WireMessageFromJson(*encoded);
  ASSERT_TRUE(decoded.ok()) << decoded.status();
  EXPECT_EQ(*decoded, message);
}

TEST(DataJsonTest, AcceptsPythonOmittedDefaults) {
  auto decoded = WireMessageFromJson(
      R"({"node_fragments":[{"data":{}},{"data":{"id":"target"}}]})");
  ASSERT_TRUE(decoded.ok()) << decoded.status();
  ASSERT_EQ(decoded->node_fragments.size(), 2);
  EXPECT_TRUE(std::holds_alternative<Chunk>(decoded->node_fragments[0].data));
  EXPECT_TRUE(std::holds_alternative<NodeRef>(decoded->node_fragments[1].data));
}

}  // namespace
}  // namespace a11::data
