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

#include "a11/flow/module_json.h"

#include <algorithm>
#include <limits>

#include <absl/status/status_macros.h>
#include <absl/strings/match.h>

#include "a11/data/serializable.h"
#include "a11/json_codec.h"

namespace a11::flow {
namespace {
constexpr size_t kMaximumModules = 256;
constexpr size_t kMaximumBytes = 8 * 1024 * 1024;

bool LogicalIdentity(std::string_view value) {
  return !value.empty() && value.size() <= 1024 && value.front() != '/' &&
         !absl::StrContains(value, '\0') && !absl::StrContains(value, "://") &&
         IsValidUtf8(value) && std::ranges::none_of(value, [](char character) {
           const auto byte = static_cast<unsigned char>(character);
           return byte < 32 || byte == 127;
         });
}

absl::Status Validate(const ModuleEnvironment& value) {
  if (value.resolver) {
    return absl::InvalidArgumentError(
        "Module resolvers are not serializable authority");
  }
  if (value.sources.size() > kMaximumModules ||
      value.imports.size() > kMaximumModules) {
    return absl::ResourceExhaustedError(
        "Module environment count exceeds limit");
  }
  size_t bytes = 0;
  for (const auto& [identity, source] : value.sources) {
    if (!LogicalIdentity(identity) || !IsValidUtf8(source)) {
      return absl::InvalidArgumentError(
          "Invalid logical module identity or UTF-8 source");
    }
    if (identity.size() > kMaximumBytes - bytes ||
        source.size() > kMaximumBytes - bytes - identity.size()) {
      return absl::ResourceExhaustedError(
          "Module environment source bytes exceed limit");
    }
    bytes += identity.size() + source.size();
  }
  for (const auto& [alias, identity] : value.imports) {
    if (!LogicalIdentity(alias) || !LogicalIdentity(identity) ||
        !value.sources.contains(identity)) {
      return absl::InvalidArgumentError(
          "Module alias has no supplied logical source");
    }
    if (alias.size() > kMaximumBytes - bytes ||
        identity.size() > kMaximumBytes - bytes - alias.size()) {
      return absl::ResourceExhaustedError(
          "Module environment import bytes exceed limit");
    }
    bytes += alias.size() + identity.size();
  }
  return absl::OkStatus();
}
}  // namespace

std::string_view A11SerialTag(a11::data::TypeTag<ModuleEnvironment>) {
  return "a11.flow.module-environment.v1";
}

size_t A11ApproxBytes(const ModuleEnvironment& value) {
  constexpr auto maximum = std::numeric_limits<size_t>::max();
  if (value.resolver || value.cache) {
    return maximum;
  }
  size_t result = sizeof(value) + 64;
  const auto add = [&](size_t count) {
    result = count > maximum - result ? maximum : result + count;
  };
  for (const auto* entries : {&value.sources, &value.imports}) {
    constexpr size_t width = sizeof(ModuleSources::value_type) + 16;
    add(entries->capacity() > maximum / width ? maximum
                                              : entries->capacity() * width);
    for (const auto& [key, text] : *entries) {
      add(key.capacity());
      add(text.capacity());
      add(66);
    }
  }
  return result;
}

absl::StatusOr<nlohmann::json> A11ToJson(const ModuleEnvironment& value) {
  ABSL_RETURN_IF_ERROR(Validate(value));
  nlohmann::json sources = nlohmann::json::object();
  nlohmann::json imports = nlohmann::json::object();
  for (const auto& [identity, source] : value.sources) {
    sources[identity] = source;
  }
  for (const auto& [alias, identity] : value.imports) {
    imports[alias] = identity;
  }
  return nlohmann::json{{"sources", std::move(sources)},
                        {"imports", std::move(imports)}};
}

absl::StatusOr<ModuleEnvironment> A11FromJson(
    a11::data::TypeTag<ModuleEnvironment>, const nlohmann::json& value) {
  if (!value.is_object() || value.size() != 2 || !value.contains("sources") ||
      !value["sources"].is_object() || !value.contains("imports") ||
      !value["imports"].is_object()) {
    return absl::InvalidArgumentError(
        "Module environment requires sources and imports objects");
  }
  if (value["sources"].size() > kMaximumModules ||
      value["imports"].size() > kMaximumModules) {
    return absl::ResourceExhaustedError(
        "Module environment count exceeds limit");
  }
  ModuleEnvironment result;
  size_t bytes = 0;
  for (const auto& [field, destination] :
       {std::pair<std::string_view, ModuleSources*>("sources", &result.sources),
        {"imports", &result.imports}}) {
    for (const auto& [key, item] : value[field].items()) {
      if (!item.is_string()) {
        return absl::InvalidArgumentError(
            "Module environment values must be strings");
      }
      const auto& text = item.get_ref<const std::string&>();
      if (key.size() > kMaximumBytes - bytes ||
          text.size() > kMaximumBytes - bytes - key.size()) {
        return absl::ResourceExhaustedError(
            "Module environment bytes exceed limit");
      }
      bytes += key.size() + text.size();
      destination->emplace(key, text);
    }
  }
  ABSL_RETURN_IF_ERROR(Validate(result));
  return result;
}
}  // namespace a11::flow
