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
#include <utility>

#include <absl/container/flat_hash_map.h>
#include <absl/container/inlined_vector.h>
#include <absl/status/status_macros.h>
#include <absl/status/statusor.h>
#include <absl/strings/match.h>
#include <absl/strings/str_cat.h>
#include <nlohmann/json.hpp>

#include "a11/actions/schema.h"
#include "a11/flow/contract.h"
#include "a11/flow/schema.h"
#include "a11/flow/vocabulary.h"
#include "a11/utf8.h"

namespace a11::flow {
ActionDeclaration DeclareAction(const actions::ActionSchema& schema) {
  ActionDeclaration result;
  result.interface.name = schema.name;
  result.interface.description = schema.description;
  result.interface.interface_only = true;
  const auto reject = [&](std::string message) {
    Diagnostic diagnostic;
    diagnostic.code = "flow.schema.unsupported-keyword";
    diagnostic.family = Family::kForm;
    diagnostic.severity = Severity::kError;
    diagnostic.message = std::move(message);
    result.diagnostics.push_back(std::move(diagnostic));
  };
  if (const auto status = schema.Validate(); !status.ok()) {
    reject(std::string(status.message()));
    return result;
  }
  if (!utf8::IsValid(schema.name) || !utf8::IsValid(schema.description)) {
    reject(
        "An action declaration requires valid UTF-8 names and descriptions.");
    return result;
  }
  for (const auto* ports : {&schema.inputs, &schema.outputs}) {
    for (const auto& [name, port] : *ports) {
      if (!utf8::IsValid(name) || !utf8::IsValid(port.type) ||
          !utf8::IsValid(port.description)) {
        reject("Action port metadata requires valid UTF-8 text.");
        return result;
      }
    }
  }
  for (const auto& [name, header] : schema.headers) {
    if (!utf8::IsValid(name) || !utf8::IsValid(header.description) ||
        (header.default_value.has_value() &&
         !utf8::IsValid(*header.default_value))) {
      reject("A header has no lossless UTF-8 Flow spelling.");
      return result;
    }
  }
  const auto encode = [](std::string_view value) {
    constexpr char hex[] = "0123456789abcdef";
    std::string name;
    for (const char character : value) {
      const auto byte = static_cast<unsigned char>(character);
      name += hex[byte >> 4];
      name += hex[byte & 15];
    }
    return name;
  };

  for (const auto direction :
       {syntax::PortDirection::kInput, syntax::PortDirection::kOutput}) {
    const auto& ports = direction == syntax::PortDirection::kInput
                            ? schema.inputs
                            : schema.outputs;
    std::vector<std::string> names;
    for (const auto& [name, port] : ports) {
      names.push_back(name);
    }
    std::sort(names.begin(), names.end());
    for (const auto& name : names) {
      const auto& port = ports.at(name);
      PortPlan entry;
      entry.name = name;
      entry.direction = direction;
      entry.unary = port.unary;
      entry.required = port.required;
      entry.description = port.description;
      entry.type = port.type;
      entry.declared = port.type;
      if (port.type == "str") {
        entry.declared = "string";
      } else if (port.type == "dict") {
        entry.declared = "object";
      } else if (port.type == "float") {
        entry.declared = "number";
      } else if (port.type == "a11.Time") {
        entry.declared = "time";
      } else if (port.type == "a11.Duration") {
        entry.declared = "duration";
      } else if (absl::StrContains(port.type, '/')) {
        entry.declared = nlohmann::json(port.type).dump();
      }
      if (!port.json_schema.empty()) {
        const auto metadata =
            nlohmann::json::parse(port.json_schema, nullptr, false);
        if (metadata.is_object() && metadata.contains("type") &&
            metadata["type"].is_string() && metadata["type"] == "object" &&
            metadata.contains("properties")) {
          const auto representable = [](const nlohmann::json& root) -> bool {
            struct Frame {
              const nlohmann::json* absl_nonnull value;
              bool record;
              int depth;
            };
            absl::InlinedVector<Frame, 8> pending{{&root, true, 0}};
            while (!pending.empty()) {
              const auto current = pending.back();
              pending.pop_back();
              const auto& value = *current.value;
              const bool record = current.record;
              const int depth = current.depth;
              if (depth > 128 || !value.is_object()) {
                return false;
              }
              for (const auto& item : value.items()) {
                const auto& key = item.key();
                if (key == "title" || key == "description" ||
                    key == "$schema" || key == "x-a11-type" ||
                    key == "x-a11-order") {
                  continue;
                }
                if (key == "type") {
                  if (!item.value().is_string()) {
                    return false;
                  }
                } else if (record && key == "properties") {
                  if (!item.value().is_object()) {
                    return false;
                  }
                  for (const auto& field : item.value()) {
                    pending.push_back({&field, false, depth + 1});
                  }
                } else if (record && key == "$defs") {
                  if (!item.value().is_object()) {
                    return false;
                  }
                  for (const auto& definition : item.value()) {
                    pending.push_back({&definition, true, depth + 1});
                  }
                } else if (record && key == "required") {
                  if (!item.value().is_array()) {
                    return false;
                  }
                  for (const auto& name : item.value()) {
                    if (!name.is_string() || !value.contains("properties") ||
                        !value["properties"].contains(
                            name.get<std::string>())) {
                      return false;
                    }
                  }
                } else if (key == "additionalProperties") {
                  if (!item.value().is_boolean()) {
                    return false;
                  }
                } else if (!record && key == "items") {
                  if (!item.value().is_object()) {
                    return false;
                  }
                  for (const auto& item_key : item.value().items()) {
                    if (item_key.key() != "type" && item_key.key() != "$ref" &&
                        item_key.key() != "description" &&
                        item_key.key() != "title") {
                      return false;
                    }
                  }
                  const auto type = item.value().find("type");
                  if (type != item.value().end() &&
                      (!type->is_string() || *type == "array")) {
                    return false;
                  }
                } else if (!record && (key == "enum" || key == "const")) {
                  if (item.value().is_null()) {
                    return false;
                  }
                  if (key == "enum") {
                    if (!item.value().is_array() || item.value().empty()) {
                      return false;
                    }
                    for (const auto& choice : item.value()) {
                      if (choice.is_null()) {
                        return false;
                      }
                    }
                  }
                } else if (!record &&
                           (key == "$ref" || key == "default" ||
                            key == "minimum" || key == "maximum" ||
                            key == "minLength" || key == "maxLength" ||
                            key == "minItems" || key == "maxItems" ||
                            key == "uniqueItems" || key == "pattern")) {
                  continue;
                } else if (!record && key == "format") {
                  if (item.value() != "date-time" &&
                      item.value() != "duration") {
                    return false;
                  }
                } else if (!record && key == "contentEncoding") {
                  if (item.value() != "base64") {
                    return false;
                  }
                } else {
                  return false;
                }
              }
            }
            return true;
          };
          if (!representable(metadata)) {
            reject(
                "Object metadata contains a constraint without a lossless "
                "Flow declaration.");
            continue;
          }
          const auto prefix = absl::StrCat(
              "Action_", encode(schema.name), "_",
              direction == syntax::PortDirection::kInput ? "in_" : "out_",
              encode(name), "_");
          auto imported = JsonSchemaToDtos(metadata, "Payload");
          absl::flat_hash_map<std::string, std::string> renamed;
          for (const auto& dto : imported.dtos) {
            renamed.emplace(dto.name, prefix + encode(dto.name));
          }
          const auto rename_type = [&](std::string value) {
            const size_t bracket = value.find('[');
            if (bracket != std::string::npos && value.back() == ']') {
              const auto element =
                  value.substr(bracket + 1, value.size() - bracket - 2);
              if (const auto found = renamed.find(element);
                  found != renamed.end()) {
                value.replace(bracket + 1, element.size(), found->second);
              }
            } else if (const auto found = renamed.find(value);
                       found != renamed.end()) {
              value = found->second;
            }
            return value;
          };
          for (auto& dto : imported.dtos) {
            dto.name = renamed.at(dto.name);
            for (auto& field : dto.fields) {
              field.declared = rename_type(field.declared);
              field.type = rename_type(field.type);
              field.dto_name = rename_type(field.dto_name);
              field.element = rename_type(field.element);
              field.element_dto_name = rename_type(field.element_dto_name);
              field.syntax_type.reset();
            }
          }
          for (auto& diagnostic : imported.diagnostics) {
            diagnostic.severity = Severity::kError;
            result.diagnostics.push_back(std::move(diagnostic));
          }
          if (imported.diagnostics.empty() && !imported.dtos.empty()) {
            entry.declared = imported.dtos.front().name;
            for (auto& dto : imported.dtos) {
              result.types.push_back(std::move(dto));
            }
          }
        } else if (metadata.is_object() && metadata.contains("type") &&
                   metadata["type"] == "array") {
          const auto array_type =
              [](const nlohmann::json& root) -> absl::StatusOr<std::string> {
            const nlohmann::json* current = &root;
            size_t depth = 0;
            std::string spelling;
            while (true) {
              const auto& value = *current;
              if (depth > 128 || !value.is_object() ||
                  !value.contains("type") || !value["type"].is_string()) {
                return absl::InvalidArgumentError(
                    "An array item has no representable Flow type.");
              }
              for (const auto& item : value.items()) {
                if (item.key() != "type" && item.key() != "items" &&
                    item.key() != "description" && item.key() != "title" &&
                    item.key() != "$schema") {
                  return absl::InvalidArgumentError(
                      "Array metadata contains a constraint without a Flow "
                      "port "
                      "spelling.");
                }
              }
              const auto& type = value["type"].get_ref<const std::string&>();
              if (type == "array" && value.contains("items")) {
                spelling += "list[";
                ++depth;
                current = &value["items"];
                continue;
              }
              if (type == "array") {
                spelling += "list";
              } else if (vocabulary::TypeNames().contains(type)) {
                spelling += type;
              } else {
                return absl::InvalidArgumentError(
                    "An array item type has no Flow spelling.");
              }
              spelling.append(depth, ']');
              return spelling;
            }
          };
          const auto type = array_type(metadata);
          if (type.ok()) {
            entry.declared = *type;
          } else {
            reject(std::string(type.status().message()));
          }
        } else {
          bool representable = metadata.is_object();
          if (representable) {
            for (const auto& item : metadata.items()) {
              if (item.key() != "$schema" && item.key() != "title" &&
                  item.key() != "description" && item.key() != "type") {
                representable = false;
              }
            }
            const auto declared_type = metadata.find("type");
            if (declared_type != metadata.end()) {
              Program evidence;
              if (!declared_type->is_string() ||
                  RefinesType(port.type, declared_type->get<std::string>(),
                              evidence) != Refinement::kYes ||
                  RefinesType(declared_type->get<std::string>(), port.type,
                              evidence) != Refinement::kYes) {
                representable = false;
              }
            }
          }
          if (!representable) {
            Diagnostic diagnostic;
            diagnostic.code = "flow.schema.unsupported-keyword";
            diagnostic.message =
                "This action port's metadata has no lossless Flow declaration.";
            result.diagnostics.push_back(std::move(diagnostic));
          }
        }
      }
      result.interface.ports.push_back(std::move(entry));
    }
  }
  std::vector<std::string> names;
  for (const auto& [name, header] : schema.headers) {
    names.push_back(name);
  }
  std::sort(names.begin(), names.end());
  for (const auto& name : names) {
    const auto& header = schema.headers.at(name);
    HeaderPlan entry;
    entry.name = name;
    entry.alias = absl::StrCat("header", result.interface.headers.size());
    entry.description = header.description;
    entry.has_default = header.default_value.has_value();
    if (entry.has_default) {
      entry.default_value = syntax::Constant::String(*header.default_value);
    }
    result.interface.headers.push_back(std::move(entry));
  }
  return result;
}

}  // namespace a11::flow
