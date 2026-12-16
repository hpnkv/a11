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

#include "a11/flow/catalogue.h"

#include <algorithm>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <absl/strings/escaping.h>
#include <absl/strings/str_cat.h>
#include <nlohmann/json.hpp>

#include "a11/flow/catalogue_data.h"
#include "a11/flow/syntax.h"
#include "a11/search/sorted_table.h"

namespace a11::flow::catalogue {
struct Catalogue::Lookups {
  using Table = search::SortedTable<std::string, size_t, std::less<>>;
  Table actions;
  Table types;
  Table aliases;
};

namespace {
// Preparation amortizes over repeated queries in larger catalogues.
constexpr size_t kIndexedEntries = 128;

using syntax::Constant;

std::string Text(const nlohmann::json& value, std::string_view key) {
  const auto found = value.find(key);
  if (found == value.end() || !found->is_string()) {
    return "";
  }
  return found->get<std::string>();
}

bool Flag(const nlohmann::json& value, std::string_view key, bool fallback) {
  const auto found = value.find(key);
  if (found == value.end() || !found->is_boolean()) {
    return fallback;
  }
  return found->get<bool>();
}

PortInfo PortFromJson(const nlohmann::json& value) {
  PortInfo port;
  port.name = Text(value, "name");
  port.type = Text(value, "type");
  port.description = Text(value, "description");
  port.required = Flag(value, "required", false);
  port.unary = Flag(value, "unary", true);
  return port;
}

std::vector<PortInfo> PortsFromJson(const nlohmann::json& value,
                                    std::string_view key) {
  std::vector<PortInfo> ports;
  const auto found = value.find(key);
  if (found == value.end() || !found->is_array()) {
    return ports;
  }
  for (const nlohmann::json& one : *found) {
    if (!one.is_object()) {
      continue;
    }
    PortInfo port = PortFromJson(one);
    if (port.name.empty()) {
      continue;
    }
    ports.push_back(std::move(port));
  }
  return ports;
}

nlohmann::json PortToJson(const PortInfo& port) {
  nlohmann::json value{{"name", port.name}, {"type", port.type}};
  if (!port.description.empty()) {
    value["description"] = port.description;
  }
  if (port.required) {
    value["required"] = true;
  }
  if (!port.unary) {
    value["unary"] = false;
  }
  return value;
}

/// Reads an entry origin, or `nullopt` when its file is absent.
std::optional<Origin> OriginFromJson(const nlohmann::json& value) {
  const auto found = value.find("origin");
  if (found == value.end() || !found->is_object()) {
    return std::nullopt;
  }
  Origin origin;
  origin.file = Text(*found, "file");
  if (origin.file.empty()) {
    return std::nullopt;
  }
  if (const auto line = found->find("line");
      line != found->end() && line->is_number_integer()) {
    origin.line = line->get<int>();
  }
  if (const auto column = found->find("column");
      column != found->end() && column->is_number_integer()) {
    origin.column = column->get<int>();
  }
  return origin;
}

nlohmann::json OriginToJson(const Origin& origin) {
  return nlohmann::json{
      {"file", origin.file}, {"line", origin.line}, {"column", origin.column}};
}

nlohmann::json PortsToJson(const std::vector<PortInfo>& ports) {
  nlohmann::json list = nlohmann::json::array();
  for (const PortInfo& port : ports) {
    list.push_back(PortToJson(port));
  }
  return list;
}

/// A constant from JSON, for a field's default and its allowed values.
Constant ConstantFromJson(const nlohmann::json& value) {
  if (value.is_boolean()) {
    return Constant::Bool(value.get<bool>());
  }
  if (value.is_number_integer()) {
    return Constant::Integer(value.get<long long>());
  }
  if (value.is_number()) {
    return Constant::Double(value.get<double>());
  }
  if (value.is_string()) {
    return Constant::String(value.get<std::string>());
  }
  if (value.is_array()) {
    Constant list;
    list.kind = Constant::Kind::kList;
    for (const nlohmann::json& item : value) {
      list.items.push_back(ConstantFromJson(item));
    }
    return list;
  }
  if (value.is_object()) {
    Constant object;
    object.kind = Constant::Kind::kObject;
    for (const auto& [key, held] : value.items()) {
      object.pairs.emplace_back(key, ConstantFromJson(held));
    }
    return object;
  }
  return Constant::Null();
}

nlohmann::json ConstantToJson(const Constant& value) {
  switch (value.kind) {
    case Constant::Kind::kNull:
      return nullptr;
    case Constant::Kind::kBool:
      return value.boolean;
    case Constant::Kind::kInteger:
      return value.integer;
    case Constant::Kind::kDouble:
      return value.number;
    case Constant::Kind::kString:
      return value.text;
    case Constant::Kind::kBytes:
      return nlohmann::json{{"$bytes", absl::Base64Escape(value.text)}};
    case Constant::Kind::kRegex:
      return nlohmann::json{{"$regex", value.text}};
    case Constant::Kind::kDuration:
      return absl::FormatDuration(value.duration);
    case Constant::Kind::kList: {
      nlohmann::json items = nlohmann::json::array();
      for (const Constant& item : value.items) {
        items.push_back(ConstantToJson(item));
      }
      return items;
    }
    case Constant::Kind::kObject: {
      nlohmann::json pairs = nlohmann::json::object();
      for (const auto& [key, held] : value.pairs) {
        pairs[key] = ConstantToJson(held);
      }
      return pairs;
    }
  }
  return nullptr;
}

/// A type's fields, in the shape a `struct` records them.
///
/// The same [DtoPlan] a declared shape produces, so completion of a registered
/// type's fields and completion of a `struct`'s are one code path.
DtoPlan ShapeFromJson(std::string_view tag, const nlohmann::json& value) {
  DtoPlan shape;
  shape.name = std::string(tag);
  shape.description = Text(value, "description");
  const auto fields = value.find("fields");
  if (fields == value.end() || !fields->is_array()) {
    return shape;
  }
  for (const nlohmann::json& one : *fields) {
    if (!one.is_object()) {
      continue;
    }
    FieldPlan field;
    field.name = Text(one, "name");
    if (field.name.empty()) {
      continue;
    }
    field.type = Text(one, "type");
    field.declared = field.type;
    field.element = Text(one, "element");
    field.description = Text(one, "description");
    field.required = Flag(one, "required", false);
    if (const auto given = one.find("default"); given != one.end()) {
      field.default_value = ConstantFromJson(*given);
      field.has_default = true;
    }
    if (field.type == "bytes" || field.element == "bytes") {
      shape.binary = true;
    }
    shape.fields.push_back(std::move(field));
  }
  return shape;
}

nlohmann::json ShapeToJson(const DtoPlan& shape) {
  nlohmann::json fields = nlohmann::json::array();
  for (const FieldPlan& field : shape.fields) {
    nlohmann::json one{{"name", field.name}, {"type", field.type}};
    if (!field.element.empty()) {
      one["element"] = field.element;
    }
    if (!field.description.empty()) {
      one["description"] = field.description;
    }
    if (field.required) {
      one["required"] = true;
    }
    if (field.has_default) {
      one["default"] = ConstantToJson(field.default_value);
    }
    fields.push_back(std::move(one));
  }
  nlohmann::json value{{"fields", std::move(fields)}};
  if (!shape.description.empty()) {
    value["description"] = shape.description;
  }
  return value;
}

}  // namespace

const PortInfo* absl_nullable ActionInfo::Port(
    std::string_view port_name, syntax::PortDirection direction) const {
  const std::vector<PortInfo>& side =
      direction == syntax::PortDirection::kInput ? inputs : outputs;
  for (const PortInfo& port : side) {
    if (port.name == port_name) {
      return &port;
    }
  }
  return nullptr;
}

std::vector<std::string> ActionInfo::PortNames(
    syntax::PortDirection direction) const {
  const std::vector<PortInfo>& side =
      direction == syntax::PortDirection::kInput ? inputs : outputs;
  std::vector<std::string> names;
  names.reserve(side.size());
  for (const PortInfo& port : side) {
    names.push_back(port.name);
  }
  return names;
}

Catalogue Catalogue::Of(
    std::vector<ActionInfo> actions, std::vector<TypeInfo> types,
    absl::flat_hash_map<std::string, std::string> intrinsics) {
  Catalogue built;
  built.actions_ = std::move(actions);
  built.types_ = std::move(types);
  built.intrinsics_ = std::move(intrinsics);
  built.PrepareLookups();
  return built;
}

Catalogue Catalogue::FromJson(const nlohmann::json& value) {
  Catalogue built;
  if (!value.is_object()) {
    built.PrepareLookups();
    return built;
  }

  if (const auto actions = value.find("actions");
      actions != value.end() && actions->is_array()) {
    for (const nlohmann::json& one : *actions) {
      if (!one.is_object()) {
        continue;
      }
      ActionInfo action;
      action.name = Text(one, "name");
      if (action.name.empty()) {
        continue;
      }
      action.description = Text(one, "description");
      action.schema_complete = Flag(one, "schema_complete", true);
      action.inputs = PortsFromJson(one, "inputs");
      action.outputs = PortsFromJson(one, "outputs");
      action.headers = PortsFromJson(one, "headers");
      action.origin = OriginFromJson(one);
      if (const auto origins = one.find("schema_origins");
          origins != one.end() && origins->is_array()) {
        for (const auto& item : *origins) {
          if (auto origin = OriginFromJson({{"origin", item}});
              origin.has_value()) {
            action.schema_origins.push_back(std::move(*origin));
          }
        }
      }
      built.actions_.push_back(std::move(action));
    }
  }
  if (const auto types = value.find("types");
      types != value.end() && types->is_array()) {
    for (const nlohmann::json& one : *types) {
      if (!one.is_object()) {
        continue;
      }
      TypeInfo type;
      type.tag = Text(one, "tag");
      if (type.tag.empty()) {
        continue;
      }
      type.shape = ShapeFromJson(type.tag, one);
      type.origin = OriginFromJson(one);
      built.types_.push_back(std::move(type));
    }
  }
  if (const auto values = value.find("intrinsics");
      values != value.end() && values->is_object()) {
    for (const auto& item : values->items()) {
      if (item.value().is_string()) {
        built.intrinsics_[item.key()] = item.value().get<std::string>();
      }
    }
  }
  built.PrepareLookups();
  return built;
}

nlohmann::json Catalogue::ToJson() const {
  nlohmann::json actions = nlohmann::json::array();
  for (const ActionInfo& action : actions_) {
    nlohmann::json one{{"name", action.name}};
    if (!action.description.empty()) {
      one["description"] = action.description;
    }
    if (!action.schema_complete) {
      one["schema_complete"] = false;
    }
    if (!action.inputs.empty()) {
      one["inputs"] = PortsToJson(action.inputs);
    }
    if (!action.outputs.empty()) {
      one["outputs"] = PortsToJson(action.outputs);
    }
    if (!action.headers.empty()) {
      one["headers"] = PortsToJson(action.headers);
    }
    if (action.origin.has_value()) {
      one["origin"] = OriginToJson(*action.origin);
    }
    if (!action.schema_origins.empty()) {
      one["schema_origins"] = nlohmann::json::array();
      for (const auto& origin : action.schema_origins) {
        one["schema_origins"].push_back(OriginToJson(origin));
      }
    }
    actions.push_back(std::move(one));
  }
  nlohmann::json types = nlohmann::json::array();
  for (const TypeInfo& type : types_) {
    nlohmann::json one = ShapeToJson(type.shape);
    one["tag"] = type.tag;
    if (type.origin.has_value()) {
      one["origin"] = OriginToJson(*type.origin);
    }
    types.push_back(std::move(one));
  }
  nlohmann::json intrinsics = nlohmann::json::object();
  for (const auto& [name, canonical] : intrinsics_) {
    intrinsics[name] = canonical;
  }
  return nlohmann::json{{"format", kCatalogueFormat},
                        {"actions", std::move(actions)},
                        {"types", std::move(types)},
                        {"intrinsics", std::move(intrinsics)}};
}

Program Catalogue::SchemaProgram() const {
  Program program;
  for (const auto& type : types_) {
    program.dtos.push_back(type.shape);
  }
  for (const auto& action : actions_) {
    FlowPlan flow;
    flow.name = action.name;
    flow.description = action.description;
    flow.interface_only = true;
    for (const auto direction :
         {syntax::PortDirection::kInput, syntax::PortDirection::kOutput}) {
      const auto& ports = direction == syntax::PortDirection::kInput
                              ? action.inputs
                              : action.outputs;
      for (const auto& info : ports) {
        PortPlan port;
        port.name = info.name;
        port.declared = info.type;
        port.type = info.type;
        port.description = info.description;
        port.unary = info.unary;
        port.required = info.required;
        port.direction = direction;
        flow.ports.push_back(std::move(port));
      }
    }
    for (const auto& info : action.headers) {
      HeaderPlan header;
      header.name = info.name;
      header.description = info.description;
      flow.headers.push_back(std::move(header));
    }
    program.flows.push_back(std::move(flow));
  }
  return program;
}

Catalogue Catalogue::MergedWith(const Catalogue& other) const {
  Catalogue merged = *this;
  for (const ActionInfo& action : other.actions_) {
    bool replaced = false;
    for (ActionInfo& mine : merged.actions_) {
      if (mine.name != action.name) {
        continue;
      }
      if (!action.schema_complete && mine.schema_complete) {
        if (action.origin.has_value()) {
          mine.origin = action.origin;
        }
        if (!action.description.empty()) {
          mine.description = action.description;
        }
      } else {
        mine = action;
      }
      replaced = true;
    }
    if (!replaced) {
      merged.actions_.push_back(action);
    }
  }
  for (const TypeInfo& type : other.types_) {
    bool replaced = false;
    for (TypeInfo& mine : merged.types_) {
      if (mine.tag != type.tag) {
        continue;
      }
      mine = type;
      replaced = true;
    }
    if (!replaced) {
      merged.types_.push_back(type);
    }
  }
  for (const auto& [name, canonical] : other.intrinsics_) {
    merged.intrinsics_[name] = canonical;
  }
  merged.PrepareLookups();
  return merged;
}

void Catalogue::PrepareLookups() {
  lookups_.reset();
  if (actions_.size() < kIndexedEntries && types_.size() < kIndexedEntries) {
    return;
  }
  // Owned keys and positional IDs let value copies share immutable lookups.
  auto prepared = std::make_shared<Lookups>();
  using Entry = Lookups::Table::Entry;
  if (actions_.size() >= kIndexedEntries) {
    std::vector<Entry> entries;
    entries.reserve(actions_.size());
    for (size_t i = 0; i < actions_.size(); ++i) {
      entries.push_back({actions_[i].name, i});
    }
    prepared->actions = Lookups::Table::Build(std::move(entries));
  }
  if (types_.size() >= kIndexedEntries) {
    std::vector<Entry> entries, aliases;
    entries.reserve(types_.size());
    aliases.reserve(types_.size());
    for (size_t i = 0; i < types_.size(); ++i) {
      entries.push_back({types_[i].tag, i});
      aliases.push_back({syntax::SourceTypeName(types_[i].tag), i});
    }
    prepared->types = Lookups::Table::Build(std::move(entries));
    prepared->aliases = Lookups::Table::Build(std::move(aliases));
  }
  lookups_ = std::move(prepared);
}

const ActionInfo* absl_nullable Catalogue::Action(std::string_view name) const {
  if (lookups_ != nullptr && actions_.size() >= kIndexedEntries) {
    const auto found = lookups_->actions.Equal(name);
    return found.empty() ? nullptr : &actions_[found.front().id];
  }
  for (const ActionInfo& action : actions_) {
    if (action.name == name) {
      return &action;
    }
  }
  return nullptr;
}

const TypeInfo* absl_nullable Catalogue::Type(std::string_view tag) const {
  if (lookups_ != nullptr && types_.size() >= kIndexedEntries) {
    const auto exact = lookups_->types.Equal(tag);
    const auto alias = lookups_->aliases.Equal(tag);
    if (exact.empty() && alias.empty()) {
      return nullptr;
    }
    const auto index = exact.empty() ? alias.front().id
                       : alias.empty()
                           ? exact.front().id
                           : std::min(exact.front().id, alias.front().id);
    return &types_[index];
  }
  for (const TypeInfo& type : types_) {
    if (type.tag == tag || syntax::SourceTypeName(type.tag) == tag) {
      return &type;
    }
  }
  return nullptr;
}

const Catalogue& Catalogue::Builtin() {
  // Parsed once. A snapshot that will not parse is a generator bug and would be
  // caught by the check that regenerates it, so a bad one here is an empty
  // catalogue rather than a crash in an editor.
  static const Catalogue* const kBuiltin = [] {
    const nlohmann::json value =
        nlohmann::json::parse(kCatalogueSnapshot, nullptr, false);
    return new Catalogue(value.is_discarded() ? Catalogue() : FromJson(value));
  }();
  return *kBuiltin;
}

}  // namespace a11::flow::catalogue
