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

#ifndef A11_FLOW_MODULE_JSON_H_
#define A11_FLOW_MODULE_JSON_H_

#include <cstddef>
#include <string_view>

#include <nlohmann/json_fwd.hpp>

#include "a11/flow/module.h"

namespace a11::data {
template <typename T>
struct TypeTag;
}

namespace a11::flow {
// Descriptive inputs only. Runtime resolvers cannot cross this boundary and
// derived prepared caches are rebuilt by the receiving owner. Logical source
// identities are bounded UTF-8 names, never native filenames or access grants.
std::string_view A11SerialTag(a11::data::TypeTag<ModuleEnvironment>);
// Opaque runtime cache/resolver ownership has no bounded description weight;
// transport a detached sources/imports value through bounded ChunkObjects.
[[nodiscard]] size_t A11ApproxBytes(const ModuleEnvironment& value);
absl::StatusOr<nlohmann::json> A11ToJson(const ModuleEnvironment& value);
absl::StatusOr<ModuleEnvironment> A11FromJson(
    a11::data::TypeTag<ModuleEnvironment>, const nlohmann::json& value);
}  // namespace a11::flow
#endif  // A11_FLOW_MODULE_JSON_H_
