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
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include <absl/strings/str_cat.h>
#include <absl/strings/str_join.h>
#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include "a11/flow/emit_json.h"
#include "a11/flow/format.h"
#include "a11/flow/parser.h"
#include "a11/flow/syntax.h"
#include "absl/strings/match.h"

namespace a11::flow {
namespace {

using syntax::As;
using syntax::NodeKind;

TEST(FlowParser, RequiredModifierPrecedesAnUpperOnlyFieldRange) {
  const auto parsed = Parse("struct Limited { value: string required ..4096 }");
  ASSERT_FALSE(parsed.HasErrors());
  ASSERT_EQ(parsed.dtos.size(), 1);
  ASSERT_EQ(parsed.dtos.front()->fields.size(), 1);
  const auto& field = *parsed.dtos.front()->fields.front();
  EXPECT_TRUE(field.required);
  EXPECT_FALSE(field.range.has_minimum);
  EXPECT_TRUE(field.range.has_maximum);
  EXPECT_EQ(field.minimum_source, nullptr);
  EXPECT_EQ(field.maximum_source, nullptr);
}

TEST(FlowConstant, NestedObjectsAndListsHaveIndependentValueOwnership) {
  auto object = syntax::Constant::Null();
  object.kind = syntax::Constant::Kind::kObject;
  auto list = syntax::Constant::Null();
  list.kind = syntax::Constant::Kind::kList;
  list.items.push_back(syntax::Constant::Null());
  list.items.push_back(syntax::Constant::String("original"));
  object.pairs.emplace_back("nested", std::move(list));
  auto copy = object;
  ASSERT_EQ(copy.pairs.size(), 1);
  ASSERT_EQ(copy.pairs.front().second.items.size(), 2);
  EXPECT_EQ(copy.pairs.front().second.items.front().kind,
            syntax::Constant::Kind::kNull);
  copy.pairs.front().second.items.back().text = "changed";
  EXPECT_EQ(object.pairs.front().second.items.back().text, "original");
  EXPECT_EQ(copy.pairs.front().second.items.back().text, "changed");
}

TEST(FlowParser, OptionalProjectionKeepsItsOperatorAndStage) {
  const ParseResult parsed = Parse(R"(
flow f {
  out output: std::any stream
  item = ({title: 1})?.title
  item?["value"] | present -> output
}
)");
  ASSERT_TRUE(parsed.diagnostics.empty());
  const auto* bind = As<syntax::Bind>(parsed.flows.front()->body[0].get());
  ASSERT_NE(bind, nullptr);
  const auto* attr = As<syntax::Attr>(bind->value.get());
  ASSERT_NE(attr, nullptr);
  EXPECT_TRUE(attr->optional);
  const auto* pipe = As<syntax::Pipe>(parsed.flows.front()->body[1].get());
  ASSERT_NE(pipe, nullptr);
  const auto* index = As<syntax::Index>(pipe->pipeline->source.get());
  ASSERT_NE(index, nullptr);
  EXPECT_TRUE(index->optional);
  ASSERT_EQ(pipe->pipeline->stages.size(), 1u);
  EXPECT_EQ(pipe->pipeline->stages[0]->name, "present");
}

std::vector<std::string> Codes(const ParseResult& result) {
  std::vector<std::string> codes;
  codes.reserve(result.diagnostics.size());
  for (const Diagnostic& diagnostic : result.diagnostics) {
    codes.push_back(diagnostic.code);
  }
  return codes;
}

std::vector<std::string> Messages(const ParseResult& result) {
  std::vector<std::string> messages;
  messages.reserve(result.diagnostics.size());
  for (const Diagnostic& diagnostic : result.diagnostics) {
    messages.push_back(diagnostic.message);
  }
  return messages;
}

/// The kinds of a flow's statements, which is the shape a test usually means.
std::vector<std::string> BodyKinds(const syntax::FlowDeclaration& flow) {
  std::vector<std::string> kinds;
  kinds.reserve(flow.body.size());
  for (const syntax::NodePtr& statement : flow.body) {
    kinds.emplace_back(syntax::NodeKindName(statement->kind));
  }
  return kinds;
}

// One flow using most of the grammar at once, kept in a single test so
// thirty: what matters is that a realistic flow comes out with the shape it was
// written in, and a per-construct test says less than this does.
constexpr std::string_view kResearch = R"flow(
# Look something up, then say what was found.
flow research {
  describe "Search, read and summarise."
  in  question: string required "What to look up"
  out answer:   string
  header "x-a11-budget" as budget default 3 "How many pages to read"

  nodes scratch

  hits = run web-search(query: question) timeout 30s via scratch
  for hit in hits.results parallel 2 {
    page = try call web-fetch(url: hit.url)
      with "accept": "text/html"
      forward headers "authorization"
    page.text | truncate 200 | where it != "" -> pages
  }
  close pages after hits
  repeat state = {"round": 0} max 6 {
    step = run think(state: state)
    state <- step.next

  } until step.next.done
  if (pages | count) > 0 {
    pages | join ", " -> answer
  } else {
    fail not_found "nothing to read"
  }
}
)flow";

// --- the entry flow ----------------------------------------------------------

TEST(FlowParser, ANamelessFlowIsTheEntryPoint) {
  const ParseResult parsed = Parse("flow {\n  describe \"a program\"\n}\n");
  EXPECT_TRUE(Codes(parsed).empty()) << absl::StrJoin(Codes(parsed), ", ");
  ASSERT_EQ(parsed.flows.size(), 1u);
  EXPECT_TRUE(parsed.flows[0]->entry);
  EXPECT_TRUE(parsed.flows[0]->name.text.empty());
}

TEST(FlowParser, ANamedFlowIsNotAnEntryPoint) {
  const ParseResult parsed = Parse("flow named { }\n");
  ASSERT_EQ(parsed.flows.size(), 1u);
  EXPECT_FALSE(parsed.flows[0]->entry);
  EXPECT_EQ(parsed.flows[0]->name.text, "named");
}

TEST(FlowParser, AFileMayHoldBothAnEntryFlowAndNamedOnes) {
  const ParseResult parsed =
      Parse("flow helper { }\nflow {\n}\nflow other { }\n");
  EXPECT_TRUE(Codes(parsed).empty()) << absl::StrJoin(Codes(parsed), ", ");
  ASSERT_EQ(parsed.flows.size(), 3u);
  EXPECT_FALSE(parsed.flows[0]->entry);
  EXPECT_TRUE(parsed.flows[1]->entry);
  EXPECT_FALSE(parsed.flows[2]->entry);
}

TEST(FlowParser, AnUnclosedEntryFlowSaysSoWithoutQuotingAnEmptyName) {
  const ParseResult parsed = Parse("flow {\n  in x: string\n");
  ASSERT_FALSE(parsed.diagnostics.empty());
  const std::vector<std::string> messages = Messages(parsed);
  bool mentioned = false;
  for (const std::string& message : messages) {
    // "Flow '' is missing its closing" would read as a file that forgot a name.
    mentioned = mentioned || absl::StrContains(message, "entry flow");
    EXPECT_EQ(message.find("Flow ''"), std::string::npos) << message;
  }
  EXPECT_TRUE(mentioned) << absl::StrJoin(messages, " | ");
}

TEST(FlowParser, ReadsAWholeFlowWithTheShapeItWasWrittenIn) {
  const ParseResult result = Parse(kResearch);
  ASSERT_TRUE(result.diagnostics.empty())
      << absl::StrJoin(Messages(result), "; ");
  ASSERT_EQ(result.flows.size(), 1u);
  const syntax::FlowDeclaration& flow = *result.flows.front();

  EXPECT_EQ(flow.name.text, "research");
  EXPECT_EQ(flow.description, "Search, read and summarise.");

  ASSERT_EQ(flow.ports.size(), 2u);
  EXPECT_EQ(flow.ports[0]->name.text, "question");
  EXPECT_EQ(flow.ports[0]->direction, syntax::PortDirection::kInput);
  EXPECT_EQ(flow.ports[0]->type.ToString(), "string");
  EXPECT_TRUE(flow.ports[0]->required);
  EXPECT_TRUE(flow.ports[0]->unary);
  EXPECT_EQ(flow.ports[0]->description, "What to look up");
  EXPECT_EQ(flow.ports[1]->direction, syntax::PortDirection::kOutput);

  ASSERT_EQ(flow.headers.size(), 1u);
  EXPECT_EQ(flow.headers[0]->name, "x-a11-budget");
  EXPECT_EQ(flow.headers[0]->alias.text, "budget");
  ASSERT_TRUE(flow.headers[0]->has_default);
  EXPECT_EQ(flow.headers[0]->default_value.integer, 3);

  EXPECT_EQ(BodyKinds(flow),
            (std::vector<std::string>{"nodes", "bind", "for-each", "close",
                                      "repeat", "if"}));

  // The call, its modifiers, and the pipeline feeding a port.
  const auto* bind = As<syntax::Bind>(flow.body[1].get());
  ASSERT_NE(bind, nullptr);
  const auto* call = As<syntax::CallExpression>(bind->value.get());
  ASSERT_NE(call, nullptr);
  EXPECT_EQ(call->action, "web-search");
  EXPECT_EQ(call->mode, "run");
  EXPECT_FALSE(call->tolerant);
  ASSERT_EQ(call->args.size(), 1u);
  EXPECT_EQ(call->args[0].port.text, "query");
  EXPECT_EQ(call->modifiers->timeout, absl::Seconds(30));
  EXPECT_EQ(call->modifiers->node_map.text, "scratch");

  const auto* loop = As<syntax::ForEach>(flow.body[2].get());
  ASSERT_NE(loop, nullptr);
  EXPECT_EQ(loop->variable().text, "hit");
  EXPECT_EQ(loop->parallel, 2);
  ASSERT_EQ(loop->body.size(), 2u);
  const auto* inner = As<syntax::Bind>(loop->body[0].get());
  ASSERT_NE(inner, nullptr);
  const auto* tolerant = As<syntax::CallExpression>(inner->value.get());
  ASSERT_NE(tolerant, nullptr);
  EXPECT_TRUE(tolerant->tolerant);
  EXPECT_EQ(tolerant->mode, "call");
  ASSERT_EQ(tolerant->modifiers->headers.size(), 1u);
  EXPECT_EQ(tolerant->modifiers->headers[0].first, "accept");
  EXPECT_EQ(tolerant->modifiers->forward,
            (std::vector<std::string>{"authorization"}));

  const auto* pipe = As<syntax::Pipe>(loop->body[1].get());
  ASSERT_NE(pipe, nullptr);
  ASSERT_EQ(pipe->pipeline->stages.size(), 2u);
  EXPECT_EQ(pipe->pipeline->stages[0]->name, "truncate");
  EXPECT_EQ(pipe->pipeline->stages[0]->number, 200);
  EXPECT_TRUE(pipe->pipeline->stages[0]->is_integer);
  EXPECT_EQ(pipe->pipeline->stages[1]->name, "where");
  EXPECT_EQ(pipe->pipeline->stages[1]->argument->kind, NodeKind::kBinary);
  ASSERT_EQ(pipe->targets.size(), 1u);

  const auto* drain = As<syntax::Close>(flow.body[3].get());
  ASSERT_NE(drain, nullptr);
  ASSERT_EQ(drain->after.size(), 1u);
  EXPECT_EQ(drain->after[0].text, "hits");

  const auto* repeat = As<syntax::Repeat>(flow.body[4].get());
  ASSERT_NE(repeat, nullptr);
  EXPECT_EQ(repeat->variable.text, "state");
  EXPECT_EQ(repeat->max_iterations, 6);
  // `{"round": 0}` is a value here even though a `{` opens a block two tokens
  // later: a repeat's start is an expression, and the block is what follows it.
  EXPECT_EQ(repeat->start->kind, NodeKind::kObjectLiteral);
  EXPECT_EQ(BodyKinds(*result.flows.front()).size(), flow.body.size());

  const auto* branch = As<syntax::If>(flow.body[5].get());
  ASSERT_NE(branch, nullptr);
  EXPECT_EQ(branch->condition->kind, NodeKind::kBinary);
  ASSERT_EQ(branch->then_body.size(), 1u);
  ASSERT_EQ(branch->else_body.size(), 1u);
  EXPECT_EQ(branch->else_body[0]->kind, NodeKind::kFail);
}

TEST(FlowParser, LogAndLogfReadTheSameTailAsAStatementAndAsAStage) {
  const ParseResult result = Parse(
      "flow f {\n"
      "  in a: string stream\n"
      "  out b: string stream\n"
      "  if a { log warning it2 }\n"
      "  a | log | logf \"saw %s, %s\" it, a -> b\n"
      "  log \"done\" after b\n"
      "}\n");
  ASSERT_EQ(result.flows.size(), 1u);
  const syntax::FlowDeclaration& flow = *result.flows.front();

  // The statement inside the `if`: a level and a value.
  const auto* branch = As<syntax::If>(flow.body[0].get());
  ASSERT_NE(branch, nullptr);
  const auto* logged = As<syntax::Log>(branch->then_body.front().get());
  ASSERT_NE(logged, nullptr);
  EXPECT_EQ(logged->tail.level.text, "warning");
  EXPECT_FALSE(logged->tail.has_format);
  ASSERT_EQ(logged->tail.arguments.size(), 1u);

  // The two stages: `log` with nothing written, and `logf` with a format and
  // two values to fill it.
  const auto* pipe = As<syntax::Pipe>(flow.body[1].get());
  ASSERT_NE(pipe, nullptr);
  ASSERT_EQ(pipe->pipeline->stages.size(), 2u);
  const syntax::Stage& bare = *pipe->pipeline->stages[0];
  EXPECT_EQ(bare.name, "log");
  EXPECT_EQ(bare.takes, vocabulary::StageArgument::kLog);
  EXPECT_TRUE(bare.log.level.Empty());
  EXPECT_TRUE(bare.log.arguments.empty());
  const syntax::Stage& formatted = *pipe->pipeline->stages[1];
  EXPECT_EQ(formatted.name, "logf");
  EXPECT_EQ(formatted.takes, vocabulary::StageArgument::kLogFormat);
  EXPECT_TRUE(formatted.log.has_format);
  EXPECT_EQ(formatted.log.format, "saw %s, %s");
  EXPECT_EQ(formatted.log.arguments.size(), 2u);

  // A trailing `after`, as `fail` takes one.
  const auto* last = As<syntax::Log>(flow.body[2].get());
  ASSERT_NE(last, nullptr);
  ASSERT_EQ(last->after.size(), 1u);
  EXPECT_EQ(last->after[0].text, "b");
}

TEST(FlowParser, LogIsStillANameWhereTheGrammarWantsOne) {
  // Making a word open a statement makes it a keyword *there* and nowhere else.
  const ParseResult result = Parse(
      "flow f {\n"
      "  in a: string stream\n"
      "  out log: string stream\n"
      "  a -> log\n"
      "  log | count -> n\n"
      "}\n");
  EXPECT_TRUE(result.diagnostics.empty())
      << absl::StrJoin(Messages(result), "; ");
  ASSERT_EQ(result.flows.size(), 1u);
  const syntax::FlowDeclaration& flow = *result.flows.front();
  EXPECT_EQ(flow.ports[1]->name.text, "log");
  EXPECT_EQ(BodyKinds(flow), (std::vector<std::string>{"pipe", "pipe"}));
}

TEST(FlowParser, UnderscoreOnItsOwnIsTheDiscardAndNotAName) {
  const ParseResult result = Parse(
      "flow f {\n"
      "  in a: string stream\n"
      "  out b: string stream\n"
      "  a -> b, _\n"
      "  a | count -> _\n"
      "}\n");
  EXPECT_TRUE(result.diagnostics.empty())
      << absl::StrJoin(Messages(result), "; ");
  ASSERT_EQ(result.flows.size(), 1u);
  const syntax::FlowDeclaration& flow = *result.flows.front();
  ASSERT_EQ(flow.body.size(), 2u);
  const auto* tee = As<syntax::Pipe>(flow.body[0].get());
  ASSERT_NE(tee, nullptr);
  ASSERT_EQ(tee->targets.size(), 2u);
  EXPECT_EQ(tee->targets[0]->kind, NodeKind::kName);
  EXPECT_EQ(tee->targets[1]->kind, NodeKind::kDiscard);
  const auto* counted = As<syntax::Pipe>(flow.body[1].get());
  ASSERT_NE(counted, nullptr);
  ASSERT_EQ(counted->targets.size(), 1u);
  EXPECT_EQ(counted->targets[0]->kind, NodeKind::kDiscard);

  // Only `_` exactly: an underscore is an ordinary letter in a name, so a name
  // that merely holds one -- or starts with one -- is still a name.
  const ParseResult named = Parse(
      "flow f {\n"
      "  in _a: string stream\n"
      "  out b_c: string stream\n"
      "  _a -> b_c\n"
      "}\n");
  EXPECT_TRUE(named.diagnostics.empty())
      << absl::StrJoin(Messages(named), "; ");
  ASSERT_EQ(named.flows.size(), 1u);
  const auto* piped = As<syntax::Pipe>(named.flows.front()->body[0].get());
  ASSERT_NE(piped, nullptr);
  EXPECT_EQ(piped->targets[0]->kind, NodeKind::kName);
  EXPECT_EQ(As<syntax::Name>(piped->targets[0].get())->name, "b_c");
}

TEST(FlowParser, UncountedSkipExplainsThatUnusedOutputsAreAutomatic) {
  const ParseResult result = Parse("flow f { skip call.output }");
  ASSERT_EQ(result.diagnostics.size(), 1u);
  EXPECT_EQ(result.diagnostics[0].code, "flow.syntax.unexpected");
  EXPECT_NE(result.diagnostics[0].message.find("drained automatically"),
            std::string::npos);
}

TEST(FlowParser, SkipStillTakesACountedSingleReference) {
  const ParseResult result = Parse(
      "flow f {\n"
      "  in  rows: string stream\n"
      "  skip 1 rows\n"
      "}\n");
  ASSERT_TRUE(result.diagnostics.empty())
      << absl::StrJoin(Messages(result), "; ");
  const auto* skip = As<syntax::Skip>(result.flows[0]->body.back().get());
  ASSERT_NE(skip, nullptr);
  ASSERT_EQ(skip->count, 1);
  ASSERT_EQ(skip->targets.size(), 1u);
  ASSERT_NE(skip->targets[0].pipeline, nullptr);
  EXPECT_EQ(skip->targets[0].pipeline->source->kind, NodeKind::kName);
}

TEST(FlowParser, ANoteAboutTheOnlyPlaceAWordMeansTwoThings) {
  // `then` and `where` may go without their pipe; a word spelled like a stage
  // with nothing after it is a name.
  const ParseResult bare = Parse("flow f { in a: string\n a where it -> b }");
  ASSERT_TRUE(bare.diagnostics.empty());
  const auto* pipe = As<syntax::Pipe>(bare.flows[0]->body[0].get());
  ASSERT_NE(pipe, nullptr);
  ASSERT_EQ(pipe->pipeline->stages.size(), 1u);

  const ParseResult name = Parse("flow f { in a: string\n where -> b }");
  ASSERT_TRUE(name.diagnostics.empty());
  const auto* named = As<syntax::Pipe>(name.flows[0]->body[0].get());
  ASSERT_NE(named, nullptr);
  EXPECT_TRUE(named->pipeline->stages.empty());
  EXPECT_EQ(named->pipeline->source->kind, NodeKind::kName);

  // And a statement word left of a `->` is a name too.
  const ParseResult keyword = Parse("flow f { in a: string\n skip -> b }");
  ASSERT_TRUE(keyword.diagnostics.empty());
  EXPECT_EQ(keyword.flows[0]->body[0]->kind, NodeKind::kPipe);
}

TEST(FlowParser, FailuresIntoAcceptsANameAlsoUsedAsAnArgument) {
  const ParseResult result = Parse(R"(
flow f {
  in input: int stream
  out good: int stream
  out total: int
  failures = node()
  input | try map it failures
    into failures -> good
  input | sum failures -> total
}
)");
  ASSERT_TRUE(result.diagnostics.empty())
      << absl::StrJoin(Messages(result), "; ");
  const auto* routed = As<syntax::Pipe>(result.flows[0]->body[1].get());
  ASSERT_NE(routed, nullptr);
  ASSERT_EQ(routed->pipeline->stages.size(), 1u);
  const auto* target =
      As<syntax::Name>(routed->pipeline->stages[0]->failures.get());
  ASSERT_NE(target, nullptr);
  EXPECT_EQ(target->name, "failures");
  const auto* summed = As<syntax::Pipe>(result.flows[0]->body[2].get());
  ASSERT_NE(summed, nullptr);
  ASSERT_EQ(summed->pipeline->stages.size(), 1u);
  const auto* argument =
      As<syntax::Name>(summed->pipeline->stages[0]->argument.get());
  ASSERT_NE(argument, nullptr);
  EXPECT_EQ(argument->name, "failures");
}

TEST(FlowParser, ADescriptionMayStandOnTheLineBelowWhatItDescribes) {
  // Prose that says anything runs past the width of the declaration it belongs
  // to, so it may go underneath it -- at any indentation, or none.
  const ParseResult result = Parse(
      "flow f {\n"
      "  describe\n"
      "    \"What this flow is for.\"\n"
      "  in  question: string required\n"
      "      \"What to find out, at length.\"\n"
      "  out answer: string\n"
      "\"not indented at all\"\n"
      "  header \"x-a11-budget\" as budget default 3\n"
      "    \"How many pages to read.\"\n"
      "}\n");
  ASSERT_TRUE(result.diagnostics.empty())
      << absl::StrJoin(Messages(result), "; ");
  ASSERT_EQ(result.flows.size(), 1u);
  const syntax::FlowDeclaration& flow = *result.flows.front();
  EXPECT_EQ(flow.description, "What this flow is for.");
  ASSERT_EQ(flow.ports.size(), 2u);
  EXPECT_EQ(flow.ports[0]->description, "What to find out, at length.");
  EXPECT_TRUE(flow.ports[0]->required);
  EXPECT_EQ(flow.ports[1]->description, "not indented at all");
  ASSERT_EQ(flow.headers.size(), 1u);
  EXPECT_EQ(flow.headers[0]->description, "How many pages to read.");
  EXPECT_TRUE(flow.body.empty());
}

TEST(FlowParser, TryFrontsThreeDifferentThingsToldApartByWhatFollows) {
  // `try` is the one word in the language that fronts three shapes, and the
  // test exists because getting the lookahead off by one silently reclassified
  // every `try run` in the repository as a pipe -- `Peek(0)` is.
  struct Case {
    std::string_view body;
    syntax::NodeKind kind;
  };

  for (const Case& one : {
           Case{"  try run t(p: a)\n", syntax::NodeKind::kCallStatement},
           Case{"  try run t(p: a)\n", syntax::NodeKind::kCallStatement},
           Case{"  try call t(p: a)\n", syntax::NodeKind::kCallStatement},
           Case{"  try a -> o\n", syntax::NodeKind::kPipe},
           Case{"  try a | first 1 -> o\n", syntax::NodeKind::kPipe},
           Case{"  try { a -> o }\n", syntax::NodeKind::kBlock},
       }) {
    const ParseResult result =
        Parse(absl::StrCat("flow f {\n  in a: string stream\n"
                           "  out o: string stream\n",
                           one.body, "}\n"));
    ASSERT_TRUE(result.diagnostics.empty())
        << one.body << " gave " << absl::StrJoin(Messages(result), "; ");
    ASSERT_EQ(result.flows.size(), 1u) << one.body;
    ASSERT_FALSE(result.flows.front()->body.empty()) << one.body;
    EXPECT_EQ(result.flows.front()->body.front()->kind, one.kind)
        << one.body << " read as "
        << syntax::NodeKindName(result.flows.front()->body.front()->kind);
  }
}

TEST(FlowParser, ACallStartsAPipelineOnlyWhenFollowedByPipeOrArrow) {
  const ParseResult parsed = Parse(R"(
flow main {
  out output: string stream
  run echo()
  run echo() -> output
  run echo() | map it -> output
}
)");
  ASSERT_TRUE(parsed.diagnostics.empty())
      << absl::StrJoin(Messages(parsed), "; ");
  ASSERT_EQ(parsed.flows.size(), 1u);
  const auto& body = parsed.flows.front()->body;
  ASSERT_EQ(body.size(), 3u);
  EXPECT_NE(syntax::As<syntax::CallStatement>(body[0].get()), nullptr);
  for (size_t i : {1u, 2u}) {
    const auto* pipe = syntax::As<syntax::Pipe>(body[i].get());
    ASSERT_NE(pipe, nullptr);
    EXPECT_NE(syntax::As<syntax::CallExpression>(pipe->pipeline->source.get()),
              nullptr);
  }
}

TEST(FlowParser, ALoopMayBeNamedAndMayCarryAnAfter) {
  const ParseResult result = Parse(
      "flow f {\n  in w: string stream\n  out o: string stream\n"
      "  taken = node()\n  first = run t()\n"
      "  done = for x in w { x -> taken } after first\n"
      "  close taken after done\n  taken -> o\n}\n");
  ASSERT_TRUE(result.diagnostics.empty())
      << absl::StrJoin(Messages(result), "; ");
  ASSERT_EQ(result.flows.size(), 1u);
  const syntax::Node* bound = result.flows.front()->body[2].get();
  ASSERT_EQ(bound->kind, syntax::NodeKind::kBind);
  const auto* bind = syntax::As<syntax::Bind>(bound);
  ASSERT_NE(bind->value, nullptr);
  ASSERT_EQ(bind->value->kind, syntax::NodeKind::kForEach);
  const auto* loop = syntax::As<syntax::ForEach>(bind->value.get());
  ASSERT_EQ(loop->after.size(), 1u);
  EXPECT_EQ(loop->after.front().text, "first");
}

TEST(FlowParser, AfterTakesACommaSeparatedList) {
  const ParseResult result = Parse(
      "flow f {\n"
      "  first = run a()\n"
      "  second = run b()\n"
      "  run c() after first,\n"
      "    second\n"
      "  close done after first, second\n"
      "}\n");
  ASSERT_TRUE(result.diagnostics.empty())
      << absl::StrJoin(Messages(result), "; ");
  const auto* call = As<syntax::CallStatement>(result.flows[0]->body[2].get());
  ASSERT_NE(call, nullptr);
  ASSERT_EQ(call->call->modifiers->after.size(), 2u);
  EXPECT_EQ(call->call->modifiers->after[0].text, "first");
  EXPECT_EQ(call->call->modifiers->after[1].text, "second");
  const auto* drain = As<syntax::Close>(result.flows[0]->body[3].get());
  ASSERT_NE(drain, nullptr);
  ASSERT_EQ(drain->after.size(), 2u);
}

TEST(FlowParser, InsideBracketsALineBreakIsWhitespace) {
  // A break inside `{ }`, `[ ]` or `( )` ends nothing -- the closing bracket is
  // what ends it -- so an operator may begin the next line.
  for (const std::string_view wrapped : {
           "  l | map {\"a\": std::startswith(it, \"B\")\n       or "
           "std::endswith(it, \"E\")} -> o\n",
           "  l | map {\"a\": std::len(it) > 1\n       and std::len(it) < 9} "
           "-> o\n",
           "  l | map {\"a\": std::len(it)\n       > 1} -> o\n",
           "  l | map {\"a\": std::len(it)\n       + 1} -> o\n",
           "  l | map [std::len(it) > 1\n       and std::len(it) < 9] -> o\n",
           "  l | map (std::len(it)\n       + 1) -> o\n",
       }) {
    const ParseResult result = Parse(absl::StrCat(
        "flow f {\n  in l: string stream\n  out o: std::json stream\n", wrapped,
        "}\n"));
    EXPECT_TRUE(result.diagnostics.empty())
        << wrapped << " gave " << absl::StrJoin(Messages(result), "; ");
  }
}

TEST(FlowParser, OperatorsContinueExpressionsAcrossSoftNewlines) {
  const ParseResult result = Parse(
      "flow f {\n  in l: string stream\n  out o: string stream\n  l where "
      "std::startswith(it, \"B\")\n  or std::endswith(it, \"E\") -> o\n}\n");
  EXPECT_TRUE(result.diagnostics.empty());
}

TEST(FlowParser, AStringWithSomethingAfterItIsAStatementAndNotADescription) {
  // What makes the form above unambiguous: a description is *alone* on its
  // line.
  const ParseResult result = Parse(
      "flow f {\n"
      "  in  a: string\n"
      "  out b: string\n"
      "  \"a literal\" -> b\n"
      "}\n");
  ASSERT_TRUE(result.diagnostics.empty())
      << absl::StrJoin(Messages(result), "; ");
  EXPECT_EQ(result.flows[0]->ports[0]->description, "");
  ASSERT_EQ(result.flows[0]->body.size(), 1u);
  EXPECT_EQ(result.flows[0]->body[0]->kind, NodeKind::kPipe);
}

TEST(FlowParser, ATripleQuotedStringHoldsLineBreaksAndLosesItsIndentation) {
  const ParseResult result = Parse(
      "flow f {\n"
      "  describe \"\"\"\n"
      "    What this flow is for.\n"
      "\n"
      "      An indented line, kept indented.\n"
      "    \"\"\"\n"
      "  in a: string\n"
      "  out b: string\n"
      "  \"\"\"a value, in a statement\"\"\" -> b\n"
      "}\n");
  ASSERT_TRUE(result.diagnostics.empty())
      << absl::StrJoin(Messages(result), "; ");
  const syntax::FlowDeclaration& flow = *result.flows.front();
  // The blank first line and the whitespace-only last one go; the indentation
  // every remaining line shares comes off, and what one line has *extra* stays.
  EXPECT_EQ(flow.description,
            "What this flow is for.\n\n  An indented line, kept indented.");
  const auto* pipe = As<syntax::Pipe>(flow.body[0].get());
  ASSERT_NE(pipe, nullptr);
  const auto* literal = As<syntax::Literal>(pipe->pipeline->source.get());
  ASSERT_NE(literal, nullptr);
  EXPECT_EQ(literal->value.text, "a value, in a statement");
}

TEST(FlowParser, KeywordsMayBeShoutedAndMixedCaseIsAName) {
  const ParseResult shouted =
      Parse("FLOW f { IN a: STRING REQUIRED\n OUT b: STRING\n a -> b }");
  ASSERT_TRUE(shouted.diagnostics.empty());
  ASSERT_EQ(shouted.flows.size(), 1u);
  EXPECT_TRUE(shouted.flows[0]->ports[0]->required);

  const ParseResult mixed = Parse("flow f { out a: bool\n True -> a }");
  ASSERT_TRUE(mixed.diagnostics.empty());
  const auto* pipe = As<syntax::Pipe>(mixed.flows[0]->body[0].get());
  ASSERT_NE(pipe, nullptr);
  // `TRUE` is the literal; `True` is a name, and resolving it is what fails.
  EXPECT_EQ(pipe->pipeline->source->kind, NodeKind::kName);
}

TEST(FlowParser, AProblemCostsItsOwnLineAndNothingMore) {
  // The property the whole recovering design exists for: a mistake in the
  // middle of a flow does not hide what is around it.
  const ParseResult result = Parse(
      "flow f {\n"
      "  in  a: string\n"
      "  out b: string\n"
      "  a | wat -> b\n"
      "  a -> b\n"
      "}\n");
  EXPECT_EQ(Codes(result),
            (std::vector<std::string>{"flow.form.unknown-stage"}));
  ASSERT_EQ(result.flows.size(), 1u);
  // Both statements are there, and the ports around them too.
  EXPECT_EQ(result.flows[0]->ports.size(), 2u);
  EXPECT_EQ(BodyKinds(*result.flows[0]),
            (std::vector<std::string>{"pipe", "pipe"}));
}

TEST(FlowParser, ReportsEveryProblemRatherThanTheFirst) {
  const ParseResult result = Parse(
      "flow f {\n"
      "  in  a: string\n"
      "  a | wat -> b\n"
      "  a | nope -> b\n"
      "  nothing(1) -> b\n"
      "}\n");
  EXPECT_EQ(Codes(result),
            (std::vector<std::string>{"flow.form.unknown-stage",
                                      "flow.form.unknown-stage"}));
}

TEST(FlowParser, ExplainsAnUngroupedStringPipelineInAnObjectField) {
  const std::string source = R"(
flow main {
  in items: object stream
  out c: object stream
  items | map {name: it.name, desc: std::string(it.schema.description) | truncate 1500, props: it.schema.original_input_schema} -> c
}
)";
  const ParseResult parsed = Parse(source);
  ASSERT_EQ(parsed.diagnostics.size(), 1u)
      << absl::StrJoin(Messages(parsed), "; ");
  const Diagnostic& diagnostic = parsed.diagnostics.front();
  EXPECT_EQ(diagnostic.code, "flow.syntax.ungrouped-pipeline");
  EXPECT_NE(diagnostic.message.find("A unary string cannot start a pipeline "
                                    "in an object field without parentheses"),
            std::string::npos);
  EXPECT_EQ(diagnostic.range.start.offset, source.find("| truncate 1500"));
  ASSERT_EQ(diagnostic.fixes.size(), 1u);
  const Fix& fix = diagnostic.fixes.front();
  ASSERT_EQ(fix.edits.size(), 2u);
  std::string repaired = source;
  for (auto it = fix.edits.rbegin(); it != fix.edits.rend(); ++it) {
    repaired.replace(it->start, it->end - it->start, it->text);
  }
  EXPECT_TRUE(Parse(repaired).diagnostics.empty()) << repaired;
}

TEST(FlowParser, ScalarStringPipelineAtStatementLevelStillParses) {
  const ParseResult parsed = Parse(R"(
flow main {
  out c: string stream
  "hello" | truncate 2 -> c
}
)");
  EXPECT_TRUE(parsed.diagnostics.empty())
      << absl::StrJoin(Messages(parsed), "; ");
}

TEST(FlowParser, UngroupedPipelinesNameTheValuePositionAndRepairIt) {
  struct Case {
    std::string_view statement;
    std::string_view position;
  };

  const Case cases[] = {
      {"v = [text | truncate 3, 1]", "a list element"},
      {"v = [text where it != null, 1]", "a list element"},
      {"v = {a: 1}[text | truncate 3]", "an index"},
      {"if text | count > 0 { log text }", "a condition"},
      {"repeat { log text } until text | count > 0", "a condition"},
      {"repeat state = text | truncate 3 { log state }",
       "a repeat initializer"},
      {"for item in text parallel text | count { log item }",
       "a parallel count"},
      {"log text | truncate 3", "a statement value"},
      {"logf \"%s\" text | truncate 3", "a statement value"},
      {"fail invalid_argument text | truncate 3", "a statement value"},
      {"abort text invalid_argument text | truncate 3", "a statement value"},
  };
  for (const Case& one : cases) {
    const std::string source = absl::StrCat(
        "flow main {\n in text: string stream\n ", one.statement, "\n}\n");
    const ParseResult parsed = Parse(source);
    ASSERT_EQ(parsed.diagnostics.size(), 1u)
        << one.statement << ": " << absl::StrJoin(Messages(parsed), "; ");
    const Diagnostic& diagnostic = parsed.diagnostics.front();
    EXPECT_EQ(diagnostic.code, "flow.syntax.ungrouped-pipeline")
        << one.statement;
    EXPECT_NE(diagnostic.message.find(one.position), std::string::npos)
        << one.statement;
    ASSERT_EQ(diagnostic.fixes.size(), 1u) << one.statement;
    std::string repaired = source;
    for (auto it = diagnostic.fixes.front().edits.rbegin();
         it != diagnostic.fixes.front().edits.rend(); ++it) {
      repaired.replace(it->start, it->end - it->start, it->text);
    }
    EXPECT_TRUE(Parse(repaired).diagnostics.empty()) << repaired;
  }
}

TEST(FlowParser, SaysWhatIsMissingInTheWordsThePythonCompilerUses) {
  struct Case {
    std::string_view source;
    std::string_view code;
    std::string_view message;
  };

  // The sentences are the reference implementation's, because they are what the
  // suite and the documentation already quote.
  const Case cases[] = {
      {"flow f { in a: stream string\n }", "flow.form.port-modifier-order",
       "'stream' follows the type: write 'a: TYPE stream'"},
      {"flow f { in a: std::list[string\n }", "flow.syntax.unexpected",
       "Expected ']'"},
      {"flow f { in a: string\n out b: string\n a -> b b -> b }",
       "flow.syntax.statement-end", "one statement per line"},
      {"flow f { in a: string", "flow.syntax.unclosed", "missing its closing"},
      {"flow wrong { out o: string\n x = run thing(a: \"b\") forward \"x\"\n"
       " x.out -> o }",
       "flow.syntax.unexpected", "Expected 'headers'"},
      {"flow wrong { out o: string stream\n n = node\n n -> o }",
       "flow.form.node-parentheses", "takes parentheses"},
      {"flow wrong { in w: string stream\n skip 0 w }",
       "flow.form.count-not-positive", "counts whole values"},
      {"flow wrong { in w: string stream\n skip 1.5 w }",
       "flow.form.count-not-positive", "counts whole values"},
      {"flow f { in a: string\n a | first -> b }", "flow.form.stage-argument",
       "Expected a count for 'first'"},
      // The tail a stage may carry, and what each part of it needs.
      {"flow f { in w: string stream\n out o: string stream\n"
       " w | collect parallel 4 -> o }",
       "flow.form.stage-not-parallel", "nothing for 'parallel' to run at once"},
      {"flow f { in w: string stream\n out o: string stream\n"
       " w | map it unordered -> o }",
       "flow.form.unordered-without-parallel", "needs 'parallel n'"},
      {"flow f { in w: string stream\n out o: string stream\n out b: std::json "
       "stream\n w | map it failures into b -> o }",
       "flow.form.into-without-try", "has to be a 'try'"},
      {"flow f { in w: number stream\n out o: number\n"
       " w | fold it as total, total + it -> o }",
       "flow.form.fold-start", "starts from a literal"},
      {"flow f { in w: number stream\n out o: number\n"
       " w | fold 0, it -> o }",
       "flow.form.fold-name", "names what it carries"},
      {"# nothing here\n", "flow.syntax.unexpected",
       "A flow file must declare at least one flow or struct."},
  };
  for (const Case& one : cases) {
    const ParseResult result = Parse(one.source);
    ASSERT_FALSE(result.diagnostics.empty()) << one.source;
    bool found = false;
    for (const Diagnostic& diagnostic : result.diagnostics) {
      if (diagnostic.code == one.code &&
          diagnostic.message.find(one.message) != std::string::npos) {
        found = true;
      }
    }
    EXPECT_TRUE(found) << one.source << " gave "
                       << absl::StrJoin(Messages(result), "; ");
  }
}

TEST(FlowParser, EveryDiagnosticCodeItProducesIsPublished) {
  // The contract `a11 flow codes` and the documentation stand on: a code a
  // toolchain can see is a code the table explains.
  const std::string_view sources[] = {
      "flow f { in a: stream string\n }",
      "flow f { in a: std::list[string\n }",
      "flow f { in a: string\n a -> b b -> b }",
      "flow f { in a: string",
      "flow f { out o: string\n n = node\n n -> o }",
      "flow f { in w: string stream\n skip 0 w }",
      "flow f { in a: string\n a | wat -> b }",
      "flow f { in a: string\n a | first -> b }",
      "flow f { out o: string\n nothing(1) -> o }",
      "flow f { header \"x-a\" default a }",
      "flow f { out o: string\n x = run t(a: \"b\") headers \"x\"\n x.o -> o }",
      "not a flow at all",
      "flow f { in a: string\n [1, 2 }",
  };
  for (const std::string_view source : sources) {
    for (const Diagnostic& diagnostic : Parse(source).diagnostics) {
      EXPECT_NE(FindCode(diagnostic.code), nullptr)
          << diagnostic.code << " from " << source;
    }
  }
}

TEST(FlowParser, StopsRatherThanSpinsOnTextThatIsNotAFlowAtAll) {
  const std::string_view sources[] = {
      "",
      "}",
      "{",
      "flow",
      "flow f",
      "flow f {",
      "flow f {\n a",
      "flow f { a -> }",
      "flow f { a | }",
      "flow f { a( }",
      "flow f { in }",
      "flow f { in a: }",
      "flow f { for }",
      "flow f { if { } }",
      "flow f { repeat }",
      "flow f { x = }",
      "flow f { \"s\" }",
      "flow f { a -> b, }",
      "flow f { {\"a\": } }",
      ",,,,",
      "flow f { a | then }",
      "flow f { status }",
      "flow f { a[ }",
  };
  for (const std::string_view source : sources) {
    const ParseResult result = Parse(source);
    // Something was wrong with every one of these, and it was said out loud.
    EXPECT_TRUE(result.HasErrors()) << source;
    EXPECT_NE(result.FirstError(), nullptr) << source;
  }
}

TEST(FlowParser, TheFirstErrorIsWhatAStrictCallerRefusesWith) {
  const ParseResult result = Parse("flow f { in a: string\n a | wat -> b\n }");
  const Diagnostic* first = result.FirstError();
  ASSERT_NE(first, nullptr);
  EXPECT_EQ(first->code, "flow.form.unknown-stage");
  // The position the Python `FlowSyntaxError` carries: 1-based, at the word.
  EXPECT_EQ(first->range.start.line, 2);
  EXPECT_EQ(first->range.start.column, 6);
  EXPECT_EQ(first->flow, "f");
}

TEST(FlowParser, CallArgumentsMayUseSameNamedSources) {
  const ParseResult parsed = Parse(
      "flow f { in i1: int\n in i2: int\n"
      "  result = run target(i2, i1: i1)\n }");
  ASSERT_FALSE(parsed.HasErrors()) << absl::StrJoin(Messages(parsed), "\n");
  const auto* bind = As<syntax::Bind>(parsed.flows[0]->body[0].get());
  ASSERT_NE(bind, nullptr);
  const auto* call = As<syntax::CallExpression>(bind->value.get());
  ASSERT_NE(call, nullptr);
  ASSERT_EQ(call->args.size(), 2u);
  EXPECT_EQ(call->args[0].port.text, "i2");
  const auto* source = As<syntax::Name>(call->args[0].pipeline->source.get());
  ASSERT_NE(source, nullptr);
  EXPECT_EQ(source->name, "i2");
  EXPECT_EQ(source->location.start, call->args[0].port.location.start);
  EXPECT_EQ(call->args[1].port.text, "i1");
}

TEST(FlowParser, CallShorthandRequiresASourceName) {
  for (const std::string_view word : {"true", "false", "null", "_"}) {
    const ParseResult parsed =
        Parse(absl::StrCat("flow f { run target(", word, ") }"));
    EXPECT_TRUE(parsed.HasErrors()) << word;
    EXPECT_EQ(Codes(parsed),
              (std::vector<std::string>{"flow.syntax.unexpected"}))
        << word;
  }
  const ParseResult implicit = Parse("flow f { x = run target(it) }");
  ASSERT_FALSE(implicit.HasErrors());
  const auto* bind = As<syntax::Bind>(implicit.flows[0]->body[0].get());
  ASSERT_NE(bind, nullptr);
  const auto* call = As<syntax::CallExpression>(bind->value.get());
  ASSERT_NE(call, nullptr);
  ASSERT_EQ(call->args.size(), 1u);
  EXPECT_NE(As<syntax::It>(call->args[0].pipeline->source.get()), nullptr);
}

TEST(FlowParser, PipelinesAreArgumentsWithoutExtraParentheses) {
  const ParseResult parsed = Parse(R"(
flow main {
  in text: string stream
  in other: string stream
  value = std::startswith(text | truncate 3, "a")
  streams = zip(text | truncate 3, other)
  node-id = node("identifier" | truncate 3)
  action = run target(text: text | truncate 3)
}
)");
  ASSERT_TRUE(parsed.diagnostics.empty())
      << absl::StrJoin(Messages(parsed), "; ");
  const auto& body = parsed.flows.front()->body;
  ASSERT_EQ(body.size(), 4u);
  const auto* value = As<syntax::Bind>(body[0].get());
  const auto* streams = As<syntax::Bind>(body[1].get());
  const auto* node_id = As<syntax::Bind>(body[2].get());
  const auto* action_bind = As<syntax::Bind>(body[3].get());
  ASSERT_NE(value, nullptr);
  ASSERT_NE(streams, nullptr);
  ASSERT_NE(node_id, nullptr);
  ASSERT_NE(action_bind, nullptr);
  const auto* builtin = As<syntax::Builtin>(value->value.get());
  ASSERT_NE(builtin, nullptr);
  ASSERT_EQ(builtin->args.size(), 2u);
  EXPECT_NE(As<syntax::PipelineValue>(builtin->args[0].get()), nullptr);
  const auto* zip = As<syntax::Zip>(streams->value.get());
  ASSERT_NE(zip, nullptr);
  ASSERT_EQ(zip->sources.size(), 2u);
  EXPECT_NE(As<syntax::PipelineValue>(zip->sources[0].get()), nullptr);
  const auto* node = As<syntax::NodeExpression>(node_id->value.get());
  ASSERT_NE(node, nullptr);
  EXPECT_NE(As<syntax::PipelineValue>(node->id.get()), nullptr);
  const auto* action = As<syntax::CallExpression>(action_bind->value.get());
  ASSERT_NE(action, nullptr);
  ASSERT_EQ(action->args.size(), 1u);
  EXPECT_EQ(action->args[0].pipeline->stages.size(), 1u);
}

TEST(FlowParser, ActionShorthandRejectsAnythingButASingleName) {
  for (const std::string_view expression :
       {"text | truncate 3", "text.name", "text + \"x\""}) {
    const std::string source = absl::StrCat(
        "flow main {\n in text: string stream\n action = run target(",
        expression, ")\n}\n");
    const ParseResult parsed = Parse(source);
    ASSERT_EQ(parsed.diagnostics.size(), 1u) << expression;
    const Diagnostic& diagnostic = parsed.diagnostics.front();
    EXPECT_EQ(diagnostic.code, "flow.syntax.shorthand-argument");
    EXPECT_NE(diagnostic.message.find("must be a single name"),
              std::string::npos);
    ASSERT_EQ(diagnostic.fixes.size(), 1u);
    const Edit& edit = diagnostic.fixes.front().edits.front();
    std::string repaired = source;
    repaired.insert(edit.start, edit.text);
    EXPECT_TRUE(Parse(repaired).diagnostics.empty()) << repaired;
  }
}

TEST(FlowParser, ALexProblemIsReportedAndParsingCarriesOn) {
  const ParseResult result = Parse(
      "flow f {\n"
      "  in  a: string\n"
      "  a -> b\n"
      "  \"unterminated -> a\n"
      "  a -> b\n"
      "}\n");
  EXPECT_EQ(Codes(result),
            (std::vector<std::string>{"flow.syntax.unterminated-string",
                                      "flow.syntax.unexpected"}));
  ASSERT_EQ(result.flows.size(), 1u);
  // The line after the broken string is still a statement.
  EXPECT_EQ(result.flows[0]->body.back()->kind, NodeKind::kPipe);
}

TEST(FlowParser, ParallelExpressionsArePreservedInTheSyntaxEnvelope) {
  const auto parsed = Parse(R"(
flow main {
  in workers: int
  in rows: int stream
  out values: int stream
  for n in rows parallel (workers + 1) { n -> values }
  rows | map it parallel workers unordered -> values
}
)");
  ASSERT_FALSE(parsed.HasErrors()) << absl::StrJoin(Messages(parsed), "; ");
  const auto value = SyntaxToJsonValue("parallel.flow", parsed);
  const auto& body = value["flows"][0]["body"];
  EXPECT_FALSE(body[0]["parallel_expression"].is_null());
  EXPECT_EQ(body[0]["parallel"], 1);
  const auto& stage = body[1]["pipeline"]["stages"][0];
  EXPECT_FALSE(stage["parallel_expression"].is_null());
  EXPECT_FALSE(stage["ordered"].get<bool>());
}

TEST(FlowParser, ContextRequiresBothCountsAndPreservesTheirExpressions) {
  const auto parsed = Parse(R"(
flow main {
  in rows: string stream
  in width: int

  out excerpts: list[string] stream

  rows | CONTEXT std::contains(it, "error") BEFORE width + 1 AFTER width
    NUMBERED BASE width - 1 -> excerpts
}
)");
  ASSERT_FALSE(parsed.HasErrors()) << absl::StrJoin(Messages(parsed), "; ");
  const auto value = SyntaxToJsonValue("context.flow", parsed);
  const auto& stage = value["flows"][0]["body"][0]["pipeline"]["stages"][0];
  EXPECT_EQ(stage["name"], "context");
  EXPECT_EQ(stage["before"]["kind"], "binary");
  EXPECT_EQ(stage["after"]["kind"], "name");
  EXPECT_EQ(stage["numbered"], true);
  EXPECT_EQ(stage["base"]["kind"], "binary");
  for (const auto tail :
       {"true", "true before 1", "true before 1 after",
        "true before 1 after 1 parallel 2", "true before 1 after 1 unordered",
        "true before 1 after 1 base 0",
        "true before 1 after 1 numbered base"}) {
    EXPECT_TRUE(Parse(absl::StrCat("flow f { [1] | flatten | context ", tail,
                                   " -> _\n}"))
                    .HasErrors())
        << tail;
  }
}

TEST(FlowParser, ContextOptionsPreserveFollowingStatementsAndContextualNames) {
  const auto parsed = Parse(R"(
flow main {
  a = [1] | flatten | context true before 0 after 0
  numbered = 2
  b = [1] | flatten | context true before 0 after 0 numbered
  base = 0
  c = [1] | flatten | context true before 0 after 0 numbered base base
  [1] | flatten | context true before 0 after 0 numbered -> _
  [1] | flatten | context true before 0 after 0
    numbered -> _
  a -> _
  b -> _
  c -> _
}
)");
  ASSERT_FALSE(parsed.HasErrors()) << absl::StrJoin(Messages(parsed), "; ");
}

TEST(FlowParser, TheSyntaxEnvelopeIsWhatTheFormatSays) {
  const ParseResult result =
      Parse("flow f { in a: string\n out b: string\n a | truncate 5 -> b }");
  const nlohmann::json value = SyntaxToJsonValue("f.flow", result);
  EXPECT_EQ(value["format"], "flow.syntax/v1");
  EXPECT_EQ(value["source"], "f.flow");
  EXPECT_TRUE(value["diagnostics"].empty());
  ASSERT_EQ(value["flows"].size(), 1u);

  const nlohmann::json& flow = value["flows"][0];
  EXPECT_EQ(flow["kind"], "flow");
  EXPECT_EQ(flow["name"], "f");
  EXPECT_EQ(flow["ports"][0]["direction"], "inputs");
  EXPECT_EQ(flow["ports"][0]["type"]["name"], "string");
  const nlohmann::json& stage = flow["body"][0]["pipeline"]["stages"][0];
  EXPECT_EQ(stage["name"], "truncate");
  EXPECT_EQ(stage["takes"], "number");
  EXPECT_EQ(stage["arg"], 5);
  // Every node says where it is, in bytes and in line and column -- under `at`,
  // clear of the fields a node of its own kind has.
  EXPECT_EQ(flow["at"]["start"], 0);
  EXPECT_EQ(flow["at"]["line"], 1);
}

// A block and an `abort` are statements like any other, and both were once
// missing from the switches that name a node and write one out: the envelope
// carried a `block` with no body at all, and `abort` came back as "error".
TEST(FlowParser, RefusesToDescendPastItsNestingBound) {
  std::string deep = "flow f {\n  out o: std::json\n  ";
  deep.append(400, '[');
  deep.append(400, ']');
  deep += " -> o\n}\n";
  const ParseResult result = Parse(deep);
  const std::vector<std::string> codes = Codes(result);
  EXPECT_NE(
      std::find(codes.begin(), codes.end(), "flow.syntax.nesting-too-deep"),
      codes.end())
      << absl::StrJoin(codes, ", ");
  // Once, not once per level.
  EXPECT_EQ(
      std::count(codes.begin(), codes.end(), "flow.syntax.nesting-too-deep"),
      1);
}

TEST(FlowParser, TheEnvelopeCarriesABlockBodyAndNamesAnAbort) {
  const ParseResult result = Parse(
      "flow f { in a: string stream\n out o: string stream\n"
      " try { a -> o\n abort o }\n}\n");
  ASSERT_TRUE(result.diagnostics.empty())
      << absl::StrJoin(Messages(result), "; ");
  const nlohmann::json value = SyntaxToJsonValue("-", result);
  const nlohmann::json& block = value["flows"][0]["body"][0];
  EXPECT_EQ(block["kind"], "block");
  EXPECT_EQ(block["tolerant"], true);
  ASSERT_EQ(block["body"].size(), 2u);
  EXPECT_EQ(block["body"][0]["kind"], "pipe");
  EXPECT_EQ(block["body"][1]["kind"], "abort");
}

TEST(FlowParser, ADurationIsTaggedSoItIsNotReadAsACount) {
  const ParseResult result = Parse(
      "flow f { in a: string\n x = run t(a: a) timeout 250ms\n"
      " x.o -> a }");
  const nlohmann::json value = SyntaxToJsonValue("-", result);
  const nlohmann::json& modifiers =
      value["flows"][0]["body"][0]["value"]["modifiers"];
  EXPECT_EQ(modifiers["timeout"]["$duration"], 0.25);
}

TEST(FlowParser, ReadsEveryFlowInOneFileAndSaysWhichOneAProblemIsIn) {
  const ParseResult result = Parse(
      "flow first { in a: string\n a -> b }\n"
      "flow second { in a: string\n a | wat -> b }\n");
  ASSERT_EQ(result.flows.size(), 2u);
  EXPECT_EQ(result.flows[0]->name.text, "first");
  EXPECT_EQ(result.flows[1]->name.text, "second");
  ASSERT_EQ(result.diagnostics.size(), 1u);
  EXPECT_EQ(result.diagnostics[0].flow, "second");
}

// <repo>/cpp/tests/flow_parser_test.cc -> <repo>/testdata/flow/<name>
std::filesystem::path GoldenPath(std::string_view name) {
  return (std::filesystem::path(A11_CPP_SOURCE_ROOT).parent_path() /
          std::filesystem::path(__FILE__))
             .parent_path()
             .parent_path()
             .parent_path() /
         "testdata" / "flow" / name;
}

std::string ReadFile(const std::filesystem::path& path) {
  std::ifstream stream(path);
  if (!stream.is_open()) {
    return "";
  }
  std::stringstream buffer;
  buffer << stream.rdbuf();
  return buffer.str();
}

TEST(FlowSyntaxJson, MatchesTheGoldenEveryLanguageReads) {
  // `testdata/flow/syntax.json` is the syntax format pinned against one small
  // flow, in the same spirit as `testdata/flow/codes.json`: the C++ owns it,
  // and another-language frontend reads it back to check its decoder.
  // Regenerate with:
  //
  //   A11_UPDATE_GOLDENS=1 build/ctests/cpp/tests/a11_flow_test
  //       --gtest_filter=FlowSyntaxJson.MatchesTheGoldenEveryLanguageReads
  const std::filesystem::path source_path = GoldenPath("example.flow");
  const std::string source = ReadFile(source_path);
  ASSERT_FALSE(source.empty()) << "cannot read " << source_path;

  const ParseResult result = Parse(source);
  ASSERT_TRUE(result.diagnostics.empty())
      << absl::StrJoin(Messages(result), "; ");
  const std::string generated =
      SyntaxToJson("testdata/flow/example.flow", result);

  const std::filesystem::path path = GoldenPath("syntax.json");
  if (std::getenv("A11_UPDATE_GOLDENS") != nullptr) {
    std::filesystem::create_directories(path.parent_path());
    std::ofstream out(path, std::ios::trunc);
    ASSERT_TRUE(out.is_open()) << "cannot write " << path;
    out << generated;
    out.close();
    GTEST_SKIP() << "rewrote " << path;
  }
  EXPECT_EQ(ReadFile(path), generated)
      << "the syntax format changed; regenerate testdata/flow/syntax.json";
}

TEST(FlowParser, ConstantFoldingIsWhatTheGrammarsConstantPositionsUse) {
  const ParseResult result = Parse(
      "flow f { header \"x-a\" as a default [1, {\"k\": \"v\"}, 1.5]\n"
      " in q: string }");
  ASSERT_TRUE(result.diagnostics.empty())
      << absl::StrJoin(Messages(result), "; ");
  const syntax::HeaderDeclaration& header = *result.flows[0]->headers[0];
  ASSERT_TRUE(header.has_default);
  ASSERT_EQ(header.default_value.kind, syntax::Constant::Kind::kList);
  ASSERT_EQ(header.default_value.items.size(), 3u);
  EXPECT_EQ(header.default_value.items[0].integer, 1);
  EXPECT_EQ(header.default_value.items[1].kind,
            syntax::Constant::Kind::kObject);
  EXPECT_EQ(header.default_value.items[2].kind,
            syntax::Constant::Kind::kDouble);
}

/// The first node of a flow's body, for a test that only wants the expression.
const syntax::Node* absl_nullable FirstStatement(const ParseResult& result) {
  if (result.flows.empty() || result.flows[0]->body.empty()) {
    return nullptr;
  }
  return result.flows[0]->body[0].get();
}

TEST(FlowParser, StringsWrittenNextToEachOtherAreOneString) {
  // Prose that says anything outgrows the line it is written on, and `+` at run
  // time is the wrong tool for something that is a constant.
  const ParseResult result = Parse(
      "flow f {\n"
      "  describe \"one \" \"two \" \"three\"\n"
      "  in  a: string required \"first \" \"second\"\n"
      "  out b: string\n"
      "  \"x \" \"y\" -> b\n"
      "}\n");
  ASSERT_TRUE(Messages(result).empty())
      << absl::StrJoin(Messages(result), "; ");
  EXPECT_EQ(result.flows[0]->description, "one two three");
  EXPECT_EQ(result.flows[0]->ports[0]->description, "first second");

  const auto* pipe = As<syntax::Pipe>(FirstStatement(result));
  ASSERT_NE(pipe, nullptr);
  const auto* literal = As<syntax::Literal>(pipe->pipeline->source.get());
  ASSERT_NE(literal, nullptr);
  EXPECT_EQ(literal->value.text, "x y");
}

TEST(FlowParser, ADescriptionOnItsOwnLineMayBeARunToo) {
  const ParseResult result = Parse(
      "flow f {\n"
      "  in a: string required\n"
      "    \"first \" \"second\"\n"
      "  out b: string\n"
      "  a -> b\n"
      "}\n");
  ASSERT_TRUE(Messages(result).empty())
      << absl::StrJoin(Messages(result), "; ");
  EXPECT_EQ(result.flows[0]->ports[0]->description, "first second");
}

TEST(FlowParser, ALiteralMaySpreadAnotherIntoItself) {
  const ParseResult result = Parse(
      "flow f {\n  in a: std::json stream required\n  out b: std::json "
      "stream\n  a | map {...it, \"tag\": 1} -> b\n  a | map [...it, 2] -> "
      "b\n}\n");
  ASSERT_TRUE(Messages(result).empty())
      << absl::StrJoin(Messages(result), "; ");

  const auto* pipe = As<syntax::Pipe>(FirstStatement(result));
  ASSERT_NE(pipe, nullptr);
  const auto* object =
      As<syntax::ObjectLiteral>(pipe->pipeline->stages[0]->argument.get());
  ASSERT_NE(object, nullptr);
  ASSERT_EQ(object->pairs.size(), 2u);
  // A spread has no key: what it brings in keeps its own.
  EXPECT_TRUE(object->pairs[0].first.empty());
  const auto* spread = As<syntax::Spread>(object->pairs[0].second.get());
  ASSERT_NE(spread, nullptr);
  EXPECT_EQ(spread->value->kind, NodeKind::kIt);
  EXPECT_EQ(object->pairs[1].first, "tag");

  // `...` is the same thing as `...`, in a list as in an object.
  const auto* second = As<syntax::Pipe>(result.flows[0]->body[1].get());
  ASSERT_NE(second, nullptr);
  const auto* list =
      As<syntax::ListLiteral>(second->pipeline->stages[0]->argument.get());
  ASSERT_NE(list, nullptr);
  ASSERT_EQ(list->items.size(), 2u);
  EXPECT_EQ(list->items[0]->kind, NodeKind::kSpread);
}

TEST(FlowParser, ASpreadOfConstantsIsStillAConstant) {
  // A header's default has to be a constant, and splicing values that are all
  // known here is folding rather than running anything. A later key wins, so
  // the result is a mapping and not a list of pairs with a duplicate in it.
  const ParseResult result = Parse(
      "flow f {\n"
      "  header \"x-a\" as a default {...{\"p\": 1, \"q\": 2}, \"q\": 3}\n"
      "  header \"x-b\" as b default [...[1, 2], 3]\n"
      "  in x: string required\n  out y: string\n  x -> y\n}\n");
  ASSERT_TRUE(Messages(result).empty())
      << absl::StrJoin(Messages(result), "; ");
  const syntax::Constant& object = result.flows[0]->headers[0]->default_value;
  ASSERT_EQ(object.pairs.size(), 2u);
  EXPECT_EQ(object.pairs[0].first, "p");
  EXPECT_EQ(object.pairs[1].first, "q");
  EXPECT_EQ(object.pairs[1].second.integer, 3);
  EXPECT_EQ(result.flows[0]->headers[1]->default_value.items.size(), 3u);
}

TEST(FlowParser, ATypeMayBeWrittenWithTrailingBrackets) {
  const ParseResult result = Parse(
      "flow f {\n  in a: string[] required\n  in b: std::list[string] "
      "required\n  in c: a11::Chunk[][] required\n  out d: string\n  \"\" -> "
      "d\n}\n");
  ASSERT_TRUE(Messages(result).empty())
      << absl::StrJoin(Messages(result), "; ");
  const syntax::TypeExpression& sugared = result.flows[0]->ports[0]->type;
  const syntax::TypeExpression& spelled = result.flows[0]->ports[1]->type;
  EXPECT_EQ(sugared.name, "list");
  EXPECT_EQ(sugared.parameters[0].name, "string");
  EXPECT_EQ(spelled.name, "std::list");
  // The same type; only how it reads back differs, so a file formatted twice
  // says what its author wrote.
  EXPECT_TRUE(sugared.sugared);
  EXPECT_FALSE(spelled.sugared);
  EXPECT_EQ(sugared.ToString(), "string[]");
  EXPECT_EQ(spelled.ToString(), "std::list[string]");
  // Each `[]` wraps what was read so far, so a list of lists is two of them.
  EXPECT_EQ(result.flows[0]->ports[2]->type.ToString(), "a11::Chunk[][]");
}

TEST(FlowParser, ReadsADtoBesideAFlow) {
  const ParseResult result = Parse(
      "struct S {\n  describe \"a shape\"\n"
      "  a: string required matching \"^x\" \"why\"\n"
      "  b: number 0..1 default 0.5\n"
      "  c: string one of [\"p\", \"q\"]\n}\n"
      "flow f {\n  in x: S required\n  out y: string\n  x.a -> y\n}\n");
  ASSERT_TRUE(Messages(result).empty())
      << absl::StrJoin(Messages(result), "; ");
  ASSERT_EQ(result.dtos.size(), 1u);
  ASSERT_EQ(result.flows.size(), 1u);

  const syntax::DtoDeclaration& shape = *result.dtos[0];
  EXPECT_EQ(shape.name.text, "S");
  EXPECT_EQ(shape.description, "a shape");
  ASSERT_EQ(shape.fields.size(), 3u);
  // A keyword's quoted argument is one literal, so the description after it is
  // still a description rather than more of the pattern.
  EXPECT_EQ(shape.fields[0]->pattern, "^x");
  EXPECT_EQ(shape.fields[0]->description, "why");
  EXPECT_TRUE(shape.fields[1]->has_default);
  EXPECT_EQ(shape.fields[2]->enumeration.size(), 2u);
}

TEST(FlowParser, AFileMayDeclareOnlyShapes) {
  const ParseResult result = Parse("struct S {\n  a: string required\n}\n");
  EXPECT_TRUE(Messages(result).empty())
      << absl::StrJoin(Messages(result), "; ");
  EXPECT_EQ(result.dtos.size(), 1u);
  // And a file that declares nothing at all still says so.
  EXPECT_FALSE(Messages(Parse("x -> y\n")).empty());
}

TEST(FlowParser, TellsABlockFromARecordAtTheHeadOfAStatement) {
  // Both are statements and both begin with `{`.
  const auto kind = [](std::string_view source) {
    const ParseResult result = Parse(source);
    if (result.flows.empty() || result.flows.front()->body.empty()) {
      return "none";
    }
    return syntax::NodeKindName(result.flows.front()->body.front()->kind)
        .data();
  };
  EXPECT_STREQ(kind("flow f {\n  out o: std::json\n  {\"a\": 1} -> o\n}\n"),
               "pipe");
  EXPECT_STREQ(kind("flow f {\n  out o: std::json\n  {} -> o\n}\n"), "pipe");
  EXPECT_STREQ(kind("flow f {\n  in i: std::json\n  out o: std::json\n"
                    "  {…i, \"a\": 1} -> o\n}\n"),
               "pipe");
  // A block whose first statement writes a string starts the same way and is
  // not a record, because no `:` follows.
  EXPECT_STREQ(kind("flow f {\n  out o: string\n  { \"one\" -> o }\n}\n"),
               "block");
  EXPECT_STREQ(kind("flow f {\n  out o: string\n  { skip 1 o }\n}\n"), "block");
  EXPECT_STREQ(kind("flow f {\n  out o: string\n  try { skip 1 o }\n}\n"),
               "block");
}

TEST(FlowParser, BuiltinArgumentsConcatenateStringsAcrossLines) {
  const auto result = Parse(
      "flow f {\n log std::strformat(\n \"first\"\n \" second {}\",\n"
      " std::trim(\" value\"\n \" \"))\n}\n");
  ASSERT_FALSE(result.HasErrors()) << absl::StrJoin(Messages(result), "; ");
  const auto* log = As<syntax::Log>(result.flows[0]->body[0].get());
  ASSERT_NE(log, nullptr);
  const auto* builtin = As<syntax::Builtin>(log->tail.arguments[0].get());
  ASSERT_NE(builtin, nullptr);
  ASSERT_EQ(builtin->args.size(), 2u);
  const auto* literal = As<syntax::Literal>(builtin->args[0].get());
  ASSERT_NE(literal, nullptr);
  EXPECT_EQ(literal->value.text, "first second {}");
}

nlohmann::json ParsedMeaning(std::string_view source) {
  const auto parsed = Parse(source);
  EXPECT_FALSE(parsed.HasErrors()) << source << "\n"
                                   << absl::StrJoin(Messages(parsed), "; ");
  auto tree = SyntaxToJsonValue("-", parsed);
  tree.erase("source");
  tree.erase("diagnostics");
  std::vector<nlohmann::json*> pending{&tree};
  while (!pending.empty()) {
    auto* at = pending.back();
    pending.pop_back();
    if (at->is_object()) {
      const bool literal = at->contains("kind") && (*at)["kind"] == "literal";
      at->erase("at");
      for (auto& [key, value] : at->items()) {
        if (!(literal && key == "value") && key != "default" &&
            key != "one_of" && key != "start") {
          pending.push_back(&value);
        }
      }
    } else if (at->is_array()) {
      for (auto& value : *at) {
        pending.push_back(&value);
      }
    }
  }
  return tree;
}

TEST(FlowParser, ContinuationsPreserveMeaningAndFormatting) {
  const std::vector<std::pair<std::string, std::string>> cases{
      {"fail invalid_argument \"Configuration is missing.\"",
       "fail invalid_argument\n\t\"Configuration is missing.\""},
      {"fail invalid_argument \"Configuration is missing.\"",
       "fail (invalid_argument)\n (\n\"Configuration is missing.\"\n)"},
      {"logf \"format {}\" \"value\"",
       "logf\n (\n\"format\"\n\" {}\"\n)\n\"value\""},
      {"log std::strformat(\"{}\", not (false or true))",
       "log\n std\n ::\n strformat\n (\n \"{}\"\n ,\n not\n (false\n or\n "
       "true)\n )"},
      {"x = [1, 2][0]\nlog x", "x\n =\n [\n1\n,\n2\n]\n[\n0\n]\nlog x"},
      {"x = \"a\" in values\nlog x", "x = \"a\"\n in\n values\nlog x"},
      {"log ({key: [1, 2]}).key[0]",
       "log (\n {\nkey\n:\n[1\n,2]\n}\n)\n.\nkey\n[\n0\n]"},
      {"x = \"first second\"\nlog x",
       "x = \"first\"\n# between literals\n \" second\"\nlog x"},
      {"run work(value: \"first second\", count: 1) timeout 2s via scratch",
       "run\nwork\n(\nvalue\n:\n\"first\"\n\" second\"\n,\ncount\n:\n1\n)"
       "\ntimeout\n2s\nvia\nscratch"},
      {"run work() with \"x-key\": 1 forward headers \"x-other\"",
       "run work()\n with\n \"x-key\"\n :\n 1\n forward\n headers\n "
       "\"x-other\""},
      {"rows | sum it.value -> output",
       "rows\n|\nsum\n it\n .\n value\n->\noutput"},
      {"rows | join \", \" -> output", "rows\n| join\n \", \"\n -> output"},
      {"rows | sort by it.value desc -> output",
       "rows | sort\nby\nit.value\ndesc -> output"},
      {"for item in [1, 2] parallel 1 { log item }",
       "for\nitem\nin\n[1,2]\nparallel\n1\n{\nlog item\n}"},
      {"if not false { log \"yes\" } else { log \"no\" }",
       "if\nnot\nfalse\n{\nlog \"yes\"\n}\nelse\n{\nlog \"no\"\n}"},
      {"if row = try take rows { log row } else if next = try take rows { log "
       "next }",
       "if row = try take rows { log row }\nelse\nif next = try take rows { "
       "log next }"},
      {"repeat max 2 { log \"yes\" } until true",
       "repeat\nmax\n2\n{log \"yes\"}\nuntil\ntrue"},
      {"wait first of one, two timeout 1s",
       "wait\nfirst\nof\none,\n two\n timeout\n1s"},
      {"list[string] names = [\"a\"]\nlog names",
       "list\n[\nstring\n]\nnames\n=\n[\"a\"]\nlog names"},
      {"left, right = [1, 2]\nlog left", "left\n,\nright\n=\n[1,2]\nlog left"},
      {"value -> left, right", "value\n->\nleft\n,\nright"},
  };
  for (const auto& [flat, wrapped] : cases) {
    const auto source = absl::StrCat("flow f {\n", wrapped, "\n}\n");
    SCOPED_TRACE(source);
    const auto expected =
        ParsedMeaning(absl::StrCat("flow f {\n", flat, "\n}\n"));
    EXPECT_EQ(ParsedMeaning(source), expected);
    const auto formatted = Format(source);
    EXPECT_FALSE(FirstError(formatted.diagnostics)) << source;
    EXPECT_EQ(ParsedMeaning(formatted.formatted), expected);
    EXPECT_EQ(Format(formatted.formatted).formatted, formatted.formatted);
  }
}

TEST(FlowParser, CompleteFollowingStatementsKeepTheirBoundaries) {
  for (const auto* next :
       {"\"message\" -> output", "\"message\"\n -> output", "[1, 2] -> output",
        "run work()", "other = 1", "after work { log \"done\" }"}) {
    for (const auto* indent : {"", " ", "\t\t", "        "}) {
      const auto source = absl::StrCat("flow f {\nfail invalid_argument\n",
                                       indent, next, "\n}\n");
      SCOPED_TRACE(source);
      const auto parsed = Parse(source);
      ASSERT_FALSE(parsed.HasErrors()) << absl::StrJoin(Messages(parsed), "; ");
      ASSERT_EQ(parsed.flows[0]->body.size(), 2u);
      const auto* fail = As<syntax::Fail>(parsed.flows[0]->body[0].get());
      ASSERT_NE(fail, nullptr);
      EXPECT_EQ(fail->message, nullptr);
      const auto formatted = Format(source);
      EXPECT_EQ(ParsedMeaning(formatted.formatted), ParsedMeaning(source));
      EXPECT_FALSE(Format(formatted.formatted).changed);
    }
  }
}

TEST(FlowParser, ExplicitTerminatorsStopAllContinuationAndDoNotReplaceCommas) {
  for (const auto* source :
       {"flow f { x = 1; * 2 -> output }",
        "flow f { rows; | collect -> output }",
        "flow f { log std::join([1; 2], \",\") }",
        "flow f { run work(a: 1; b: 2) }", "flow f { log (\"one\"; \"two\") }",
        "flow f { in value; : string }", "flow f { if true {}; else {} }",
        "flow f { log [1\n 2] }", "flow f { run work(a: 1\n b: 2) }",
        "flow f { log std::json{; key: 1} }",
        "flow f { fail invalid_argument; \"message\" }"}) {
    SCOPED_TRACE(source);
    EXPECT_TRUE(Parse(source).HasErrors());
  }
  const std::string source =
      "flow f { fail invalid_argument; \"message\" -> output; }";
  const auto formatted = Format(source);
  ASSERT_EQ(FirstError(formatted.diagnostics), nullptr);
  EXPECT_EQ(formatted.formatted.find(';'), std::string::npos);
  EXPECT_EQ(ParsedMeaning(source), ParsedMeaning(formatted.formatted));
  EXPECT_FALSE(Format(formatted.formatted).changed);
}

TEST(FlowParser, DeclarationsKeepDescriptionsAndDefaultsSeparate) {
  const std::string flat = R"(struct Settings {
  root: string default "repository"
    "The repository directory."
}
flow f {
  in value: list[string] required "Input values."
  header "x-mode" as mode default "review"
    "The selected mode."
  "transfer" -> output
}
)";
  const std::string wrapped = R"(struct
Settings
{
root
:
string
default
"repository"
"The repository directory."
}
flow
f
{
in
value
:
list
[
string
]
required
"Input values."
header
"x-mode"
as
mode
default
"review"
"The selected mode."
"transfer" -> output
}
)";
  EXPECT_EQ(ParsedMeaning(flat), ParsedMeaning(wrapped));
  const auto formatted = Format(wrapped);
  EXPECT_EQ(ParsedMeaning(flat), ParsedMeaning(formatted.formatted));
  EXPECT_FALSE(Format(formatted.formatted).changed);
}

TEST(FlowParser, AllCountStagesAcceptScalarExpressions) {
  for (const auto name : vocabulary::Stages()) {
    if (vocabulary::StageTakes(name) != vocabulary::StageArgument::kNumber) {
      continue;
    }
    for (std::string_view count : {"settings.count", "(settings.count - 1)",
                                   "(\n settings.count\n -\n 1\n)"}) {
      const auto source =
          absl::StrCat("flow f { in settings: object\n [1, 2] | flatten | ",
                       name, " ", count, " -> _\n}");
      const auto parsed = Parse(source);
      ASSERT_FALSE(parsed.HasErrors()) << source;
      EXPECT_FALSE(Format(source).diagnostics.size());
      EXPECT_EQ(ParsedMeaning(source), ParsedMeaning(Format(source).formatted));
    }
    const auto constant = Parse(
        absl::StrCat("flow f { [1, 2] | flatten | ", name, " (1 + 1) -> _\n}"));
    ASSERT_FALSE(constant.HasErrors()) << name;
    for (std::string_view count : {"1.5", "true", "\"two\"", "null"}) {
      EXPECT_TRUE(Parse(absl::StrCat("flow f { [1] | flatten | ", name, " ",
                                     count, " -> _\n}"))
                      .HasErrors())
          << name << ": " << count;
    }
    EXPECT_TRUE(
        Parse(absl::StrCat("flow f { [1] | flatten | ", name, "; 2 -> _\n}"))
            .HasErrors());
  }
}

TEST(FlowParser, IncompleteDeclarationPrefixesContinueAcrossNewlines) {
  for (std::string_view gap : {" ", "\n", "\r\n\t", "\n\n  "}) {
    const std::string source =
        absl::StrCat("declare", gap, "mod library { declare", gap,
                     "flow work { in value: string; out result: string; } }");
    const auto parsed = Parse(source);
    ASSERT_FALSE(parsed.HasErrors()) << source;
    ASSERT_EQ(parsed.modules.size(), 1u);
    EXPECT_TRUE(parsed.modules[0].interface_only);
    EXPECT_EQ(parsed.modules[0].extent.start, 0u);
    ASSERT_EQ(parsed.flows.size(), 1u);
    EXPECT_TRUE(parsed.flows[0]->interface_only);
    EXPECT_EQ(parsed.flows[0]->name.text, "library::work");
  }
  EXPECT_TRUE(Parse("declare; mod library {}").HasErrors());
  EXPECT_TRUE(Parse("declare; flow work {}").HasErrors());
}

TEST(FlowParser, ExplicitBoundariesAndGroupedErrorsKeepSourceLocations) {
  const std::string source =
      "flow f {\nfail invalid_argument;\n\t\"café\" -> output;\n}\n";
  const auto parsed = Parse(source);
  ASSERT_FALSE(parsed.HasErrors());
  ASSERT_EQ(parsed.flows[0]->body.size(), 2u);
  EXPECT_EQ(parsed.flows[0]->body[0]->location.line, 2);
  EXPECT_EQ(parsed.flows[0]->body[0]->location.column, 1);
  EXPECT_EQ(parsed.flows[0]->body[1]->location.line, 3);
  EXPECT_EQ(parsed.flows[0]->body[1]->location.column, 2);
  EXPECT_EQ(parsed.flows[0]->body[1]->location.start, source.find("\"café\""));
  const auto invalid = Parse("flow f {\n log std::len(\n \"α\";\n \"β\")\n}");
  ASSERT_TRUE(invalid.HasErrors());
  EXPECT_EQ(invalid.FirstError()->range.start.line, 3);
  EXPECT_EQ(invalid.FirstError()->range.start.column, 5);
}

TEST(FlowParser, OperationSelectionsRequireGroupingAcrossWhitespace) {
  for (const auto* separator : {"", " ", "\n", "\n\t"}) {
    const auto invalid = Parse(
        absl::StrCat("flow f {\n x = run work()", separator, ".result\n}\n"));
    EXPECT_TRUE(invalid.HasErrors());
    const auto grouped =
        absl::StrCat("flow f {\n x = (run work())", separator, ".result\n}\n");
    EXPECT_EQ(ParsedMeaning(grouped),
              ParsedMeaning("flow f {\n x = (run work()).result\n}\n"));
  }
}

TEST(FlowParser, CommentsTabsAndCrlfPreserveNativeSourceMeaning) {
  const std::string flat =
      "from std import trim as clean, len\n"
      "flow f {\n in rows: string stream\n out text: string\n"
      " x = std::strformat(\"%s\", ({key: [\"α\"]}).key[0])\n"
      " x -> text\n}\n";
  const std::string wrapped =
      "from\r\nstd\r\nimport\r\ntrim\r\nas\r\nclean\r\n,\r\nlen\r\n"
      "flow\r\nf\r\n{\r\n\tin rows:\r\nstring\r\nstream\r\n"
      "out text: string\r\nx = std::strformat(\r\n\"%s\"\r\n,\r\n"
      "# nested values\r\n({key:\r\n[\"α\"]}\r\n)\r\n.key[\r\n0\r\n]"
      "\r\n)\r\nx\r\n->\r\ntext\r\n}\r\n";
  EXPECT_EQ(ParsedMeaning(flat), ParsedMeaning(wrapped));
  const auto formatted = Format(wrapped);
  EXPECT_EQ(ParsedMeaning(flat), ParsedMeaning(formatted.formatted));
  EXPECT_FALSE(Format(formatted.formatted).changed);
}

TEST(FlowParser, InvalidRegexFlagsAndMixedGroupsAreDiagnostics) {
  const auto flags = Parse(R"(flow f { x = /a/g })");
  ASSERT_TRUE(flags.HasErrors());
  EXPECT_EQ(flags.FirstError()->code, "flow.form.bad-pattern");

  const auto mixed = Parse(R"(flow f { x = /(?<named>a)(b)/ })");
  ASSERT_TRUE(mixed.HasErrors());
  EXPECT_EQ(mixed.FirstError()->code, "flow.form.bad-pattern");
}

TEST(FlowParser, InvalidRegexPatternsFailWhenDeclared) {
  for (std::string_view source : {
           R"(flow f { x = /(?=a)a/ })",
           R"(flow f { out x: string; "a" | match /(?=a)a/ -> x })",
           R"(struct S { x: string matching /(?=a)a/ })",
           R"(struct S { x: string matching "(?=a)a" })",
           R"(struct S { x: string matching ("(?=" "a)a") })",
       }) {
    const auto parsed = Parse(source);
    ASSERT_TRUE(parsed.HasErrors()) << source;
    EXPECT_EQ(parsed.FirstError()->code, "flow.form.bad-pattern") << source;
  }

  const auto valid = Parse(R"(struct S {
  x: string matching /\bRae\b/i
  y: string matching "(?i)\\bRae\\b"
})");
  EXPECT_FALSE(valid.HasErrors()) << absl::StrJoin(Messages(valid), ", ");
}

}  // namespace
}  // namespace a11::flow
