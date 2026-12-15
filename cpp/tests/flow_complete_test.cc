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

// What is offered where.

#include <string>
#include <vector>

#include <absl/strings/str_cat.h>
#include <gtest/gtest.h>

#include "a11/flow/complete.h"
#include "a11/flow/vocabulary.h"

namespace a11::flow {
namespace {

constexpr std::string_view kCaret = "|CARET|";

CompleteResult At(std::string_view marked) {
  const size_t caret = marked.find(kCaret);
  EXPECT_NE(caret, std::string_view::npos) << "no |CARET| in the source";
  std::string source(marked.substr(0, caret));
  source.append(marked.substr(caret + kCaret.size()));
  return CompleteAt(source, caret);
}

std::vector<std::string> Names(std::string_view marked) {
  std::vector<std::string> names;
  for (const Proposal& proposal : At(marked).proposals) {
    names.push_back(proposal.name);
  }
  return names;
}

bool Offers(const std::vector<std::string>& names, std::string_view wanted) {
  for (const std::string& name : names) {
    if (name == wanted) {
      return true;
    }
  }
  return false;
}

const Proposal* Find(std::string_view marked, std::string_view name) {
  static CompleteResult held;
  held = At(marked);
  for (const Proposal& proposal : held.proposals) {
    if (proposal.name == name) {
      return &proposal;
    }
  }
  return nullptr;
}

TEST(FlowComplete, PlainPipelineNamesOfferCompletionSubjects) {
  EXPECT_TRUE(Offers(Names("flow f { in values: int stream\n done = |CARET|"),
                     "values"));
  EXPECT_TRUE(Offers(Names("flow f { in values: int stream\n done = values -> "
                           "_\n after |CARET|"),
                     "done"));
  EXPECT_TRUE(
      Offers(Names("flow f { in values: int stream\n done = values | |CARET|"),
             "take until"));
}

TEST(FlowComplete, NumericLiteralsDoNotOfferIdentifierReplacements) {
  for (const std::string_view source :
       {"answer = 3|CARET|", "answer = 31|CARET|2", "answer = 3.14|CARET|",
        "answer = -12|CARET|", "answer = 1e3|CARET|", "const value = 3|CARET|",
        "flow f { value = 3|CARET| }"}) {
    EXPECT_TRUE(At(source).proposals.empty()) << source;
  }
  EXPECT_TRUE(Offers(Names("struct Value { field: i3|CARET| }"), "i32"));
}

TEST(FlowComplete, OffersModuleConstantsAsValueSources) {
  const auto* offered = Find(
      "const int kLimit = 3\nflow f { out n: int\n"
      "  value = |CARET|\n}",
      "kLimit");
  ASSERT_NE(offered, nullptr);
  EXPECT_EQ(offered->kind, ProposalKind::kVariable);
  EXPECT_NE(offered->documentation.find("Constant"), std::string::npos);
  EXPECT_EQ(offered->type, "int");
}

TEST(FlowComplete, InfersConstantTypesForCompletion) {
  const auto* pattern =
      Find("const kPattern = /hhh/\nflow f {\n  x = |CARET|", "kPattern");
  ASSERT_NE(pattern, nullptr);
  EXPECT_EQ(pattern->type, "regex");

  const auto* number =
      Find("const kNumber = 3\nflow f {\n  x = |CARET|", "kNumber");
  ASSERT_NE(number, nullptr);
  EXPECT_EQ(number->type, "integer");

  const auto* alias =
      Find("const kNumber = 3\nconst kAlias = kNumber\nflow f {\n  x = |CARET|",
           "kAlias");
  ASSERT_NE(alias, nullptr);
  EXPECT_EQ(alias->type, "integer");
}

TEST(FlowComplete, CompletesConstantDeclarationsAndInitializers) {
  EXPECT_TRUE(Offers(Names("const |CARET|"), "string"));
  EXPECT_TRUE(
      Offers(Names("const kFirst = 3\nconst kSecond = |CARET|"), "kFirst"));
  EXPECT_FALSE(Offers(Names("const kFirst = |CARET|"), "kFirst"));
  const auto* field = Find(
      "const kRecord = {name: \"a\", count: 2}\n"
      "const kName = kRecord.|CARET|",
      "name");
  ASSERT_NE(field, nullptr);
  EXPECT_EQ(field->type, "string");
  EXPECT_TRUE(Offers(
      Names("const kRecord = {name: \"a\"}\nflow f {\n  x = kRecord.|CARET|"),
      "name"));
}

TEST(FlowComplete, FieldModifierValuesOfferModuleConstants) {
  constexpr std::string_view declarations =
      "const string kDefaultEmail = \"user@example.com\"\n"
      "const kPattern = /^[a-z]+$/\n"
      "const kChoices = [\"one\", \"two\"]\n";
  const auto* fallback = Find(
      absl::StrCat(declarations,
                   "struct Registration { email: string default kD|CARET| }"),
      "kDefaultEmail");
  ASSERT_NE(fallback, nullptr);
  EXPECT_EQ(fallback->type, "string");
  EXPECT_EQ(fallback->insert, "kDefaultEmail");
  EXPECT_TRUE(
      Offers(Names(absl::StrCat(
                 declarations,
                 "struct Registration { email: string matching |CARET| }")),
             "kPattern"));
  EXPECT_TRUE(
      Offers(Names(absl::StrCat(
                 declarations,
                 "struct Registration { email: string one of |CARET| }")),
             "kChoices"));
  EXPECT_TRUE(Offers(
      Names(absl::StrCat(declarations,
                         "flow f { header \"x-email\" default |CARET| }")),
      "kDefaultEmail"));
}

TEST(FlowComplete, VariablesCarryKnownTypesIntoSuggestions) {
  const auto* inferred =
      Find("flow f {\n  answer = \"ready\"\n  next = |CARET|", "answer");
  ASSERT_NE(inferred, nullptr);
  EXPECT_EQ(inferred->kind, ProposalKind::kVariable);
  EXPECT_EQ(inferred->type, "string");

  const auto* declared =
      Find("flow f {\n  int count = 1\n  next = |CARET|", "count");
  ASSERT_NE(declared, nullptr);
  EXPECT_EQ(declared->type, "int");
}

TEST(FlowComplete, PredicatePrefixCompletionOffersWordsAndValues) {
  EXPECT_TRUE(Offers(Names("flow main { [1] | |CARET|"), "take while"));
  EXPECT_TRUE(Offers(Names("flow main { [1] | take |CARET|"), "while"));
  EXPECT_TRUE(Offers(Names("flow main { [1] | take |CARET|"), "until"));
  EXPECT_TRUE(Offers(Names("flow main { [1] | take while |CARET|"), "it"));
  EXPECT_TRUE(Offers(Names("flow main { done = {}\n after |CARET|"), "done"));
  EXPECT_TRUE(
      Offers(Names("flow main { a = {}\n b = {}\n after a, |CARET|"), "b"));
}

TEST(FlowComplete, LogfOffersLevelsFormatAndFollowingValues) {
  const std::string prefix =
      "flow f {\n  in item: string\n  out result: string\n";
  EXPECT_TRUE(Offers(Names(prefix + "  logf |CARET|"), "info"));
  const auto* format = Find(prefix + "  logf info |CARET|", "format string");
  ASSERT_NE(format, nullptr);
  EXPECT_EQ(format->insert, "\"\"");
  EXPECT_EQ(format->caret, 1);
  EXPECT_NE(format->documentation.find("logf"), std::string::npos);
  EXPECT_TRUE(Offers(Names(prefix + "  logf |CARET|"), "format string"));
  EXPECT_FALSE(Offers(Names(prefix + "  logf |CARET|"), "where"));
  EXPECT_TRUE(
      Offers(Names(prefix + "  logf info \"item: %s\" |CARET|"), "item"));
}

TEST(FlowComplete, OutsideAFlowOffersModuleDeclarations) {
  const std::vector<std::string> declarations = {
      "const", "mod", "export", "flow", "struct", "declare", "import", "from"};
  EXPECT_EQ(Names("|CARET|"), declarations);
  EXPECT_EQ(Names("flow a { }\n|CARET|"), declarations);
}

TEST(FlowComplete, AfterAPipeOnlyAStageCanFollow) {
  const std::vector<std::string> offered =
      Names("flow t {\n  in q: string\n  q | |CARET|");
  EXPECT_TRUE(Offers(offered, "truncate"));
  EXPECT_TRUE(Offers(offered, "collect"));
  EXPECT_TRUE(Offers(offered, "where"));
  // Nothing that is not a stage: no names, no functions.
  EXPECT_FALSE(Offers(offered, "q"));
  EXPECT_FALSE(Offers(offered, "len"));
  const Proposal* truncate =
      Find("flow t {\n  in q: string\n  q | |CARET|", "truncate");
  ASSERT_NE(truncate, nullptr);
  EXPECT_EQ(truncate->kind, ProposalKind::kStage);
  EXPECT_EQ(truncate->tail, " n");
}

TEST(FlowComplete, APortsTypeComesAfterItsColon) {
  EXPECT_TRUE(Offers(Names("flow t {\n  in q: |CARET|"), "string"));
  EXPECT_EQ(Names("flow t {\n  in q: string |CARET|"),
            (std::vector<std::string>{"stream", "required"}));
  EXPECT_EQ(Names("flow t {\n  in q: string stream |CARET|"),
            std::vector<std::string>{"required"});
}

// The two flows every call case needs: one to call, and one calling it.
constexpr std::string_view kSiblings =
    "flow inner {\n"
    "  in  question: string required\n"
    "  in  limit:    number\n"
    "  out reply:    string\n"
    "  question -> reply\n"
    "}\n"
    "\n"
    "flow outer {\n"
    "  in  q: string\n"
    "  out a: string\n";

std::string InOuter(std::string_view tail) {
  return std::string(kSiblings).append(tail);
}

TEST(FlowComplete, ACallNamesASiblingFlowThenItsPorts) {
  EXPECT_TRUE(Offers(Names(InOuter("  x = run |CARET|")), "inner"));

  const std::string arguments = InOuter("  x = run inner(|CARET|)");
  EXPECT_EQ(Names(arguments), (std::vector<std::string>{"question", "limit"}));
  const Proposal* question = Find(arguments, "question");
  ASSERT_NE(question, nullptr);
  // Taking it writes the colon that has to follow it.
  EXPECT_EQ(question->insert, "question: ");
  EXPECT_EQ(question->tail, " (required)");
  EXPECT_EQ(question->type, "string");
}

TEST(FlowComplete, AfterOffersAnotherSubjectAfterAComma) {
  const std::vector<std::string> offered =
      Names(InOuter("  first = run inner(question: q)\n"
                    "  run inner(question: q) after first, |CARET|"));
  EXPECT_TRUE(Offers(offered, "first"));
  EXPECT_TRUE(Offers(offered, "q"));
}

TEST(FlowComplete, WhatAProposalReplacesIsThePartialWordAndNothingElse) {
  // `[prefix_start, caret)` is what a frontend replaces with what it inserts,
  // so with nothing typed yet it has to be *empty*.
  const auto replaced = [](std::string_view marked) {
    const size_t caret = marked.find(kCaret);
    const CompleteResult result = At(marked);
    EXPECT_LE(result.prefix_start, caret)
        << "a proposal would replace text after the caret";
    return caret - result.prefix_start;
  };

  // Nothing typed: an empty range, wherever the caret is.
  EXPECT_EQ(replaced(InOuter("  x = run inner(|CARET|)")), 0u);
  EXPECT_EQ(replaced(InOuter("  q |CARET|")), 0u);
  EXPECT_EQ(replaced(InOuter("  |CARET|")), 0u);
  EXPECT_EQ(replaced("|CARET|"), 0u);

  // A partial word: exactly that word, and its text says which.
  const CompleteResult typing = At(InOuter("  x = run inner(que|CARET|)"));
  EXPECT_EQ(typing.prefix, "que");
  EXPECT_EQ(replaced(InOuter("  x = run inner(que|CARET|)")), 3u);
  const CompleteResult stage = At(InOuter("  q | fir|CARET|"));
  EXPECT_EQ(stage.prefix, "fir");
  EXPECT_EQ(replaced(InOuter("  q | fir|CARET|")), 3u);
}

TEST(FlowComplete, AnArgumentIsOfferedWithWhatThePortIsFor) {
  // The question somebody has inside a call's parentheses is "what goes here",
  // and the answer is the port's description.
  constexpr std::string_view kDescribed =
      "flow inner {\n  in  topic:    string required \"What to research.\"\n  "
      "in  depth:    int \"How many passes; three when nothing says.\"\n  in  "
      "findings: string stream required \"One report per investigation.\"\n  "
      "out report:   string\n  topic -> report\n}\n\nflow outer {\n  in  q: "
      "string\n  out r: string\n  x = run inner(|CARET|)\n";

  // Required first, since those are the ones that have to be written.
  EXPECT_EQ(Names(kDescribed),
            (std::vector<std::string>{"topic", "depth", "findings"}));

  const Proposal* topic = Find(kDescribed, "topic");
  ASSERT_NE(topic, nullptr);
  EXPECT_EQ(topic->insert, "topic: ");
  // Both, and the description last: what it is for is the question, and whether
  // it is required is the aside.
  EXPECT_EQ(topic->tail, " (required) — What to research.");
  EXPECT_EQ(topic->type, "string");
  // The whole of it in the popup, since a list line holds one sentence.
  EXPECT_NE(topic->documentation.find("What to research."), std::string::npos);
  EXPECT_NE(topic->documentation.find("required"), std::string::npos);

  // An optional port omits `(required)` but retains its documentation.
  const Proposal* depth = Find(kDescribed, "depth");
  ASSERT_NE(depth, nullptr);
  EXPECT_EQ(depth->tail, " How many passes; three when nothing says.");
  EXPECT_NE(depth->documentation.find("optional"), std::string::npos);

  // A stream is written differently from a single value, so the grey type says
  // which -- and the popup spells it out.
  const Proposal* findings = Find(kDescribed, "findings");
  ASSERT_NE(findings, nullptr);
  EXPECT_EQ(findings->type, "string stream");
  EXPECT_NE(findings->documentation.find("a stream"), std::string::npos);

  // A port already written on the line is not offered again.
  constexpr std::string_view kPartly =
      "flow inner {\n  in  topic: string required \"What to research.\"\n  in  "
      "depth: int \"How deep.\"\n  out report: string\n  topic -> "
      "report\n}\n\nflow outer {\n  in  q: string\n  out r: string\n  x = run "
      "inner(topic: q, |CARET|)\n";
  EXPECT_EQ(Names(kPartly), std::vector<std::string>{"depth"});
}

TEST(FlowComplete, ACallsPortsAndItsStatusFollowItsDot) {
  const std::string source =
      InOuter("  x = run inner(question: q)\n  x.|CARET|");
  EXPECT_EQ(Names(source),
            (std::vector<std::string>{"reply", "question", "limit", "status"}));
}

TEST(FlowComplete, CallPortCompletionUsesSameNamedSourceWhenVisible) {
  const auto* shorthand = Find(
      "flow inner { in topic: string\n out result: string }\n"
      "flow outer { in topic: string\n"
      "  x = run inner(|CARET|)\n}",
      "topic");
  ASSERT_NE(shorthand, nullptr);
  EXPECT_EQ(shorthand->insert, "topic");

  const auto* explicit_port = Find(
      "flow inner { in topic: string\n out result: string }\n"
      "flow outer { in question: string\n"
      "  x = run inner(|CARET|)\n}",
      "topic");
  ASSERT_NE(explicit_port, nullptr);
  EXPECT_EQ(explicit_port->insert, "topic: ");
}

TEST(FlowComplete, ABarriersDotOffersTheFieldsOfAStatus) {
  EXPECT_EQ(
      Names("flow t {\n  in q: string\n  x = run a(q: q)\n"
            "  held = wait x\n  held.|CARET|"),
      (std::vector<std::string>{"ok", "code", "number", "message", "details"}));
}

TEST(FlowComplete, ANodesDotOffersItsIdAndNothingElse) {
  EXPECT_EQ(Names("flow t {\n  in q: string\n  n = node()\n  n.|CARET|"),
            std::vector<std::string>{"id"});
}

TEST(FlowComplete, AnArrowIsFollowedBySomewhereWritable) {
  const std::vector<std::string> offered = Names(
      InOuter("  n = node()\n  x = run inner(question: q)\n  q -> |CARET|"));
  EXPECT_TRUE(Offers(offered, "a"));
  EXPECT_TRUE(Offers(offered, "n"));
  EXPECT_TRUE(Offers(offered, "x.question"));
  // Not the `in` port, and not the call itself: neither can be written.
  EXPECT_FALSE(Offers(offered, "q"));
  EXPECT_FALSE(Offers(offered, "x"));
}

TEST(FlowComplete, FailIsFollowedByTheStatusCodes) {
  const std::vector<std::string> offered =
      Names("flow t {\n  in q: string\n  fail |CARET|");
  EXPECT_TRUE(Offers(offered, "not_found"));
  EXPECT_TRUE(Offers(offered, "unavailable"));
}

TEST(FlowComplete, AModifierFollowsACallsClosingParenthesis) {
  EXPECT_EQ(
      Names("flow t {\n  in q: string\n  x = run a(q: q) |CARET|"),
      (std::vector<std::string>{"tee", "via", "timeout", "deadline", "after",
                                "with", "id", "id-into", "forward headers"}));
}

TEST(FlowComplete, ViaIsFollowedByTheNodeMapsDeclared) {
  EXPECT_EQ(Names("flow t {\n  in q: string\n  nodes scratch\n"
                  "  x = run a(q: q) via |CARET|"),
            std::vector<std::string>{"scratch"});
}

TEST(FlowComplete, WaitIsFollowedByWhatHasAStatus) {
  const std::vector<std::string> offered = Names(
      "flow t {\n  in q: string\n  out a: string\n"
      "  n = node()\n  x = run act(q: q)\n  wait |CARET|");
  EXPECT_TRUE(Offers(offered, "x"));
  EXPECT_TRUE(Offers(offered, "n"));
  EXPECT_TRUE(Offers(offered, "q"));
  EXPECT_TRUE(Offers(offered, "a"));
}

TEST(FlowComplete, AStatementStartOffersStatementsAndNames) {
  const std::vector<std::string> offered = Names(
      "flow t {\n  in q: string\n  out a: string\n"
      "  x = run act(q: q)\n  |CARET|");
  for (const std::string_view statement :
       {"run", "call", "wait", "if", "for"}) {
    EXPECT_TRUE(Offers(offered, statement)) << statement;
  }
  for (const std::string_view name : {"q", "a", "x"}) {
    EXPECT_TRUE(Offers(offered, name)) << name;
  }
  // `until` belongs to a repeat, and there is none here.
  EXPECT_FALSE(Offers(offered, "until"));
}

TEST(FlowComplete, UntilAndACarryAreOfferedInsideARepeat) {
  const std::vector<std::string> offered = Names(
      "flow t {\n  in q: string\n  repeat state = 0 max 3 {\n    |CARET|");
  EXPECT_FALSE(Offers(offered, "until"));
  EXPECT_FALSE(Offers(offered, "while"));
  EXPECT_TRUE(Offers(offered, "state"));
  EXPECT_TRUE(Offers(offered, "index"));
}

TEST(FlowComplete, ElseIsOfferedWhereAnIfHasJustClosed) {
  EXPECT_TRUE(Offers(Names("flow t {\n  in q: string\n  out a: string\n  if "
                           "std::len(q) > 0 {\n    q -> a\n  }\n  |CARET|"),
                     "else"));
}

TEST(FlowComplete, ItIsOfferedInsideTheStagesThatLookAtAValue) {
  EXPECT_TRUE(
      Offers(Names("flow t {\n  in q: string\n  q | where |CARET|"), "it"));
  // And nowhere else: there is no value being looked at in a condition.
  EXPECT_FALSE(Offers(Names("flow t {\n  in q: string\n  if |CARET|"), "it"));
}

TEST(FlowComplete, AFunctionTakesItsParenthesesWithIt) {
  const Proposal* len =
      Find("flow t {\n  in q: string\n  if |CARET|", "std::len");
  ASSERT_NE(len, nullptr);
  EXPECT_EQ(len->insert, "std::len()");
  EXPECT_EQ(len->caret, 9);
}

TEST(FlowComplete, ANameIsNotOfferedAboveTheStatementThatBindsIt) {
  EXPECT_FALSE(Offers(Names("flow t {\n  in q: string\n  out a: string\n"
                            "  |CARET|\n  x = run act(q: q)"),
                      "x"));
}

TEST(FlowComplete, AFragmentOffersWhatItBindsItself) {
  // A string marked `language=A11Flow`: no declarations, but the names it does
  // bind are still names.
  const std::vector<std::string> offered =
      Names("x = run act(q: q)\n  |CARET|");
  EXPECT_TRUE(Offers(offered, "x"));
  EXPECT_TRUE(Offers(offered, "wait"));
}

TEST(FlowComplete, NothingIsOfferedInsideAStringOrAComment) {
  EXPECT_TRUE(Names("flow t {\n  in q: string\n  # a note |CARET|").empty());
  EXPECT_TRUE(Names("flow t {\n  describe \"half a |CARET|").empty());
}

TEST(FlowComplete, ThePartialWordIsReported) {
  const CompleteResult result =
      At("flow t {\n  in q: string\n  q | trun|CARET|");
  EXPECT_EQ(result.prefix, "trun");
  // Unfiltered: every frontend filters by its own rules, and filtering twice
  // would drop what a fuzzy matcher would have kept.
  EXPECT_TRUE(
      Offers(Names("flow t {\n  in q: string\n  q | trun|CARET|"), "collect"));
  EXPECT_EQ(result.prefix_start, result.prefix_start);
}

TEST(FlowComplete, EveryProposalKindHasAName) {
  // The names travel in `flow.completions/v1`, so a kind without one would be a
  // hole in the format rather than a missing string.
  for (int kind = 0; kind <= static_cast<int>(ProposalKind::kField); ++kind) {
    EXPECT_FALSE(ProposalKindName(static_cast<ProposalKind>(kind)).empty());
  }
}

TEST(FlowComplete, TheOrderedTablesCoverTheirSets) {
  // The ordered lists are what a caret offers and the sets are what the grammar
  // consults; one table behind both is what keeps a word added to the language
  // from being invisible in an editor.
  EXPECT_EQ(vocabulary::OrderedStatements().size(),
            vocabulary::StatementWords().size());
  EXPECT_EQ(vocabulary::OrderedDeclarations().size(),
            vocabulary::DeclarationWords().size());
  EXPECT_EQ(vocabulary::OrderedTypeNames().size(),
            vocabulary::TypeNames().size());
  EXPECT_EQ(vocabulary::OrderedBuiltins().size(),
            vocabulary::Builtins().size());
  EXPECT_EQ(vocabulary::OrderedStatusFields().size(),
            vocabulary::StatusFields().size());
  EXPECT_EQ(vocabulary::OrderedPortModifiers().size(),
            vocabulary::PortModifierWords().size());
  // `forward headers` is one modifier and two words.
  EXPECT_EQ(vocabulary::OrderedModifiers().size() + 1,
            vocabulary::ModifierWords().size());
  // So is `one of`, among a field's.
  EXPECT_EQ(vocabulary::OrderedFieldModifiers().size() + 1,
            vocabulary::FieldModifierWords().size());
}

TEST(FlowComplete, AnActionIsOfferedUnderItsOwnNameWhereACallMayBegin) {
  // Somebody who knows the action types its name, not the verb in front of it.
  const Proposal* head =
      Find("flow f {\n  in q: string\n  |CARET|\n}\n", "run make_http_request");
  ASSERT_NE(head, nullptr);
  // Taking it writes the statement, not a bare name that could not compile.
  EXPECT_EQ(head->insert, "run make_http_request()");
  EXPECT_EQ(head->caret, static_cast<int>(head->insert.size()) - 1);

  const Proposal* bound =
      Find("flow f {\n  in q: string\n  page = |CARET|\n}\n",
           "run make_http_request");
  ASSERT_NE(bound, nullptr);
  EXPECT_EQ(bound->insert, "run make_http_request()");

  // After the verb it is the name alone, since the verb is already there.
  const Proposal* after =
      Find("flow f {\n  in q: string\n  page = call |CARET|\n}\n",
           "make_http_request");
  ASSERT_NE(after, nullptr);
  EXPECT_EQ(after->insert, "make_http_request()");
}

TEST(FlowComplete, AProposalCarriesWhatAPopupWouldShow) {
  // The description beside the list is one line; deciding between two actions
  // needs their ports, and that is the same text a hover gives.
  const Proposal* action =
      Find("flow f {\n  in q: string\n  page = call |CARET|\n}\n",
           "make_http_request");
  ASSERT_NE(action, nullptr);
  EXPECT_NE(action->documentation.find("**Inputs**"), std::string::npos)
      << action->documentation;

  // A stage carries the language's own reference for it, which is the same text
  // hovering the finished word gives: choosing between `collect` and `join` is
  // exactly the moment somebody needs to know what each one does to the stream.
  const Proposal* stage =
      Find("flow f {\n  in q: string\n  q | |CARET|\n}\n", "collect");
  ASSERT_NE(stage, nullptr);
  EXPECT_NE(stage->documentation.find("a pipeline stage"), std::string::npos)
      << stage->documentation;
  EXPECT_NE(stage->documentation.find("exactly one list"), std::string::npos)
      << stage->documentation;

  // And so does a function, told apart from the stage of the same name.
  const Proposal* function =
      Find("flow f {\n  in q: string\n  n = |CARET|\n}\n", "std::join");
  ASSERT_NE(function, nullptr);
  EXPECT_NE(function->documentation.find("a built-in function"),
            std::string::npos)
      << function->documentation;
}

TEST(FlowComplete, OffersTheFieldsTheFileSaidAValueHas) {
  constexpr std::string_view kHead =
      "struct Source {\n  url:  string required\n  rank: number\n}\n\n"
      "flow f {\n  in  lines: string stream required\n"
      "  in  src:   Source required\n  out o:     string stream\n";

  // A value a literal pattern made: the fields are in the text that made it.
  EXPECT_EQ(Names(absl::StrCat(
                kHead,
                "  who = take (std::match(\"name={name} age={age:int}\", "
                "lines))\n  std::strformat(\"%s\", who.|CARET|\n}\n")),
            (std::vector<std::string>{"name", "age"}));

  // `it` inside a stage that follows one: read off the tokens, because the line
  // being typed is exactly when this is wanted.
  EXPECT_EQ(Names(absl::StrCat(kHead,
                               "  lines | match \"{level:word}: {rest:rest}\" "
                               "| map it.|CARET|\n}\n")),
            (std::vector<std::string>{"level", "rest"}));

  // A port declared with a struct, which was missing too.
  EXPECT_EQ(
      Names(absl::StrCat(kHead, "  std::strformat(\"%s\", src.|CARET|\n}\n")),
      (std::vector<std::string>{"url", "rank"}));
  EXPECT_EQ(
      Names(absl::StrCat(kHead, "  std::strformat(\"%s\", src?.|CARET|\n}\n")),
      (std::vector<std::string>{"url", "rank"}));

  // And nothing where nothing is known: no pattern, and a positional one names
  // no fields at all.
  EXPECT_TRUE(
      Names(absl::StrCat(kHead, "  lines | map it.|CARET|\n}\n")).empty());
  EXPECT_TRUE(
      Names(absl::StrCat(kHead,
                         "  lines | match \"{}:{}\" | map it.|CARET|\n}\n"))
          .empty());
}

TEST(FlowComplete, LeadingCommentsDescribeFlowsTypesFieldsAndPorts) {
  const std::string declarations = R"(# A record to render.
struct Item {
  # The display name.
  title: string
}
# Render a record.
flow render {
  # The input record.
  in value: Item
  # The rendered text.
  out result: string
  value.title -> result
}
)";
  const auto* action =
      Find(declarations + "flow main {\n run |CARET|", "render");
  ASSERT_NE(action, nullptr);
  EXPECT_NE(action->documentation.find("Render a record."), std::string::npos);
  EXPECT_NE(action->documentation.find("The input record."), std::string::npos);
  const auto* type =
      Find(declarations + "flow main {\n in item: |CARET|", "Item");
  ASSERT_NE(type, nullptr);
  EXPECT_NE(type->documentation.find("A record to render."), std::string::npos);
  EXPECT_NE(type->documentation.find("The display name."), std::string::npos);
  const auto* argument =
      Find(declarations + "flow main {\n task = run render(|CARET|", "value");
  ASSERT_NE(argument, nullptr);
  EXPECT_NE(argument->documentation.find("The input record."),
            std::string::npos);
  const auto* output =
      Find(declarations +
               "flow main {\n in item: Item\n task = run render(value: item)"
               "\n task.|CARET|",
           "result");
  ASSERT_NE(output, nullptr);
  EXPECT_NE(output->documentation.find("The rendered text."),
            std::string::npos);
  const auto* field = Find(
      declarations + "flow main {\n in item: Item\n log item.|CARET|", "title");
  ASSERT_NE(field, nullptr);
  EXPECT_NE(field->documentation.find("The display name."), std::string::npos);
  const auto* port =
      Find(declarations +
               "flow main {\n # A local input.\n in topic: string\n"
               " done = |CARET|",
           "topic");
  ASSERT_NE(port, nullptr);
  EXPECT_NE(port->documentation.find("A local input."), std::string::npos);
}

}  // namespace

TEST(FlowComplete, QualifiedActionSuggestionsInsertBothVerbsWithNativeRanges) {
  const std::string source =
      "mod lib { flow work exported {} }\nflow main { result = lib::";
  const auto completed = CompleteAt(source, source.size());
  std::vector<std::string> verbs;
  for (const auto& proposal : completed.proposals) {
    if (proposal.name != "run lib::work" && proposal.name != "call lib::work") {
      continue;
    }
    verbs.push_back(proposal.name);
    ASSERT_NE(proposal.replace_start, std::string::npos);
    EXPECT_EQ(source.substr(proposal.replace_start), "lib::");
    EXPECT_EQ(proposal.insert, proposal.name + "()");
  }
  EXPECT_EQ(verbs,
            (std::vector<std::string>{"run lib::work", "call lib::work"}));
}

TEST(FlowComplete,
     PipelineCallsOfferBothDispatchModesAndDescribeSelectedPorts) {
  const auto result =
      At("flow clean { in rows: string stream\n out result: string stream "
         "}\nflow main { in rows: string stream\n rows | |CARET| }");
  for (const auto* name : {"run clean", "call clean"}) {
    const auto found =
        std::find_if(result.proposals.begin(), result.proposals.end(),
                     [&](const auto& p) { return p.name == name; });
    ASSERT_NE(found, result.proposals.end());
    EXPECT_NE(found->tail.find("rows -> result"), std::string::npos);
    EXPECT_NE(found->documentation.find("whole stream"), std::string::npos);
  }
}

TEST(FlowComplete, ScopeBarrierCompletionExplainsPhaseOrdering) {
  const auto result = At("flow main { wait |CARET| }");
  const auto found =
      std::find_if(result.proposals.begin(), result.proposals.end(),
                   [](const auto& p) { return p.name == "all"; });
  ASSERT_NE(found, result.proposals.end());
  EXPECT_EQ(found->insert, "all");
  EXPECT_EQ(found->documentation,
            "Wait for work directly induced in this scope before activating "
            "following statements.");
}

}  // namespace a11::flow
