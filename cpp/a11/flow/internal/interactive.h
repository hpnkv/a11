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

#ifndef A11_FLOW_INTERNAL_INTERACTIVE_H_
#define A11_FLOW_INTERNAL_INTERACTIVE_H_

#include <functional>
#include <memory>
#include <string>

#include <absl/container/flat_hash_map.h>

#include "a11/flow/internal/runtime_transport.h"

namespace a11::flow::internal {

struct ExternalBinding {
  std::function<absl::StatusOr<Value>()> value;
  std::function<absl::StatusOr<ReaderPtr>()> source;
  std::function<absl::StatusOr<NodePtr>()> node;
  std::function<absl::StatusOr<std::shared_ptr<actions::Action>>()> action;
  std::function<absl::StatusOr<NodePtr>(std::string_view,
                                        syntax::PortDirection)>
      port;
  std::function<absl::Status()> outcome;
  std::function<absl::StatusOr<std::shared_ptr<nodes::NodeMap>>()> node_map;
};

struct PersistentEnvironment {
  std::string identity;
  absl::flat_hash_map<std::string, std::shared_ptr<const ExternalBinding>>
      names;
  absl::flat_hash_map<std::string, std::shared_ptr<const ExternalBinding>> maps;
};

}  // namespace a11::flow::internal
#endif  // A11_FLOW_INTERNAL_INTERACTIVE_H_
