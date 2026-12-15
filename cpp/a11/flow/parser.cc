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

#include "a11/flow/parser.h"

#include <algorithm>
#include <cstddef>
#include <initializer_list>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <absl/strings/str_cat.h>
#include <absl/strings/str_join.h>
#include <absl/types/span.h>

#include "a11/flow/diagnostic.h"
#include "a11/flow/lexer.h"
#include "a11/flow/regex_literal.h"
#include "a11/flow/syntax.h"
#include "a11/flow/token.h"
#include "a11/flow/vocabulary.h"
#include "a11/internal/regex.h"

namespace a11::flow {
namespace {

using syntax::Location;
using syntax::Node;
using syntax::NodePtr;
using syntax::Word;

/// Quotes text for diagnostics, escaping control characters.
std::string Quoted(std::string_view text) {
  std::string quoted;
  quoted.reserve(text.size() + 2);
  quoted.push_back('\'');
  for (const char letter : text) {
    switch (letter) {
      case '\n':
        quoted += "\\n";
        break;
      case '\t':
        quoted += "\\t";
        break;
      case '\r':
        quoted += "\\r";
        break;
      case '\'':
        quoted += "\\'";
        break;
      case '\\':
        quoted += "\\\\";
        break;
      default:
        quoted.push_back(letter);
        break;
    }
  }
  quoted.push_back('\'');
  return quoted;
}

/// The words the grammar reads as opening a statement rather than naming one.
bool OpensStatementWord(std::string_view canonical) {
  return vocabulary::StatementWords().contains(canonical);
}

/// Recursive descent over one token stream with diagnostic recovery.
class ParserImpl {
 public:
  ParserImpl(std::string_view source, absl::Span<const Token> tokens,
             std::vector<Diagnostic> diagnostics, CompilationLimits limits,
             CompilationBudget* budget)
      : lines_(source),
        limits_(limits),
        local_budget_(limits),
        budget_(budget == nullptr ? &local_budget_ : budget) {
    result_.diagnostics = std::move(diagnostics);
    // A parser has no use for comments, and stepping over them here rather than
    // at every lookahead is what lets one lex serve a highlighter and a parser
    // both.
    tokens_.reserve(tokens.size());
    for (const Token& token : tokens) {
      if (token.kind != TokenKind::kComment) {
        tokens_.push_back(token);
      }
    }
    if (tokens_.empty() || tokens_.back().kind != TokenKind::kEnd) {
      Token end;
      end.kind = TokenKind::kEnd;
      end.start = source.size();
      end.end = source.size();
      tokens_.push_back(end);
    }
  }

  ParseResult Run() {
    ParseProgram();
    // Recorded as they were read, which is source order for everything but a
    // nested literal; sorted so a consumer can binary-search.
    std::sort(result_.value_braces.begin(), result_.value_braces.end());
    std::sort(result_.tagged_braces.begin(), result_.tagged_braces.end());
    return std::move(result_);
  }

  absl::StatusOr<syntax::TypeExpression> RunType() {
    auto type = ParseType();
    Expect(TokenKind::kEnd, "the end of the type");
    if (const auto* error = result_.FirstError(); error != nullptr) {
      return absl::InvalidArgumentError(error->message);
    }
    return type;
  }

 private:
  // -- token helpers ---------------------------------------------------------

  [[nodiscard]] size_t TokenIndex(size_t offset = 0) const {
    size_t at = position_;
    if (brackets_ == 0) {
      return std::min(at + offset, tokens_.size() - 1);
    }
    for (;;) {
      while (tokens_[at].kind == TokenKind::kNewline) {
        ++at;
      }
      if (offset == 0 || at == tokens_.size() - 1) {
        return at;
      }
      --offset;
      ++at;
    }
  }

  [[nodiscard]] const Token& Current() const { return tokens_[TokenIndex()]; }

  [[nodiscard]] const Token& Peek(size_t offset = 1) const {
    return tokens_[TokenIndex(offset)];
  }

  const Token& Advance() {
    position_ = TokenIndex();
    const Token& token = tokens_[position_];
    if (token.kind != TokenKind::kEnd) {
      ++position_;
      if (!budget_->Check()) {
        if (!reported_budget_) {
          reported_budget_ = true;
          Report("flow.form.resource-limit",
                 "Parsing exceeded the configured work or time limit.", token);
        }
        position_ = tokens_.size() - 1;
      }
    }
    return token;
  }

  [[nodiscard]] const Token& Following() const {
    const size_t ahead = NewlinesAhead(1);
    return Peek(ahead > 1 && StartsStatement(ahead) ? 1 : ahead);
  }

  [[nodiscard]] bool At(TokenKind kind) const { return Current().kind == kind; }

  /// The token at `offset` as a keyword, or `""` if it is not a word.
  ///
  /// A word written in one case throughout reads as its lower-case self, so
  /// `FOR` and `for` are the same keyword and `For` is a name.
  [[nodiscard]] std::string Keyword(size_t offset = 0) const {
    const Token& token = offset == 0 ? Current() : Peek(offset);
    if (!token.IsWord()) {
      return "";
    }
    return vocabulary::Canonical(token.text);
  }

  [[nodiscard]] bool AtWord(std::string_view word) const {
    return Current().IsWord() && Keyword() == word;
  }

  [[nodiscard]] bool AtWord(std::string_view first,
                            std::string_view second) const {
    if (!Current().IsWord()) {
      return false;
    }
    const std::string word = Keyword();
    return word == first || word == second;
  }

  void SkipNewlines() {
    while (tokens_[position_].kind == TokenKind::kNewline) {
      ++position_;
    }
  }

  void SkipTerminators() {
    while (At(TokenKind::kNewline) || At(TokenKind::kSemicolon)) {
      Advance();
    }
  }

  [[nodiscard]] size_t NewlinesAhead(size_t offset = 0) const {
    while (Peek(offset).kind == TokenKind::kNewline) {
      ++offset;
    }
    return offset;
  }

  [[nodiscard]] bool BlockAt(size_t offset) const {
    if (Peek(offset).kind != TokenKind::kLeftBrace) {
      return false;
    }
    size_t inner = NewlinesAhead(offset + 1);
    const auto kind = Peek(inner).kind;
    if (kind == TokenKind::kRightBrace || kind == TokenKind::kSpread) {
      return false;
    }
    if (kind == TokenKind::kString || kind == TokenKind::kWord) {
      do {
        inner = NewlinesAhead(inner + 1);
      } while (kind == TokenKind::kString &&
               Peek(inner).kind == TokenKind::kString);
      return Peek(inner).kind != TokenKind::kColon;
    }
    return true;
  }

  // Recognise statement heads and top-level transfer/binding punctuation.
  // Group contents do not participate in the enclosing statement boundary.
  [[nodiscard]] bool StartsStatement(size_t offset,
                                     bool needs_transfer = false) const {
    if (brackets_ > 0) {
      return false;
    }
    const auto& first = Peek(offset);
    switch (first.kind) {
      case TokenKind::kPipe:
      case TokenKind::kArrow:
      case TokenKind::kDot:
      case TokenKind::kPlus:
      case TokenKind::kEqual:
      case TokenKind::kCarry:
      case TokenKind::kColon:
      case TokenKind::kComma:
      case TokenKind::kScope:
      case TokenKind::kEqualEqual:
      case TokenKind::kBangEqual:
      case TokenKind::kLess:
      case TokenKind::kLessEqual:
      case TokenKind::kGreater:
      case TokenKind::kGreaterEqual:
        return false;
      default:
        break;
    }
    const auto word = Keyword(offset);
    const size_t second = NewlinesAhead(offset + 1);
    const auto next = Peek(second).kind;
    if (word == "else" &&
        (Keyword(second) == "if" || next == TokenKind::kLeftBrace)) {
      return false;
    }
    if (BlockAt(offset)) {
      return true;
    }
    const bool name_use =
        next == TokenKind::kArrow || next == TokenKind::kPipe ||
        next == TokenKind::kEqual || next == TokenKind::kCarry ||
        next == TokenKind::kDot || next == TokenKind::kScope ||
        next == TokenKind::kLeftBracket;
    const bool port = (word == "in" || word == "out") &&
                      Peek(second).IsWord() &&
                      Peek(NewlinesAhead(second + 1)).kind == TokenKind::kColon;
    if (!name_use && word != "after" &&
        (OpensStatementWord(word) || port ||
         (word == "header" && next == TokenKind::kString) || word == "struct" ||
         word == "flow" || word == "declare" || word == "import" ||
         word == "from" || word == "describe" || word == "mod" ||
         word == "export")) {
      return true;
    }
    const bool operand_after_name =
        first.IsWord() &&
        (Peek(second).IsWord() || next == TokenKind::kString ||
         next == TokenKind::kNumber || next == TokenKind::kDuration);
    int depth = 0;
    for (size_t at = offset;; ++at) {
      if (!budget_->Check()) {
        return true;
      }
      const auto kind = Peek(at).kind;
      if (kind == TokenKind::kEnd || kind == TokenKind::kSemicolon ||
          (depth == 0 && kind == TokenKind::kRightBrace)) {
        return false;
      }
      if (depth == 0) {
        if (kind == TokenKind::kEqual || kind == TokenKind::kCarry) {
          return true;
        }
        if (kind == TokenKind::kArrow) {
          return word == "id" || (!needs_transfer && !operand_after_name);
        }
        if (kind == TokenKind::kLeftBrace && word == "after") {
          return true;
        }
        if (kind == TokenKind::kNewline) {
          const size_t next_at = NewlinesAhead(at);
          const auto following = Peek(next_at).kind;
          const auto tail = Keyword(next_at);
          const auto after_tail = Peek(NewlinesAhead(next_at + 1)).kind;
          const bool stage_clause =
              tail == "failures" ? Keyword(NewlinesAhead(next_at + 1)) == "into"
                                 : vocabulary::ClauseWords().find(tail) !=
                                       vocabulary::ClauseWords().end();
          const bool clause = word != "after" &&
                              (stage_clause ||
                               vocabulary::ModifierWords().find(tail) !=
                                   vocabulary::ModifierWords().end() ||
                               vocabulary::BareStages().find(tail) !=
                                   vocabulary::BareStages().end()) &&
                              after_tail != TokenKind::kEqual &&
                              after_tail != TokenKind::kCarry;
          if (following != TokenKind::kPipe && following != TokenKind::kArrow &&
              Peek(at - 1).kind != TokenKind::kComma && !clause &&
              !(word == "after" && following == TokenKind::kLeftBrace)) {
            return false;
          }
          at = next_at - 1;
          continue;
        }
      }
      if (kind == TokenKind::kLeftParen || kind == TokenKind::kLeftBracket ||
          kind == TokenKind::kLeftBrace) {
        ++depth;
      } else if (kind == TokenKind::kRightParen ||
                 kind == TokenKind::kRightBracket ||
                 kind == TokenKind::kRightBrace) {
        if (depth == 0) {
          return false;
        }
        --depth;
      }
    }
  }

  template <typename Predicate>
  bool Continue(Predicate accepts) {
    const size_t ahead = NewlinesAhead();
    if (!accepts(ahead) ||
        (ahead > 0 && StartsStatement(ahead, required_transfer_))) {
      return false;
    }
    if (ahead > 0) {
      SkipNewlines();
    }
    return true;
  }

  bool ContinueToken(TokenKind kind) {
    return Continue([&](size_t at) { return Peek(at).kind == kind; });
  }

  bool ContinueWord(std::string_view word) {
    return Continue([&](size_t at) { return Keyword(at) == word; });
  }

  bool OptionalArgument() {
    return Continue([&](size_t at) {
      const auto& token = Peek(at);
      switch (token.kind) {
        case TokenKind::kWord:
          if (Keyword(at) == "failures") {
            return Keyword(NewlinesAhead(at + 1)) != "into";
          }
          return vocabulary::ClauseWords().find(Keyword(at)) ==
                     vocabulary::ClauseWords().end() &&
                 Keyword(at) != "after";
        case TokenKind::kString:
        case TokenKind::kNumber:
        case TokenKind::kDuration:
        case TokenKind::kLeftParen:
        case TokenKind::kLeftBracket:
        case TokenKind::kLeftBrace:
        case TokenKind::kScope:
          return true;
        default:
          return false;
      }
    });
  }

  bool AcceptToken(TokenKind kind) {
    if (!ContinueToken(kind)) {
      return false;
    }
    Advance();
    return true;
  }

  bool AcceptWord(std::string_view word) {
    if (!ContinueWord(word)) {
      return false;
    }
    Advance();
    return true;
  }

  /// What is actually here, for a message.
  [[nodiscard]] std::string Found() const {
    return Quoted(Current().text.empty() ? "end of file" : Current().text);
  }

  void Report(std::string_view code, std::string message, const Token& token,
              Severity severity = Severity::kError,
              Family family = Family::kSyntax) {
    Diagnostic diagnostic;
    diagnostic.code = std::string(code);
    diagnostic.severity = severity;
    diagnostic.family = family;
    diagnostic.message = std::move(message);
    diagnostic.range = lines_.Between(token.start, token.end);
    diagnostic.flow = flow_name_;
    result_.diagnostics.push_back(std::move(diagnostic));
  }

  void ReportHere(std::string_view code, std::string message,
                  Family family = Family::kSyntax) {
    Report(code, std::move(message), Current(), Severity::kError, family);
  }

  /// Require a token, or say what was wanted and leave the position alone.
  ///
  /// Not consuming on failure is deliberate: the token that is there belongs to
  /// whatever comes next, and eating it would turn one mistake into two.
  bool Expect(TokenKind kind, std::string_view what = "") {
    const size_t ahead = NewlinesAhead();
    if (Peek(ahead).kind == kind || !StartsStatement(ahead)) {
      SkipNewlines();
    }
    if (Current().kind == kind) {
      Advance();
      return true;
    }
    ReportHere("flow.syntax.unexpected",
               absl::StrCat("Expected ", what.empty() ? KindName(kind) : what,
                            ", found ", Found(), "."));
    return false;
  }

  bool ExpectWord(std::string_view word) {
    SkipNewlines();
    if (AtWord(word)) {
      Advance();
      return true;
    }
    ReportHere(
        "flow.syntax.unexpected",
        absl::StrCat("Expected ", Quoted(word), ", found ", Found(), "."));
    return false;
  }

  bool ExpectWord(std::string_view first, std::string_view second) {
    SkipNewlines();
    if (AtWord(first, second)) {
      Advance();
      return true;
    }
    ReportHere("flow.syntax.unexpected",
               absl::StrCat("Expected ", Quoted(first), " or ", Quoted(second),
                            ", found ", Found(), "."));
    return false;
  }

  /// A bare name, or an empty [Word] where there is none.
  Word ExpectName(std::string_view what = "a name") {
    SkipNewlines();
    if (!Current().IsWord()) {
      ReportHere("flow.syntax.unexpected",
                 absl::StrCat("Expected ", what, ", found ", Found(), "."));
      return Word{"", syntax::LocationOf(Current())};
    }
    const Token& token = Advance();
    return Word{std::string(token.text), syntax::LocationOf(token)};
  }

  /// Step to the end of the statement being read, and past it.
  ///
  /// The recovery point of the whole grammar, and it is the right one because
  /// the language is one statement per line: whatever went wrong, the next line
  /// is a statement again, so a mistake costs its own line and nothing more.
  void Recover() {
    while (!Current().EndsStatement()) {
      Advance();
    }
    if (At(TokenKind::kNewline) || At(TokenKind::kSemicolon)) {
      SkipTerminators();
    }
  }

  /// Require the end of a statement: a line break, a `}`, or the file.
  void EndStatement() {
    if (At(TokenKind::kNewline) || At(TokenKind::kSemicolon)) {
      SkipTerminators();
      return;
    }
    if (At(TokenKind::kRightBrace) || At(TokenKind::kEnd)) {
      return;
    }
    ReportHere("flow.syntax.statement-end",
               absl::StrCat("Unexpected ", Found(),
                            " after a complete statement; one statement per "
                            "line."));
    Recover();
  }

  template <typename T>
  std::unique_ptr<T> Make(const Token& token) {
    auto node = std::make_unique<T>();
    node->location = syntax::LocationOf(token);
    node->extent = node->location;
    return node;
  }

  /**
   * @brief How deep a document may nest before the parser stops descending.
   *
   * The parse is recursive descent, so the call depth follows the input's
   * nesting -- and A11 runs its work on pooled fibers whose stacks are fixed
   * and small (see thread/thread_pool.cc). Without a bound, `[[[[[...]]]]]` in
   * a file is a stack overflow rather than a diagnostic, and a flow can arrive
   * from anywhere: an editor buffer, a `scan` of a repository, a request.
   *
   * 128 is far past anything written by hand and far short of the smallest
   * fiber stack. Every walker downstream -- the resolver, the JSON emitters,
   * the formatter -- inherits the bound, because what they descend is the tree
   * this built.
   */
  int MaxNesting() const {
    return static_cast<int>(std::min<size_t>(limits_.max_nesting, 128));
  }

  /// Counts one level of descent, and gives it back on the way out.
  class Descent {
   public:
    explicit Descent(ParserImpl& parser) : parser_(&parser) {
      ++parser_->depth_;
    }

    ~Descent() { --parser_->depth_; }

    Descent(const Descent&) = delete;
    Descent& operator=(const Descent&) = delete;
    Descent(Descent&&) = delete;
    Descent& operator=(Descent&&) = delete;

   private:
    ParserImpl* absl_nonnull parser_;
  };

  /// Whether the parser has descended as far as it will go.
  ///
  /// Reports once per document: past the bound every construct would say the
  /// same thing, and a reader needs the first one.
  bool TooDeep() {
    if (depth_ <= MaxNesting()) {
      return false;
    }
    if (!reported_too_deep_) {
      reported_too_deep_ = true;
      Report("flow.syntax.nesting-too-deep",
             absl::StrCat("This nests more than ", MaxNesting(),
                          " levels deep, which is deeper than the language "
                          "reads. Give the inner part a name and refer to it."),
             Current());
    }
    return true;
  }

  NodePtr Bounded(NodePtr node) {
    std::vector<std::pair<const Node*, int>> pending{{node.get(), 1}};
    while (!pending.empty()) {
      const auto [current, depth] = pending.back();
      pending.pop_back();
      if (depth > MaxNesting()) {
        const int saved = depth_;
        depth_ = MaxNesting() + 1;
        TooDeep();
        depth_ = saved;
        return MakeError(Current(), "a less deeply nested expression");
      }
      syntax::VisitChildren(*current, [&](const Node& child) {
        pending.emplace_back(&child, depth + 1);
      });
    }
    return node;
  }

  /// A stand-in for a value that could not be read.
  NodePtr MakeError(const Token& token, std::string expected) {
    auto node = Make<syntax::ErrorNode>(token);
    node->expected = std::move(expected);
    return node;
  }

  // -- program ---------------------------------------------------------------

  void ParseProgram(bool nested = false, bool declarations_only = false) {
    const StatementBody statements(this);
    SkipTerminators();
    while (!At(TokenKind::kEnd) && !(nested && At(TokenKind::kRightBrace))) {
      const size_t before = position_;
      if (AtWord("import", "from")) {
        result_.imports.push_back(ParseImport());
        EndStatement();
        continue;
      }
      if (AtWord("export")) {
        const Token start = Advance();
        syntax::ExportDeclaration item;
        item.scope = module_scope_;
        item.symbol = ParseDottedName("an exported symbol");
        item.alias = AcceptWord("as") ? ExpectName("an export alias") : Word{};
        item.extent = syntax::LocationOf(start);
        item.extent.end = tokens_[position_ - 1].end;
        result_.exports.push_back(std::move(item));
        EndStatement();
        continue;
      }
      if (AtWord("const")) {
        const Token start = Advance();
        SkipNewlines();
        syntax::ConstDeclaration declaration;
        declaration.scope = module_scope_;
        if (Keyword(NewlinesAhead(1)) != "exported" &&
            OpensTypedBinding(/*allow_exported=*/true)) {
          declaration.type = ParseType();
        }
        declaration.name = ExpectName("a constant name");
        declaration.name.text = Qualify(declaration.name.text);
        declaration.exported = AcceptWord("exported");
        Expect(TokenKind::kEqual);
        SkipNewlines();
        declaration.value = ParseExpression();
        declaration.extent = syntax::LocationOf(start);
        declaration.extent.end = tokens_[position_ - 1].end;
        if (declarations_only) {
          Report("flow.form.declaration-body",
                 "A declared module cannot define a constant.", start,
                 Severity::kError, Family::kForm);
        }
        result_.constants.push_back(std::move(declaration));
        EndStatement();
        continue;
      }
      if (AtWord("struct") && Following().kind == TokenKind::kWord) {
        const Token& keyword = Advance();
        auto dto = ParseDto(keyword);
        dto->scope = module_scope_;
        dto->name.text = Qualify(dto->name.text);
        const auto separator = dto->name.text.rfind("::");
        if (separator != std::string::npos) {
          dto->scope = dto->name.text.substr(0, separator);
        }
        result_.dtos.push_back(std::move(dto));
        SkipTerminators();
        if (position_ == before) {
          Advance();
        }
        continue;
      }
      const bool interface_only = AcceptWord("declare");
      if (interface_only) {
        SkipNewlines();
      }
      if (AtWord("mod")) {
        const Token start = Advance();
        syntax::ModuleDeclaration module;
        module.name = ExpectName("a module name");
        if (module.name.text == "std") {
          Report("flow.name.taken", "The builtin 'std' module is reserved.",
                 start, Severity::kError, Family::kName);
        }
        module.name.text = Qualify(module.name.text);
        module.interface_only = interface_only;
        if (declarations_only && !interface_only) {
          Report("flow.form.declaration-body",
                 "A declared module contains explicitly declared modules.",
                 start, Severity::kError, Family::kForm);
        }
        module.exported = AcceptWord("exported");
        module.extent = syntax::LocationOf(start);
        if (interface_only) {
          module.extent.start = tokens_[before].start;
        }
        const auto owner = result_.modules.size();
        result_.modules.push_back(std::move(module));
        if (Expect(TokenKind::kLeftBrace)) {
          const auto outer = module_scope_;
          module_scope_ = result_.modules[owner].name.text;
          const Descent descent(*this);
          if (!TooDeep()) {
            ParseProgram(true, declarations_only || interface_only);
          } else {
            Recover();
          }
          Expect(TokenKind::kRightBrace);
          module_scope_ = outer;
        }
        result_.modules[owner].extent.end = tokens_[position_ - 1].end;
        SkipTerminators();
        continue;
      }
      if (!ExpectWord("flow")) {
        // Not a declaration at all. The line is skipped rather than read as
        // one, so a stray statement outside a flow costs one diagnostic.
        Recover();
        if (position_ == before) {
          Advance();
        }
        continue;
      }
      const Token& keyword = tokens_[position_ - 1];
      auto flow = ParseFlow(keyword, interface_only);
      flow->scope = module_scope_;
      if (flow->entry && !module_scope_.empty()) {
        Report("flow.form.declaration-body",
               "An entry flow belongs at the document root.", keyword,
               Severity::kError, Family::kForm);
      }
      if (declarations_only && !interface_only) {
        Report("flow.form.declaration-body",
               "A declared module contains contracts, not executable flows.",
               keyword, Severity::kError, Family::kForm);
      }
      if (!flow->entry) {
        flow->name.text = Qualify(flow->name.text);
        if (interface_only) {
          AddImplicitModules(flow->name);
        }
      }
      if (interface_only) {
        flow->extent.start = tokens_[before].start;
      }
      result_.flows.push_back(std::move(flow));
      SkipTerminators();
      if (position_ == before) {
        Advance();
      }
    }
    if (result_.flows.empty() && result_.dtos.empty() &&
        result_.constants.empty() && result_.imports.empty() &&
        result_.modules.empty()) {
      ReportHere("flow.syntax.unexpected",
                 "A flow file must declare at least one flow or struct.");
    }
  }

  std::string Qualify(std::string_view name) const {
    if (name.starts_with("::")) {
      return std::string(name.substr(2));
    }
    return module_scope_.empty() ? std::string(name)
                                 : absl::StrCat(module_scope_, "::", name);
  }

  void AddImplicitModules(const Word& name) {
    for (size_t at = name.text.find("::"); at != std::string::npos;
         at = name.text.find("::", at + 2)) {
      const auto prefix = name.text.substr(0, at);
      const bool present =
          std::any_of(result_.modules.begin(), result_.modules.end(),
                      [&](const auto& m) { return m.name.text == prefix; });
      if (!present) {
        syntax::ModuleDeclaration module;
        module.name = Word{prefix, name.location};
        module.interface_only = true;
        module.extent = name.location;
        result_.modules.push_back(std::move(module));
      }
    }
  }

  syntax::Import ParseImport() {
    const Token start = Advance();
    SkipNewlines();
    syntax::Import item;
    item.location = syntax::LocationOf(start);
    item.extent = item.location;
    item.scope = module_scope_;
    if (vocabulary::Canonical(start.text) == "import" &&
        At(TokenKind::kString)) {
      item.source_location = syntax::LocationOf(Current());
      item.source = std::string(Advance().string_value);
    } else if (vocabulary::Canonical(start.text) == "from") {
      item.source = ParseDottedName("a module namespace").text;
      item.namespace_source = true;
    } else {
      ReportHere("flow.syntax.unexpected", "Expected a module source string.");
    }
    item.selective = vocabulary::Canonical(start.text) == "from";
    if (item.selective) {
      ExpectWord("import");
      item.selection_start = tokens_[position_ - 1].end;
      do {
        SkipNewlines();
        syntax::ImportedSymbol symbol;
        if (At(TokenKind::kStar)) {
          const auto star = Advance();
          symbol.name = Word{"*", syntax::LocationOf(star)};
        } else {
          symbol.name = ParseDottedName("an imported symbol");
        }
        symbol.explicit_alias = AcceptWord("as");
        symbol.alias = symbol.explicit_alias ? ExpectName("a local symbol name")
                                             : symbol.name;
        item.symbols.push_back(std::move(symbol));
      } while (AcceptToken(TokenKind::kComma));
    } else {
      if (AcceptWord("as")) {
        item.explicit_alias = true;
        item.alias = ExpectName("a module namespace");
      } else {
        const size_t slash = item.source.find_last_of("/\\");
        std::string name =
            item.source.substr(slash == std::string::npos ? 0 : slash + 1);
        if (name.ends_with(".flow")) {
          name.resize(name.size() - 5);
        }
        item.alias = Word{name, item.source_location};
      }
      if (item.alias.text == "std" && item.source != "std") {
        Report("flow.name.taken", "Import this source with a non-'std' alias.",
               start, Severity::kError, Family::kName);
      }
    }
    item.exported = AcceptWord("exported");
    item.extent.end = tokens_[position_ - 1].end;
    return item;
  }

  // `struct Name { describe ".." field: type modifiers ".." ...
  /// `struct Name { describe ".."  field: type modifiers ".." ... }`.
  ///
  /// The body is fields and nothing else: a shape has no statements, so
  /// anything that is not a field is one diagnostic and one skipped line rather
  /// than a statement parse that would go badly wrong.
  syntax::DtoDeclarationPtr ParseDto(const Token& keyword) {
    const StatementBody statements(this);
    auto declaration = Make<syntax::DtoDeclaration>(keyword);
    declaration->name = ParseDottedName("a struct name");
    declaration->exported = AcceptWord("exported");
    while ((AtWord("exported", "private") || AtWord("export"))) {
      ReportHere("flow.form.declaration-attribute",
                 "Only one 'exported' attribute is allowed here.",
                 Family::kForm);
      Advance();
    }
    const std::string outer_flow = flow_name_;
    flow_name_ = declaration->name.text;
    if (!Expect(TokenKind::kLeftBrace)) {
      Recover();
      flow_name_ = outer_flow;
      return declaration;
    }
    SkipTerminators();
    while (!At(TokenKind::kRightBrace)) {
      if (At(TokenKind::kEnd)) {
        ReportHere("flow.syntax.unclosed",
                   absl::StrCat("Struct ", Quoted(declaration->name.text),
                                " is missing its closing '}'."));
        break;
      }
      const size_t before = position_;
      if (AtWord("describe") && DescribeFollows()) {
        Advance();
        declaration->description = ParseDescription();
      } else if (AtWord("import", "from") &&
                 Peek().kind == TokenKind::kString) {
        ReportHere("flow.form.import-context",
                   "A struct cannot contain imports.", Family::kForm);
        ParseImport();
      } else if (Current().IsWord() && Following().kind == TokenKind::kColon) {
        declaration->fields.push_back(ParseField());
      } else {
        ReportHere("flow.syntax.unexpected",
                   absl::StrCat("Expected a field ('name: type'), found ",
                                Found(), "."));
        Recover();
      }
      EndStatement();
      if (position_ == before) {
        Advance();
      }
    }
    AcceptToken(TokenKind::kRightBrace);
    declaration->extent = declaration->location;
    declaration->extent.end =
        At(TokenKind::kEnd) ? Current().end : tokens_[position_ - 1].end;
    flow_name_ = outer_flow;
    return declaration;
  }

  // `name: type [required] [unique] [a..b] [matching ".."] [one of [..]]
  // [default v] ["description"]`.
  /// `name: type [required] [unique] [a..b] [matching ".."] [one of [..]]
  ///  [default v] ["description"]`.
  ///
  /// The modifiers are read in a loop and their order checked against the
  /// vocabulary's, so the table says what the order is and this only enforces
  /// it. Out of order is a diagnostic and not a refusal: the field still means
  /// what it plainly says, and an editor should say so while it is being typed.
  syntax::FieldDeclarationPtr ParseField() {
    const Token& start = Current();
    auto field = Make<syntax::FieldDeclaration>(start);
    field->name = ExpectName("a field name");
    Expect(TokenKind::kColon);
    field->type = ParseType();

    int reached = -1;
    const auto ordered = [&](std::string_view modifier, const Token& at) {
      const absl::Span<const std::string_view> order =
          vocabulary::OrderedFieldModifiers();
      int rank = 0;
      for (size_t index = 0; index < order.size(); ++index) {
        if (order[index] == modifier) {
          rank = static_cast<int>(index);
        }
      }
      if (rank < reached) {
        // Reached at least one modifier to be out of order with, so the index
        // is not the initial -1.
        Report("flow.form.field-modifier-order",
               absl::StrCat(Quoted(modifier), " is written before ",
                            Quoted(order[static_cast<size_t>(reached)]),
                            "; a field's modifiers read ",
                            absl::StrJoin(order, ", "), "."),
               at, Severity::kWarning, Family::kForm);
      }
      reached = std::max(reached, rank);
    };

    while (true) {
      Continue([&](size_t at) {
        const auto word = Keyword(at);
        return vocabulary::FieldModifierWords().find(word) !=
                   vocabulary::FieldModifierWords().end() ||
               Peek(at).kind == TokenKind::kRange;
      });
      const Token& at = Current();
      bool named_range = false;
      if (Current().IsWord()) {
        size_t ahead = NewlinesAhead(1);
        while (Peek(ahead).kind == TokenKind::kScope &&
               Peek(NewlinesAhead(ahead + 1)).IsWord()) {
          ahead = NewlinesAhead(ahead + 2);
        }
        named_range = !vocabulary::FieldModifierWords().contains(Keyword()) &&
                      Peek(ahead).kind == TokenKind::kRange;
      }
      if (At(TokenKind::kRange) || At(TokenKind::kNumber) ||
          At(TokenKind::kDuration) || named_range) {
        if (!ParseFieldRange(*field)) {
          break;
        }
        continue;
      }
      if (!Current().IsWord()) {
        break;
      }
      const std::string word = Keyword();
      if (word == "required") {
        Advance();
        ordered("required", at);
        field->required = true;
        continue;
      }
      if (word == "unique") {
        Advance();
        ordered("unique", at);
        field->unique = true;
        continue;
      }
      if (word == "matching") {
        Advance();
        SkipNewlines();
        ordered("matching", at);
        if (At(TokenKind::kRegex)) {
          const Token& token = Advance();
          CheckRegex(token);
          const auto expression = RegexExpression(token.text);
          if (expression.ok()) {
            field->pattern = *expression;
            field->has_pattern = true;
          }
        } else if (At(TokenKind::kString) || At(TokenKind::kLeftParen)) {
          const Token& pattern_token = Current();
          field->pattern = ParseStringArgument();
          field->has_pattern = true;
          if (field->pattern.size() > 4096) {
            Report("flow.form.bad-pattern",
                   "A regex pattern exceeds 4096 bytes.", pattern_token,
                   Severity::kError, Family::kForm);
          } else {
            CheckRegexExpression(field->pattern, pattern_token);
          }
        } else if (Current().IsWord()) {
          const Token& pattern_token = Current();
          auto pattern = Make<syntax::Name>(pattern_token);
          pattern->name = ParseDottedName("a constant pattern name").text;
          field->pattern_source = std::move(pattern);
        } else {
          ReportHere("flow.syntax.unexpected",
                     absl::StrCat("Expected a regex literal or quoted pattern "
                                  "after 'matching', found ",
                                  Found(), "."));
        }
        continue;
      }
      if (word == "one" && Keyword(NewlinesAhead(1)) == "of") {
        Advance();
        ExpectWord("of");
        ordered("one of", at);
        ParseFieldEnumeration(*field);
        continue;
      }
      if (word == "default") {
        Advance();
        ordered("default", at);
        const DescriptionBoundary description(this);
        NodePtr value = ParseExpression();
        std::optional<syntax::Constant> constant =
            syntax::ConstantValue(value.get());
        if (constant.has_value()) {
          field->default_value = *std::move(constant);
          field->has_default = true;
        } else if (value->kind != syntax::NodeKind::kError) {
          field->default_source = std::move(value);
        }
        continue;
      }
      break;
    }
    field->description = ParseDescription();
    return field;
  }

  /// `1..200`, `1..`, `..200` -- read where a field's modifiers are.
  ///
  /// False when what is here turned out not to be a range after all, so the
  /// modifier loop can stop rather than spin.
  bool ParseFieldRange(syntax::FieldDeclaration& field) {
    const Token& start = Current();
    syntax::FieldRange range;
    if (!At(TokenKind::kRange)) {
      if (Current().IsWord()) {
        const Token& low = Current();
        auto name = Make<syntax::Name>(low);
        name->name = ParseDottedName("a constant range bound").text;
        field.minimum_source = std::move(name);
        range.has_minimum = true;
      } else {
        const Token& low = Advance();
        std::optional<syntax::Constant> minimum = BoundOf(low);
        if (!minimum.has_value()) {
          return false;
        }
        range.minimum = *std::move(minimum);
        range.has_minimum = true;
      }
      if (!At(TokenKind::kRange)) {
        Report("flow.syntax.unexpected",
               "Expected '..' after the lower bound to make a range.", start);
        return false;
      }
    }
    Expect(TokenKind::kRange);
    if (At(TokenKind::kNumber) || At(TokenKind::kDuration)) {
      const Token& high = Advance();
      std::optional<syntax::Constant> maximum = BoundOf(high);
      if (maximum.has_value()) {
        range.maximum = *std::move(maximum);
        range.has_maximum = true;
      }
    } else if (Current().IsWord() &&
               !vocabulary::FieldModifierWords().contains(Keyword())) {
      const Token& high = Current();
      auto name = Make<syntax::Name>(high);
      name->name = ParseDottedName("a constant range bound").text;
      field.maximum_source = std::move(name);
      range.has_maximum = true;
    }
    if (range.Empty()) {
      Report("flow.form.empty-range",
             "A range needs at least one bound: '1..', '..200', or '1..200'.",
             start, Severity::kError, Family::kForm);
      return true;
    }
    if (!field.range.Empty()) {
      Report("flow.form.repeated-modifier", "A field accepts one range.", start,
             Severity::kError, Family::kForm);
      return true;
    }
    field.range = std::move(range);
    return true;
  }

  /// The constant a range's bound is, or nothing where the token is not one.
  static std::optional<syntax::Constant> BoundOf(const Token& token) {
    if (token.kind == TokenKind::kDuration) {
      return syntax::Constant::Duration(token.duration);
    }
    if (token.kind != TokenKind::kNumber) {
      return std::nullopt;
    }
    return token.is_integer ? syntax::Constant::Integer(token.integer)
                            : syntax::Constant::Double(token.number);
  }

  void ParseFieldEnumeration(syntax::FieldDeclaration& field) {
    const Token& at = Current();
    NodePtr value = ParseExpression();
    std::optional<syntax::Constant> constant =
        syntax::ConstantValue(value.get());
    if (!constant.has_value()) {
      if (value->kind != syntax::NodeKind::kError) {
        field.enumeration_source = std::move(value);
      }
      return;
    }
    if (constant->kind != syntax::Constant::Kind::kList) {
      Report("flow.form.one-of-not-a-list",
             R"('one of' takes a list: write 'one of ["a", "b"]'.)", at,
             Severity::kError, Family::kForm);
      return;
    }
    field.enumeration = std::move(constant->items);
    field.has_enumeration = true;
    if (field.enumeration.empty()) {
      Report("flow.form.one-of-empty",
             "'one of' requires at least one allowed value.", at,
             Severity::kError, Family::kForm);
    }
  }

  syntax::FlowDeclarationPtr ParseFlow(const Token& keyword,
                                       bool interface_only = false) {
    const StatementBody statements(this);
    SkipNewlines();
    auto declaration = Make<syntax::FlowDeclaration>(keyword);
    Descent descent(*this);
    if (TooDeep()) {
      Recover();
      return declaration;
    }
    declaration->interface_only = interface_only;
    // `flow { ...
    if (At(TokenKind::kLeftBrace)) {
      declaration->entry = true;
      if (interface_only) {
        ReportHere("flow.form.declaration-body",
                   "A declared flow requires a name.", Family::kForm);
      }
      declaration->name.location = syntax::LocationOf(keyword);
    } else {
      declaration->name = ParseDottedName("a flow name");
      if (declaration->name.text.empty()) {
        ReportHere("flow.form.declaration-body",
                   "A named flow requires a nonempty name.", Family::kForm);
      }
    }
    declaration->exported = AcceptWord("exported");
    if (declaration->entry && declaration->exported) {
      ReportHere("flow.form.declaration-attribute",
                 "An entry flow cannot be exported.", Family::kForm);
    }
    while ((AtWord("exported", "private") || AtWord("export"))) {
      ReportHere("flow.form.declaration-attribute",
                 "Only one 'exported' attribute is allowed here.",
                 Family::kForm);
      Advance();
    }
    // The flow a diagnostic is in, for everything reported until this one ends.
    const std::string outer_flow = flow_name_;
    flow_name_ = declaration->name.text;
    if (!Expect(TokenKind::kLeftBrace)) {
      // Nothing to read the body out of. Give up on this declaration rather
      // than read the rest of the file as its statements.
      Recover();
      flow_name_ = outer_flow;
      return declaration;
    }
    SkipTerminators();
    while (!At(TokenKind::kRightBrace)) {
      if (At(TokenKind::kEnd)) {
        ReportHere("flow.syntax.unclosed",
                   declaration->entry
                       ? std::string("The entry flow is missing its closing "
                                     "'}'.")
                       : absl::StrCat("Flow ", Quoted(declaration->name.text),
                                      " is missing its closing '}'."));
        break;
      }
      const size_t before = position_;
      if (AtWord("describe") && DescribeFollows()) {
        Advance();
        declaration->description = ParseDescription();
      } else if (AtWord("in", "out") && Following().kind == TokenKind::kWord) {
        declaration->ports.push_back(ParsePort());
      } else if (AtWord("header") && Following().kind == TokenKind::kString) {
        declaration->headers.push_back(ParseHeader());
      } else if (AtWord("import", "from") && !interface_only) {
        declaration->imports.push_back(ParseImport());
      } else if (!interface_only && AtWord("declare") && Peek().IsWord() &&
                 vocabulary::Canonical(Peek().text) == "flow") {
        const auto start = Advance();
        if (ExpectWord("flow")) {
          auto nested = ParseFlow(tokens_[position_ - 1], true);
          nested->extent.start = start.start;
          if (nested->exported) {
            ReportHere("flow.form.declaration-attribute",
                       "A flow-local declaration cannot be exported. Move it "
                       "to module scope to export it.",
                       Family::kForm);
          }
          declaration->declarations.push_back(std::move(nested));
        }
      } else if (!interface_only && AtWord("struct") &&
                 Peek().kind == TokenKind::kWord) {
        const auto nested_keyword = Advance();
        auto nested = ParseDto(nested_keyword);
        if (nested->exported) {
          ReportHere("flow.form.declaration-attribute",
                     "A flow-local struct cannot be exported. Move it to "
                     "module scope to export it.",
                     Family::kForm);
        }
        declaration->structs.push_back(std::move(nested));
      } else if (!interface_only && AtWord("flow") &&
                 (Peek().IsWord() || Peek().kind == TokenKind::kString ||
                  Peek().kind == TokenKind::kLeftBrace)) {
        ReportHere("flow.form.declaration-body",
                   "Move this executable flow definition to module scope. "
                   "Only 'declare flow' and structs can be nested in a flow.",
                   Family::kForm);
        const auto nested_keyword = Advance();
        ParseFlow(nested_keyword);
      } else if (interface_only) {
        ReportHere("flow.form.declaration-body",
                   "A flow declaration must contain only descriptions, "
                   "headers, inputs, and outputs. Remove this statement, or "
                   "remove 'declare' to define an executable flow.",
                   Family::kForm);
        Recover();
      } else {
        declaration->body.push_back(ParseStatement());
      }
      EndStatement();
      if (position_ == before) {
        Advance();
      }
    }
    AcceptToken(TokenKind::kRightBrace);
    declaration->extent = declaration->location;
    declaration->extent.end =
        At(TokenKind::kEnd) ? Current().end : tokens_[position_ - 1].end;
    flow_name_ = outer_flow;
    return declaration;
  }

  syntax::PortDeclarationPtr ParsePort() {
    const Token& keyword = Current();
    const bool input = AtWord("in");
    Advance();
    auto port = Make<syntax::PortDeclaration>(keyword);
    port->direction =
        input ? syntax::PortDirection::kInput : syntax::PortDirection::kOutput;
    port->name = ExpectName("a port name");
    Expect(TokenKind::kColon);
    port->type = ParseType();

    // `stream` and `required` are what the port is like, not what its type is,
    // so they follow the type and may be written in either order. A port
    // carries one value unless it says otherwise, because most do.
    const std::string written = vocabulary::Canonical(port->type.name);
    if (!port->type.quoted && port->type.parameters.empty() &&
        vocabulary::PortModifierWords().contains(written)) {
      Report("flow.form.port-modifier-order",
             absl::StrCat(Quoted(port->type.name), " follows the type: write '",
                          port->name.text, ": TYPE ", port->type.name, "'."),
             TokenAt(port->type.location), Severity::kError, Family::kForm);
      if (written == "stream") {
        port->unary = false;
      } else {
        port->required = true;
      }
      if (Current().IsWord() || At(TokenKind::kString)) {
        port->type = ParseType();
      }
    }
    while (Continue([&](size_t at) {
      return Keyword(at) == "stream" || Keyword(at) == "required";
    })) {
      if (AcceptWord("stream")) {
        port->unary = false;
      } else if (AcceptWord("required")) {
        port->required = true;
      } else {
        break;
      }
    }
    port->description = ParseDescription();
    return port;
  }

  [[nodiscard]] bool DescribeFollows() const {
    return Peek(NewlinesAhead(1)).kind == TokenKind::kString;
  }

  std::string ParseDescription() {
    if (!ContinueToken(TokenKind::kString)) {
      return {};
    }
    return ParseStringRun();
  }

  std::string ParseStringRun() {
    std::string value(Advance().string_value);
    while (At(TokenKind::kString) ||
           (!description_boundary_ && ContinueToken(TokenKind::kString))) {
      absl::StrAppend(&value, Advance().string_value);
    }
    return value;
  }

  std::string ParseBytesRun() {
    std::string value(Advance().string_value);
    while (At(TokenKind::kBytes) || ContinueToken(TokenKind::kBytes)) {
      absl::StrAppend(&value, Advance().string_value);
    }
    return value;
  }

  // Literal-only arguments use grouping to separate concatenation from the
  // next argument or a declaration's description.
  std::string ParseStringArgument() {
    if (AcceptToken(TokenKind::kLeftParen)) {
      const Bracketed brackets(this);
      if (!At(TokenKind::kString)) {
        ReportHere("flow.syntax.unexpected", "Expected a quoted string.");
        return {};
      }
      auto value = ParseStringRun();
      Expect(TokenKind::kRightParen);
      return value;
    }
    return Advance().string_value;
  }

  /// A qualified type name, its generic arguments, or a quoted MIME type.
  syntax::TypeExpression ParseType() {
    SkipNewlines();
    const Descent descent(*this);
    syntax::TypeExpression type;
    if (TooDeep()) {
      Recover();
      type.name = "any";
      return type;
    }
    type.location = syntax::LocationOf(Current());
    if (At(TokenKind::kString)) {
      type.name = std::string(Advance().string_value);
      type.quoted = true;
      return type;
    }
    const auto name = ParseDottedName("a port type");
    type.name = name.text;
    if (!name.Empty()) {
      type.location = name.location;
    }
    // Brackets with something inside them are the parameters a generic type is
    // given; empty ones are the `T[]` sugar, and are read by the loop below.
    if (ContinueToken(TokenKind::kLeftBracket) &&
        Peek(NewlinesAhead(1)).kind != TokenKind::kRightBracket) {
      Advance();
      const Bracketed brackets(this);
      while (true) {
        type.parameters.push_back(ParseType());
        if (!AcceptToken(TokenKind::kComma)) {
          break;
        }
      }
      Expect(TokenKind::kRightBracket, "']' after the type parameters");
    }
    // `T[][]` is a list of lists, so the suffix is read in a loop rather than
    // once: each `[]` wraps what has been read so far.
    while (ContinueToken(TokenKind::kLeftBracket) &&
           Peek(NewlinesAhead(1)).kind == TokenKind::kRightBracket) {
      type = ArrayOf(std::move(type));
    }
    return type;
  }

  /// `T[]` -- the same type `list[T]` names, having eaten the brackets.
  ///
  /// Sugar rather than a second spelling in the tree: everything downstream
  /// sees a `list`, so nothing but the formatter has to know both ways of
  /// writing it. `sugared` is what tells the formatter to write it back the way
  /// it was.
  syntax::TypeExpression ArrayOf(syntax::TypeExpression element) {
    Advance();
    SkipNewlines();
    const Token& closing = Advance();
    syntax::TypeExpression list;
    list.location = element.location;
    list.location.end = closing.end;
    list.name = "list";
    list.sugared = true;
    list.parameters.push_back(std::move(element));
    return list;
  }

  syntax::HeaderDeclarationPtr ParseHeader() {
    const Token& keyword = Current();
    ExpectWord("header");
    SkipNewlines();
    auto header = Make<syntax::HeaderDeclaration>(keyword);
    if (At(TokenKind::kString)) {
      header->name = std::string(Advance().string_value);
    } else {
      ReportHere("flow.syntax.unexpected",
                 absl::StrCat("Expected a header name, found ", Found(), "."));
    }
    std::string alias = header->name;
    for (char& letter : alias) {
      if (letter == '-' || letter == '.') {
        letter = '_';
      }
    }
    header->alias = Word{alias, syntax::LocationOf(keyword)};
    if (AcceptWord("as")) {
      header->alias = ExpectName("a header alias");
    }
    if (AcceptWord("default")) {
      const DescriptionBoundary description(this);
      NodePtr value = ParseExpression();
      std::optional<syntax::Constant> constant =
          syntax::ConstantValue(value.get());
      if (constant.has_value()) {
        header->default_value = *std::move(constant);
        header->has_default = true;
      } else if (value->kind != syntax::NodeKind::kError) {
        header->default_source = std::move(value);
      }
    }
    header->description = ParseDescription();
    return header;
  }

  // -- statements ------------------------------------------------------------

  std::vector<NodePtr> ParseBlock() {
    const StatementBody statements(this);
    std::vector<NodePtr> body;
    if (!Expect(TokenKind::kLeftBrace)) {
      return body;
    }
    SkipTerminators();
    while (!At(TokenKind::kRightBrace)) {
      if (At(TokenKind::kEnd)) {
        ReportHere("flow.syntax.unclosed", "Missing '}'.");
        return body;
      }
      const size_t before = position_;
      body.push_back(ParseStatement());
      EndStatement();
      if (position_ == before) {
        Advance();
      }
    }
    Advance();
    return body;
  }

  [[nodiscard]] bool OpensBlock() const { return BlockAt(0); }

  /// `{ ... }` as a statement, with `try` already read where it was written.
  NodePtr ParseBlockStatement(const Token& opener, bool tolerant) {
    auto block = Make<syntax::Block>(opener);
    block->tolerant = tolerant;
    block->body = ParseBlock();
    return block;
  }

  NodePtr ParseAfterBlock(const Token& opener, bool tolerant = false) {
    auto block = Make<syntax::Block>(opener);
    block->tolerant = tolerant;
    {
      const BlockHeader header(this);
      ExpectWord("after");
      SkipNewlines();
      do {
        if (At(TokenKind::kLeftBrace) || Current().EndsStatement()) {
          ReportHere(
              "flow.syntax.unexpected",
              "Name a completion subject before the 'after' block body.");
          break;
        }
        block->after.push_back(ParseCompletionSubject());
        if (!AcceptToken(TokenKind::kComma)) {
          break;
        }
        SkipNewlines();
      } while (true);
    }
    SkipNewlines();
    block->body = ParseBlock();
    return block;
  }

  /// Whether a statement-opening word is used as a keyword here.
  [[nodiscard]] bool OpensStatement(std::string_view word) const {
    if (!OpensStatementWord(word)) {
      return false;
    }
    // `skip -> out` and `wait | count -> n` treat the word as a name.
    switch (Following().kind) {
      case TokenKind::kArrow:
      case TokenKind::kPipe:
      case TokenKind::kEqual:
      case TokenKind::kCarry:
      case TokenKind::kDot:
      case TokenKind::kLeftBracket:
        return false;
      default:
        return true;
    }
  }

  bool OpensTypedBinding(bool allow_exported = false) const {
    size_t at = 0;
    const auto step = [&] {
      at = NewlinesAhead(at + 1);
    };
    if (Peek(at).kind == TokenKind::kScope) {
      step();
    }
    if (!Peek(at).IsWord()) {
      return false;
    }
    step();
    while (Peek(at).kind == TokenKind::kScope) {
      step();
      if (!Peek(at).IsWord()) {
        return false;
      }
      step();
    }
    while (Peek(at).kind == TokenKind::kLeftBracket) {
      int depth = 0;
      do {
        if (!budget_->Check() || Peek(at).kind == TokenKind::kSemicolon ||
            Peek(at).kind == TokenKind::kEnd) {
          return false;
        }
        depth += Peek(at).kind == TokenKind::kLeftBracket;
        depth -= Peek(at).kind == TokenKind::kRightBracket;
        step();
      } while (depth > 0);
    }
    if (!Peek(at).IsWord()) {
      return false;
    }
    step();
    while (Peek(at).kind == TokenKind::kComma) {
      step();
      if (!Peek(at).IsWord()) {
        return false;
      }
      step();
    }
    if (allow_exported && Keyword(at) == "exported") {
      at = NewlinesAhead(at + 1);
    }
    return Peek(at).kind == TokenKind::kEqual;
  }

  NodePtr ParseStatement() {
    const Descent descent(*this);
    if (TooDeep()) {
      // Past the bound nothing more can be read, and the caller's loop needs a
      // token consumed or it spins.
      Advance();
      return MakeError(Current(), "a statement");
    }
    const Token& keyword = Current();
    if (AtWord("import", "from") && Peek().kind == TokenKind::kString) {
      ReportHere("flow.form.import-context",
                 "Imports belong at module scope or directly inside an "
                 "implemented flow.",
                 Family::kForm);
      ParseImport();
      return MakeError(keyword, "an executable statement");
    }
    if (keyword.IsWord()) {
      const std::string word = Keyword();
      if (OpensStatement(word)) {
        if (word == "after") {
          return ParseAfterBlock(keyword);
        }
        if (word == "run" || word == "call" || word == "try") {
          if (word == "try" && Peek().IsWord() &&
              vocabulary::Canonical(Peek().text) == "after") {
            Advance();
            return ParseAfterBlock(keyword, true);
          }
          if (word == "try" && Peek().kind == TokenKind::kLeftBrace) {
            Advance();
            return ParseBlockStatement(keyword, /*tolerant=*/true);
          }
          if (word == "try" && !NextWordIsCallVerb()) {
            Advance();
            return ParsePipeStatement(keyword, /*tolerant=*/true);
          }
          auto call = ParseCall();
          if (ContinueToken(TokenKind::kPipe) ||
              ContinueToken(TokenKind::kArrow)) {
            auto pipeline = Make<syntax::Pipeline>(keyword);
            pipeline->source = std::move(call);
            ParsePipelineTail(*pipeline);
            pipeline->extent.end = tokens_[position_ - 1].end;
            return ParsePipeStatement(keyword, false, std::move(pipeline));
          }
          auto statement = Make<syntax::CallStatement>(keyword);
          statement->call = std::move(call);
          return statement;
        }
        if (word == "skip") {
          Advance();
          return ParseSkip(keyword);
        }
        if (word == "wait") {
          Advance();
          auto wait_node = ParseWaitSubject(keyword, false);
          auto* wait = wait_node.get();
          // `wait first of a, b -> n` writes the winner's number, exactly as a
          // pipe writes a value. Only a race has one to write.
          ContinueToken(TokenKind::kArrow);
          if (AcceptToken(TokenKind::kArrow)) {
            wait->targets.push_back(ParseReference());
            while (AcceptToken(TokenKind::kComma)) {
              SkipNewlines();
              wait->targets.push_back(ParseReference());
            }
          }
          wait->after = ParseAfter();
          if (wait->scope_barrier &&
              (!wait->after.empty() || !wait->targets.empty())) {
            Report("flow.form.scope-barrier",
                   "Bare 'wait all' accepts no modifiers or result binding.",
                   keyword, Severity::kError, Family::kForm);
          }
          return wait_node;
        }
        if (word == "close") {
          Advance();
          auto drain = Make<syntax::Close>(keyword);
          drain->target = ParseReference();
          drain->after = ParseAfter();
          return drain;
        }
        if (word == "cancel") {
          Advance();
          auto cancel = Make<syntax::Cancel>(keyword);
          cancel->name = ParseCompletionSubject();
          cancel->after = ParseAfter();
          return cancel;
        }
        if (word == "fail") {
          Advance();
          return ParseFail(keyword);
        }
        if (word == "abort") {
          Advance();
          auto abort = Make<syntax::Abort>(keyword);
          abort->target = ParseReference();
          // The same tail `fail` takes, because it is the same question: which
          // status, and what to say about it.
          if (OptionalArgument()) {
            abort->code = ParseNestedExpression(
                "a statement value",
                {TokenKind::kNewline, TokenKind::kSemicolon,
                 TokenKind::kRightBrace, TokenKind::kEnd});
          }
          if (OptionalArgument()) {
            abort->message = ParseNestedExpression(
                "a statement value",
                {TokenKind::kNewline, TokenKind::kSemicolon,
                 TokenKind::kRightBrace, TokenKind::kEnd});
          }
          abort->after = ParseAfter();
          return abort;
        }
        if (word == "log" || word == "logf") {
          Advance();
          auto log = Make<syntax::Log>(keyword);
          log->tail = ParseLogTail(/*formatted=*/word == "logf",
                                   /*in_stage=*/false);
          log->after = ParseAfter();
          return log;
        }
        if (word == "for") {
          return ParseForEach();
        }
        if (word == "repeat") {
          return ParseRepeat();
        }
        if (word == "if") {
          return ParseIf();
        }
        if (word == "nodes") {
          Advance();
          auto nodes = Make<syntax::Nodes>(keyword);
          nodes->name = ExpectName("a node map name");
          if (ContinueToken(TokenKind::kLeftBrace)) {
            nodes->has_body = true;
            nodes->body = ParseBlock();
          }
          return nodes;
        }
      }

      const bool constant = word == "const";
      if (constant) {
        Advance();
        SkipNewlines();
      }
      const bool typed_binding = OpensTypedBinding();
      if (constant || typed_binding || Following().kind == TokenKind::kEqual ||
          Following().kind == TokenKind::kComma) {
        auto bind = Make<syntax::Bind>(keyword);
        bind->constant = constant;
        if (typed_binding) {
          bind->type = ParseType();
        }
        bind->name = ExpectName("a variable name");
        while (AcceptToken(TokenKind::kComma)) {
          bind->names.push_back(ExpectName("a variable name"));
        }
        Expect(TokenKind::kEqual);
        SkipNewlines();
        if (AtWord("wait", "close") || AtWord("for", "repeat") ||
            AtWord("after")) {
          // A loop, bound to a name, reads as its own outcome -- the same thing
          // a bound `wait`/`close`/block does, so it takes the same route.
          bind->value = ParseStatement();
        } else if (AtWord("try") && Peek().kind != TokenKind::kLeftBrace &&
                   !NextWordIsCallVerb() && Keyword(1) != "take") {
          // `p = try src -> dest`: the name reads how the pipe went, which is
          // the only way a tolerated failure is anything but silence.
          bind->value = ParseStatement();
        } else if (OpensBlock() ||
                   (AtWord("try") && Peek().kind == TokenKind::kLeftBrace)) {
          // Empty braces bind a block; an arrow or stage after them makes
          // them an empty record source instead.
          const Token& opener = Current();
          const bool tolerant = AcceptWord("try");
          bind->value = ParseBlockStatement(opener, tolerant);
        } else {
          const Token source = Current();
          auto pipeline = ParsePipeline();
          if (ContinueToken(TokenKind::kArrow)) {
            bind->value =
                ParsePipeStatement(source, false, std::move(pipeline));
          } else {
            if (const auto* name =
                    syntax::As<syntax::Name>(pipeline->source.get());
                name != nullptr &&
                vocabulary::Canonical(name->name) == "node") {
              ReportNodeParentheses(source);
            }
            if (pipeline->stages.empty()) {
              bind->value = std::move(pipeline->source);
            } else {
              auto stream = Make<syntax::PipelineValue>(source);
              stream->pipeline = std::move(pipeline);
              bind->value = std::move(stream);
            }
          }
        }
        if (const auto* wait = syntax::As<syntax::Wait>(bind->value.get());
            wait != nullptr && wait->scope_barrier) {
          Report("flow.form.scope-barrier",
                 "Bare 'wait all' is a scope barrier, not a value.", keyword,
                 Severity::kError, Family::kForm);
        }
        if (bind->type.has_value() && bind->names.empty()) {
          auto typed = Make<syntax::TypedValue>(keyword);
          typed->type = *bind->type;
          typed->value = std::move(bind->value);
          bind->value = std::move(typed);
        }
        return bind;
      }

      if (Following().kind == TokenKind::kCarry) {
        auto carry = Make<syntax::Carry>(keyword);
        carry->name =
            Word{std::string(Advance().text), syntax::LocationOf(keyword)};
        Expect(TokenKind::kCarry);
        carry->pipeline = ParsePipeline();
        return carry;
      }
    }

    if (OpensBlock()) {
      return ParseBlockStatement(keyword, /*tolerant=*/false);
    }

    return ParsePipeStatement(keyword, /*tolerant=*/false);
  }

  /// `[try] source [| stage ..] -> dest[, dest ..] [after ..]`.
  ///
  /// One routine so the plain and the tolerated form cannot drift: `try` in
  /// front changes what a failure *means* and nothing about the grammar.
  NodePtr ParsePipeStatement(const Token& keyword, bool tolerant,
                             syntax::PipelinePtr pipeline = nullptr,
                             bool modifiers = true) {
    const Descent descent(*this);
    if (TooDeep()) {
      return MakeError(Current(), "a continuation destination");
    }
    auto pipe = Make<syntax::Pipe>(keyword);
    pipe->tolerant = tolerant;
    if (pipeline != nullptr) {
      pipe->pipeline = std::move(pipeline);
    } else {
      const RequiredTransfer required(this);
      pipe->pipeline = ParsePipeline();
    }
    ContinueToken(TokenKind::kArrow);
    if (!Expect(TokenKind::kArrow, "'->' and a destination port")) {
      return pipe;
    }
    const Token destination = Current();
    auto right = ParsePipeline();
    if (ContinueToken(TokenKind::kArrow)) {
      pipe->targets.push_back(
          ParsePipeStatement(destination, false, std::move(right), false));
    } else {
      if (!right->stages.empty()) {
        Report("flow.form.continuation-grouping",
               "A destination cannot be a pipeline. Group a source pipeline "
               "before its arrow.",
               destination, Severity::kError, Family::kForm);
      }
      pipe->targets.push_back(std::move(right->source));
      while (AcceptToken(TokenKind::kComma)) {
        SkipNewlines();
        pipe->targets.push_back(ParseReference());
      }
      if (At(TokenKind::kArrow)) {
        ReportHere("flow.form.continuation-grouping",
                   "An arrow after a broadcast is ambiguous. Group the "
                   "serial transfer and put the broadcast at its end.",
                   Family::kForm);
      }
    }
    if (modifiers) {
      pipe->after = ParseAfter();
    }
    pipe->extent.end = tokens_[position_ - 1].end;
    return pipe;
  }

  /// Whether the word after this one is `run` or `call`.
  ///
  /// Distinguishes `try run foo(..)` from `try foo.out -> dest`. This is not a
  /// "word followed by `(`" test: `try zip(a, b) -> dest` is a pipe whose
  /// source is a source word, and that heuristic would read it as a call.
  [[nodiscard]] bool NextWordIsCallVerb() const {
    const size_t offset = NewlinesAhead(1);
    const Token& token = Peek(offset);
    if (!token.IsWord()) {
      return false;
    }
    const std::string word = vocabulary::Canonical(token.text);
    return word == "run" || word == "call";
  }

  // `first of a, b` / `all of a, b`, with `wait` already read. One routine
  // because a race is written in two places -- at the head of a statement, and
  // where a value is expected -- and the two must not drift.
  /// `first of a, b` / `all of a, b`, with `wait` already read.
  ///
  /// One routine because a race is written in two places -- at the head of a
  /// statement, and where a value is expected -- and the two must not drift.
  std::unique_ptr<syntax::Wait> ParseWaitSubject(const Token& keyword,
                                                 bool value) {
    auto wait = Make<syntax::Wait>(keyword);
    SkipNewlines();
    if (AtWord("all") && !(Following().IsWord() &&
                           vocabulary::Canonical(Following().text) == "of")) {
      Advance();
      wait->scope_barrier = true;
      wait->extent.end = tokens_[position_ - 1].end;
      if (value) {
        Report("flow.form.scope-barrier",
               "Bare 'wait all' is a scope barrier, not a value.", keyword,
               Severity::kError, Family::kForm);
      }
    } else if ((AtWord("first") || AtWord("all")) && Following().IsWord() &&
               vocabulary::Canonical(Following().text) == "of") {
      wait->race = AtWord("first");
      Advance();
      ExpectWord("of");
      wait->subjects.push_back(ParseExpression());
      while (AcceptToken(TokenKind::kComma)) {
        SkipNewlines();
        wait->subjects.push_back(ParseExpression());
      }
      if (wait->subjects.size() < 2) {
        Report("flow.form.wait-of-one",
               "An explicit 'wait first/all of' expects several subjects.",
               keyword, Severity::kWarning, Family::kForm);
      }
    } else {
      wait->subject = ParseReference();
    }
    ParseWaitLimits(*wait);
    if (wait->scope_barrier &&
        (wait->timeout_expression != nullptr || wait->deadline != nullptr)) {
      Report("flow.form.scope-barrier",
             "Bare 'wait all' accepts no timeout or deadline.", keyword,
             Severity::kError, Family::kForm);
    }
    return wait;
  }

  /// `skip n reference`, which removes the first `n` values for every reader.
  NodePtr ParseSkip(const Token& keyword) {
    auto skip = Make<syntax::Skip>(keyword);
    SkipNewlines();
    if (!At(TokenKind::kNumber)) {
      ReportHere("flow.syntax.unexpected",
                 absl::StrCat("Expected a positive count after 'skip', found ",
                              Found(),
                              ". Unused call outputs are drained "
                              "automatically."));
      auto pipeline = Make<syntax::Pipeline>(Current());
      pipeline->source = ParseReference();
      skip->targets.push_back(syntax::SkipTarget{
          .pipeline = std::move(pipeline), .call = {}, .outputs = {}});
    } else {
      const Token& number = Advance();
      if (!number.is_integer || number.number < 1) {
        Report("flow.form.count-not-positive",
               absl::StrCat("'skip' counts whole values, so ", number.text,
                            " is not a number of them to skip."),
               number, Severity::kError, Family::kForm);
      } else {
        skip->count = number.integer;
      }
      auto pipeline = Make<syntax::Pipeline>(Current());
      pipeline->source = ParseReference();
      skip->targets.push_back(syntax::SkipTarget{
          .pipeline = std::move(pipeline), .call = {}, .outputs = {}});
    }
    skip->after = ParseAfter();
    return skip;
  }

  /// `fail`, `fail thing`, or `fail code thing`.
  NodePtr ParseFail(const Token& keyword) {
    auto fail = Make<syntax::Fail>(keyword);
    if (OptionalArgument()) {
      fail->code = ParseNestedExpression(
          "a statement value", {TokenKind::kNewline, TokenKind::kSemicolon,
                                TokenKind::kRightBrace, TokenKind::kEnd});
    }
    if (OptionalArgument()) {
      fail->message = ParseNestedExpression(
          "a statement value", {TokenKind::kNewline, TokenKind::kSemicolon,
                                TokenKind::kRightBrace, TokenKind::kEnd});
    }
    fail->after = ParseAfter();
    return fail;
  }

  /// The tail `log` and `logf` share, in a statement or after a `|`.
  ///
  /// `[level] what` for a `log`, `[level] "format" [args]` for a `logf`. One
  /// routine because they are one grammar written in two places: a stage that
  /// took a subtly different tail from the statement of the same name would be
  /// a second dialect to learn for no gain.
  ///
  /// @param formatted Whether this is a `logf`, which requires a format.
  /// @param in_stage Whether the value may be left out, meaning `it`.
  syntax::LogTail ParseLogTail(bool formatted, bool in_stage) {
    syntax::LogTail tail;
    // A level is a bare word, the way a `fail` code is. `log error.message`
    // is not one: a word followed by something that continues an expression is
    // the start of a value, which is the same test OpensStatement makes.
    Continue([&](size_t at) { return vocabulary::IsLogLevel(Keyword(at)); });
    if (Current().IsWord() && vocabulary::IsLogLevel(Keyword())) {
      switch (Peek().kind) {
        case TokenKind::kDot:
        case TokenKind::kLeftBracket:
        case TokenKind::kLeftParen:
          break;
        default: {
          const Token& level = Advance();
          tail.level = Word{std::string(level.text), syntax::LocationOf(level)};
          break;
        }
      }
    }
    if (formatted) {
      SkipNewlines();
      if (At(TokenKind::kString) || At(TokenKind::kLeftParen)) {
        tail.format = ParseStringArgument();
        tail.has_format = true;
      } else {
        Report("flow.form.log-format",
               absl::StrCat("'logf' requires a format string; found ", Found(),
                            ". Use 'log' for an unformatted value."),
               Current(), Severity::kError, Family::kForm);
      }
      while (OptionalArgument() && !AtStageEnd()) {
        tail.arguments.push_back(
            in_stage ? ParseExpression()
                     : ParseNestedExpression(
                           "a statement value",
                           {TokenKind::kComma, TokenKind::kNewline,
                            TokenKind::kSemicolon, TokenKind::kRightBrace,
                            TokenKind::kEnd}));
        if (!AcceptToken(TokenKind::kComma)) {
          break;
        }
      }
      return tail;
    }
    if (OptionalArgument() && !AtStageEnd()) {
      tail.arguments.push_back(
          in_stage ? ParseExpression()
                   : ParseNestedExpression(
                         "a statement value",
                         {TokenKind::kNewline, TokenKind::kSemicolon,
                          TokenKind::kRightBrace, TokenKind::kEnd}));
      // Something is still there, so the bare name just read was meant as the
      // level and is not one of the five.
      if (tail.level.Empty() && !AtStatementEnd() && !AtStageEnd()) {
        const syntax::Node* value = tail.arguments.back().get();
        if (const auto* name = syntax::As<syntax::Name>(value);
            name != nullptr) {
          tail.level = Word{name->name, value->location};
          tail.arguments.clear();
          tail.arguments.push_back(
              in_stage ? ParseExpression()
                       : ParseNestedExpression(
                             "a statement value",
                             {TokenKind::kNewline, TokenKind::kSemicolon,
                              TokenKind::kRightBrace, TokenKind::kEnd}));
        }
      }
    } else if (!in_stage) {
      Report("flow.form.log-value",
             tail.level.Empty()
                 ? "'log' requires a value."
                 : absl::StrCat("'log' requires a value after the level. If ",
                                Quoted(tail.level.text),
                                " is a value name, specify a level first."),
             Current(), Severity::kError, Family::kForm);
    }
    return tail;
  }

  /// Whether a stage's argument has run out: the next `|`, `->` or line.
  [[nodiscard]] bool AtStageEnd() const {
    return At(TokenKind::kPipe) || At(TokenKind::kArrow);
  }

  /// `node()`, `node(id)`, or either of those with `in <map>`.
  ///
  /// The parentheses are not decoration: making a node is the one thing in the
  /// language that *does* something without naming an action, and `x = node()`
  /// reads as the construction it is.
  void ReportNodeParentheses(const Token& keyword) {
    Report("flow.form.node-parentheses",
           "Making a node takes parentheses: 'node()', or 'node(id)' to "
           "attach to one somebody else named.",
           keyword, Severity::kError, Family::kForm);
  }

  NodePtr ParseNode() {
    const Token& keyword = Current();
    ExpectWord("node");
    SkipNewlines();
    auto node = Make<syntax::NodeExpression>(keyword);
    if (!At(TokenKind::kLeftParen)) {
      ReportNodeParentheses(keyword);
      return node;
    }
    Advance();
    {
      const Bracketed brackets(this);
      if (!At(TokenKind::kRightParen)) {
        node->id = ParsePipelineArgument();
      }
      Expect(TokenKind::kRightParen);
    }
    if (AcceptWord("in")) {
      node->node_map = ParseDottedName("a node map name");
    }
    return node;
  }

  [[nodiscard]] bool AtStatementEnd() const {
    return Current().EndsStatement() || AtWord("after");
  }

  void ParseWaitLimits(syntax::Wait& wait) {
    while (ContinueWord("timeout") || ContinueWord("deadline")) {
      if (AcceptWord("timeout")) {
        if (wait.timeout_expression != nullptr) {
          ReportHere("flow.syntax.unexpected", "A wait has only one timeout.");
        }
        ParseTimeout(wait.timeout, wait.timeout_expression);
      } else {
        Advance();
        if (wait.deadline != nullptr) {
          ReportHere("flow.syntax.unexpected", "A wait has only one deadline.");
        }
        wait.deadline = ParseExpression();
      }
    }
  }

  /// A trailing `after a, b` on a statement that is not a call.
  Word ParseCompletionSubject() {
    auto expression = ParseExpression();
    Word word;
    word.location = expression->extent;
    if (const auto* name = syntax::As<syntax::Name>(expression.get());
        name != nullptr) {
      word.text = name->name;
    } else {
      word.text = "<expression>";
      word.expression = std::move(expression);
    }
    return word;
  }

  std::vector<Word> ParseAfter() {
    std::vector<Word> names;
    if (!AcceptWord("after")) {
      return names;
    }
    names.push_back(ParseCompletionSubject());
    while (AcceptToken(TokenKind::kComma)) {
      SkipNewlines();
      names.push_back(ParseCompletionSubject());
    }
    return names;
  }

  NodePtr ParseForEach() {
    const Token& keyword = Current();
    ExpectWord("for");
    auto loop = Make<syntax::ForEach>(keyword);
    // One name takes the whole value; several take it apart by position.
    loop->variables.push_back(ExpectName("a loop variable"));
    while (AcceptToken(TokenKind::kComma)) {
      loop->variables.push_back(ExpectName("a loop variable"));
    }
    ExpectWord("in");
    {
      const BlockHeader header(this);
      loop->pipeline = ParsePipeline();
    }
    if (AcceptWord("parallel")) {
      loop->parallel_expression = ParseParallelCount(loop->parallel);
    }
    loop->body = ParseBlock();
    loop->termination = ParseLoopTermination();
    loop->after = ParseAfter();
    return loop;
  }

  NodePtr ParseRepeat() {
    const Token& keyword = Current();
    ExpectWord("repeat");
    SkipNewlines();
    auto repeat = Make<syntax::Repeat>(keyword);
    if (Current().IsWord() && Following().kind == TokenKind::kEqual) {
      const Token& name = Advance();
      repeat->variable = Word{std::string(name.text), syntax::LocationOf(name)};
      Expect(TokenKind::kEqual);
      const BlockHeader header(this);
      repeat->start = ParseNestedExpression(
          "a repeat initializer", {TokenKind::kLeftBrace, TokenKind::kWord},
          true);
    }
    if (AcceptWord("max")) {
      if (Current().IsWord()) {
        const Token& name = Current();
        auto source = Make<syntax::Name>(name);
        source->name = ParseDottedName("a constant maximum").text;
        repeat->max_source = std::move(source);
      } else {
        repeat->max_iterations = ExpectCount();
      }
    }
    repeat->body = ParseBlock();
    repeat->termination = ParseLoopTermination();
    repeat->after = ParseAfter();
    return repeat;
  }

  NodePtr ParseLoopTermination() {
    if (!ContinueWord("until") && !ContinueWord("while")) {
      return nullptr;
    }
    const Token keyword = Advance();
    auto condition = Make<syntax::Until>(keyword);
    condition->stop_when = vocabulary::Canonical(keyword.text) == "until";
    condition->condition =
        ParseNestedExpression("a condition",
                              {TokenKind::kNewline, TokenKind::kSemicolon,
                               TokenKind::kRightBrace, TokenKind::kEnd},
                              true);
    condition->extent.end = tokens_[position_ - 1].end;
    return condition;
  }

  NodePtr ParseIf() {
    const Token& keyword = Current();
    ExpectWord("if");
    auto branch = Make<syntax::If>(keyword);
    SkipNewlines();
    if (Current().IsWord() && Following().kind == TokenKind::kEqual) {
      branch->binding = ExpectName("an optional binding name");
      Expect(TokenKind::kEqual);
    }
    {
      const BlockHeader header(this);
      branch->condition =
          ParseNestedExpression("a condition", {TokenKind::kLeftBrace}, true);
    }
    branch->binding_scope = syntax::LocationOf(Current());
    branch->then_body = ParseBlock();
    const bool incomplete =
        At(TokenKind::kEnd) && (position_ == 0 || tokens_[position_ - 1].kind !=
                                                      TokenKind::kRightBrace);
    branch->binding_scope.end = incomplete      ? tokens_.back().end + 1
                                : position_ > 0 ? tokens_[position_ - 1].end
                                                : tokens_.back().end;
    ContinueWord("else");
    if (AcceptWord("else")) {
      SkipNewlines();
      if (AtWord("if")) {
        branch->else_body.push_back(ParseIf());
      } else {
        branch->else_body = ParseBlock();
      }
    }
    return branch;
  }

  /// A literal, where an expression must not be read.
  ///
  /// `fold 0 as total` needs the `0` without letting the expression parser
  /// reach the `as`, which it would read as a cast. So this is the one place
  /// that takes a value straight from a token.
  std::optional<syntax::Constant> AcceptLiteral() {
    SkipNewlines();
    switch (Current().kind) {
      case TokenKind::kNumber: {
        const Token& token = Advance();
        return token.is_integer ? syntax::Constant::Integer(token.integer)
                                : syntax::Constant::Double(token.number);
      }
      case TokenKind::kString:
        return syntax::Constant::String(std::string(Advance().string_value));
      case TokenKind::kBytes:
        return syntax::Constant::Bytes(std::string(Advance().string_value));
      case TokenKind::kRegex: {
        const Token& token = Advance();
        CheckRegex(token);
        return syntax::Constant::Regex(std::string(token.text));
      }
      case TokenKind::kDuration:
        return syntax::Constant::Duration(Advance().duration);
      default:
        break;
    }
    if (Current().IsWord()) {
      const std::string word = Keyword();
      if (word == "true" || word == "false") {
        Advance();
        return syntax::Constant::Bool(word == "true");
      }
      if (word == "null" && !At(TokenKind::kLeftParen)) {
        Advance();
        return syntax::Constant::Null();
      }
    }
    return std::nullopt;
  }

  NodePtr ParseParallelCount(int& count) {
    const Token& token = Current();
    const BlockHeader header(this);
    auto expression = ParseNestedExpression("a parallel count",
                                            {TokenKind::kLeftBrace}, true);
    const auto literal = syntax::ConstantValue(expression.get());
    if (literal.has_value() &&
        (literal->kind == syntax::Constant::Kind::kInteger ||
         literal->kind == syntax::Constant::Kind::kDouble)) {
      if (literal->kind != syntax::Constant::Kind::kInteger ||
          literal->integer < std::numeric_limits<int>::min() ||
          literal->integer > std::numeric_limits<int>::max()) {
        Report("flow.form.bad-number",
               "This count must fit in a signed 32-bit integer.", token,
               Severity::kError, Family::kForm);
      } else {
        count = static_cast<int>(literal->integer);
      }
      return nullptr;
    }
    return expression;
  }

  /// A whole number of something: `max 6`.
  int ExpectCount() {
    SkipNewlines();
    if (!At(TokenKind::kNumber)) {
      ReportHere("flow.syntax.unexpected",
                 absl::StrCat("Expected a count, found ", Found(), "."));
      return 1;
    }
    const auto token = Advance();
    if (!token.is_integer || token.integer < std::numeric_limits<int>::min() ||
        token.integer > std::numeric_limits<int>::max()) {
      Report("flow.form.bad-number",
             "This count must fit in a signed 32-bit integer.", token,
             Severity::kError, Family::kForm);
      return 1;
    }
    return static_cast<int>(token.integer);
  }

  absl::Duration ExpectDuration() {
    SkipNewlines();
    if (!At(TokenKind::kDuration)) {
      ReportHere("flow.syntax.unexpected",
                 absl::StrCat("Expected a duration, found ", Found(), "."));
      return absl::ZeroDuration();
    }
    return Advance().duration;
  }

  void ParseTimeout(std::optional<absl::Duration>& literal,
                    NodePtr& expression) {
    expression = ParseExpression();
    const auto value = syntax::ConstantValue(expression.get());
    if (value.has_value() && value->kind == syntax::Constant::Kind::kDuration) {
      literal = value->duration;
    }
  }

  // -- calls -----------------------------------------------------------------

  syntax::CallExpressionPtr ParseCall() {
    const Token& keyword = Current();
    auto call = Make<syntax::CallExpression>(keyword);
    call->tolerant = AcceptWord("try");
    // The verb is the dispatch: `run` binds the handler registered here, `call`
    // puts the action on the stream this flow is attached to.
    SkipNewlines();
    const std::string mode = Keyword();
    if (!ExpectWord("run", "call")) {
      call->modifiers = Make<syntax::CallModifiers>(Current());
      return call;
    }
    call->mode = mode;
    const auto action = ParseDottedName("an action name");
    call->action = action.text;
    call->action_location = action.location;
    if (action.text.empty()) {
      Report("flow.form.invalid-action-target",
             "An action target requires a nonempty name.", keyword,
             Severity::kError, Family::kForm);
      call->invalid_target = true;
    }
    Expect(TokenKind::kLeftParen);
    {
      const Bracketed brackets(this);
      SkipNewlines();
      while (!At(TokenKind::kRightParen)) {
        if (At(TokenKind::kEnd) || At(TokenKind::kRightBrace)) {
          ReportHere("flow.syntax.unclosed",
                     absl::StrCat("Call to ", Quoted(call->action),
                                  " is missing its closing ')'."));
          call->modifiers = Make<syntax::CallModifiers>(Current());
          return call;
        }
        const size_t before = position_;
        syntax::CallExpression::Argument argument;
        argument.port = ExpectName("a port name");
        if (!argument.port.Empty() && (ContinueToken(TokenKind::kComma) ||
                                       ContinueToken(TokenKind::kRightParen))) {
          const Token token = TokenAt(argument.port.location);
          argument.pipeline = Make<syntax::Pipeline>(token);
          const std::string word = vocabulary::Canonical(argument.port.text);
          if (word == "it") {
            argument.pipeline->source = Make<syntax::It>(token);
          } else {
            auto source = Make<syntax::Name>(token);
            source->name = argument.port.text;
            argument.pipeline->source = std::move(source);
          }
          if (word == "true" || word == "false" || word == "null" ||
              word == "_") {
            Report("flow.syntax.unexpected",
                   "A shorthand argument needs a source name; write the port "
                   "and value explicitly.",
                   token);
          }
        } else if (AcceptToken(TokenKind::kColon)) {
          argument.pipeline = ParsePipeline();
        } else if (!argument.port.Empty()) {
          const Token unexpected = Current();
          Report("flow.syntax.shorthand-argument",
                 "A shorthand action argument must be a single name; write "
                 "'port: expression' for a pipeline or other expression.",
                 unexpected);
          const size_t diagnostic = result_.diagnostics.size() - 1;
          position_ = before;
          argument.pipeline = ParsePipeline();
          if (result_.diagnostics.size() == diagnostic + 1 &&
              (At(TokenKind::kComma) || At(TokenKind::kRightParen))) {
            result_.diagnostics[diagnostic].fixes.push_back(
                {"Name the action input explicitly",
                 {{argument.port.location.start, argument.port.location.start,
                   absl::StrCat(argument.port.text, ": ")}}});
          }
        } else {
          Expect(TokenKind::kColon);
          argument.pipeline = ParsePipeline();
        }
        call->args.push_back(std::move(argument));
        SkipNewlines();
        if (!AcceptToken(TokenKind::kComma)) {
          if (position_ == before) {
            Advance();
          }
          break;
        }
        SkipNewlines();
        if (position_ == before) {
          Advance();
        }
      }
      Expect(TokenKind::kRightParen);
    }
    const Token target_tail = Current();
    const size_t invocation_end = tokens_[position_ - 1].end;
    while (ContinueToken(TokenKind::kDot) ||
           ContinueToken(TokenKind::kLeftBracket)) {
      call->invalid_target = true;
      syntax::CallExpression::TargetSuffix suffix;
      suffix.location = syntax::LocationOf(Current());
      if (AcceptToken(TokenKind::kDot)) {
        suffix.member = ExpectName("a member name").text;
      } else {
        Advance();
        suffix.index =
            ParseNestedExpression("an index", {TokenKind::kRightBracket});
        Expect(TokenKind::kRightBracket);
      }
      suffix.location.end = tokens_[position_ - 1].end;
      call->target_suffixes.push_back(std::move(suffix));
    }
    if (!call->target_suffixes.empty()) {
      Report("flow.form.invalid-action-target",
             "Invalid action target: a member or index of an invocation cannot "
             "be run. Likely missing parentheses around 'run action(...)'.",
             target_tail, Severity::kError, Family::kForm);
      result_.diagnostics.back().fixes.push_back(
          {"Group the operation before selecting its result",
           {{keyword.start, keyword.start, "("},
            {invocation_end, invocation_end, ")"}}});
    }
    call->modifiers = ParseModifiers();
    call->extent = syntax::LocationOf(keyword);
    call->extent.end = tokens_[position_ - 1].end;
    return call;
  }

  syntax::CallModifiersPtr ParseModifiers() {
    auto modifiers = Make<syntax::CallModifiers>(Current());
    while (true) {
      Continue([&](size_t at) {
        return vocabulary::ModifierWords().find(Keyword(at)) !=
               vocabulary::ModifierWords().end();
      });
      if (!vocabulary::ModifierWords().contains(Keyword())) {
        break;
      }
      const Token& word = Advance();
      const std::string modifier = vocabulary::Canonical(word.text);
      modifiers->clause_locations.push_back(syntax::LocationOf(word));
      if (modifier == "tee") {
        modifiers->tee = true;
      } else if (modifier == "via") {
        modifiers->node_map = ParseDottedName("a node map name");
      } else if (modifier == "timeout") {
        ParseTimeout(modifiers->timeout, modifiers->timeout_expression);
      } else if (modifier == "deadline") {
        modifiers->deadline = ParseExpression();
      } else if (modifier == "id") {
        modifiers->action_id = ParseExpression();
      } else if (modifier == "id-into") {
        modifiers->id_into = ParseReference();
      } else if (modifier == "after") {
        modifiers->after.push_back(ParseCompletionSubject());
        while (At(TokenKind::kComma) && Peek(2).kind != TokenKind::kColon &&
               AcceptToken(TokenKind::kComma)) {
          SkipNewlines();
          modifiers->after.push_back(ParseCompletionSubject());
        }
      } else if (modifier == "forward") {
        // `forward headers "a", "b"`: send the call the headers this flow was
        // given, without naming a value for each.
        if (!ExpectWord("headers")) {
          continue;
        }
        while (true) {
          SkipNewlines();
          if (!At(TokenKind::kString)) {
            ReportHere(
                "flow.syntax.unexpected",
                absl::StrCat("Expected a header name, found ", Found(), "."));
            break;
          }
          modifiers->forward.emplace_back(Advance().string_value);
          if (At(TokenKind::kComma) && Peek().kind == TokenKind::kString) {
            Advance();
            continue;
          }
          break;
        }
      } else if (modifier == "with") {
        while (true) {
          SkipNewlines();
          if (!At(TokenKind::kString)) {
            ReportHere(
                "flow.syntax.unexpected",
                absl::StrCat("Expected a header name, found ", Found(), "."));
            break;
          }
          std::string header = std::string(Advance().string_value);
          Expect(TokenKind::kColon);
          modifiers->headers.emplace_back(std::move(header), ParseExpression());
          if (At(TokenKind::kComma) && Peek().kind == TokenKind::kString) {
            Advance();
            continue;
          }
          break;
        }
      } else {  // `headers`, reached without the `forward` that owns it.
        Report("flow.form.forward-headers",
               absl::StrCat(Quoted(word.text),
                            " belongs to 'forward headers'; write 'forward "
                            "headers \"x-name\"'."),
               word, Severity::kError, Family::kForm);
        break;
      }
    }
    return modifiers;
  }

  // -- pipelines -------------------------------------------------------------

  syntax::PipelinePtr ParsePipeline() {
    const Token& keyword = Current();
    auto pipeline = Make<syntax::Pipeline>(keyword);
    pipeline->source = ParseExpression();
    ParsePipelineTail(*pipeline);
    pipeline->extent.end = tokens_[position_ - 1].end;
    return pipeline;
  }

  void ParsePipelineTail(syntax::Pipeline& pipeline) {
    while (true) {
      // `then` and `where` read as words between the things they join --
      // `history then asked`, `hits where it.ok` -- so the pipe is optional in
      // front of those two.
      Continue([&](size_t at) {
        return Peek(at).kind == TokenKind::kPipe || AtBareStage(at);
      });
      if (AcceptToken(TokenKind::kPipe)) {
        SkipNewlines();
        pipeline.stages.push_back(ParseStage(AcceptWord("try")));
        continue;
      }
      if (AtBareStage()) {
        pipeline.stages.push_back(ParseStage());
        continue;
      }
      break;
    }
  }

  NodePtr ParsePipelineArgument() {
    const Token source = Current();
    auto pipeline = ParsePipeline();
    if (pipeline->stages.empty()) {
      return std::move(pipeline->source);
    }
    auto value = Make<syntax::PipelineValue>(source);
    value->extent = pipeline->extent;
    value->pipeline = std::move(pipeline);
    return value;
  }

  NodePtr ParseNestedExpression(std::string_view context,
                                std::initializer_list<TokenKind> endings,
                                bool condition = false) {
    const Token source = Current();
    NodePtr value = ParseExpression();
    if (!Continue([&](size_t at) {
          return Peek(at).kind == TokenKind::kPipe || AtBareStage(at);
        })) {
      return value;
    }
    const Token stage = Current();
    const auto* builtin = syntax::As<syntax::Builtin>(value.get());
    const auto* literal = syntax::As<syntax::Literal>(value.get());
    const bool unary_string =
        context == "an object field" &&
        ((builtin != nullptr && builtin->name == "std::string") ||
         (literal != nullptr &&
          literal->value.kind == syntax::Constant::Kind::kString));
    Report("flow.syntax.ungrouped-pipeline",
           unary_string
               ? "A unary string cannot start a pipeline in an object field "
                 "without parentheses; wrap the source and stages in "
                 "parentheses."
               : absl::StrCat("A pipeline used as ", context,
                              " needs parentheses around its source and "
                              "stages."),
           stage);
    const size_t diagnostic = result_.diagnostics.size() - 1;
    auto pipeline = Make<syntax::Pipeline>(source);
    pipeline->source = std::move(value);
    pipeline->extent.start = pipeline->source->extent.start;
    ParsePipelineTail(*pipeline);
    pipeline->extent.end = tokens_[position_ - 1].end;
    const bool at_end = std::find(endings.begin(), endings.end(),
                                  Current().kind) != endings.end() ||
                        (context == "a statement value" && AtWord("after")) ||
                        (condition && (IsComparison(Current().kind) ||
                                       AtWord("in") || AtWord("and", "or")));
    if (result_.diagnostics.size() == diagnostic + 1 && at_end) {
      result_.diagnostics[diagnostic].fixes.push_back(
          {"Parenthesize the pipeline",
           {{pipeline->extent.start, pipeline->extent.start, "("},
            {pipeline->extent.end, pipeline->extent.end, ")"}},
           context != "a statement value"});
    }
    auto grouped = Make<syntax::PipelineValue>(source);
    grouped->extent = pipeline->extent;
    grouped->pipeline = std::move(pipeline);
    if (!condition) {
      return grouped;
    }
    value = ParseComparisonTail(std::move(grouped));
    value = ParseAndTail(std::move(value));
    value = ParseOrTail(std::move(value));
    value->extent.start = source.start;
    value->extent.end = tokens_[position_ - 1].end;
    return value;
  }

  /// Whether a stage that may go without its pipe starts here.
  [[nodiscard]] bool AtBareStage(size_t offset = 0) const {
    if (!vocabulary::BareStages().contains(Keyword(offset))) {
      return false;
    }
    // `then` and `where` take an operand, so a bare one at the end of a
    // statement is a name that happens to be spelled like a stage.
    switch (Peek(NewlinesAhead(offset + 1)).kind) {
      case TokenKind::kNewline:
      case TokenKind::kSemicolon:
      case TokenKind::kEnd:
      case TokenKind::kRightBrace:
      case TokenKind::kArrow:
      case TokenKind::kComma:
        return false;
      default:
        return true;
    }
  }

  void CheckRegexExpression(std::string_view expression, const Token& token) {
    const auto regex = internal::CompileRegex(expression);
    if (!regex.ok()) {
      Report("flow.form.bad-pattern", std::string(regex.status().message()),
             token, Severity::kError, Family::kForm);
      return;
    }
    if (regex->CaptureCount() > 32) {
      Report("flow.form.bad-pattern", "A regex may capture at most 32 groups.",
             token, Severity::kError, Family::kForm);
    }
    bool named = false;
    bool positional = false;
    for (size_t group = 1; group <= regex->CaptureCount(); ++group) {
      if (regex->CaptureName(group).empty()) {
        positional = true;
      } else {
        named = true;
      }
    }
    if (named && positional) {
      Report("flow.form.bad-pattern",
             "Use either named or positional capture groups in one regex.",
             token, Severity::kError, Family::kForm);
    }
  }

  void CheckRegex(const Token& token) {
    if (token.text.size() > 4096) {
      Report("flow.form.bad-pattern", "A regex literal exceeds 4096 bytes.",
             token, Severity::kError, Family::kForm);
      return;
    }
    const auto expression = RegexExpression(token.text);
    if (!expression.ok()) {
      Report("flow.form.bad-pattern",
             std::string(expression.status().message()), token,
             Severity::kError, Family::kForm);
      return;
    }
    CheckRegexExpression(*expression, token);
  }

  /// One stage, and whether a `try` stood before its name.
  syntax::StagePtr ParseStage(bool tolerant = false) {
    const Token& keyword = Current();
    auto stage = Make<syntax::Stage>(keyword);
    stage->tolerant = tolerant;
    if (AtWord("run", "call")) {
      const Descent descent(*this);
      if (TooDeep()) {
        Recover();
        return stage;
      }
      auto call = ParseCall();
      call->tolerant = tolerant;
      stage->name = call->mode;
      stage->extent = call->extent;
      stage->argument = std::move(call);
      return stage;
    }
    if (!Current().IsWord()) {
      ReportHere("flow.syntax.unexpected",
                 absl::StrCat("Expected a stage name, found ", Found(), "."));
      return stage;
    }
    Advance();
    stage->name = vocabulary::Canonical(keyword.text);
    if (stage->name == "match" && AtWord("all")) {
      Advance();
      stage->match_all = true;
    }
    if (stage->name == "take") {
      SkipNewlines();
      if (AtWord("while", "until")) {
        absl::StrAppend(&stage->name, " ", Keyword());
        Advance();
      } else {
        ReportHere("flow.form.stage-argument",
                   "Write 'take while CONDITION' or 'take until CONDITION'.",
                   Family::kForm);
        return stage;
      }
      SkipNewlines();
      if (Current().EndsStatement() || At(TokenKind::kPipe) ||
          At(TokenKind::kArrow) || At(TokenKind::kRightParen) ||
          At(TokenKind::kRightBracket)) {
        ReportHere("flow.form.stage-argument",
                   "A 'take while' or 'take until' stage requires a condition.",
                   Family::kForm);
        return stage;
      }
    }
    const std::optional<vocabulary::StageArgument> takes =
        vocabulary::StageTakes(stage->name);
    if (!takes.has_value()) {
      Report("flow.form.unknown-stage",
             absl::StrCat("Unknown stage ", Quoted(stage->name), " (known: ",
                          absl::StrJoin(SortedStages(), ", "), ")."),
             keyword, Severity::kError, Family::kForm);
      return stage;
    }
    stage->takes = *takes;
    if (*takes != vocabulary::StageArgument::kNone &&
        *takes != vocabulary::StageArgument::kOptionalString &&
        *takes != vocabulary::StageArgument::kOptionalExpression &&
        *takes != vocabulary::StageArgument::kSortKey &&
        *takes != vocabulary::StageArgument::kLog) {
      SkipNewlines();
    }
    switch (*takes) {
      case vocabulary::StageArgument::kNone:
        break;
      case vocabulary::StageArgument::kNumber: {
        if (Current().EndsStatement() || At(TokenKind::kPipe) ||
            At(TokenKind::kArrow) || At(TokenKind::kRightParen) ||
            At(TokenKind::kRightBracket) || At(TokenKind::kComma)) {
          Report("flow.form.stage-argument",
                 absl::StrCat("Expected a count for ", Quoted(stage->name),
                              ", found ", Found(), "."),
                 Current(), Severity::kError, Family::kForm);
          break;
        }
        const Token count = Current();
        stage->argument = ParseExpression();
        const auto value = syntax::ConstantValue(stage->argument.get());
        if (value.has_value()) {
          if (value->kind != syntax::Constant::Kind::kInteger) {
            Report("flow.form.stage-argument",
                   absl::StrCat("The count for ", Quoted(stage->name),
                                " must be an integer."),
                   count, Severity::kError, Family::kForm);
          } else {
            stage->integer = value->integer;
            stage->number = static_cast<double>(value->integer);
            stage->is_integer = true;
          }
        }
        break;
      }
      case vocabulary::StageArgument::kString:
        if (stage->name == "match" && At(TokenKind::kRegex)) {
          const Token& token = Advance();
          CheckRegex(token);
          stage->match_regex = true;
          stage->text = std::string(token.text);
        } else if (stage->name == "strformat" && At(TokenKind::kBytes)) {
          stage->text_is_bytes = true;
          stage->text = ParseBytesRun();
        } else if (At(TokenKind::kString)) {
          stage->text = ParseStringRun();
        } else {
          Report("flow.form.stage-argument",
                 absl::StrCat("Expected a pattern for ", Quoted(stage->name),
                              ", found ", Found(), "."),
                 Current(), Severity::kError, Family::kForm);
        }
        break;
      case vocabulary::StageArgument::kOptionalString:
        if (stage->name == "join" && ContinueToken(TokenKind::kBytes)) {
          stage->text_is_bytes = true;
          stage->text = ParseBytesRun();
        } else if (ContinueToken(TokenKind::kString)) {
          stage->text = ParseStringRun();
        }
        break;
      case vocabulary::StageArgument::kExpression:
        stage->argument = ParseExpression();
        if (stage->name == "context") {
          for (const auto clause : {"before", "after"}) {
            SkipNewlines();
            if (!AcceptWord(clause)) {
              ReportHere("flow.form.stage-argument",
                         absl::StrCat("Expected '", clause,
                                      " COUNT in a context stage."),
                         Family::kForm);
              break;
            }
            const BlockHeader header(this);
            auto count = ParseExpression();
            if (clause == std::string_view("before")) {
              stage->context_before = std::move(count);
            } else {
              stage->context_after = std::move(count);
            }
          }
          if (AcceptWord("numbered")) {
            stage->context_numbered = true;
            if (AcceptWord("base")) {
              const BlockHeader header(this);
              stage->context_base = ParseExpression();
            }
          }
        }
        break;
      case vocabulary::StageArgument::kStream:
        // A stream rather than a value: `then` reads this one and then that
        // one, so its argument is whatever a pipeline may start with.
        stage->argument = ParsePostfix();
        break;
      case vocabulary::StageArgument::kType:
        stage->type = ParseType();
        break;
      case vocabulary::StageArgument::kOptionalExpression:
        // `| sum` is the values themselves and `| sum it.price` one field of
        // each.
        if (StageArgumentFollows()) {
          stage->argument = ParseExpression();
        }
        break;
      case vocabulary::StageArgument::kSortKey:
        if (AcceptWord("by")) {
          stage->argument = ParseExpression();
        }
        if (AcceptWord("desc")) {
          stage->descending = true;
        }
        break;
      case vocabulary::StageArgument::kFold:
        ParseFoldArgument(*stage);
        break;
      case vocabulary::StageArgument::kDuration:
        stage->argument = ParseExpression();
        if (const auto value = syntax::ConstantValue(stage->argument.get());
            value.has_value() &&
            value->kind == syntax::Constant::Kind::kDuration) {
          stage->duration = value->duration;
        }
        break;
      case vocabulary::StageArgument::kLog:
      case vocabulary::StageArgument::kLogFormat:
        stage->log =
            ParseLogTail(*takes == vocabulary::StageArgument::kLogFormat,
                         /*in_stage=*/true);
        break;
    }
    if (stage->name == "match") {
      if (stage->match_all && !stage->match_regex) {
        Report("flow.form.stage-argument",
               "'match all' requires a regex literal.", keyword,
               Severity::kError, Family::kForm);
      }
      while (AtWord("offset")) {
        Advance();
        if (!At(TokenKind::kString)) {
          ReportHere("flow.form.stage-argument",
                     "A span field needs a quoted name.", Family::kForm);
          break;
        }
        std::string name = ParseStringRun();
        if (!stage->match_offset.empty() || name.empty() || name == "value") {
          Report("flow.form.stage-argument",
                 "Offset needs one name distinct from 'value'.", keyword,
                 Severity::kError, Family::kForm);
        }
        stage->match_offset = std::move(name);
      }
    }
    ParseStageTail(*stage, keyword);
    return stage;
  }

  /// Whether an optional stage argument was written, rather than the stage
  /// ending here.
  bool StageArgumentFollows() { return OptionalArgument(); }

  /// Parses the constant start and carried name of `fold` or `scan`.
  /// Record literals are accepted as constant starts.
  void ParseFoldArgument(syntax::Stage& stage) {
    const std::string spelled(stage.name);
    if (At(TokenKind::kLeftBrace)) {
      const Token& brace = Current();
      const syntax::NodePtr record = ParseObjectLiteral();
      std::optional<syntax::Constant> folded =
          record == nullptr ? std::nullopt
                            : syntax::ConstantValue(record.get());
      if (folded.has_value()) {
        stage.start = *std::move(folded);
      } else {
        Report("flow.form.fold-start",
               absl::StrCat("'", spelled,
                            "' starts from a value that is known before the "
                            "stream is, so the record it starts from cannot "
                            "read `it` or anything else the stream carries."),
               brace, Severity::kError, Family::kForm);
      }
    } else if (const std::optional<syntax::Constant> start = AcceptLiteral()) {
      stage.start = *start;
    } else {
      Report("flow.form.fold-start",
             absl::StrCat("'", spelled,
                          "' starts from a literal -- a number, a string, a "
                          "duration, a record, true, false or null -- and "
                          "found ",
                          Found(), "."),
             Current(), Severity::kError, Family::kForm);
    }
    if (!AcceptWord("as")) {
      Report("flow.form.fold-name",
             absl::StrCat("'", spelled, "' names what it carries: `", spelled,
                          " 0 as total, total + it`. Found ", Found(), "."),
             Current(), Severity::kError, Family::kForm);
      return;
    }
    stage.carried =
        ExpectName(absl::StrCat("a name for what the ", spelled, " carries"));
    if (!Expect(TokenKind::kComma,
                "',' and the expression that folds one value in")) {
      return;
    }
    SkipNewlines();
    stage.argument = ParseExpression();
  }

  /// `[parallel n [unordered]] [failures into ref]`, after a stage.
  void ParseStageTail(syntax::Stage& stage, const Token& keyword) {
    while (Continue([&](size_t at) {
      const auto word = Keyword(at);
      return word == "parallel" || word == "unordered" ||
             (word == "failures" && Keyword(NewlinesAhead(at + 1)) == "into");
    })) {
      const std::string word = Keyword();
      Advance();
      if (word == "parallel") {
        stage.parallel_expression = ParseParallelCount(stage.parallel);
      } else if (word == "unordered") {
        stage.ordered = false;
      } else {
        ExpectWord("into");
        stage.failures = ParseReference();
      }
    }
    const auto concurrent = [&] {
      return stage.parallel > 1 || stage.parallel_expression != nullptr;
    };
    if ((stage.name == "take while" || stage.name == "take until" ||
         stage.name == "context") &&
        (concurrent() || !stage.ordered)) {
      Report("flow.form.stage-not-parallel",
             absl::StrCat("'", stage.name,
                          "' evaluates predicates in input order. Remove "
                          "'parallel' and 'unordered' from this stage."),
             keyword, Severity::kError, Family::kForm);
      stage.parallel = 1;
      stage.parallel_expression.reset();
      stage.ordered = true;
    }
    if (concurrent() && !vocabulary::ParallelStages().contains(stage.name)) {
      Report("flow.form.stage-not-parallel",
             absl::StrCat("'", stage.name,
                          "' reads the whole stream, so there is nothing for "
                          "'parallel' to run at once. It goes on a stage that "
                          "reshapes each value, like 'map'."),
             keyword, Severity::kError, Family::kForm);
      stage.parallel = 1;
      stage.parallel_expression.reset();
    }
    if (!stage.ordered && !concurrent()) {
      Report("flow.form.unordered-without-parallel",
             absl::StrCat("'unordered' says a parallel stage may finish its "
                          "values in any order, so it needs 'parallel n'. "
                          "Without it, '",
                          stage.name,
                          "' sees one value at a time and the order is the "
                          "one it was given."),
             keyword, Severity::kWarning, Family::kForm);
      stage.ordered = true;
    }
    if (stage.failures != nullptr && !stage.tolerant) {
      Report("flow.form.into-without-try",
             absl::StrCat("'failures into' says where a tolerated failure "
                          "goes, so "
                          "the stage has to be a 'try': "
                          "`try ",
                          stage.name, " ... failures into errors`."),
             keyword, Severity::kError, Family::kForm);
    }
  }

  static std::vector<std::string> SortedStages() {
    std::vector<std::string> names;
    for (const std::string_view stage : vocabulary::Stages()) {
      names.emplace_back(stage);
    }
    std::sort(names.begin(), names.end());
    return names;
  }

  // -- expressions -----------------------------------------------------------

  /// A name, optionally with `.port` -- what a pipe writes to, and what `wait`,
  /// `close`, `status` and a counted `skip` take.
  NodePtr ParseReference() {
    SkipNewlines();
    const Descent descent(*this);
    if (TooDeep()) {
      return MakeError(Current(), "a completion or node subject");
    }
    const Token& at = Current();
    NodePtr node = ParsePostfix();
    // `_` is reference-shaped and only a pipe's target may be one, so it is let
    // through here and refused by the resolver -- which knows which of the
    // several statements that read a reference this is.
    if (syntax::IsAnyOf(
            node.get(),
            {syntax::NodeKind::kName, syntax::NodeKind::kAttr,
             syntax::NodeKind::kOutcome, syntax::NodeKind::kDiscard,
             syntax::NodeKind::kActionId, syntax::NodeKind::kCallExpression,
             syntax::NodeKind::kNodeExpression, syntax::NodeKind::kWait,
             syntax::NodeKind::kClose, syntax::NodeKind::kPipe,
             syntax::NodeKind::kError})) {
      return node;
    }
    Report("flow.syntax.unexpected",
           "Expected a port or a node here, like 'out-port' or 'call.port'.",
           at);
    return node;
  }

  NodePtr ParseExpression() {
    SkipNewlines();
    const Descent descent(*this);
    if (TooDeep()) {
      return MakeError(Current(), "a value");
    }
    const Token first = Current();
    NodePtr result = ParseOr();
    result->extent = syntax::LocationOf(first);
    if (position_ > 0) {
      result->extent.end = tokens_[position_ - 1].end;
    }
    return Bounded(std::move(result));
  }

  NodePtr ParseOr() { return ParseOrTail(ParseAnd()); }

  NodePtr ParseOrTail(NodePtr left) {
    while (ContinueWord("or")) {
      const Token& op = Advance();
      auto binary = Make<syntax::Binary>(op);
      binary->op = "or";
      binary->left = std::move(left);
      SkipNewlines();
      binary->right = ParseAnd();
      left = Bounded(std::move(binary));
    }
    return left;
  }

  NodePtr ParseAnd() { return ParseAndTail(ParseNot()); }

  NodePtr ParseAndTail(NodePtr left) {
    while (ContinueWord("and")) {
      const Token& op = Advance();
      auto binary = Make<syntax::Binary>(op);
      binary->op = "and";
      binary->left = std::move(left);
      SkipNewlines();
      binary->right = ParseNot();
      left = Bounded(std::move(binary));
    }
    return left;
  }

  NodePtr ParseNot() {
    const Descent descent(*this);
    if (TooDeep()) {
      return MakeError(Current(), "a value");
    }
    if (AtWord("not")) {
      const Token& op = Advance();
      auto unary = Make<syntax::Unary>(op);
      unary->op = "not";
      SkipNewlines();
      unary->operand = ParseNot();
      return Bounded(std::move(unary));
    }
    return ParseComparison();
  }

  static bool IsComparison(TokenKind kind) {
    switch (kind) {
      case TokenKind::kEqualEqual:
      case TokenKind::kBangEqual:
      case TokenKind::kLess:
      case TokenKind::kLessEqual:
      case TokenKind::kGreater:
      case TokenKind::kGreaterEqual:
        return true;
      default:
        return false;
    }
  }

  NodePtr ParseComparison() { return ParseComparisonTail(ParseAdditive()); }

  NodePtr ParseComparisonTail(NodePtr left) {
    if (Continue([&](size_t at) { return IsComparison(Peek(at).kind); })) {
      const Token& op = Advance();
      auto binary = Make<syntax::Binary>(op);
      binary->op = std::string(KindName(op.kind));
      binary->left = std::move(left);
      SkipNewlines();
      binary->right = ParseAdditive();
      return Bounded(std::move(binary));
    }
    if (ContinueWord("in")) {
      const Token& op = Advance();
      auto binary = Make<syntax::Binary>(op);
      binary->op = "in";
      binary->left = std::move(left);
      SkipNewlines();
      binary->right = ParseAdditive();
      return Bounded(std::move(binary));
    }
    return left;
  }

  /// Additive arithmetic. `a-b` remains one name; subtraction needs spaces.
  NodePtr ParseAdditive() {
    NodePtr left = ParseMultiplicative();
    while (ContinueToken(TokenKind::kPlus) ||
           ContinueToken(TokenKind::kMinus)) {
      const Token& op = Advance();
      auto binary = Make<syntax::Binary>(op);
      binary->op = std::string(KindName(op.kind));
      binary->left = std::move(left);
      SkipNewlines();
      binary->right = ParseMultiplicative();
      left = Bounded(std::move(binary));
    }
    return left;
  }

  NodePtr ParseMultiplicative() {
    NodePtr left = ParseNumericUnary();
    while (ContinueToken(TokenKind::kStar) ||
           ContinueToken(TokenKind::kSlash) ||
           ContinueToken(TokenKind::kPercent)) {
      const Token& op = Advance();
      auto binary = Make<syntax::Binary>(op);
      binary->op = std::string(KindName(op.kind));
      binary->left = std::move(left);
      SkipNewlines();
      binary->right = ParseNumericUnary();
      left = Bounded(std::move(binary));
    }
    return left;
  }

  NodePtr ParseNumericUnary() {
    if (ContinueToken(TokenKind::kPlus) || ContinueToken(TokenKind::kMinus)) {
      const Token& op = Advance();
      auto unary = Make<syntax::Unary>(op);
      unary->op = std::string(KindName(op.kind));
      SkipNewlines();
      unary->operand = ParseNumericUnary();
      return Bounded(std::move(unary));
    }
    return ParseCast();
  }

  /// `expr as TYPE` -- the value, made a value of that type.
  NodePtr ParseCast() {
    NodePtr node = ParsePostfix();
    while (ContinueWord("as")) {
      const Token& op = Advance();
      auto cast = Make<syntax::TypedValue>(op);
      cast->type = ParseType();
      cast->value = std::move(node);
      node = Bounded(std::move(cast));
    }
    return node;
  }

  /// Turns off `Tag{...}` for as long as it is in scope.
  ///
  /// A `{` opens a block, not a value, in an `if` condition and a `for`'s
  /// source, for the reason Go forbids the same thing in the same places: `if
  /// x.y {` has to keep meaning what it looks like. Brackets of any kind turn
  /// it back on, so `if (x as T{a: 1}).ok { }` is still available.
  class BlockHeader {
   public:
    explicit BlockHeader(ParserImpl* parser)
        : parser_(parser), outer_(parser->brace_literals_) {
      parser_->brace_literals_ = false;
    }

    ~BlockHeader() { parser_->brace_literals_ = outer_; }

    BlockHeader(const BlockHeader&) = delete;
    BlockHeader& operator=(const BlockHeader&) = delete;

   private:
    ParserImpl* absl_nonnull parser_;
    bool outer_;
  };

  /// Turns `Tag{...}` back on for as long as it is in scope: inside brackets a
  /// `{` cannot be opening a block.
  ///
  /// It also counts the depth, which is the other thing being inside brackets
  /// means: a line break there ends nothing, so a run of strings may cross one.
  class DescriptionBoundary {
   public:
    explicit DescriptionBoundary(ParserImpl* absl_nonnull parser)
        : parser_(parser), outer_(parser->description_boundary_) {
      parser_->description_boundary_ = true;
    }

    ~DescriptionBoundary() { parser_->description_boundary_ = outer_; }

    DescriptionBoundary(const DescriptionBoundary&) = delete;
    DescriptionBoundary& operator=(const DescriptionBoundary&) = delete;

   private:
    ParserImpl* absl_nonnull parser_;
    bool outer_;
  };

  class StatementBody {
   public:
    explicit StatementBody(ParserImpl* absl_nonnull parser)
        : parser_(parser),
          outer_(parser->brackets_),
          transfer_(parser->required_transfer_) {
      parser_->brackets_ = 0;
      parser_->required_transfer_ = false;
    }

    ~StatementBody() {
      parser_->brackets_ = outer_;
      parser_->required_transfer_ = transfer_;
    }

    StatementBody(const StatementBody&) = delete;
    StatementBody& operator=(const StatementBody&) = delete;

   private:
    ParserImpl* absl_nonnull parser_;
    int outer_;
    bool transfer_;
  };

  class RequiredTransfer {
   public:
    explicit RequiredTransfer(ParserImpl* absl_nonnull parser)
        : parser_(parser), outer_(parser->required_transfer_) {
      parser_->required_transfer_ = true;
    }

    ~RequiredTransfer() { parser_->required_transfer_ = outer_; }

    RequiredTransfer(const RequiredTransfer&) = delete;
    RequiredTransfer& operator=(const RequiredTransfer&) = delete;

   private:
    ParserImpl* absl_nonnull parser_;
    bool outer_;
  };

  class Bracketed {
   public:
    explicit Bracketed(ParserImpl* parser)
        : parser_(parser), outer_(parser->brace_literals_) {
      parser_->brace_literals_ = true;
      ++parser_->brackets_;
    }

    ~Bracketed() {
      parser_->brace_literals_ = outer_;
      --parser_->brackets_;
    }

    Bracketed(const Bracketed&) = delete;
    Bracketed& operator=(const Bracketed&) = delete;

   private:
    ParserImpl* absl_nonnull parser_;
    bool outer_;
  };

  NodePtr ParsePostfix() {
    SkipNewlines();
    NodePtr node = ParsePrimary();
    while (true) {
      if (auto* call = syntax::As<syntax::CallExpression>(node.get());
          call != nullptr && call->groups.empty() &&
          (ContinueToken(TokenKind::kDot) ||
           ContinueToken(TokenKind::kQuestionDot) ||
           ContinueToken(TokenKind::kLeftBracket) ||
           ContinueToken(TokenKind::kQuestionBracket))) {
        const Token selector = Current();
        const size_t operation_end = call->extent.end;
        while (ContinueToken(TokenKind::kDot) ||
               ContinueToken(TokenKind::kQuestionDot) ||
               ContinueToken(TokenKind::kLeftBracket) ||
               ContinueToken(TokenKind::kQuestionBracket)) {
          syntax::CallExpression::TargetSuffix suffix;
          suffix.location = syntax::LocationOf(Current());
          if (AcceptToken(TokenKind::kDot) ||
              AcceptToken(TokenKind::kQuestionDot)) {
            suffix.member = ExpectName("a member name").text;
          } else {
            Advance();
            suffix.index =
                ParseNestedExpression("an index", {TokenKind::kRightBracket});
            Expect(TokenKind::kRightBracket);
          }
          suffix.location.end = tokens_[position_ - 1].end;
          call->target_suffixes.push_back(std::move(suffix));
        }
        call->invalid_target = true;
        Report("flow.form.invalid-action-target",
               "An action target with modifiers cannot be selected as data. "
               "Likely missing parentheses around the whole operation.",
               selector, Severity::kError, Family::kForm);
        result_.diagnostics.back().fixes.push_back(
            {"Group the operation before selecting its result",
             {{call->extent.start, call->extent.start, "("},
              {operation_end, operation_end, ")"}}});
        call->extent.end = tokens_[position_ - 1].end;
        return node;
      }
      if (ContinueToken(TokenKind::kDot) ||
          ContinueToken(TokenKind::kQuestionDot)) {
        const Token& dot = Advance();
        auto attr = Make<syntax::Attr>(dot);
        attr->optional = dot.kind == TokenKind::kQuestionDot;
        attr->name = ExpectName("a name after '.'").text;
        attr->extent = node->extent;
        if (!node->groups.empty()) {
          attr->extent.start = node->groups.back().start;
        }
        attr->extent.end = tokens_[position_ - 1].end;
        attr->base = std::move(node);
        node = Bounded(std::move(attr));
        continue;
      }
      if (ContinueToken(TokenKind::kLeftBracket) ||
          ContinueToken(TokenKind::kQuestionBracket)) {
        const Token& bracket = Advance();
        auto index = Make<syntax::Index>(bracket);
        index->optional = bracket.kind == TokenKind::kQuestionBracket;
        {
          const Bracketed brackets(this);
          index->index =
              ParseNestedExpression("an index", {TokenKind::kRightBracket});
          Expect(TokenKind::kRightBracket);
        }
        index->extent = node->extent;
        if (!node->groups.empty()) {
          index->extent.start = node->groups.back().start;
        }
        index->extent.end = tokens_[position_ - 1].end;
        index->base = std::move(node);
        node = Bounded(std::move(index));
        continue;
      }
      // `a11::sdk::Interaction{...}`: a value of a named type, written the way
      // the type's own fields read. A generic one is spelled with `as`, where
      // the brackets cannot be mistaken for an index.
      if (brace_literals_ && ContinueToken(TokenKind::kLeftBrace)) {
        std::optional<std::string> name = syntax::DottedName(node.get());
        if (!name.has_value()) {
          return node;
        }
        auto typed = std::make_unique<syntax::TypedValue>();
        typed->location = node->location;
        typed->type.location = node->location;
        typed->type.name = *std::move(name);
        result_.tagged_braces.push_back(Current().start);
        typed->value = ParseObjectLiteral();
        node = std::move(typed);
        continue;
      }
      return node;
    }
  }

  NodePtr ParsePrimary() {
    const Token& token = Current();
    if (AtWord("take") ||
        (AtWord("try") && Keyword(NewlinesAhead(1)) == "take")) {
      const bool optional = AcceptWord("try");
      ExpectWord("take");
      auto value = Make<syntax::PipelineValue>(token);
      value->take = true;
      value->optional = optional;
      value->pipeline = Make<syntax::Pipeline>(Current());
      value->pipeline->source = ParsePostfix();
      value->extent.end = tokens_[position_ - 1].end;
      return value;
    }
    if ((AtWord("try") && Following().kind == TokenKind::kLeftBrace) ||
        ((AtWord("fail", "cancel") || AtWord("abort", "log") ||
          AtWord("skip", "for") || AtWord("repeat", "if") || AtWord("nodes")) &&
         (Following().IsWord() || Following().kind == TokenKind::kLeftBrace))) {
      ReportHere("flow.form.statement-as-value",
                 "This construct is a statement. Bind its completion and read "
                 "its status where a value is needed.",
                 Family::kForm);
      return ParseStatement();
    }
    if ((AtWord("run", "call") &&
         (Following().IsWord() || Following().kind == TokenKind::kString)) ||
        (AtWord("try") && NextWordIsCallVerb())) {
      return ParseCall();
    }
    if (AtWord("node") && Following().kind == TokenKind::kLeftParen) {
      return ParseNode();
    }
    if (AtWord("close") &&
        (Following().IsWord() || Following().kind == TokenKind::kLeftParen)) {
      Advance();
      auto drain = Make<syntax::Close>(token);
      drain->target = ParseReference();
      return drain;
    }
    // `status` reads an outcome when something follows it to be the outcome
    // *of*; on its own it is an ordinary name, so a port may be called that.
    if (AtWord("status") &&
        (Following().IsWord() || Following().kind == TokenKind::kLeftParen)) {
      Advance();
      auto outcome = Make<syntax::Outcome>(token);
      outcome->subject = ParseReference();
      return outcome;
    }
    if (AtWord("id") &&
        (Following().IsWord() || Following().kind == TokenKind::kLeftParen)) {
      Advance();
      auto identity = Make<syntax::ActionId>(token);
      identity->subject = ParseReference();
      return identity;
    }
    if (AtWord("wait") &&
        (Following().IsWord() || Following().kind == TokenKind::kLeftParen)) {
      Advance();
      return ParseWaitSubject(token, true);
    }
    if (At(TokenKind::kString)) {
      auto literal = Make<syntax::Literal>(token);
      literal->value = syntax::Constant::String(ParseStringRun());
      return literal;
    }
    if (At(TokenKind::kBytes)) {
      auto literal = Make<syntax::Literal>(token);
      literal->value = syntax::Constant::Bytes(ParseBytesRun());
      return literal;
    }
    if (At(TokenKind::kRegex)) {
      Advance();
      CheckRegex(token);
      auto literal = Make<syntax::Literal>(token);
      literal->value = syntax::Constant::Regex(std::string(token.text));
      return literal;
    }
    if (At(TokenKind::kNumber)) {
      Advance();
      auto literal = Make<syntax::Literal>(token);
      literal->value = token.is_integer
                           ? syntax::Constant::Integer(token.integer)
                           : syntax::Constant::Double(token.number);
      return literal;
    }
    if (At(TokenKind::kDuration)) {
      Advance();
      auto literal = Make<syntax::Literal>(token);
      literal->value = syntax::Constant::Duration(token.duration);
      return literal;
    }
    if (At(TokenKind::kLeftParen)) {
      Advance();
      const Bracketed brackets(this);
      SkipNewlines();
      const bool tolerant_transfer =
          AtWord("try") && Peek().kind != TokenKind::kLeftBrace &&
          !NextWordIsCallVerb() && Keyword(1) != "take";
      if (tolerant_transfer) {
        Advance();
      }
      auto pipeline = ParsePipeline();
      NodePtr node;
      if (ContinueToken(TokenKind::kArrow)) {
        node =
            ParsePipeStatement(token, tolerant_transfer, std::move(pipeline));
      } else if (!pipeline->stages.empty()) {
        auto value = Make<syntax::PipelineValue>(token);
        value->pipeline = std::move(pipeline);
        node = std::move(value);
      } else {
        node = std::move(pipeline->source);
      }
      SkipNewlines();
      const Token close = Current();
      if (Expect(TokenKind::kRightParen)) {
        syntax::Location group = syntax::LocationOf(token);
        group.end = close.end;
        node->groups.push_back(group);
      }
      return node;
    }
    if (At(TokenKind::kLeftBracket)) {
      Advance();
      const Bracketed brackets(this);
      auto list = Make<syntax::ListLiteral>(token);
      SkipNewlines();
      while (!At(TokenKind::kRightBracket)) {
        if (At(TokenKind::kEnd) || At(TokenKind::kRightBrace)) {
          ReportHere("flow.syntax.unclosed", "Missing ']'.");
          return list;
        }
        const size_t before = position_;
        list->items.push_back(
            At(TokenKind::kSpread)
                ? ParseSpread()
                : ParseNestedExpression(
                      "a list element",
                      {TokenKind::kComma, TokenKind::kRightBracket}));
        SkipNewlines();
        if (!AcceptToken(TokenKind::kComma)) {
          if (position_ == before) {
            Advance();
          }
          break;
        }
        SkipNewlines();
        if (position_ == before) {
          Advance();
        }
      }
      Expect(TokenKind::kRightBracket);
      return list;
    }
    if (At(TokenKind::kLeftBrace)) {
      return ParseObjectLiteral();
    }
    if (Current().IsWord()) {
      std::string spelled(Advance().text);
      while (ContinueToken(TokenKind::kScope)) {
        Advance();
        absl::StrAppend(&spelled, "::", ExpectName("a qualified name").text);
      }
      const std::string word = vocabulary::Canonical(spelled);
      if (word == "true" || word == "false") {
        auto literal = Make<syntax::Literal>(token);
        literal->value = syntax::Constant::Bool(word == "true");
        return literal;
      }
      if (word == "null") {
        return Make<syntax::Literal>(token);
      }
      if (word == "it") {
        return Make<syntax::It>(token);
      }
      // `_` is the discard, and a word rather than punctuation only because
      // that is how it is spelled.
      if (word == "_") {
        return Make<syntax::Discard>(token);
      }
      // `zip(a, b)` reads several streams in step and `interleave(a, b)` reads
      // them at once. Both are spelled like a function and parsed apart from
      // one, because their arguments are streams: see [syntax::Zip].
      if ((word == "zip" || word == "interleave") &&
          ContinueToken(TokenKind::kLeftParen)) {
        auto zip = Make<syntax::Zip>(token);
        zip->name = word;
        Advance();
        const Bracketed brackets(this);
        SkipNewlines();
        while (!At(TokenKind::kRightParen)) {
          if (At(TokenKind::kEnd) || At(TokenKind::kRightBrace)) {
            ReportHere("flow.syntax.unclosed",
                       absl::StrCat("Call to '", word,
                                    "' is missing its closing ')'."));
            return zip;
          }
          const size_t before = position_;
          zip->sources.push_back(ParsePipelineArgument());
          SkipNewlines();
          if (!AcceptToken(TokenKind::kComma)) {
            if (position_ == before) {
              Advance();
            }
            break;
          }
          SkipNewlines();
          if (position_ == before) {
            Advance();
          }
        }
        Expect(TokenKind::kRightParen);
        if (zip->sources.empty()) {
          Report("flow.form.zip-empty",
                 absl::StrCat("'", word,
                              "' reads several streams as one, so it takes at "
                              "least one."),
                 token, Severity::kError, Family::kForm);
        }
        return zip;
      }
      if (ContinueToken(TokenKind::kLeftParen)) {
        // Read the call either way: the arguments are still an expression, and
        // reporting one unknown function beats reporting everything after it.
        auto builtin = Make<syntax::Builtin>(token);
        builtin->name = word;
        Advance();
        const Bracketed brackets(this);
        std::unique_ptr<syntax::ObjectLiteral> reference_options;
        SkipNewlines();
        while (!At(TokenKind::kRightParen)) {
          if (At(TokenKind::kEnd) || At(TokenKind::kRightBrace)) {
            ReportHere("flow.syntax.unclosed",
                       absl::StrCat("Call to ", Quoted(word),
                                    " is missing its closing ')'."));
            return builtin;
          }
          const size_t before = position_;
          if (word == "ref" && !builtin->args.empty() && Current().IsWord() &&
              Following().kind == TokenKind::kColon) {
            if (reference_options == nullptr) {
              reference_options = Make<syntax::ObjectLiteral>(Current());
            }
            std::string key = ExpectName("a reference option").text;
            Expect(TokenKind::kColon);
            reference_options->pairs.emplace_back(std::move(key),
                                                  ParsePipelineArgument());
          } else {
            if (reference_options != nullptr) {
              ReportHere(
                  "flow.form.stage-argument",
                  "Positional reference arguments precede named options.");
            }
            builtin->args.push_back(ParsePipelineArgument());
          }
          SkipNewlines();
          if (!AcceptToken(TokenKind::kComma)) {
            if (position_ == before) {
              Advance();
            }
            break;
          }
          SkipNewlines();
          if (position_ == before) {
            Advance();
          }
        }
        if (reference_options != nullptr) {
          builtin->args.push_back(std::move(reference_options));
        }
        Expect(TokenKind::kRightParen);
        return builtin;
      }
      auto name = Make<syntax::Name>(token);
      name->name = spelled;
      return name;
    }
    ReportHere("flow.syntax.unexpected",
               absl::StrCat("Expected a value, found ", Found(), "."));
    return MakeError(token, "a value");
  }

  static std::vector<std::string> SortedBuiltins() {
    std::vector<std::string> names;
    for (const std::string_view builtin : vocabulary::Builtins()) {
      names.emplace_back(builtin);
    }
    std::sort(names.begin(), names.end());
    return names;
  }

  /// `...expr` -- what it holds, spread into the literal being written.
  ///
  /// The operand is a postfix expression rather than a whole one, so `...a.b`
  /// is the spread of `a.b` and `...a + b` is not a spread of a sum: an
  /// arithmetic expression is never a thing with parts to spread, and reading
  /// it that way only postpones the diagnostic.
  NodePtr ParseSpread() {
    const Token& dots = Advance();
    auto spread = Make<syntax::Spread>(dots);
    spread->value = ParsePostfix();
    return spread;
  }

  /// `{ key: expr, ... }`, wherever one is allowed.
  ///
  /// Inside the braces a line break is never the end of anything, so an object
  /// with a field per line reads the way it is written.
  NodePtr ParseObjectLiteral() {
    const Token& brace = Current();
    auto object = Make<syntax::ObjectLiteral>(brace);
    if (!Expect(TokenKind::kLeftBrace)) {
      return object;
    }
    result_.value_braces.push_back(brace.start);
    const Bracketed brackets(this);
    SkipNewlines();
    while (!At(TokenKind::kRightBrace)) {
      if (At(TokenKind::kEnd)) {
        ReportHere("flow.syntax.unclosed", "Missing '}'.");
        return object;
      }
      const size_t before = position_;
      if (At(TokenKind::kSpread)) {
        // A spread has no key: the pairs it brings in keep their own.
        object->pairs.emplace_back(std::string(), ParseSpread());
        SkipNewlines();
        if (!AcceptToken(TokenKind::kComma)) {
          if (position_ == before) {
            Advance();
          }
          break;
        }
        SkipNewlines();
        if (position_ == before) {
          Advance();
        }
        continue;
      }
      std::string key;
      if (At(TokenKind::kString)) {
        key = ParseStringRun();
      } else {
        key = ExpectName("an object key").text;
      }
      Expect(TokenKind::kColon);
      object->pairs.emplace_back(
          std::move(key),
          ParseNestedExpression("an object field",
                                {TokenKind::kComma, TokenKind::kRightBrace}));
      SkipNewlines();
      if (!AcceptToken(TokenKind::kComma)) {
        if (position_ == before) {
          Advance();
        }
        break;
      }
      SkipNewlines();
      if (position_ == before) {
        Advance();
      }
    }
    if (Expect(TokenKind::kRightBrace)) {
      object->extent.end = tokens_[position_ - 1].end;
    }
    return object;
  }

  Word ParseDottedName(std::string_view what) {
    SkipNewlines();
    if (At(TokenKind::kString)) {
      const Token& token = Advance();
      return Word{std::string(token.string_value), syntax::LocationOf(token)};
    }
    const bool rooted = AcceptToken(TokenKind::kScope);
    Word first = ExpectName(what);
    if (first.Empty()) {
      return first;
    }
    Word dotted = first;
    if (rooted) {
      dotted.text = absl::StrCat("::", dotted.text);
    }
    while (ContinueToken(TokenKind::kScope)) {
      Advance();
      const auto part = ExpectName("a qualified name");
      absl::StrAppend(&dotted.text, "::", part.text);
      dotted.location.end = part.location.end;
    }
    return dotted;
  }

  /// The token a location came from, for a report that has only the location.
  ///
  /// Cheap enough: the range is all [Report] reads out of it.
  [[nodiscard]] Token TokenAt(const Location& location) const {
    Token token;
    token.start = location.start;
    token.end = location.end;
    token.line = location.line;
    token.column = location.column;
    return token;
  }

  LineIndex lines_;
  CompilationLimits limits_;
  CompilationBudget local_budget_;
  CompilationBudget* budget_;
  bool reported_budget_ = false;
  std::vector<Token> tokens_;
  size_t position_ = 0;
  /// Whether `Tag{...}` may start here: see [BlockHeader].
  bool brace_literals_ = true;
  /// How many brackets deep this is, where a line break ends nothing.
  int brackets_ = 0;
  bool description_boundary_ = false;
  bool required_transfer_ = false;
  /// How many levels of recursive descent are on the stack; see MaxNesting().
  int depth_ = 0;
  /// Whether the nesting bound has already been reported for this document.
  bool reported_too_deep_ = false;
  /// The flow being read, so every diagnostic says which one it is in.
  std::string flow_name_;
  std::string module_scope_;
  ParseResult result_;
};

}  // namespace

bool ParseResult::HasErrors() const {
  return FirstError() != nullptr;
}

const Diagnostic* absl_nullable ParseResult::FirstError() const {
  return flow::FirstError(diagnostics);
}

ParseResult Parse(std::string_view source, CompilationLimits limits,
                  CompilationBudget* budget) {
  CompilationBudget local_budget(limits);
  if (budget == nullptr) {
    budget = &local_budget;
  }
  LexResult lexed = Lex(
      source,
      LexOptions{.keep_comments = false, .limits = limits, .budget = budget});
  return ParseTokens(source, lexed.tokens, std::move(lexed.diagnostics), limits,
                     budget);
}

absl::StatusOr<syntax::TypeExpression> ParseTypeExpression(
    std::string_view source, CompilationLimits limits,
    CompilationBudget* budget) {
  CompilationBudget local_budget(limits);
  if (budget == nullptr) {
    budget = &local_budget;
  }
  auto lexed = Lex(
      source,
      LexOptions{.keep_comments = false, .limits = limits, .budget = budget});
  return ParserImpl(source, lexed.tokens, std::move(lexed.diagnostics), limits,
                    budget)
      .RunType();
}

ParseResult ParseTokens(std::string_view source, absl::Span<const Token> tokens,
                        std::vector<Diagnostic> diagnostics,
                        CompilationLimits limits, CompilationBudget* budget) {
  return ParserImpl(source, tokens, std::move(diagnostics), limits, budget)
      .Run();
}

}  // namespace a11::flow
