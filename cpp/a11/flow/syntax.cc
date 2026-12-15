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

#include "a11/flow/syntax.h"

#include <algorithm>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <absl/strings/str_cat.h>
#include <absl/strings/str_join.h>
#include <absl/strings/str_replace.h>
#include <nlohmann/json.hpp>

#include "a11/flow/lexer.h"
#include "a11/utf8.h"

namespace a11::flow::syntax {

Location LocationOf(const Token& token) {
  Location location;
  location.start = token.start;
  location.end = token.end;
  location.line = token.line;
  location.column = token.column;
  return location;
}

Constant::Constant() = default;
Constant::~Constant() = default;
Constant::Constant(const Constant&) = default;
Constant::Constant(Constant&&) noexcept = default;
Constant& Constant::operator=(const Constant&) = default;
Constant& Constant::operator=(Constant&&) noexcept = default;

Constant Constant::Null() {
  return {};
}

Constant Constant::Bool(bool value) {
  Constant constant;
  constant.kind = Kind::kBool;
  constant.boolean = value;
  return constant;
}

Constant Constant::Integer(long long value) {
  Constant constant;
  constant.kind = Kind::kInteger;
  constant.integer = value;
  constant.number = static_cast<double>(value);
  return constant;
}

Constant Constant::Double(double value) {
  Constant constant;
  constant.kind = Kind::kDouble;
  constant.number = value;
  return constant;
}

Constant Constant::String(std::string value) {
  Constant constant;
  constant.kind = Kind::kString;
  constant.text = std::move(value);
  return constant;
}

Constant Constant::Bytes(std::string value) {
  Constant constant;
  constant.kind = Kind::kBytes;
  constant.text = std::move(value);
  return constant;
}

Constant Constant::Regex(std::string value) {
  Constant constant;
  constant.kind = Kind::kRegex;
  constant.text = std::move(value);
  return constant;
}

Constant Constant::Duration(absl::Duration value) {
  Constant constant;
  constant.kind = Kind::kDuration;
  constant.duration = value;
  return constant;
}

double Constant::AsDouble() const {
  switch (kind) {
    case Kind::kInteger:
      return static_cast<double>(integer);
    case Kind::kDouble:
      return number;
    case Kind::kBool:
      return boolean ? 1.0 : 0.0;
    default:
      return 0.0;
  }
}

std::string_view ConstantKindName(Constant::Kind kind) {
  switch (kind) {
    case Constant::Kind::kNull:
      return "null";
    case Constant::Kind::kBool:
      return "bool";
    case Constant::Kind::kInteger:
      return "integer";
    case Constant::Kind::kDouble:
      return "number";
    case Constant::Kind::kString:
      return "string";
    case Constant::Kind::kBytes:
      return "bytes";
    case Constant::Kind::kRegex:
      return "regex";
    case Constant::Kind::kDuration:
      return "duration";
    case Constant::Kind::kList:
      return "list";
    case Constant::Kind::kObject:
      return "object";
  }
  return "null";
}

std::string RuntimeActionName(std::string_view name) {
  return absl::StrReplaceAll(name, {{"::", "#"}});
}

std::string ActionSource(std::string_view name) {
  const auto lexed = Lex(name, LexOptions{.keep_comments = true});
  bool word = true;
  bool valid = !name.empty() && lexed.diagnostics.empty();
  for (const auto& token : lexed.tokens) {
    if (token.kind == TokenKind::kEnd) {
      break;
    }
    valid &=
        word ? token.kind == TokenKind::kWord : token.kind == TokenKind::kScope;
    word = !word;
  }
  return valid && !word ? std::string(name) : nlohmann::json(name).dump();
}

std::string SourceFunctionName(std::string_view name) {
  if (name.starts_with("std::")) {
    name.remove_prefix(5);
  }
  return vocabulary::IsPrimitiveType(name) ? SourceTypeName(name)
                                           : absl::StrCat("std::", name);
}

std::string SourceTypeName(std::string_view name) {
  if (name == "integer") {
    return "int";
  }
  if (name.find("::") != std::string_view::npos) {
    return std::string(name);
  }
  if (name.find('/') != std::string_view::npos) {
    return std::string(name);
  }
  if (vocabulary::IsPrimitiveType(name)) {
    return std::string(name);
  }
  if (vocabulary::TypeNames().contains(name)) {
    return absl::StrCat("std::", name);
  }
  return absl::StrReplaceAll(name, {{".", "::"}});
}

std::string TypeExpression::ToString() const {
  if (sugared && parameters.size() == 1) {
    return absl::StrCat(parameters.front().ToString(), "[]");
  }
  if (parameters.empty()) {
    return name;
  }
  std::vector<std::string> inside;
  inside.reserve(parameters.size());
  for (const TypeExpression& parameter : parameters) {
    inside.push_back(parameter.ToString());
  }
  return absl::StrCat(name, "[", absl::StrJoin(inside, ", "), "]");
}

absl::StatusOr<std::string> TypeExpression::ToSource() const {
  std::vector<std::pair<const TypeExpression*, size_t>> pending{{this, 0}};
  while (!pending.empty()) {
    const auto [type, depth] = pending.back();
    pending.pop_back();
    if (depth > 128 || !utf8::IsValid(type->name)) {
      return absl::InvalidArgumentError("Type nesting or UTF-8 is invalid.");
    }
    for (const auto& parameter : type->parameters) {
      pending.push_back({&parameter, depth + 1});
    }
  }
  const auto emit = [&](const auto& self,
                        const TypeExpression& type) -> std::string {
    if (type.quoted) {
      return nlohmann::json(type.name).dump();
    }
    if (type.sugared && type.parameters.size() == 1) {
      return absl::StrCat(self(self, type.parameters.front()), "[]");
    }
    if (type.parameters.empty()) {
      return SourceTypeName(type.name);
    }
    std::vector<std::string> parameters;
    for (const auto& parameter : type.parameters) {
      parameters.push_back(self(self, parameter));
    }
    return absl::StrCat(SourceTypeName(type.name), "[",
                        absl::StrJoin(parameters, ", "), "]");
  };
  return emit(emit, *this);
}

std::string_view NodeKindName(NodeKind kind) {
  switch (kind) {
    case NodeKind::kError:
      return "error";
    case NodeKind::kLiteral:
      return "literal";
    case NodeKind::kListLiteral:
      return "list";
    case NodeKind::kObjectLiteral:
      return "object";
    case NodeKind::kSpread:
      return "spread";
    case NodeKind::kIt:
      return "it";
    case NodeKind::kDiscard:
      return "discard";
    case NodeKind::kName:
      return "name";
    case NodeKind::kAttr:
      return "attr";
    case NodeKind::kIndex:
      return "index";
    case NodeKind::kBuiltin:
      return "builtin";
    case NodeKind::kZip:
      return "zip";
    case NodeKind::kTypedValue:
      return "typed-value";
    case NodeKind::kUnary:
      return "unary";
    case NodeKind::kBinary:
      return "binary";
    case NodeKind::kStage:
      return "stage";
    case NodeKind::kPipeline:
      return "pipeline";
    case NodeKind::kOutcome:
      return "outcome";
    case NodeKind::kActionId:
      return "action-id";
    case NodeKind::kPipelineValue:
      return "pipeline-value";
    case NodeKind::kCallModifiers:
      return "call-modifiers";
    case NodeKind::kCallExpression:
      return "call";
    case NodeKind::kBind:
      return "bind";
    case NodeKind::kBlock:
      return "block";
    case NodeKind::kCallStatement:
      return "call-statement";
    case NodeKind::kPipe:
      return "pipe";
    case NodeKind::kSkip:
      return "skip";
    case NodeKind::kWait:
      return "wait";
    case NodeKind::kClose:
      return "close";
    case NodeKind::kCancel:
      return "cancel";
    case NodeKind::kAbort:
      return "abort";
    case NodeKind::kFail:
      return "fail";
    case NodeKind::kLog:
      return "log";
    case NodeKind::kForEach:
      return "for-each";
    case NodeKind::kRepeat:
      return "repeat";
    case NodeKind::kCarry:
      return "carry";
    case NodeKind::kUntil:
      return "until";
    case NodeKind::kIf:
      return "if";
    case NodeKind::kNodes:
      return "nodes";
    case NodeKind::kNodeExpression:
      return "node";
    case NodeKind::kPortDeclaration:
      return "port";
    case NodeKind::kHeaderDeclaration:
      return "header";
    case NodeKind::kFlowDeclaration:
      return "flow";
    case NodeKind::kFieldDeclaration:
      return "field";
    case NodeKind::kDtoDeclaration:
      return "struct";
  }
  return "error";
}

bool IsAnyOf(const Node* node, std::initializer_list<NodeKind> kinds) {
  if (node == nullptr) {
    return false;
  }
  return std::find(kinds.begin(), kinds.end(), node->kind) != kinds.end();
}

std::string_view PortDirectionName(PortDirection direction) {
  return direction == PortDirection::kInput ? "inputs" : "outputs";
}

namespace {

/// Put `value` at `key`, replacing a pair already there.
///
/// What makes a later pair win over one a spread brought in, and what keeps the
/// result a mapping rather than a list of pairs with a duplicate in it.
void SetPair(Constant& object, std::string_view key, Constant value) {
  for (auto& [existing, held] : object.pairs) {
    if (existing == key) {
      held = std::move(value);
      return;
    }
  }
  object.pairs.emplace_back(std::string(key), std::move(value));
}

}  // namespace

bool IsPureLiteralExpression(const Node& node) {
  std::vector<const Node*> pending{&node};
  size_t visited = 0;
  size_t bytes = 0;
  while (!pending.empty()) {
    if (++visited > 512) {
      return false;
    }
    const auto* item = pending.back();
    pending.pop_back();
    switch (item->kind) {
      case NodeKind::kLiteral:
        bytes += As<Literal>(item)->value.text.size() + 16;
        if (bytes > 4096) {
          return false;
        }
        break;
      case NodeKind::kListLiteral:
      case NodeKind::kObjectLiteral:
      case NodeKind::kSpread:
        break;
      case NodeKind::kUnary:
        if (As<Unary>(item)->op != "not") {
          return false;
        }
        break;
      case NodeKind::kBinary: {
        const auto& op = As<Binary>(item)->op;
        if (op == "+" || op == "-" || op == "*" || op == "/" || op == "%") {
          return false;
        }
        break;
      }
      case NodeKind::kAttr:
      case NodeKind::kIndex:
        break;
      default:
        return false;
    }
    VisitChildren(*item, [&](const Node& child) { pending.push_back(&child); });
  }
  return true;
}

std::optional<Constant> ConstantValue(const Node* node,
                                      const ConstantLookup* lookup) {
  if (const auto* literal = As<Literal>(node); literal != nullptr) {
    return literal->value;
  }
  if (lookup != nullptr) {
    if (const auto* name = As<Name>(node); name != nullptr) {
      return (*lookup)(name->name);
    }
    if (const auto* typed = As<TypedValue>(node); typed != nullptr) {
      return ConstantValue(typed->value.get(), lookup);
    }
  }
  if (const auto* list = As<ListLiteral>(node); list != nullptr) {
    Constant constant;
    constant.kind = Constant::Kind::kList;
    for (const NodePtr& item : list->items) {
      // A spread of a constant list is still a constant: the items are known
      // here, so splicing them is folding rather than running anything.
      if (const Spread* spread = As<Spread>(item.get()); spread != nullptr) {
        std::optional<Constant> held =
            ConstantValue(spread->value.get(), lookup);
        if (!held.has_value() || held->kind != Constant::Kind::kList) {
          return std::nullopt;
        }
        for (Constant& inner : held->items) {
          constant.items.push_back(std::move(inner));
        }
        continue;
      }
      std::optional<Constant> value = ConstantValue(item.get(), lookup);
      if (!value.has_value()) {
        return std::nullopt;
      }
      constant.items.push_back(*std::move(value));
    }
    return constant;
  }
  if (const auto* object = As<ObjectLiteral>(node); object != nullptr) {
    Constant constant;
    constant.kind = Constant::Kind::kObject;
    for (const auto& [key, item] : object->pairs) {
      if (const Spread* spread = As<Spread>(item.get()); spread != nullptr) {
        std::optional<Constant> held =
            ConstantValue(spread->value.get(), lookup);
        if (!held.has_value() || held->kind != Constant::Kind::kObject) {
          return std::nullopt;
        }
        for (auto& [inner_key, inner] : held->pairs) {
          SetPair(constant, inner_key, std::move(inner));
        }
        continue;
      }
      std::optional<Constant> value = ConstantValue(item.get(), lookup);
      if (!value.has_value()) {
        return std::nullopt;
      }
      SetPair(constant, key, *std::move(value));
    }
    return constant;
  }
  return std::nullopt;
}

// Node kinds are the type tags for these hot-path downcasts.
// NOLINTBEGIN(cppcoreguidelines-pro-type-static-cast-downcast)
void VisitChildren(const Node& node,
                   const std::function<void(const Node&)>& visit) {
  // One child, when there is one. Every field below is optional in practice --
  // the parser leaves a hole where it could not read a value.
  const auto one = [&](const auto& child) {
    if (child != nullptr) {
      visit(*child);
    }
  };
  const auto all = [&](const auto& children) {
    for (const auto& child : children) {
      one(child);
    }
  };

  const std::vector<Word>* dependencies = nullptr;
  if (const auto* value = As<Block>(&node); value != nullptr) {
    dependencies = &value->after;
  }
  if (const auto* value = As<CallModifiers>(&node); value != nullptr) {
    dependencies = &value->after;
  }
  if (const auto* value = As<Pipe>(&node); value != nullptr) {
    dependencies = &value->after;
  }
  if (const auto* value = As<Skip>(&node); value != nullptr) {
    dependencies = &value->after;
  }
  if (const auto* value = As<Wait>(&node); value != nullptr) {
    dependencies = &value->after;
  }
  if (const auto* value = As<Close>(&node); value != nullptr) {
    dependencies = &value->after;
  }
  if (const auto* value = As<Cancel>(&node); value != nullptr) {
    dependencies = &value->after;
  }
  if (const auto* value = As<Abort>(&node); value != nullptr) {
    dependencies = &value->after;
  }
  if (const auto* value = As<Fail>(&node); value != nullptr) {
    dependencies = &value->after;
  }
  if (const auto* value = As<Log>(&node); value != nullptr) {
    dependencies = &value->after;
  }
  if (const auto* value = As<ForEach>(&node); value != nullptr) {
    dependencies = &value->after;
  }
  if (const auto* value = As<Repeat>(&node); value != nullptr) {
    dependencies = &value->after;
  }
  if (dependencies != nullptr) {
    for (const auto& word : *dependencies) {
      if (word.expression != nullptr) {
        visit(*word.expression);
      }
    }
  }
  if (const auto* cancel = As<Cancel>(&node);
      cancel != nullptr && cancel->name.expression != nullptr) {
    visit(*cancel->name.expression);
  }
  switch (node.kind) {
    case NodeKind::kError:
    case NodeKind::kLiteral:
    case NodeKind::kIt:
    case NodeKind::kDiscard:
    case NodeKind::kName:
    case NodeKind::kCancel:
      return;
    case NodeKind::kListLiteral:
      all(static_cast<const ListLiteral&>(node).items);
      return;
    case NodeKind::kObjectLiteral:
      for (const auto& [key, value] :
           static_cast<const ObjectLiteral&>(node).pairs) {
        one(value);
      }
      return;
    case NodeKind::kSpread:
      one(static_cast<const Spread&>(node).value);
      return;
    case NodeKind::kAttr:
      one(static_cast<const Attr&>(node).base);
      return;
    case NodeKind::kIndex: {
      const auto& index = static_cast<const Index&>(node);
      one(index.base);
      one(index.index);
      return;
    }
    case NodeKind::kBuiltin:
      all(static_cast<const Builtin&>(node).args);
      return;
    case NodeKind::kZip:
      all(static_cast<const Zip&>(node).sources);
      return;
    case NodeKind::kTypedValue:
      one(static_cast<const TypedValue&>(node).value);
      return;
    case NodeKind::kUnary:
      one(static_cast<const Unary&>(node).operand);
      return;
    case NodeKind::kBinary: {
      const auto& binary = static_cast<const Binary&>(node);
      one(binary.left);
      one(binary.right);
      return;
    }
    case NodeKind::kStage: {
      const auto& stage = static_cast<const Stage&>(node);
      one(stage.argument);
      one(stage.parallel_expression);
      one(stage.context_before);
      one(stage.context_after);
      one(stage.context_base);
      all(stage.log.arguments);
      return;
    }
    case NodeKind::kPipeline: {
      const auto& pipeline = static_cast<const Pipeline&>(node);
      one(pipeline.source);
      for (const StagePtr& stage : pipeline.stages) {
        if (stage != nullptr) {
          visit(*stage);
        }
      }
      return;
    }
    case NodeKind::kOutcome:
      one(static_cast<const Outcome&>(node).subject);
      return;
    case NodeKind::kActionId:
      one(static_cast<const ActionId&>(node).subject);
      return;
    case NodeKind::kPipelineValue: {
      const PipelinePtr& pipeline =
          static_cast<const PipelineValue&>(node).pipeline;
      if (pipeline != nullptr) {
        visit(*pipeline);
      }
      return;
    }
    case NodeKind::kCallModifiers: {
      const auto& modifiers = static_cast<const CallModifiers&>(node);
      for (const auto& [name, value] : modifiers.headers) {
        one(value);
      }
      one(modifiers.action_id);
      one(modifiers.id_into);
      one(modifiers.deadline);
      one(modifiers.timeout_expression);
      return;
    }
    case NodeKind::kCallExpression: {
      const auto& call = static_cast<const CallExpression&>(node);
      for (const auto& suffix : call.target_suffixes) {
        one(suffix.index);
      }
      for (const CallExpression::Argument& argument : call.args) {
        if (argument.pipeline != nullptr) {
          visit(*argument.pipeline);
        }
      }
      if (call.modifiers != nullptr) {
        visit(*call.modifiers);
      }
      return;
    }
    case NodeKind::kBind:
      one(static_cast<const Bind&>(node).value);
      return;

    case NodeKind::kBlock:
      all(static_cast<const Block&>(node).body);
      return;
    case NodeKind::kCallStatement: {
      const CallExpressionPtr& call =
          static_cast<const CallStatement&>(node).call;
      if (call != nullptr) {
        visit(*call);
      }
      return;
    }
    case NodeKind::kPipe: {
      const auto& pipe = static_cast<const Pipe&>(node);
      if (pipe.pipeline != nullptr) {
        visit(*pipe.pipeline);
      }
      all(pipe.targets);
      return;
    }
    case NodeKind::kSkip: {
      for (const SkipTarget& target : static_cast<const Skip&>(node).targets) {
        if (target.pipeline != nullptr) {
          visit(*target.pipeline);
        }
      }
      return;
    }
    case NodeKind::kWait:
      one(static_cast<const Wait&>(node).subject);
      one(static_cast<const Wait&>(node).deadline);
      one(static_cast<const Wait&>(node).timeout_expression);
      all(static_cast<const Wait&>(node).subjects);
      all(static_cast<const Wait&>(node).targets);
      return;
    case NodeKind::kClose:
      one(static_cast<const Close&>(node).target);
      return;
    case NodeKind::kAbort: {
      const auto& abort = static_cast<const Abort&>(node);
      one(abort.target);
      one(abort.code);
      one(abort.message);
      return;
    }
    case NodeKind::kFail: {
      const auto& fail = static_cast<const Fail&>(node);
      one(fail.code);
      one(fail.message);
      return;
    }
    case NodeKind::kLog:
      all(static_cast<const Log&>(node).tail.arguments);
      return;
    case NodeKind::kForEach: {
      const auto& loop = static_cast<const ForEach&>(node);
      one(loop.parallel_expression);
      if (loop.pipeline != nullptr) {
        visit(*loop.pipeline);
      }
      all(loop.body);
      one(loop.termination);
      return;
    }
    case NodeKind::kRepeat: {
      const auto& repeat = static_cast<const Repeat&>(node);
      one(repeat.start);
      one(repeat.max_source);
      all(repeat.body);
      one(repeat.termination);
      return;
    }
    case NodeKind::kCarry: {
      const PipelinePtr& pipeline = static_cast<const Carry&>(node).pipeline;
      if (pipeline != nullptr) {
        visit(*pipeline);
      }
      return;
    }
    case NodeKind::kUntil:
      one(static_cast<const Until&>(node).condition);
      return;
    case NodeKind::kIf: {
      const auto& branch = static_cast<const If&>(node);
      one(branch.condition);
      all(branch.then_body);
      all(branch.else_body);
      return;
    }
    case NodeKind::kNodes:
      all(static_cast<const Nodes&>(node).body);
      return;
    case NodeKind::kNodeExpression:
      one(static_cast<const NodeExpression&>(node).id);
      return;
    case NodeKind::kPortDeclaration:
      return;
    case NodeKind::kHeaderDeclaration:
      one(static_cast<const HeaderDeclaration&>(node).default_source);
      return;
    case NodeKind::kFieldDeclaration: {
      const auto& field = static_cast<const FieldDeclaration&>(node);
      one(field.minimum_source);
      one(field.maximum_source);
      one(field.pattern_source);
      one(field.enumeration_source);
      one(field.default_source);
      return;
    }
    case NodeKind::kFlowDeclaration: {
      const auto& flow = static_cast<const FlowDeclaration&>(node);
      for (const PortDeclarationPtr& port : flow.ports) {
        if (port != nullptr) {
          visit(*port);
        }
      }
      for (const HeaderDeclarationPtr& header : flow.headers) {
        if (header != nullptr) {
          visit(*header);
        }
      }
      all(flow.declarations);
      all(flow.structs);
      all(flow.body);
      return;
    }
    case NodeKind::kDtoDeclaration:
      for (const FieldDeclarationPtr& field :
           static_cast<const DtoDeclaration&>(node).fields) {
        if (field != nullptr) {
          visit(*field);
        }
      }
      return;
  }
}

// NOLINTEND(cppcoreguidelines-pro-type-static-cast-downcast)

void VisitSubtree(const Node& node,
                  const std::function<void(const Node&)>& visit) {
  std::vector<const Node*> pending{&node};
  while (!pending.empty()) {
    const Node* one = pending.back();
    pending.pop_back();
    visit(*one);
    VisitChildren(*one,
                  [&pending](const Node& child) { pending.push_back(&child); });
  }
}

std::optional<std::string> DottedName(const Node* node) {
  std::vector<std::string> parts;
  while (const Attr* attr = As<Attr>(node)) {
    if (attr->optional) {
      return std::nullopt;
    }
    parts.push_back(attr->name);
    node = attr->base.get();
  }
  const Name* name = As<Name>(node);
  if (name == nullptr) {
    return std::nullopt;
  }
  parts.push_back(name->name);
  std::reverse(parts.begin(), parts.end());
  return absl::StrJoin(parts, ".");
}

void VisitMutableSubtree(Node& node, const std::function<void(Node&)>& visit) {
  VisitSubtree(node,
               [&](const Node& child) { visit(const_cast<Node&>(child)); });
}

}  // namespace a11::flow::syntax
