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

#include <limits>

#include <gtest/gtest.h>

#include "a11/data/serializable.h"
#include "a11/flow/module_json.h"

namespace a11::flow {
namespace {
TEST(FlowModuleCodec, RoundTripRebuildsCacheAndKeepsLogicalIdentity) {
  ModuleEnvironment modules;
  modules.sources.emplace("host",
                          "declare flow echo exported { out value: string }");
  modules.imports.emplace("api", "host");
  ASSERT_TRUE(modules.Prepare().ok());
  ASSERT_NE(modules.cache, nullptr);
  EXPECT_EQ(A11ApproxBytes(modules), std::numeric_limits<size_t>::max());
  auto encoded = A11ToJson(modules);
  ASSERT_TRUE(encoded.ok()) << encoded.status();
  EXPECT_EQ(encoded->size(), 2);
  auto decoded = A11FromJson(data::TypeTag<ModuleEnvironment>{}, *encoded);
  ASSERT_TRUE(decoded.ok()) << decoded.status();
  EXPECT_EQ(decoded->cache, nullptr);
  EXPECT_FALSE(decoded->resolver);
  EXPECT_GE(A11ApproxBytes(*decoded), decoded->sources.at("host").size());
  EXPECT_LT(A11ApproxBytes(*decoded), std::numeric_limits<size_t>::max());
  ASSERT_TRUE(decoded->Prepare().ok());
  auto linked = decoded->Link("flow main {}", "source");
  const auto catalogue = linked.CatalogueAt(0);
  const auto* action = catalogue.Action("api::echo");
  ASSERT_NE(action, nullptr);
  ASSERT_EQ(action->outputs.size(), 1);
  EXPECT_EQ(action->outputs.front().type, "string");
  EXPECT_EQ(decoded->sources, modules.sources);
  EXPECT_EQ(decoded->imports, modules.imports);
  data::SerializationRegistry codecs;
  ASSERT_TRUE(data::RegisterSerializable<ModuleEnvironment>(codecs).ok());
  for (const auto mimetype : {data::kJsonMimetype, data::kMsgpackMimetype}) {
    auto chunk = codecs.ToChunk(modules, mimetype);
    ASSERT_TRUE(chunk.ok()) << chunk.status();
    auto transported = codecs.FromChunk<ModuleEnvironment>(*chunk);
    ASSERT_TRUE(transported.ok()) << transported.status();
    EXPECT_EQ(transported->sources, modules.sources);
    EXPECT_EQ(transported->imports, modules.imports);
    EXPECT_FALSE(transported->resolver);
    EXPECT_EQ(transported->cache, nullptr);
  }
}

TEST(FlowModuleCodec, ResolverAndUnboundAliasesCannotCrossBoundary) {
  ModuleEnvironment modules;
  modules.resolver = [](std::string_view,
                        std::string_view) -> absl::StatusOr<ModuleSource> {
    return absl::PermissionDeniedError("Must never be invoked");
  };
  EXPECT_EQ(A11ToJson(modules).status().code(),
            absl::StatusCode::kInvalidArgument);
  modules.resolver = {};
  modules.imports.emplace("api", "missing");
  EXPECT_EQ(A11ToJson(modules).status().code(),
            absl::StatusCode::kInvalidArgument);
  const nlohmann::json input{{"sources", nlohmann::json::object()},
                             {"imports", {{"api", "missing"}}}};
  EXPECT_EQ(
      A11FromJson(data::TypeTag<ModuleEnvironment>{}, input).status().code(),
      absl::StatusCode::kInvalidArgument);
}

TEST(FlowModuleCodec, MalformedOversizedAndNonUtf8InputsAreRejected) {
  for (const auto& input :
       {nlohmann::json{{"sources", nlohmann::json::array()},
                       {"imports", nlohmann::json::object()}},
        nlohmann::json{{"sources", {{"id", 7}}},
                       {"imports", nlohmann::json::object()}},
        nlohmann::json{{"sources", {{"/native/path", "flow {}"}}},
                       {"imports", nlohmann::json::object()}},
        nlohmann::json{{"sources", {{"id", std::string("\xff", 1)}}},
                       {"imports", nlohmann::json::object()}}}) {
    EXPECT_EQ(
        A11FromJson(data::TypeTag<ModuleEnvironment>{}, input).status().code(),
        absl::StatusCode::kInvalidArgument);
  }
  ModuleEnvironment oversized;
  oversized.sources.emplace("id", std::string(8 * 1024 * 1024, 'x'));
  EXPECT_EQ(A11ToJson(oversized).status().code(),
            absl::StatusCode::kResourceExhausted);
  nlohmann::json counts{{"sources", nlohmann::json::object()},
                        {"imports", nlohmann::json::object()}};
  for (size_t i = 0; i < 257; ++i) {
    counts["sources"][std::to_string(i)] = "";
  }
  EXPECT_EQ(
      A11FromJson(data::TypeTag<ModuleEnvironment>{}, counts).status().code(),
      absl::StatusCode::kResourceExhausted);
}
}  // namespace
}  // namespace a11::flow
