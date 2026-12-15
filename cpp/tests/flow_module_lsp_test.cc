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

#include <algorithm>
#include <map>
#include <sstream>
#include <string>

#include <absl/strings/numbers.h>
#include <gtest/gtest.h>

#include "a11/flow/tool/lsp.h"
#include "a11/json_codec.h"

namespace a11::flow::tool {
namespace {
using Json = nlohmann::json;

void Frame(const Json& value, std::string* absl_nonnull messages) {
  const auto encoded = a11::DumpJson(value, "LSP test frame");
  ASSERT_TRUE(encoded.ok());
  messages->append("Content-Length: " + std::to_string(encoded->size()) +
                   "\r\n\r\n" + *encoded);
}

TEST(FlowModuleLsp, RejectedUpdateKeepsAdmittedInputsAndOmissionClearsModules) {
  std::string messages;
  const std::string source = "flow main { value = api::f";
  Json context{{"modules",
                {{"sources", {{"logical", "declare flow first exported {}"}}},
                 {"imports", {{"api", "logical"}}}}},
               {"context",
                {{"owner_incarnation", "owner"},
                 {"scope", "view"},
                 {"generation", std::uint64_t{1}}}}};
  const auto request = [&](int id, std::string method, Json params) {
    Frame({{"jsonrpc", "2.0"},
           {"id", id},
           {"method", std::move(method)},
           {"params", std::move(params)}},
          &messages);
  };
  request(1, "initialize", Json::object());
  request(2, "a11flow/setContext", context);
  Frame({{"jsonrpc", "2.0"},
         {"method", "textDocument/didOpen"},
         {"params",
          {{"textDocument",
            {{"uri", "file:///granted/main.flow"},
             {"languageId", "flow"},
             {"version", 1},
             {"text", source}}}}}},
        &messages);
  const Json completion{
      {"textDocument", {{"uri", "file:///granted/main.flow"}}},
      {"position", {{"line", 0}, {"character", source.size()}}}};
  request(3, "textDocument/completion", completion);
  context["modules"]["imports"]["api"] = "missing";
  request(4, "a11flow/setContext", context);
  request(5, "textDocument/completion", completion);
  request(6, "a11flow/setContext", Json::object());
  request(7, "textDocument/completion", completion);
  request(8, "shutdown", nullptr);
  Frame({{"jsonrpc", "2.0"}, {"method", "exit"}, {"params", nullptr}},
        &messages);
  std::istringstream input(messages);
  std::ostringstream output;
  ASSERT_EQ(RunLsp(input, output, {}, {}), 0);
  std::istringstream received(output.str());
  std::map<int, Json> responses;
  std::string line;
  while (std::getline(received, line)) {
    ASSERT_TRUE(line.starts_with("Content-Length: "));
    size_t length = 0;
    ASSERT_TRUE(absl::SimpleAtoi(
        std::string_view(line).substr(16, line.size() - 17), &length));
    ASSERT_TRUE(static_cast<bool>(std::getline(received, line)));
    ASSERT_EQ(line, "\r");
    std::string body(length, '\0');
    received.read(body.data(), static_cast<std::streamsize>(body.size()));
    ASSERT_EQ(received.gcount(), static_cast<std::streamsize>(body.size()));
    auto decoded = a11::ParseJson(body, "LSP test response");
    ASSERT_TRUE(decoded.ok());
    if (decoded->contains("id") && (*decoded)["id"].is_number_integer()) {
      const auto id = (*decoded)["id"].get<int>();
      responses.emplace(id, *std::move(decoded));
    }
  }
  ASSERT_EQ(responses.size(), 8);
  EXPECT_EQ(responses.at(4)["error"]["code"], -32602);
  EXPECT_EQ(responses.at(2)["result"]["applied"], true);
  EXPECT_EQ(responses.at(6)["result"]["applied"], true);
  const auto has_first = [&](int id) {
    const auto& result = responses.at(id)["result"];
    const auto& items = result.is_object() && result.contains("items")
                            ? result["items"]
                            : result;
    if (!items.is_array()) {
      return false;
    }
    return std::ranges::any_of(items, [](const auto& item) {
      return item.is_object() && item.contains("filterText") &&
             item["filterText"] == "first";
    });
  };
  EXPECT_TRUE(has_first(3))
      << a11::DumpJson(responses.at(3), "LSP response").value();
  EXPECT_TRUE(has_first(5))
      << a11::DumpJson(responses.at(5), "LSP response").value();
  EXPECT_FALSE(has_first(7));
}
}  // namespace
}  // namespace a11::flow::tool
