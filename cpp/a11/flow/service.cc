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

#include "a11/flow/service.h"

#include <array>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <absl/strings/ascii.h>
#include <absl/strings/str_cat.h>
#include <absl/strings/str_join.h>
#include <nlohmann/json.hpp>

#include "a11/flow/catalogue.h"
#include "a11/flow/complete.h"
#include "a11/flow/diagnostic.h"
#include "a11/flow/discover.h"
#include "a11/flow/emit_json.h"
#include "a11/flow/format.h"
#include "a11/flow/generate.h"
#include "a11/flow/inspect.h"
#include "a11/flow/module.h"
#include "a11/flow/navigate.h"
#include "a11/flow/offsets.h"
#include "a11/flow/parser.h"
#include "a11/flow/resolve.h"
#include "a11/flow/schema.h"
#include "a11/flow/single_item.h"

namespace a11::flow {
namespace {

struct Method {
  std::string_view name;
  std::string_view summary;
};

constexpr std::array kMethods = {
    Method{"check", "every problem in a document, as flow.diagnostics/v1"},
    Method{"tokens", "every token and what it means, as flow.tokens/v1"},
    Method{"parse", "the syntax tree, as flow.syntax/v1"},
    Method{"optimizations",
           "single-item transport evidence, as flow.optimizations/v1"},
    Method{"plan", "what each flow resolved to, as flow.plan/v1"},
    Method{"format", "the document formatted, as flow.format/v1"},
    Method{"complete",
           "what may be written at `offset`, as flow.completions/v1"},
    Method{"describe", "what is at `offset`, as flow.hover/v1"},
    Method{"symbols", "what the document declares, as flow.symbols/v1"},
    Method{"definition",
           "where the name at `offset` was bound, as "
           "flow.definition/v1"},
    Method{"catalogue",
           "the actions and types the tools know, as "
           "flow.catalogue/v1"},
    Method{"scan",
           "the actions `paths` declares in source, as "
           "flow.catalogue/v1 with origins"},
    Method{"schema", "the JSON Schema a shape describes, as flow.schema/v1"},
    Method{"shapes",
           "the shapes a JSON Schema describes, as Flow text and as plans"},
    Method{"codes", "the published diagnostic codes, as flow.codes/v1"},
    Method{"vocabulary",
           "every word the language knows, as flow.vocabulary/v1"},
    Method{"syntax", "an editor definition, generated for `target`"},
};

nlohmann::json Failure(const nlohmann::json& request, std::string message) {
  nlohmann::json answer{
      {"ok", false},
      {"error", nlohmann::json{{"message", std::move(message)}}}};
  if (request.contains("id")) {
    answer["id"] = request.at("id");
  }
  return answer;
}

nlohmann::json Success(const nlohmann::json& request, nlohmann::json result) {
  nlohmann::json answer{{"ok", true}, {"result", std::move(result)}};
  if (request.contains("id")) {
    answer["id"] = request.at("id");
  }
  return answer;
}

/// What the world outside the document contains, for this request.
///
/// Returns the embedded catalogue merged with caller entries. With
/// `"replace": true`, only the caller's catalogue is used, allowing an IDE to
/// reflect the exact registry attached to an inline flow.
const catalogue::Catalogue& BuiltinCatalogueOr(
    const nlohmann::json& request,
    std::optional<catalogue::Catalogue>* absl_nonnull owned) {
  const auto context = request.find("context");
  if (context == request.end() || !context->is_object()) {
    return catalogue::Catalogue::Builtin();
  }
  catalogue::Catalogue given = catalogue::Catalogue::FromJson(*context);
  if (context->value("replace", false)) {
    owned->emplace(std::move(given));
    return **owned;
  }
  owned->emplace(catalogue::Catalogue::Builtin().MergedWith(given));
  return **owned;
}

const std::shared_ptr<const Program>& BuiltinSchemaProgramShared() {
  static const auto* const kProgram = new std::shared_ptr<const Program>([]() {
    auto p = std::make_shared<Program>(
        catalogue::Catalogue::Builtin().SchemaProgram());
    p->BuildLookupIndex();
    return p;
  }());
  return *kProgram;
}

std::shared_ptr<const Program> KnownWorldSchemaProgramShared(
    const nlohmann::json& request) {
  const auto context = request.find("context");
  if (context == request.end() || !context->is_object()) {
    return BuiltinSchemaProgramShared();
  }
  std::optional<catalogue::Catalogue> custom;
  auto p = std::make_shared<Program>(
      BuiltinCatalogueOr(request, &custom).SchemaProgram());
  p->BuildLookupIndex();
  return p;
}

/// Where a catalogue entry was declared, for a hover or a definition that found
/// one outside this document.
nlohmann::json OriginToJson(const catalogue::Origin& origin) {
  return nlohmann::json{
      {"file", origin.file}, {"line", origin.line}, {"column", origin.column}};
}

nlohmann::json RangeToJson(const Range& range) {
  const auto position = [](const Position& one) {
    return nlohmann::json{
        {"offset", one.offset}, {"line", one.line}, {"column", one.column}};
  };
  return nlohmann::json{{"start", position(range.start)},
                        {"end", position(range.end)}};
}

nlohmann::json SymbolToJson(const DocumentSymbol& symbol) {
  nlohmann::json children = nlohmann::json::array();
  for (const DocumentSymbol& child : symbol.children) {
    children.push_back(SymbolToJson(child));
  }
  nlohmann::json value{{"name", symbol.name},
                       {"kind", SymbolClassName(symbol.kind)},
                       {"range", RangeToJson(symbol.range)},
                       {"selection", RangeToJson(symbol.selection)}};
  if (!symbol.detail.empty()) {
    value["detail"] = symbol.detail;
  }
  if (symbol.kind == SymbolClass::kPort) {
    value["direction"] = symbol.port_direction;
    value["type"] = symbol.port_type;
    value["stream"] = symbol.port_stream;
    value["required"] = symbol.port_required;
  }
  if (!children.empty()) {
    value["children"] = std::move(children);
  }
  return value;
}

}  // namespace

absl::Span<const std::string_view> Methods() {
  static const std::vector<std::string_view>* names = [] {
    auto* list = new std::vector<std::string_view>();
    for (const Method& method : kMethods) {
      list->push_back(method.name);
    }
    return list;
  }();
  return absl::MakeConstSpan(names->data(), names->size());
}

std::string_view MethodSummary(std::string_view method) {
  for (const Method& known : kMethods) {
    if (known.name == method) {
      return known.summary;
    }
  }
  return "";
}

namespace {

void ShiftSnippetRange(nlohmann::json& range, size_t prefix_size) {
  if (!range.is_object()) {
    return;
  }
  for (std::string_view edge : {"start", "end"}) {
    auto point = range.find(std::string(edge));
    if (point == range.end() || !point->is_object()) {
      continue;
    }
    auto offset = point->find("offset");
    auto line = point->find("line");
    if (offset != point->end() && offset->is_number_unsigned() &&
        offset->get<size_t>() >= prefix_size) {
      *offset = offset->get<size_t>() - prefix_size;
    }
    if (line != point->end() && line->is_number_integer() &&
        line->get<int>() > 1) {
      *line = line->get<int>() - 1;
    }
  }
}

bool HasSpecificHover(const nlohmann::json& answer) {
  if (!answer.is_object() || answer.value("ok", false) != true) {
    return false;
  }
  auto result = answer.find("result");
  if (result == answer.end() || !result->is_object() ||
      !result->value("found", false)) {
    return false;
  }
  const std::string name = result->value("text", std::string());
  return result->value("summary", std::string()) !=
         absl::StrCat("`", name, "` — identifier");
}

nlohmann::json HoverDisplay(const Description& about) {
  const std::string_view summary = about.summary;
  const size_t separator = summary.find(" — ");
  std::string_view role = separator == std::string_view::npos
                              ? std::string_view()
                              : summary.substr(separator + 5);
  std::string_view body;
  if (const size_t line = about.markdown.find('\n');
      line != std::string::npos) {
    body = absl::StripAsciiWhitespace(
        std::string_view(about.markdown).substr(line + 1));
  }
  std::string_view type;
  std::string role_storage;
  bool inferred_type = false;
  bool trailing_type = false;

  if (role.starts_with("call of `")) {
    constexpr std::string_view kRunning = ", running `";
    if (const size_t at = role.find(kRunning); at != std::string_view::npos) {
      const std::string_view called = role.substr(at + kRunning.size());
      role =
          called.ends_with('`') ? called.substr(0, called.size() - 1) : called;
      role_storage = absl::StrCat("call of `", role, "`");
      role = role_storage;
    }
  } else if (const size_t of = role.find(" of `");
             of != std::string_view::npos) {
    const std::string_view category = role.substr(0, of);
    if (category == "value" || category == "input-port" ||
        category == "output-port" || category == "header" ||
        category == "node" || category == "node-map" ||
        category == "continuation-sink" || category == "barrier" ||
        category == "loop-variable" || category == "carry") {
      if (const size_t colon = role.find(": ", of);
          colon != std::string_view::npos) {
        type = role.substr(colon + 2);
      }
      role = category;
      inferred_type = category == "value";
      trailing_type = category == "value" || category == "input-port" ||
                      category == "output-port";
    } else if (category == "port") {
      if (const size_t colon = role.find(": ", of);
          colon != std::string_view::npos) {
        type = role.substr(colon + 2);
        role = role.substr(0, colon);
        trailing_type = true;
      }
    }
  } else if (role.starts_with("property: ") || role.starts_with("field: ")) {
    const size_t colon = role.find(": ");
    type = role.substr(colon + 2);
    role = role.substr(0, colon);
    inferred_type = role == "property";
    trailing_type = inferred_type;
  }
  if (type.empty()) {
    if (const size_t colon = role.find(": "); colon != std::string_view::npos) {
      if (body.empty()) {
        body = role.substr(colon + 2);
      }
      role = role.substr(0, colon);
    }
  }
  if (role.starts_with("a ")) {
    role.remove_prefix(2);
  }
  if (role.starts_with("an ")) {
    role.remove_prefix(3);
  }
  if (role.ends_with(" of this file")) {
    role.remove_suffix(13);
  }
  std::string shown_role(role);
  bool code = false;
  for (char& letter : shown_role) {
    if (letter == '`') {
      code = !code;
    }
    if (letter == '-' && !code) {
      letter = ' ';
    }
  }
  nlohmann::json display{{"label", about.text},
                         {"role", std::move(shown_role)},
                         {"inferred_type", inferred_type},
                         {"trailing_type", trailing_type}};
  if (!type.empty()) {
    display["type"] = type;
  }
  if (!body.empty()) {
    display["body"] = body;
  }
  return display;
}

}  // namespace

nlohmann::json Handle(const nlohmann::json& request, ModuleResolver resolver,
                      CompilationLimits limits) {
  CompilationBudget budget(limits);
  if (!request.is_object()) {
    return Failure(nlohmann::json::object(), "A request is a JSON object.");
  }
  const std::string method = request.value("method", std::string());
  if (method.empty()) {
    return Failure(request,
                   absl::StrCat("A request says which method it wants (",
                                absl::StrJoin(Methods(), ", "), ")."));
  }
  const std::string source = request.value("source", std::string());
  const std::string path = request.value("path", std::string("-"));

  const auto snippet = request.find("snippet");
  if (method == "describe" && snippet != request.end() &&
      snippet->is_boolean() && snippet->get<bool>()) {
    nlohmann::json ordinary = request;
    ordinary.erase("snippet");
    nlohmann::json original = Handle(ordinary, resolver, limits);
    if (HasSpecificHover(original)) {
      return original;
    }
    const auto offset = ordinary.find("offset");
    if (offset == ordinary.end() || !offset->is_number_integer() ||
        offset->get<long long>() < 0) {
      return original;
    }
    const size_t original_offset = offset->get<size_t>();
    constexpr std::string_view kPrefix = "flow documentation-example {\n";
    ordinary["source"] = absl::StrCat(kPrefix, source, "\n}");
    ordinary["offset"] = original_offset + kPrefix.size();
    nlohmann::json wrapped = Handle(ordinary, std::move(resolver), limits);
    if (!HasSpecificHover(wrapped)) {
      return original;
    }
    nlohmann::json& result = wrapped["result"];
    if (auto range = result.find("range"); range != result.end()) {
      ShiftSnippetRange(*range, kPrefix.size());
    }
    if (auto definition = result.find("definition");
        definition != result.end()) {
      ShiftSnippetRange(*definition, kPrefix.size());
    }
    result["source"] = path;
    return wrapped;
  }

  // Which arithmetic this client counts in.
  OffsetBasis basis = OffsetBasis::kBytes;
  const std::string wanted = request.value("offsets", std::string());
  if (!OffsetBasisFromName(wanted, basis)) {
    return Failure(
        request,
        absl::StrCat("`offsets` is 'bytes' or 'utf16', not '", wanted, "'."));
  }
  // Built once per request and only where it is needed: for a byte-counting
  // client this is the whole cost of the feature.
  const TextIndex index =
      basis == OffsetBasis::kUtf16 ? TextIndex(source) : TextIndex();
  absl::flat_hash_map<std::string, TextIndex> document_indexes;
  const auto remember = [&](const LinkedModule& linked) {
    if (basis != OffsetBasis::kUtf16) {
      return;
    }
    for (const auto& document : linked.documents) {
      document_indexes.insert_or_assign(
          document.identity,
          TextIndex(linked.source.substr(document.start,
                                         document.end - document.start)));
    }
  };
  const auto answer = [&](nlohmann::json result) {
    if (basis == OffsetBasis::kUtf16) {
      RebaseToUtf16(result, index, document_indexes);
    }
    return Success(request, std::move(result));
  };

  ModuleImports initial_imports;
  if (const auto imports = request.find("initial_imports");
      imports != request.end()) {
    if (!imports->is_object() || imports->size() > limits.max_modules) {
      return Failure(request, "initial_imports must be a bounded object.");
    }
    for (const auto& item : imports->items()) {
      if (!item.value().is_string()) {
        return Failure(request, "Initial import references must be strings.");
      }
      initial_imports.emplace(item.key(), item.value().get<std::string>());
    }
  }

  if (method == "check") {
    ModuleSources modules;
    if (auto supplied = request.find("modules");
        supplied != request.end() && supplied->is_object()) {
      for (const auto& entry : supplied->items()) {
        if (entry.value().is_string()) {
          modules.emplace(entry.key(), entry.value().get<std::string>());
        }
      }
    }
    LinkedModule linked =
        LinkModules(source, path, modules, std::move(resolver), limits, &budget,
                    initial_imports);
    remember(linked);
    ResolveResult resolved = ResolveWithSharedContext(
        linked.source, linked.parsed, false,
        KnownWorldSchemaProgramShared(request), limits, &budget);
    for (auto& diagnostic : Inspect(linked.source, linked.parsed, resolved)) {
      resolved.diagnostics.push_back(std::move(diagnostic));
    }
    linked.Locate(resolved.diagnostics);
    SortDiagnostics(resolved.diagnostics);
    return answer(DiagnosticsToJsonValue(path, resolved.diagnostics));
  }
  if (method == "tokens") {
    return answer(TokensToJsonValue(path, source));
  }
  if (method == "parse") {
    return answer(SyntaxToJsonValue(path, Parse(source, limits, &budget)));
  }
  if (method == "plan" || method == "optimizations") {
    ModuleSources modules;
    if (auto supplied = request.find("modules");
        supplied != request.end() && supplied->is_object()) {
      for (const auto& entry : supplied->items()) {
        if (entry.value().is_string()) {
          modules.emplace(entry.key(), entry.value().get<std::string>());
        }
      }
    }
    LinkedModule linked = LinkModules(source, path, modules, resolver, limits,
                                      &budget, initial_imports);
    remember(linked);
    ResolveResult resolved = ResolveWithSharedContext(
        linked.source, linked.parsed, method == "optimizations",
        KnownWorldSchemaProgramShared(request), limits, &budget);
    linked.Locate(resolved.diagnostics);
    nlohmann::json result = PlanToJsonValue(path, resolved.program);
    if (method == "optimizations") {
      const auto option = request.find("single_item_slots");
      if (option != request.end() && !option->is_boolean()) {
        return Failure(request, "single_item_slots must be a boolean.");
      }
      const bool enabled = option == request.end() || option->get<bool>();
      auto flows = nlohmann::json::array();
      if (!resolved.HasErrors()) {
        for (const auto& flow : resolved.flows) {
          if (!flow.plan.interface_only) {
            flows.push_back(SingleItemsToJson(
                flow.graph, AnalyseSingleItems(flow.graph, &budget), enabled));
          }
        }
      }
      result = {{"format", "flow.optimizations/v1"},
                {"source", path},
                {"single_item_slots", enabled},
                {"flows", flows}};
    }
    // A plan of a document with an error in it is a partial plan, and a reader
    // that showed it as the whole truth would be lying: the diagnostics travel
    // with it.
    nlohmann::json diagnostics = nlohmann::json::array();
    for (const Diagnostic& diagnostic : resolved.diagnostics) {
      diagnostics.push_back(DiagnosticToJsonValue(diagnostic));
    }
    result["diagnostics"] = diagnostics;
    return answer(std::move(result));
  }
  if (method == "format") {
    return answer(FormatToJsonValue(Format(source, {}, limits, &budget)));
  }
  // The methods that take a caret.
  if (method == "complete" || method == "describe" || method == "definition") {
    if (!request.contains("offset")) {
      return Failure(request, absl::StrCat("`", method,
                                           "` takes the `offset` to look at."));
    }
    const nlohmann::json& offset = request.at("offset");
    if (!offset.is_number_unsigned() && !offset.is_number_integer()) {
      return Failure(request,
                     absl::StrCat("`offset` is a number of ",
                                  OffsetBasisName(basis), " into the source."));
    }
    const long long at = offset.get<long long>();
    if (at < 0) {
      return Failure(request, "`offset` cannot be negative.");
    }
    const size_t reached = basis == OffsetBasis::kUtf16
                               ? index.ByteOf(static_cast<size_t>(at))
                               : static_cast<size_t>(at);
    ModuleSources modules;
    if (auto supplied = request.find("modules");
        supplied != request.end() && supplied->is_object()) {
      for (const auto& entry : supplied->items()) {
        if (entry.value().is_string()) {
          modules.emplace(entry.key(), entry.value().get<std::string>());
        }
      }
    }
    const auto linked = LinkModules(source, path, modules, resolver, limits,
                                    &budget, initial_imports);
    remember(linked);
    const catalogue::Catalogue known = [&] {
      auto scope =
          linked.CatalogueAt(reached, method == "complete", limits, &budget);
      if (linked.SelectingImport(reached)) {
        if (method == "complete") {
          return scope;
        }
        scope = scope.MergedWith(
            linked.CatalogueAt(reached, true, limits, &budget));
      }
      std::optional<catalogue::Catalogue> custom_world;
      return BuiltinCatalogueOr(request, &custom_world).MergedWith(scope);
    }();
    if (method == "complete") {
      return answer(CompletionsToJsonValue(
          CompleteAt(source, reached, known, limits, &budget, &linked)));
    }
    const Description about =
        Describe(source, reached, known, limits, &budget, &linked);
    if (method == "definition") {
      nlohmann::json result{{"format", kDefinitionFormat},
                            {"source", path},
                            {"found", about.has_definition}};
      if (about.has_definition) {
        result["range"] = RangeToJson(about.definition);
        result["name"] = about.text;
        result["kind"] = SymbolClassName(about.kind);
      }
      // A name this document did not declare may still have somewhere to go: an
      // action a scan found in a project file.
      if (about.origin.has_value()) {
        result["origin"] = OriginToJson(*about.origin);
        result["name"] = about.text;
        result["kind"] = SymbolClassName(about.kind);
      }
      return answer(std::move(result));
    }
    nlohmann::json result{
        {"format", kHoverFormat}, {"source", path}, {"found", about.found}};
    if (about.found) {
      result["text"] = about.text;
      result["kind"] = SymbolClassName(about.kind);
      result["summary"] = about.summary;
      result["detail"] = about.detail;
      result["markdown"] = about.markdown;
      result["display"] = HoverDisplay(about);
      result["range"] = RangeToJson(about.range);
      if (about.has_definition) {
        result["definition"] = RangeToJson(about.definition);
      }
      if (about.origin.has_value()) {
        result["origin"] = OriginToJson(*about.origin);
      }
    }
    return answer(std::move(result));
  }
  if (method == "symbols") {
    nlohmann::json symbols = nlohmann::json::array();
    for (const DocumentSymbol& symbol : Symbols(source, limits, &budget)) {
      symbols.push_back(SymbolToJson(symbol));
    }
    return answer(nlohmann::json{{"format", kSymbolsFormat},
                                 {"source", path},
                                 {"symbols", std::move(symbols)}});
  }
  if (method == "catalogue") {
    // What the tools would use for this request, snapshot and override merged
    // --
    // so a frontend can see exactly what its context did rather than guess.
    std::optional<catalogue::Catalogue> custom_world;
    return Success(request, BuiltinCatalogueOr(request, &custom_world).ToJson());
  }
  if (method == "scan") {
    // The actions a *project* declares, read out of its source.
    std::vector<std::string> roots;
    if (const auto paths = request.find("paths");
        paths != request.end() && paths->is_array()) {
      for (const nlohmann::json& one : *paths) {
        if (one.is_string()) {
          roots.push_back(one.get<std::string>());
        }
      }
    }
    if (roots.empty()) {
      return Failure(request,
                     "'scan' needs 'paths': a list of files or "
                     "directories to read.");
    }
    discover::Options options = discover::Options::Default();
    if (const auto limit = request.find("max_files");
        limit != request.end() && limit->is_number_unsigned()) {
      options.max_files = limit->get<size_t>();
    }
    if (const auto limit = request.find("max_entries");
        limit != request.end() && limit->is_number_unsigned()) {
      options.max_entries = limit->get<size_t>();
    }
    const discover::Result found = discover::Discover(roots, options);
    nlohmann::json scanned = found.found.ToJson();
    // What was read and what was not. A cap that applied itself silently would
    // make a half-read project look like a project with two actions in it.
    scanned["scanned"] =
        nlohmann::json{{"files_read", found.files_read},
                       {"reached_file_limit", found.reached_file_limit},
                       {"entries_visited", found.entries_visited},
                       {"reached_entry_limit", found.reached_entry_limit},
                       {"too_large", found.too_large}};
    return Success(request, std::move(scanned));
  }
  // The two directions of the shape/schema translation.
  if (method == "schema") {
    ModuleSources modules;
    if (auto supplied = request.find("modules");
        supplied != request.end() && supplied->is_object()) {
      for (const auto& entry : supplied->items()) {
        if (entry.value().is_string()) {
          modules.emplace(entry.key(), entry.value().get<std::string>());
        }
      }
    }
    LinkedModule linked = LinkModules(source, path, modules, resolver, limits,
                                      &budget, initial_imports);
    remember(linked);
    ResolveResult resolved =
        Resolve(linked.source, linked.parsed, false, nullptr, limits, &budget);
    linked.Locate(resolved.diagnostics);
    const std::string shape_name = request.value("struct", std::string());
    nlohmann::json shapes = nlohmann::json::object();
    for (const DtoPlan& dto : resolved.program.dtos) {
      if (!shape_name.empty() && dto.name != shape_name) {
        continue;
      }
      shapes[dto.name] = DtoToJsonSchema(dto, resolved.program);
    }
    if (!shape_name.empty() && shapes.empty()) {
      std::vector<std::string> known;
      known.reserve(resolved.program.dtos.size());
      for (const DtoPlan& dto : resolved.program.dtos) {
        known.push_back(dto.name);
      }
      return Failure(
          request,
          absl::StrCat("This document declares no shape '", shape_name, "'",
                       known.empty()
                           ? " (it declares none)."
                           : absl::StrCat(" (it declares ",
                                          absl::StrJoin(known, ", "), ").")));
    }
    nlohmann::json diagnostics = nlohmann::json::array();
    for (const Diagnostic& diagnostic : resolved.diagnostics) {
      diagnostics.push_back(DiagnosticToJsonValue(diagnostic));
    }
    return answer(nlohmann::json{{"format", kSchemaFormat},
                                 {"source", path},
                                 {"schemas", std::move(shapes)},
                                 {"diagnostics", std::move(diagnostics)}});
  }
  if (method == "shapes") {
    if (!request.contains("schema")) {
      return Failure(request, "`shapes` takes the `schema` to read.");
    }
    const SchemaImport read = JsonSchemaToDtos(
        request.at("schema"), request.value("name", std::string()));
    nlohmann::json dtos = nlohmann::json::array();
    std::string text;
    for (const DtoPlan& dto : read.dtos) {
      dtos.push_back(DtoToJsonValue(dto));
      if (!text.empty()) {
        text.push_back('\n');
      }
      absl::StrAppend(&text, DtoToFlow(dto));
    }
    nlohmann::json diagnostics = nlohmann::json::array();
    for (const Diagnostic& diagnostic : read.diagnostics) {
      diagnostics.push_back(DiagnosticToJsonValue(diagnostic));
    }
    // The Flow text is the useful half: it can be pasted into a file, read,
    // edited and checked in, which a plan cannot.
    return Success(request,
                   nlohmann::json{{"format", kSchemaFormat},
                                  {"text", std::move(text)},
                                  {"structs", std::move(dtos)},
                                  {"diagnostics", std::move(diagnostics)}});
  }
  if (method == "codes") {
    return Success(request, CodesToJsonValue());
  }
  if (method == "vocabulary") {
    return Success(request, VocabularyToJsonValue());
  }
  if (method == "syntax") {
    const std::string name = request.value("target", std::string("sublime"));
    SyntaxTarget target = SyntaxTarget::kSublime;
    if (!SyntaxTargetFromName(name, target)) {
      return Failure(request, absl::StrCat("No editor definition is generated "
                                           "for ",
                                           name, "."));
    }
    return Success(request, nlohmann::json{
                                {"target", SyntaxTargetName(target)},
                                {"path", SyntaxTargetPath(target)},
                                {"text", GenerateSyntax(target)},
                            });
  }
  return Failure(request, absl::StrCat(method, " is not a method this speaks (",
                                       absl::StrJoin(Methods(), ", "), ")."));
}

}  // namespace a11::flow
