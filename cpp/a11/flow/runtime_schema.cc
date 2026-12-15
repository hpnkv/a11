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

#include <nlohmann/json.hpp>

#include "a11/flow/internal/runtime_common.h"

namespace a11::flow {

namespace {

/// What a port's declared type is called in an [actions::ActionSchema].
///
/// A schema's `type` is the host-visible payload name. Built-in types use their
/// Python names so generated Flow schemas match hand-written action schemas.
/// Tags and mimetypes are preserved as written.
std::string SchemaType(std::string_view declared) {
  if (declared == "f32" || declared == "f64") {
    return "float";
  }
  if (declared.size() > 1 &&
      (declared.front() == 'i' || declared.front() == 'u') &&
      (declared.substr(1) == "8" || declared.substr(1) == "16" ||
       declared.substr(1) == "32" || declared.substr(1) == "64" ||
       declared.substr(1) == "128")) {
    return "int";
  }
  static const auto* const kNames =
      new absl::flat_hash_map<std::string_view, std::string_view>{
          {"string", "str"},
          {"text", "str"},
          {"number", "float"},
          {"integer", "int"},
          {"int", "int"},
          {"bool", "bool"},
          {"boolean", "bool"},
          {"object", "dict"},
          {"json", "dict"},
          {"list", "list"},
          {"array", "list"},
          {"bytes", "bytes"},
          {"duration", "a11.Duration"},
          {"time", "a11.Time"},
          {"status", "a11.Status"},
          {"any", "application/json"},
      };
  const auto found = kNames->find(declared);
  return std::string(found == kNames->end() ? declared : found->second);
}

}  // namespace

absl::StatusOr<actions::ActionSchema> FlowSchema(const FlowPlan& plan,
                                                 const Program* shapes) {
  actions::ActionSchema schema;
  schema.name = plan.binding_name.empty() ? plan.name : plan.binding_name;
  schema.name = syntax::RuntimeActionName(schema.name);
  schema.description = plan.description;
  for (const PortPlan& port : plan.ports) {
    actions::ActionPortSchema entry;
    entry.name = port.name;
    entry.type = SchemaType(port.type);
    entry.description = port.description;
    entry.required = port.required;
    entry.unary = port.unary;
    if (port.type != "int" && port.type != "integer" && port.type != "number" &&
        (entry.type == "int" || entry.type == "float")) {
      entry.json_schema = nlohmann::json{
          {"type", entry.type == "int" ? "integer" : "number"},
          {"x-a11-type",
           port.type}}.dump();
    }
    if (shapes != nullptr) {
      if (const auto* shape = shapes->Dto(port.type); shape != nullptr) {
        entry.json_schema = DtoToJsonSchema(*shape, *shapes).dump();
      }
    }
    if (port.direction == syntax::PortDirection::kInput) {
      schema.inputs.emplace(port.name, std::move(entry));
    } else {
      schema.outputs.emplace(port.name, std::move(entry));
    }
  }
  for (const HeaderPlan& header : plan.headers) {
    actions::ActionHeaderSchema entry;
    entry.name = header.name;
    entry.description = header.description;
    if (header.has_default) {
      entry.default_value = HeaderBytes(header.default_value);
    }
    schema.headers.emplace(header.name, std::move(entry));
  }
  ABSL_RETURN_IF_ERROR(schema.Validate());
  return schema;
}

}  // namespace a11::flow
