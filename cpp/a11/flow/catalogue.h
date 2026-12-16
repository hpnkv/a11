/*
 * Copyright 2026 The A11 Authors
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#ifndef A11_FLOW_CATALOGUE_H_
#define A11_FLOW_CATALOGUE_H_

#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <absl/base/nullability.h>
#include <absl/container/flat_hash_map.h>
#include <nlohmann/json_fwd.hpp>

#include "a11/flow/plan.h"

namespace a11::flow {

/// Action and type metadata supplied to Flow tooling.
/// An embedded registry snapshot provides defaults. Host catalogues merge over
/// it, with later entries taking precedence.
namespace catalogue {

/// Source location of a discovered entry, with 1-based line and column.
struct Origin {
  /// Path supplied to the scanner, retaining its absolute or relative form.
  std::string file;
  int line = 1;
  int column = 1;

  friend bool operator==(const Origin&, const Origin&) = default;
};

/// One port of an action, as a tool needs to show it.
struct PortInfo {
  std::string name;
  /// The type as the action's schema spells it: a Python type name, a
  /// serialisation tag, or a mimetype.
  std::string type;
  std::string description;
  bool required = false;
  /// Whether the port carries one value rather than a stream.
  bool unary = true;
};

/// One action a flow may `run` or `call`.
struct ActionInfo {
  std::string name;
  std::string description;
  std::vector<PortInfo> inputs;
  std::vector<PortInfo> outputs;
  /// Header names the action declares, with what each is for.
  std::vector<PortInfo> headers;
  /// Where the declaration is, when it was found by reading source.
  std::optional<Origin> origin;

  /// All interfaces contributing to the effective schema.
  std::vector<Origin> schema_origins;
  /// Source discovery may omit computed members; live schemas are complete.
  bool schema_complete = true;

  [[nodiscard]] const PortInfo* absl_nullable Port(
      std::string_view port_name, syntax::PortDirection direction) const;
  [[nodiscard]] std::vector<std::string> PortNames(
      syntax::PortDirection direction) const;
};

/// A registered type, identified by its Flow tag and described as a [DtoPlan].
struct TypeInfo {
  std::string tag;
  DtoPlan shape;
  /// Where the declaration is, when it was found by reading source.
  std::optional<Origin> origin;
};

/// Everything the tools know about the world, in one place.
class Catalogue {
 public:
  /// The embedded snapshot: what a standalone tool knows with nothing
  /// configured.
  static const Catalogue& Builtin();

  /// Builds a catalogue from action and type entries. Larger catalogues prepare
  /// immutable lookup metadata; reuse the value to amortize construction.
  /// Copies own their entries and share only lookup metadata.
  static Catalogue Of(
      std::vector<ActionInfo> actions, std::vector<TypeInfo> types = {},
      absl::flat_hash_map<std::string, std::string> intrinsics = {});

  /// The catalogue `value` describes, in the shape [ToJson] writes.
  ///
  /// Never fails. Fields with unexpected types are skipped for compatibility
  /// with older and newer frontends.
  static Catalogue FromJson(const nlohmann::json& value);

  /// This catalogue with `other` laid over it.
  ///
  /// Complete entries replace matching names. Partial source discoveries add
  /// locations and descriptions while retaining an existing complete schema.
  /// Other existing names remain.
  [[nodiscard]] Catalogue MergedWith(const Catalogue& other) const;

  /// Interfaces and shapes used as analysis evidence by the native resolver.
  [[nodiscard]] Program SchemaProgram() const;

  [[nodiscard]] const ActionInfo* absl_nullable Action(
      std::string_view name) const;
  [[nodiscard]] const TypeInfo* absl_nullable Type(std::string_view tag) const;

  [[nodiscard]] const std::vector<ActionInfo>& actions() const {
    return actions_;
  }

  [[nodiscard]] const std::vector<TypeInfo>& types() const { return types_; }

  const absl::flat_hash_map<std::string, std::string>& intrinsics() const {
    return intrinsics_;
  }

  [[nodiscard]] bool Empty() const {
    return actions_.empty() && types_.empty() && intrinsics_.empty();
  }

  [[nodiscard]] nlohmann::json ToJson() const;

 private:
  struct Lookups;
  void PrepareLookups();
  std::shared_ptr<const Lookups> lookups_;
  std::vector<ActionInfo> actions_;
  std::vector<TypeInfo> types_;
  absl::flat_hash_map<std::string, std::string> intrinsics_;
};

/// The `format` field of the catalogue envelope.
inline constexpr std::string_view kCatalogueFormat = "flow.catalogue/v1";

}  // namespace catalogue
}  // namespace a11::flow

#endif  // A11_FLOW_CATALOGUE_H_
