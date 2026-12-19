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

// What the native runtime is *for*: running flows.

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <tuple>

#include <absl/strings/str_cat.h>
#include <gtest/gtest.h>
#if defined(_WIN32)
#include <windows.h>
#include <winioctl.h>
#endif

#include "a11/flow/complete.h"
#include "a11/flow/contract.h"
#include "a11/flow/document.h"
#include "a11/flow/emit_json.h"
#include "a11/flow/file_modules.h"
#include "a11/flow/inspect.h"
#include "a11/flow/navigate.h"
#include "a11/flow/service.h"
#include "temp_dir.h"

namespace a11::flow {
namespace {
TEST(FlowModule, InitialImportsPreserveSourceRangesAndSharedDependencyPrivacy) {
  const ModuleSources sources{
      {"host",
       "import \"shared\" as shared\nexport shared::reflect as reflect"},
      {"shared", "import \"leaf\" as leaf\nexport leaf::reflect as reflect"},
      {"leaf",
       "declare flow hidden_echo { out value: string }\n"
       "export hidden_echo as reflect"}};
  const ModuleImports imports{{"host", "host"}};
  const std::string source =
      "import \"shared\" as other\nflow { job = run hidden_echo() }";
  auto linked =
      LinkModules(source, "client.flow", sources, {}, {}, nullptr, imports);
  const auto private_call =
      std::find_if(linked.parsed.diagnostics.begin(),
                   linked.parsed.diagnostics.end(), [](const auto& diagnostic) {
                     return diagnostic.code == "flow.name.private-member";
                   });
  ASSERT_NE(private_call, linked.parsed.diagnostics.end());
  EXPECT_EQ(private_call->source, "client.flow");
  EXPECT_EQ(private_call->range.start.offset, source.find("hidden_echo"));
  auto visible = LinkModules(
      "import \"shared\" as other\nflow { job = run host::reflect() }",
      "client.flow", sources, {}, {}, nullptr, imports);
  EXPECT_FALSE(visible.parsed.HasErrors());
  EXPECT_NE(visible.CatalogueAt(0).Action("host::reflect"), nullptr);
  EXPECT_EQ(visible.CatalogueAt(0).Action("hidden_echo"), nullptr);
}

TEST(FlowModule, InitialNamespaceAliasesUseTheCompilationLimits) {
  CompilationLimits limits;
  limits.max_modules = 1;
  auto linked = LinkModules("flow {}", "client.flow", {}, {}, limits, nullptr,
                            {{"first", "a"}, {"second", "b"}});
  EXPECT_TRUE(linked.parsed.HasErrors());
  ASSERT_FALSE(linked.parsed.diagnostics.empty());
  EXPECT_EQ(linked.parsed.diagnostics.front().code, "flow.form.import-context");
}

TEST(FlowModule, UserModulesCannotImplicitlyCallPrivateHostActions) {
  const ModuleSources sources{
      {"host",
       "declare flow hidden_echo { out value: string }\n"
       "export hidden_echo as reflect"},
      {"user",
       "flow invoke exported { out value: string\n"
       "(run hidden_echo()).value -> value\n}"}};
  const auto linked =
      LinkModules("import \"user\" as user\nflow {}", "client.flow", sources,
                  {}, {}, nullptr, {{"host", "host"}});
  const auto diagnostic =
      std::find_if(linked.parsed.diagnostics.begin(),
                   linked.parsed.diagnostics.end(), [](const auto& problem) {
                     return problem.code == "flow.name.private-member";
                   });
  ASSERT_NE(diagnostic, linked.parsed.diagnostics.end());
  EXPECT_EQ(diagnostic->source, "user");
  EXPECT_EQ(diagnostic->range.start.offset,
            sources.at("user").find("hidden_echo"));
}

TEST(FlowModule, DirectImportsBindContractsAndTypes) {
  const ModuleSources sources{{"lib", R"(
struct Report exported { text: string }
flow render exported { out value: string
 "ok" -> value
}
)"}};
  auto linked = LinkModules(R"(
declare flow render { out value: string }
import "lib" as lib
from lib import render, Report as ImportedReport
flow main { out value: string
 (run render()).value -> value
}
)",
                            "root", sources);
  auto resolved = Resolve(linked.source, linked.parsed, true);
  ASSERT_FALSE(resolved.HasErrors())
      << DiagnosticsToJsonValue("root", resolved.diagnostics);
  EXPECT_NE(linked.CatalogueAt(0).Action("render"), nullptr);
  EXPECT_NE(linked.CatalogueAt(0).Type("ImportedReport"), nullptr);
}

TEST(FlowModule, ExportedConstantsReachImportedFlowsAndStructs) {
  const ModuleSources sources{{"lib", R"(
mod policy exported {
  const kPattern exported = /^[a-z]+$/
  const kFallback exported = "guest"
}
)"}};
  auto linked = LinkModules(R"(
import "lib" as lib
from lib::policy import kPattern, kFallback
struct User { name: string matching kPattern default kFallback }
flow main { out name: string
  kFallback -> name
}
)",
                            "root", sources);
  auto resolved = Resolve(linked.source, linked.parsed, true);
  ASSERT_FALSE(resolved.HasErrors())
      << DiagnosticsToJsonValue("root", resolved.diagnostics);
  ASSERT_EQ(resolved.program.dtos.size(), 1u);
  EXPECT_EQ(resolved.program.dtos[0].fields[0].pattern, "^[a-z]+$");
  EXPECT_EQ(resolved.program.dtos[0].fields[0].default_value.text, "guest");
}

TEST(FlowModule, ConstantsAppearOnceInDocumentOutline) {
  const std::string source = R"(
mod settings exported {
  const int kLimit exported = 3
}
flow main {
  out result: int
  settings::kLimit -> result
}
)";
  const auto symbols = Symbols(source);
  ASSERT_EQ(symbols.size(), 2u);
  EXPECT_EQ(symbols[0].name, "settings");
  ASSERT_EQ(symbols[0].children.size(), 1u);
  EXPECT_EQ(symbols[0].children[0].name, "kLimit");
  EXPECT_EQ(symbols[0].children[0].detail, "const int");
}

TEST(FlowModule, LocalConstantShadowsImportedConstant) {
  const ModuleSources sources{{"lib", "const kValue exported = 3\n"}};
  auto linked = LinkModules(R"(
import "lib" as lib
from lib import kValue
flow main { out result: int
  const kValue = 7
  kValue -> result
}
)",
                            "root", sources);
  const auto resolved = Resolve(linked.source, linked.parsed, true);
  EXPECT_FALSE(resolved.HasErrors())
      << DiagnosticsToJsonValue("root", resolved.diagnostics);
}

TEST(FlowModule, IncompleteStandardTypeDoesNotAbortLinking) {
  const std::string source = "flow { out result: std }";
  auto linked = LinkModules(source, "root");
  auto resolved = Resolve(linked.source, linked.parsed);
  EXPECT_TRUE(std::any_of(resolved.diagnostics.begin(),
                          resolved.diagnostics.end(), [](const auto& problem) {
                            return problem.code == "flow.form.unknown-type";
                          }));
  const auto hover = Handle({{"method", "describe"},
                             {"source", source},
                             {"offset", source.find("std")}});
  ASSERT_TRUE(hover.at("ok").get<bool>()) << hover.dump();
}

TEST(FlowModule, LocalDeclarationsAndStructsHaveLexicalScope) {
  auto linked = LinkModules(R"(
flow first {
 in request: Request
 declare flow external { in request: Request }
 struct Request { name: string }
 run external(request: request)
}
flow second {
 struct Request { count: int }
 in request: Request
 declare flow external { in request: Request }
 run external(request: request)
}
)",
                            "root");
  auto resolved = Resolve(linked.source, linked.parsed, true);
  ASSERT_FALSE(resolved.HasErrors())
      << DiagnosticsToJsonValue("root", resolved.diagnostics);
  ASSERT_EQ(resolved.program.dtos.size(), 2u);
  EXPECT_NE(resolved.program.dtos[0].name, resolved.program.dtos[1].name);
  EXPECT_EQ(linked.CatalogueAt(0).Action("external"), nullptr);
  EXPECT_EQ(linked.CatalogueAt(0).Type("Request"), nullptr);
  EXPECT_NE(
      linked.CatalogueAt(linked.source.find("run external")).Action("external"),
      nullptr);
}

TEST(FlowModule, LocalDeclarationsConstrainDirectImports) {
  const std::string source = R"(
flow main {
 declare flow render { out value: string stream }
 import "lib" as lib
from lib import render
 (run render()).value -> _
}
)";
  auto linked =
      LinkModules(source, "root",
                  {{"lib", "flow render exported { out value: int stream }"}});
  auto resolved = Resolve(linked.source, linked.parsed);
  linked.Locate(resolved.diagnostics);
  bool conflict = false;
  for (const auto& diagnostic : resolved.diagnostics) {
    if (diagnostic.code == "flow.form.declaration-schema-mismatch" &&
        diagnostic.source == "root") {
      conflict = true;
      EXPECT_FALSE(diagnostic.related.empty());
    }
  }
  EXPECT_TRUE(conflict) << DiagnosticsToJsonValue("root", resolved.diagnostics);
}

TEST(FlowModule, RejectsNestedExecutableDefinitionsAndDeclarationBodies) {
  for (const auto* source : {"flow outer { flow inner {} }",
                             "declare flow outer { declare flow inner {} }",
                             "declare flow outer { struct Inner {} }",
                             "flow outer { declare flow inner exported {} }",
                             "flow outer { struct Inner exported {} }"}) {
    EXPECT_TRUE(Parse(source).HasErrors()) << source;
  }
}

TEST(FlowModule, DirectImportSelectionCompletesOnlyPublicSymbols) {
  for (const auto* source :
       {"import \"lib\" as lib\nfrom lib import ",
        "flow main {\n import \"lib\" as lib\nfrom lib import "}) {
    const auto answer = Handle({{"method", "complete"},
                                {"source", source},
                                {"offset", std::string_view(source).size()},
                                {"path", "root"},
                                {"modules",
                                 {{"lib",
                                   "flow work exported {}\nflow hidden "
                                   "{}\nstruct Report exported {}"}}}});
    bool work = false, report = false;
    for (const auto& proposal : answer["result"]["proposals"]) {
      work |= proposal["name"] == "work";
      report |= proposal["name"] == "Report";
      EXPECT_TRUE(proposal["name"] == "work" || proposal["name"] == "Report")
          << answer;
    }
    EXPECT_TRUE(work) << answer;
    EXPECT_TRUE(report) << answer;
  }
}

TEST(FlowModule, MultipleDirectContractsMergeAndBodiesAreAmbiguousAtUse) {
  ModuleSources sources{
      {"one", "declare flow work exported { out value: number }"},
      {"two", "flow work exported { out value: int\n 42 -> value }"}};
  const std::string source =
      "import \"one\" as one\nfrom one import work\nimport \"two\" as "
      "two\nfrom two import work\nflow main { (run "
      "work()).value -> _ }";
  auto linked = LinkModules(source, "root", sources);
  auto resolved = Resolve(linked.source, linked.parsed);
  ASSERT_FALSE(resolved.HasErrors())
      << DiagnosticsToJsonValue("root", resolved.diagnostics);
  const auto catalogue = linked.CatalogueAt(source.find("run work"));
  ASSERT_NE(catalogue.Action("work"), nullptr);
  ASSERT_EQ(catalogue.Action("work")->outputs.size(), 1u);
  EXPECT_EQ(catalogue.Action("work")->outputs.front().type, "int");
  sources["one"] =
      "flow work exported { out value: string\n \"other\" -> value }";
  auto ambiguous = LinkModules(source, "root", sources);
  auto rejected = Resolve(ambiguous.source, ambiguous.parsed);
  EXPECT_TRUE(rejected.HasErrors());
}

TEST(FlowModule, NestedSymbolsAppearInDocumentOutlineAndNavigateLocally) {
  const std::string source = R"(flow main {
  declare flow work { out value: string }
  struct Report { value: string }
  run work()
})";
  const auto symbols = Symbols(source);
  ASSERT_EQ(symbols.size(), 1u);
  bool callable = false, shape = false;
  for (const auto& child : symbols.front().children) {
    callable |= child.name == "work" && child.kind == SymbolClass::kFlow;
    shape |= child.name == "Report" && child.kind == SymbolClass::kDto;
  }
  EXPECT_TRUE(callable);
  EXPECT_TRUE(shape);
  const auto definition = Handle({{"method", "definition"},
                                  {"source", source},
                                  {"path", "root"},
                                  {"offset", source.rfind("work()") + 1}});
  EXPECT_TRUE(definition["result"]["found"].get<bool>()) << definition;
}

TEST(FlowModule, EditsOneDirectSymbolWithoutChangingOtherSelections) {
  ModuleDocument document("root",
                          "import \"lib\" as lib\nfrom lib import work, Report "
                          "as R\nflow main { run work() }\n");
  ASSERT_TRUE(document.RenameImport("work", "render").ok());
  EXPECT_NE(document.source().find("work as render, Report as R"),
            std::string::npos);
  EXPECT_NE(document.source().find("run render()"), std::string::npos);
  ASSERT_TRUE(document.UpsertImport("lib", "render", {}, "other").ok());
  EXPECT_NE(document.source().find("other as render, Report as R"),
            std::string::npos);
  ASSERT_TRUE(document.RemoveImport("R").ok());
  EXPECT_EQ(document.source().find("Report"), std::string::npos);
  EXPECT_FALSE(Parse(document.source()).HasErrors());
}

TEST(FlowModule, GraphRenamePreservesDirectImportAliasesAndContracts) {
  ModuleDocument library(
      "lib", "flow render exported { out text: string\n \"ok\" -> text }");
  ModuleSources sources{{"root",
                         "import \"lib\" as lib\nfrom lib import render\nflow "
                         "main {\n declare flow render { out "
                         "text: string }\n (run render()).text -> _ }"}};
  const auto renamed =
      library.RenameInGraph(library.Symbols().front(), "paint", sources);
  ASSERT_TRUE(renamed.ok()) << renamed.status();
  EXPECT_NE(renamed->sources.at("root").find("paint as render"),
            std::string::npos);
  EXPECT_NE(renamed->sources.at("root").find("run render()"),
            std::string::npos);
  EXPECT_NE(renamed->sources.at("root").find("declare flow render"),
            std::string::npos);
  auto linked =
      LinkModules(renamed->sources.at("root"), "root", renamed->sources);
  EXPECT_FALSE(Resolve(linked.source, linked.parsed).HasErrors());
}

TEST(FlowModule, ResolvesCyclesAndKeepsPrivateDependencies) {
  ModuleSources sources{{"lib.flow", R"(
import "root.flow" as root
flow hidden { out value: int
  42 -> value
}
flow public exported { out value: int
  (run hidden()).value -> value
}
)"}};
  auto linked = LinkModules(
      "import \"lib.flow\" as lib\nflow f { out value: int\n (run "
      "lib::public()).value -> value }",
      "root.flow", sources);
  auto resolved = Resolve(linked.source, linked.parsed, true);
  ASSERT_FALSE(resolved.HasErrors())
      << DiagnosticsToJsonValue("root.flow", resolved.diagnostics);
  EXPECT_EQ(linked.documents.size(), 2u);
  const auto catalogue = linked.CatalogueAt(0);
  EXPECT_NE(catalogue.Action("lib::public"), nullptr);
  EXPECT_EQ(catalogue.Action("lib::hidden"), nullptr);
}

TEST(FlowModule, PrivateMembersAndPrivateExportedTypesAreErrors) {
  const ModuleSources sources{
      {"lib",
       "struct Hidden { value: int }\nflow private { }\nflow public exported { "
       "out value: Hidden }"}};
  auto linked = LinkModules(
      "import \"lib\" as lib\nflow f { run lib::private() }", "root", sources);
  auto resolved = Resolve(linked.source, linked.parsed);
  bool private_member = false, private_type = false;
  for (const auto& diagnostic : resolved.diagnostics) {
    private_member |= diagnostic.code == "flow.name.private-member";
    private_type |= diagnostic.code == "flow.form.private-type-exposed";
  }
  EXPECT_TRUE(private_member);
  EXPECT_TRUE(private_type);
}

TEST(FlowModule, ImportedCallTargetsCompleteAfterNamespaceDots) {
  const std::string source =
      "flow main {\n import \"lib\" as nested\n (run "
      "nested::package::work()).result -> _\n}";
  for (const auto* prefix : {"nested::", "nested::package::"}) {
    const auto offset = source.find(prefix) + std::string_view(prefix).size();
    const auto answer = Handle(
        {{"method", "complete"},
         {"source", source},
         {"path", "root"},
         {"offset", offset},
         {"modules",
          {{"lib",
            "flow hidden {}\nmod package exported { flow work exported { "
            "out result: string\n \"ok\" -> result } }"}}}});
    const auto expected =
        std::string_view(prefix) == "nested::" ? "package::work" : "work";
    bool found = false;
    for (const auto& proposal : answer["result"]["proposals"]) {
      found |= proposal["name"] == expected;
      EXPECT_NE(proposal["name"], "hidden");
    }
    EXPECT_TRUE(found) << answer;
  }
}

TEST(FlowModule, IncompleteCallsOfferOnlyExportedModuleSymbols) {
  const std::string source =
      "declare flow test { out output: string stream }\nflow main {\n"
      " import \"nested\" as nested\n t = run nested::\n}";
  for (const bool exported : {false, true}) {
    const auto answer = Handle(
        {{"method", "complete"},
         {"source", source},
         {"path", "root"},
         {"offset", source.find("nested::\n") + 8},
         {"modules",
          {{"nested", absl::StrCat("flow test", exported ? " exported" : "",
                                   " { out output: integer stream }")}}}});
    bool found = false;
    for (const auto& proposal : answer["result"]["proposals"]) {
      found |= proposal["name"] == "test";
    }
    EXPECT_EQ(found, exported) << answer;
  }
}

TEST(FlowModule, EmptyPrivateNamespaceDoesNotLeakShadowedExports) {
  const std::string source =
      "import \"outer\" as nested\nflow main {\n import \"inner\" as nested\n"
      " t = run nested::\n}";
  const auto answer = Handle(
      {{"method", "complete"},
       {"source", source},
       {"path", "root"},
       {"offset", source.find("nested::\n") + 8},
       {"modules",
        {{"outer", "flow visible exported {}"}, {"inner", "flow hidden {}"}}}});
  EXPECT_TRUE(answer["result"]["proposals"].empty()) << answer;
}

TEST(FlowModule, ImportedStructTypesCompleteInInterfacesAndStructFields) {
  for (const auto* declaration : {"struct Wrapper", "struct Wrapper exported",
                                  "flow main", "declare flow work"}) {
    const bool shape = std::string_view(declaration).starts_with("struct");
    const auto source =
        absl::StrCat("import \"nested\" as nested\n", declaration, " {\n ",
                     shape ? "row" : "in row", ": nested::\n}");
    const auto answer = Handle({{"method", "complete"},
                                {"source", source},
                                {"path", "root"},
                                {"offset", source.find("nested::\n") + 8},
                                {"modules",
                                 {{"nested",
                                   "struct Row exported { value: string }\n"
                                   "struct Hidden { value: string }\n"
                                   "flow action exported {}"}}}});
    const auto& proposals = answer["result"]["proposals"];
    ASSERT_EQ(proposals.size(), 1u) << answer;
    EXPECT_EQ(proposals[0]["name"], "Row") << answer;
    EXPECT_EQ(proposals[0]["kind"], "type") << answer;
  }
}

TEST(FlowModule, PrivateMemberDiagnosticsIdentifyExistingDeclarations) {
  const std::string source =
      "import \"nested\" as nested\nflow main {\n in row: nested::Row\n run "
      "nested::test()\n}";
  const std::string dependency = "struct Row { value: string }\nflow test {}";
  auto linked = LinkModules(source, "root", {{"nested", dependency}});
  auto resolved = Resolve(linked.source, linked.parsed);
  linked.Locate(resolved.diagnostics);
  size_t count = 0;
  for (const auto& diagnostic : resolved.diagnostics) {
    EXPECT_NE(diagnostic.code, "flow.name.unknown");
    if (diagnostic.code != "flow.name.private-member") {
      continue;
    }
    ++count;
    EXPECT_NE(diagnostic.message.find("exists"), std::string::npos);
    EXPECT_NE(diagnostic.message.find("private"), std::string::npos);
    EXPECT_NE(diagnostic.message.find("exported"), std::string::npos);
    ASSERT_EQ(diagnostic.related.size(), 1u);
    EXPECT_EQ(diagnostic.related[0].source, "nested");
    const auto& range = diagnostic.related[0].range;
    const auto name = dependency.substr(range.start.offset,
                                        range.end.offset - range.start.offset);
    EXPECT_TRUE(name == "test" || name == "Row");
    const auto& use = diagnostic.range;
    EXPECT_TRUE(
        source.substr(use.start.offset, use.end.offset - use.start.offset)
            .starts_with("nested::"));
  }
  EXPECT_EQ(count, 2u);
}

TEST(FlowModule, DeclarationBodyDiagnosticExplainsTheRepair) {
  const auto parsed = Parse("declare flow test {\n a = take (1)\n}");
  ASSERT_TRUE(parsed.HasErrors());
  bool found = false;
  for (const auto& diagnostic : parsed.diagnostics) {
    if (diagnostic.code != "flow.form.declaration-body") {
      continue;
    }
    found = true;
    EXPECT_TRUE(
        diagnostic.message.starts_with("A flow declaration must contain only"));
    EXPECT_NE(diagnostic.message.find("Remove this statement"),
              std::string::npos);
    EXPECT_NE(diagnostic.message.find("remove 'declare'"), std::string::npos);
  }
  EXPECT_TRUE(found);
}

TEST(FlowModule, RootInterfacesDoNotRequireExportAttributes) {
  for (const auto* attribute : {"", " exported"}) {
    auto linked = LinkModules(
        absl::StrCat("struct Report exported { title: string }\nflow main",
                     attribute,
                     " { out report: Report\n Report{title: \"ready\"} -> "
                     "report }"),
        "root");
    const auto resolved = Resolve(linked.source, linked.parsed);
    EXPECT_FALSE(resolved.HasErrors())
        << DiagnosticsToJsonValue("root", resolved.diagnostics);
  }
}

TEST(FlowModule, RootVisibilityDoesNotGrantExportsToImportersInACycle) {
  auto linked =
      LinkModules("import \"library\" as lib\nflow root_helper {}", "root",
                  {{"library",
                    "import \"root\" as root\nflow work exported { run "
                    "root::root_helper() }"}});
  const auto resolved = Resolve(linked.source, linked.parsed);
  EXPECT_TRUE(
      std::any_of(resolved.diagnostics.begin(), resolved.diagnostics.end(),
                  [](const auto& diagnostic) {
                    return diagnostic.code == "flow.name.private-member";
                  }));
  auto exposed = LinkModules(
      "import \"library\" as lib\nstruct Hidden { title: string }\n"
      "flow work exported { out value: Hidden }",
      "root", {{"library", "import \"root\" as root\nflow main {}"}});
  const auto exposed_result = Resolve(exposed.source, exposed.parsed);
  EXPECT_TRUE(
      std::any_of(exposed_result.diagnostics.begin(),
                  exposed_result.diagnostics.end(), [](const auto& diagnostic) {
                    return diagnostic.code == "flow.form.private-type-exposed";
                  }));
}

TEST(FlowModule, CompatibleContractsConjoinMembersAndRequiredness) {
  const auto parsed = Parse(R"(
declare flow work { in data: number
  out one: string
}
declare flow work { in data: int required
  out two: bool
}
)");
  const auto resolved = Resolve("", parsed);
  ASSERT_FALSE(resolved.HasErrors());
  const auto* interface = resolved.program.Flow("work");
  ASSERT_NE(interface, nullptr);
  EXPECT_EQ(interface->ports.size(), 3u);
  const auto* data = interface->Port("data", syntax::PortDirection::kInput);
  ASSERT_NE(data, nullptr);
  EXPECT_TRUE(data->required);
  EXPECT_EQ(data->declared, "int");
}

TEST(FlowModule, OpaqueComparisonsStayUnprovenOffline) {
  const std::string source =
      "declare flow work { in value: a11::UnknownOne }\ndeclare flow work { in "
      "value: a11::UnknownTwo }";
  auto linked = LinkModules(source, "root");
  const auto resolved = Resolve(linked.source, linked.parsed);
  EXPECT_FALSE(resolved.HasErrors())
      << DiagnosticsToJsonValue("", resolved.diagnostics);
  bool unproven = false;
  for (const auto& diagnostic : resolved.diagnostics) {
    unproven |= diagnostic.code == "flow.sequence.schema-refinement-unproven";
  }
  EXPECT_TRUE(unproven);
}

TEST(FlowModule, EffectiveSchemaHoverRetainsEveryModuleContributor) {
  const auto linked = LinkModules(
      "import \"one\" as one\nimport \"two\" as two\n"
      "from one import work\nfrom two import work\nflow main {}",
      "root",
      {{"one", "declare flow work exported { in value: number }"},
       {"two", "declare flow work exported { in value: int required }"}});
  const auto catalogue = linked.CatalogueAt(0);
  const auto* action = catalogue.Action("work");
  ASSERT_NE(action, nullptr);
  ASSERT_EQ(action->schema_origins.size(), 2u);
  EXPECT_EQ(action->inputs.front().type, "int");
  const auto markdown = ActionMarkdown(*action);
  EXPECT_NE(markdown.find("one:1"), std::string::npos);
  EXPECT_NE(markdown.find("two:1"), std::string::npos);
  const auto restored = catalogue::Catalogue::FromJson(catalogue.ToJson());
  ASSERT_NE(restored.Action("work"), nullptr);
  EXPECT_EQ(restored.Action("work")->schema_origins, action->schema_origins);
}

TEST(FlowModule, PreparedInterfacesReuseContractsAndPreserveCatalogueOrigins) {
  ModuleEnvironment modules;
  modules.sources.emplace("host", R"(
    struct Record { value: string required }
    declare flow echo { in request: Record stream
 out response: Record stream }
    mod tools exported { export echo as reflect
 export Record as Record }
  )");
  modules.imports.emplace("host", "host");
  ASSERT_TRUE(modules.Prepare().ok());
  ASSERT_NE(modules.cache, nullptr);
  for (const std::string source :
       {"flow { job = run host::tools::reflect() }",
        "\n\nflow main { job = run host::tools::reflect() }"}) {
    const auto prepared = modules.Link(source, "root");
    const auto ordinary = LinkModules(source, "root", modules.sources, {}, {},
                                      nullptr, modules.imports);
    ASSERT_NE(prepared.parsed.context, nullptr);
    EXPECT_EQ(prepared.parsed.flows.size(), 1u);
    const auto resolved = Resolve(prepared.source, prepared.parsed);
    EXPECT_FALSE(resolved.HasErrors())
        << DiagnosticsToJsonValue("", resolved.diagnostics);
    EXPECT_EQ(prepared.source,
              source + modules.Link("flow {}", "root").source.substr(7));
    auto cached_catalogue = prepared.CatalogueAt(0).ToJson();
    auto ordinary_catalogue = ordinary.CatalogueAt(0).ToJson();
    for (auto* catalogue : {&cached_catalogue, &ordinary_catalogue}) {
      auto& actions = (*catalogue)["actions"];
      std::sort(actions.begin(), actions.end(),
                [](const auto& left, const auto& right) {
                  return left["name"] < right["name"];
                });
    }
    EXPECT_EQ(cached_catalogue, ordinary_catalogue);
  }
  auto private_call = modules.Link("flow { run echo() }", "root");
  EXPECT_EQ(private_call.parsed.context, nullptr);
  EXPECT_TRUE(Resolve(private_call.source, private_call.parsed).HasErrors());
}

TEST(FlowModule, PreparedCommentsAndPortNavigationMatchOrdinaryModules) {
  ModuleEnvironment modules;
  modules.sources.emplace("host", R"(
    # A reusable record.
    struct Record {
      # The visible text.
      value: string required
    }
    # Echoes records.
    declare flow echo {
      # Send records here.
      in request: Record stream
      # Receive records here.
      out response: Record stream
    }
    mod tools exported { export echo as reflect
 export Record as Record }
  )");
  modules.imports.emplace("host", "host");
  ASSERT_TRUE(modules.Prepare().ok());
  ASSERT_NE(modules.cache, nullptr);
  const std::string source =
      "flow main { job = run host::tools::reflect()\n result = take "
      "job.response }";
  const auto prepared = modules.Link(source, "root");
  const auto ordinary = LinkModules(source, "root", modules.sources, {}, {},
                                    nullptr, modules.imports);
  ASSERT_NE(prepared.parsed.context, nullptr);
  for (const auto name : {"reflect", "response"}) {
    const auto at = source.find(name) + 2;
    const auto cached = Describe(source, at, catalogue::Catalogue::Builtin(),
                                 {}, nullptr, &prepared);
    const auto baseline = Describe(source, at, catalogue::Catalogue::Builtin(),
                                   {}, nullptr, &ordinary);
    EXPECT_EQ(cached.found, baseline.found);
    EXPECT_EQ(cached.detail, baseline.detail);
    EXPECT_EQ(cached.markdown, baseline.markdown);
    EXPECT_EQ(cached.origin, baseline.origin);
    EXPECT_EQ(cached.has_definition, baseline.has_definition);
    EXPECT_EQ(cached.definition.start.offset, baseline.definition.start.offset);
    EXPECT_EQ(cached.definition.end.offset, baseline.definition.end.offset);
  }
}

TEST(FlowModule, PreparedInterfacesPreservePrivateAndTypeFailureDiagnostics) {
  ModuleEnvironment modules;
  modules.sources.emplace("host", R"(
    struct Hidden { value: int required }
    declare flow echo { in request: int required
 out response: int }
    mod tools exported { export echo as reflect }
  )");
  modules.imports.emplace("host", "host");
  ASSERT_TRUE(modules.Prepare().ok());
  for (const std::string source :
       {"\nflow { job = run host::tools::reflect(request: \"bad\") }",
        "flow { value: host::Hidden = {value: 1} }",
        "flow { run host::echo() }"}) {
    auto cached = modules.Link(source, "root");
    auto ordinary = LinkModules(source, "root", modules.sources, {}, {},
                                nullptr, modules.imports);
    auto cached_result = Resolve(cached.source, cached.parsed);
    auto ordinary_result = Resolve(ordinary.source, ordinary.parsed);
    cached.Locate(cached_result.diagnostics);
    ordinary.Locate(ordinary_result.diagnostics);
    EXPECT_EQ(DiagnosticsToJsonValue("", cached_result.diagnostics),
              DiagnosticsToJsonValue("", ordinary_result.diagnostics));
  }
}

TEST(FlowModule, PreparedRecursiveRecordConstraintsMatchOrdinaryModules) {
  ModuleEnvironment modules;
  modules.sources.emplace("host", R"(
    struct Record { value: int required
 next: list[Record] }
    declare flow echo { in request: Record required
 out response: Record }
    mod tools exported { export echo as reflect
 export Record as Record }
  )");
  modules.imports.emplace("host", "host");
  ASSERT_TRUE(modules.Prepare().ok());
  ASSERT_NE(modules.cache, nullptr);
  for (const std::string source :
       {"flow { job = run host::tools::reflect(request: {value: 1}) }",
        "flow { job = run host::tools::reflect(request: {value: \"bad\"}) }",
        "flow { job = run host::tools::reflect(request: {}) }",
        "flow { value: host::tools::Record = {value: 1} }",
        "flow { value: host::tools::Record = {value: \"bad\"} }"}) {
    const auto cached = modules.Link(source, "root");
    const auto ordinary = LinkModules(source, "root", modules.sources, {}, {},
                                      nullptr, modules.imports);
    ASSERT_NE(cached.parsed.context, nullptr);
    auto cached_result = Resolve(cached.source, cached.parsed);
    auto ordinary_result = Resolve(ordinary.source, ordinary.parsed);
    cached.Locate(cached_result.diagnostics);
    ordinary.Locate(ordinary_result.diagnostics);
    EXPECT_EQ(DiagnosticsToJsonValue("", cached_result.diagnostics),
              DiagnosticsToJsonValue("", ordinary_result.diagnostics))
        << source;
  }
}

TEST(FlowModule, PreparedInterfacesInvalidateAndKeepDynamicResolversLive) {
  ModuleEnvironment modules;
  modules.sources.emplace("host",
                          "declare flow echo exported { out value: string }");
  modules.imports.emplace("host", "host");
  ASSERT_TRUE(modules.Prepare().ok());
  const auto cache = modules.cache;
  auto shared = modules;
  ASSERT_TRUE(shared.Prepare().ok());
  EXPECT_EQ(shared.cache, cache);
  ASSERT_TRUE(modules.Prepare().ok());
  EXPECT_EQ(modules.cache, cache);
  auto before = modules.Link("flow {}", "root");
  ASSERT_NE(before.parsed.context, nullptr);
  modules.sources["host"] = "declare flow echo exported { out value: int }";
  EXPECT_EQ(modules.Link("flow {}", "root").parsed.context, nullptr);
  ASSERT_TRUE(modules.Prepare().ok());
  const auto after = modules.Link("flow {}", "root");
  EXPECT_NE(after.parsed.context, nullptr);
  EXPECT_EQ(before.CatalogueAt(0).Action("host::echo")->outputs.front().type,
            "string");
  EXPECT_EQ(after.CatalogueAt(0).Action("host::echo")->outputs.front().type,
            "int");
  int loaded = 0;
  modules.resolver = [&](std::string_view,
                         std::string_view) -> absl::StatusOr<ModuleSource> {
    ++loaded;
    return ModuleSource{"dynamic", "declare flow dynamic exported {}"};
  };
  modules.sources.clear();
  ASSERT_TRUE(modules.Prepare().ok());
  EXPECT_EQ(modules.cache, nullptr);
  modules.Link("flow {}", "root");
  modules.Link("flow {}", "root");
  EXPECT_EQ(loaded, 2);
}

nlohmann::json SortedCatalogue(const LinkedModule& module) {
  auto value = module.CatalogueAt(0).ToJson();
  for (const auto* key : {"actions", "types"}) {
    std::sort(value[key].begin(), value[key].end());
  }
  return value;
}

TEST(FlowModule, PreparedRootIdentityCollisionsKeepOrdinaryResolution) {
  const std::string source = "flow main { run api::echo() }";
  for (const std::string identity : {"host", ""}) {
    ModuleEnvironment modules;
    const std::string module = identity.empty() ? "<flow>" : identity;
    modules.sources.emplace(module,
                            "declare flow echo exported { out value: string }");
    modules.imports.emplace("api", module);
    ASSERT_TRUE(modules.Prepare().ok());
    ASSERT_NE(modules.cache, nullptr);
    auto prepared = modules.Link(source, identity);
    auto ordinary = LinkModules(source, identity, modules.sources, {}, {},
                                nullptr, modules.imports);
    auto prepared_result = Resolve(prepared.source, prepared.parsed);
    auto ordinary_result = Resolve(ordinary.source, ordinary.parsed);
    ASSERT_TRUE(ordinary_result.HasErrors());
    prepared.Locate(prepared_result.diagnostics);
    ordinary.Locate(ordinary_result.diagnostics);
    EXPECT_EQ(DiagnosticsToJsonValue("", prepared_result.diagnostics),
              DiagnosticsToJsonValue("", ordinary_result.diagnostics));
    EXPECT_EQ(SortedCatalogue(prepared), SortedCatalogue(ordinary));
  }
}

TEST(FlowModule, PreparationIdentityCannotShadowSuppliedLogicalSource) {
  ModuleEnvironment modules;
  modules.sources.emplace("<host>",
                          "declare flow echo exported { out value: string }");
  modules.imports.emplace("api", "<host>");
  const auto status = modules.Prepare();
  ASSERT_TRUE(status.ok()) << status;
  // The catalogue must contain host exports before a call forces a fallback.
  const std::string source = "flow main {}";
  auto prepared = modules.Link(source, "client");
  auto ordinary = LinkModules(source, "client", modules.sources, {}, {},
                              nullptr, modules.imports);
  const auto prepared_result = Resolve(prepared.source, prepared.parsed);
  const auto ordinary_result = Resolve(ordinary.source, ordinary.parsed);
  ASSERT_FALSE(ordinary_result.HasErrors());
  EXPECT_FALSE(prepared_result.HasErrors());
  EXPECT_EQ(SortedCatalogue(prepared), SortedCatalogue(ordinary));
  EXPECT_NE(prepared.CatalogueAt(0).Action("api::echo"), nullptr);
}

TEST(FlowModule, PreparedInterfacesKeepLexicalImportsAndCompilationLimits) {
  ModuleEnvironment modules;
  modules.sources.emplace("host",
                          "declare flow echo exported { out value: string }");
  modules.imports.emplace("host", "host");
  ASSERT_TRUE(modules.Prepare().ok());
  auto shadowed =
      modules.Link("mod host { flow local exported {} }\nflow {}", "root");
  EXPECT_EQ(shadowed.parsed.context, nullptr);
  auto imported = modules.Link("import \"host\" as other\nflow {}", "root");
  EXPECT_EQ(imported.parsed.context, nullptr);
  for (const int dimension : {0, 1, 2, 3}) {
    CompilationLimits limits;
    if (dimension == 0) {
      limits.max_work = 1;
    }
    if (dimension == 1) {
      limits.max_tokens = 1;
    }
    if (dimension == 2) {
      limits.max_source_bytes = 12;
    }
    if (dimension == 3) {
      limits.max_linked_name_bytes = 1;
    }
    const auto cached = modules.Link("flow {}", "root", limits);
    const auto ordinary = LinkModules("flow {}", "root", modules.sources, {},
                                      limits, nullptr, modules.imports);
    EXPECT_EQ(cached.parsed.context, nullptr);
    EXPECT_EQ(cached.parsed.HasErrors(), ordinary.parsed.HasErrors());
  }
}

TEST(FlowModule, CatalogueOriginsRetainEachDocumentsLineAndColumn) {
  const auto linked = LinkModules(
      "import \"one\" as one\nimport \"two\" as two\nflow main {}", "root",
      {{"one",
        "# first\n  declare flow alpha exported {}\n\n  declare flow beta "
        "exported {}"},
       {"two", "\n\n    declare flow gamma exported {}"}});
  const auto catalogue = linked.CatalogueAt(0);
  for (const auto& [name, file, line, column] :
       std::vector<std::tuple<std::string, std::string, size_t, size_t>>{
           {"one::alpha", "one", 2, 16},
           {"one::beta", "one", 4, 16},
           {"two::gamma", "two", 3, 18}}) {
    const auto* action = catalogue.Action(name);
    ASSERT_NE(action, nullptr);
    ASSERT_EQ(action->schema_origins.size(), 1u);
    EXPECT_EQ(action->schema_origins.front().file, file);
    EXPECT_EQ(action->schema_origins.front().line, line);
    EXPECT_EQ(action->schema_origins.front().column, column);
  }
}

TEST(FlowModule, ImplementationCannotWeakenRequirednessOrTypes) {
  for (const auto& definition :
       {"flow work { in value: object }", "flow work { in value: int }"}) {
    const auto source = absl::StrCat(
        "declare flow work { in value: int required }\n", definition);
    EXPECT_TRUE(Resolve(source, Parse(source)).HasErrors());
  }
}

TEST(FlowModule, EqualStructsAreRepeatedSchemas) {
  const std::string source =
      "struct Value { value: integer }\nstruct Value { value: integer }";
  EXPECT_FALSE(Resolve(source, Parse(source)).HasErrors());
  const std::string conflict =
      "struct Value { value: integer }\nstruct Value { value: string }";
  EXPECT_TRUE(Resolve(conflict, Parse(conflict)).HasErrors());
}

TEST(FlowModule, RedundantGroupingFixesPreserveTheRequiredPair) {
  const std::string source =
      "flow f { out value: int\n n = take (((1)))\n n -> value }";
  auto parsed = Parse(source);
  auto resolved = Resolve(source, parsed);
  const auto diagnostics = Inspect(source, parsed, resolved);
  ModuleDocument document("root", source);
  std::vector<Edit> edits;
  for (const auto& diagnostic : diagnostics) {
    if (diagnostic.code == "flow.sequence.redundant-parentheses") {
      for (const auto& fix : diagnostic.fixes) {
        edits.insert(edits.end(), fix.edits.begin(), fix.edits.end());
      }
    }
  }
  EXPECT_FALSE(edits.empty());
  ASSERT_TRUE(document.Apply(0, edits).ok());
  EXPECT_EQ(document.source().find("((1))"), std::string::npos);
  const std::string required =
      "flow helper { out value: int\n 1 -> value }\nflow f { out value: int\n "
      "(run helper()).value -> value }";
  const auto required_parsed = Parse(required);
  const auto required_resolved = Resolve(required, required_parsed);
  for (const auto& diagnostic :
       Inspect(required, required_parsed, required_resolved)) {
    EXPECT_NE(diagnostic.code, "flow.sequence.redundant-parentheses");
  }
}

TEST(FlowDocument, TransactionsPreserveUnrelatedCommentsAndRejectStaleHandles) {
  ModuleDocument document(
      "root",
      "# preserved\nflow first { }\n\n# second stays\nflow second { }\n");
  auto symbols = document.Symbols();
  ASSERT_EQ(symbols.size(), 2u);
  ASSERT_TRUE(document.SetExported(symbols[0], true).ok());
  EXPECT_NE(document.source().find("# second stays\nflow second { }"),
            std::string::npos);
  EXPECT_FALSE(document.Remove(symbols[0]).ok());
  const auto before = document.source();
  EXPECT_FALSE(
      document.Apply(document.revision(), {{0, 5, ""}, {1, 2, ""}}).ok());
  EXPECT_EQ(document.source(), before);
}

TEST(FlowDocument, TypedExpressionsEmitRequiredGrouping) {
  auto argument = Expression::Reference("input");
  ASSERT_TRUE(argument.ok());
  auto called = Expression::Invoke("work", {{"value", *argument}});
  ASSERT_TRUE(called.ok());
  auto selected = called->Field("result");
  ASSERT_TRUE(selected.ok());
  auto destination = Expression::Reference("output");
  ASSERT_TRUE(destination.ok());
  FlowBuilder builder("f");
  ASSERT_TRUE(builder.AddPipe(*selected, *destination).ok());
  auto emitted = builder.Emit();
  ASSERT_TRUE(emitted.ok()) << emitted.status();
  EXPECT_NE(emitted->find(").result"), std::string::npos);
  EXPECT_FALSE(Parse(*emitted).HasErrors());
}

TEST(FlowDocument, DeclarationSynchronizationIsIdempotentAndOwned) {
  FlowBuilder declaration("work", true);
  ModuleDocument document("root");
  ASSERT_TRUE(document.Insert(declaration).ok());
  const auto symbol = document.Symbols().front();
  auto synchronized =
      document.UpsertDeclaration(declaration.interface(), {}, symbol);
  ASSERT_TRUE(synchronized.ok()) << synchronized.status();
  EXPECT_TRUE(synchronized->edits.empty());
  EXPECT_EQ(document.revision(), 1u);
  EXPECT_EQ(document.Symbols().size(), 1u);
}

TEST(FlowDocument, SynchronizationRetainsCommentsAndUnchangedTokens) {
  ModuleDocument document(
      "root",
      "declare flow work {\n  # keep this\n  in value: object # caller "
      "supplied\n  out result: string\n}\n");
  FlowBuilder schema("work", true);
  syntax::TypeExpression integer;
  integer.name = "integer";
  syntax::TypeExpression string;
  string.name = "string";
  ASSERT_TRUE(schema.AddPort("value", integer).ok());
  ASSERT_TRUE(
      schema.AddPort("result", string, syntax::PortDirection::kOutput).ok());
  auto change = document.UpsertDeclaration(schema.interface(), {},
                                           document.Symbols().front());
  ASSERT_TRUE(change.ok()) << change.status();
  EXPECT_NE(document.source().find("# keep this"), std::string::npos);
  EXPECT_NE(document.source().find("# caller supplied"), std::string::npos);
  EXPECT_NE(document.source().find("out result: string"), std::string::npos);
  auto again = document.UpsertDeclaration(schema.interface(), {},
                                          document.Symbols().front());
  ASSERT_TRUE(again.ok()) << again.status();
  EXPECT_TRUE(again->edits.empty());
}

TEST(FlowDocument, AliasRenameRespectsLexicalShadowing) {
  ModuleDocument document("root", R"(import "one" as lib
flow first { run lib::work() }
flow second { import "two" as lib
  run lib::work()
}
)");
  auto change = document.RenameImport("lib", "tools");
  ASSERT_TRUE(change.ok()) << change.status();
  EXPECT_NE(document.source().find("run tools::work()"), std::string::npos);
  EXPECT_NE(document.source().find("run lib::work()"), std::string::npos);
}

TEST(FlowModule, AnalysisUsesTheStrictestContextContract) {
  const auto context =
      catalogue::Catalogue::Of(
          {catalogue::ActionInfo{
              .name = "work",
              .inputs = {{"value", "integer", "", true, true}}}})
          .SchemaProgram();
  const std::string source = "declare flow work { in value: number }";
  const auto resolved = Resolve(source, Parse(source), false, &context);
  ASSERT_FALSE(resolved.HasErrors())
      << DiagnosticsToJsonValue("", resolved.diagnostics);
  const auto* port = resolved.program.Flow("work")->Port(
      "value", syntax::PortDirection::kInput);
  ASSERT_NE(port, nullptr);
  EXPECT_EQ(port->declared, "integer");
  EXPECT_TRUE(port->required);
}

TEST(FlowModule, AnonymousResultsHavePortAndFieldCompletionAndNavigation) {
  const std::string prefix =
      "struct Row { title: string }\ndeclare flow work { out result: Row "
      "}\nflow f { x = ";
  for (const auto& suffix : {"(run work()).", "(run work()).result."}) {
    const auto source = prefix + suffix;
    const auto result = CompleteAt(source, source.size());
    bool found = false;
    for (const auto& proposal : result.proposals) {
      found |= proposal.name ==
               (std::string(suffix).ends_with("result.") ? "title" : "result");
    }
    EXPECT_TRUE(found) << source;
  }
  const auto source = prefix + "(run work()).result.title\n}";
  const auto about = Describe(source, source.find(".title") + 2);
  EXPECT_EQ(about.kind, SymbolClass::kField);
  EXPECT_TRUE(about.has_definition);
}

TEST(FlowModule, ScalarRvalueStreamTipsAreOptionalEdits) {
  const std::string source =
      "declare flow work { out result: string stream }\nflow f { out result: "
      "object\n {\"text\": (run work()).result} -> result\n}";
  auto resolved = Resolve(source, Parse(source));
  ASSERT_FALSE(resolved.HasErrors())
      << DiagnosticsToJsonValue("", resolved.diagnostics);
  bool found = false;
  for (const auto& diagnostic : resolved.diagnostics) {
    if (diagnostic.code != "flow.sequence.scalar-rvalue-read") {
      continue;
    }
    found = true;
    EXPECT_EQ(diagnostic.severity, Severity::kInformation);
    ASSERT_FALSE(diagnostic.fixes.empty());
    EXPECT_FALSE(diagnostic.fixes.front().automatic);
  }
  EXPECT_TRUE(found);
}

TEST(FlowModule, RootSourceAndIdentityBudgetsApplyBeforeParsing) {
  ModuleLimits limits;
  limits.max_source_bytes = 4;
  const auto linked = LinkModules("flow f { }", "root", {}, {}, limits);
  EXPECT_TRUE(linked.parsed.HasErrors());
  EXPECT_TRUE(linked.parsed.flows.empty());
}

TEST(FlowDocument, GraphRenameUpdatesImportersAndRetainsCompiledSources) {
  ModuleDocument library(
      "lib", "flow work exported { out result: int\n 1 -> result }");
  ModuleSources modules{{"root",
                         "import \"lib\" as tools\nflow f { out result: int\n "
                         "(run tools::work()).result -> result }"}};
  const auto before = library.source();
  auto change =
      library.RenameInGraph(library.Symbols().front(), "render", modules);
  ASSERT_TRUE(change.ok()) << change.status();
  EXPECT_EQ(library.source(), before);
  EXPECT_NE(change->sources.at("root").find("tools::render"),
            std::string::npos);
  auto linked =
      LinkModules(change->sources.at("root"), "root", change->sources);
  EXPECT_FALSE(Resolve(linked.source, linked.parsed).HasErrors());
}

TEST(FlowModule, InvalidExpressionCategoriesHaveSpecificDiagnostics) {
  const std::vector<std::pair<std::string, std::string>> cases{
      {"flow f { out result: object\n {\"handle\": run work()} -> result }",
       "flow.form.handle-escape"},
      {"flow f { result = take ((fail unavailable)) }",
       "flow.form.statement-as-value"},
      {"flow f { result = take (wait first of 1, 2) }",
       "flow.form.not-waitable"},
      {"flow f { job = run work() with \"x\": job.out }",
       "flow.barrier.expression-cycle"},
      {"flow f { if true { import \"lib\" as lib } }",
       "flow.form.import-context"},
  };
  for (const auto& [source, expected] : cases) {
    const auto parsed = Parse(source);
    const auto resolved = Resolve(source, parsed);
    bool found = false;
    for (const auto& diagnostic : resolved.diagnostics) {
      found |= diagnostic.code == expected;
    }
    EXPECT_TRUE(found) << expected << " "
                       << DiagnosticsToJsonValue("", resolved.diagnostics);
  }
}

TEST(FlowModule, FlatExpressionAndPrefixChainsHaveDepthLimits) {
  for (const auto& operation : {std::string("not "), std::string("wait ")}) {
    std::string source = "flow f { result = ";
    for (int index = 0; index < 1000; ++index) {
      source += operation;
    }
    source += "x\n}";
    const auto parsed = Parse(source);
    bool found = false;
    for (const auto& diagnostic : parsed.diagnostics) {
      found |= diagnostic.code == "flow.syntax.nesting-too-deep";
    }
    EXPECT_TRUE(found);
  }
  std::string source = "flow f { result = take (1)";
  for (int index = 0; index < 1000; ++index) {
    source += " + 1";
  }
  source += "\n}";
  EXPECT_TRUE(Parse(source).HasErrors());
}

TEST(FlowDocument, VisibilityAttributesDoNotConfuseKeywordNames) {
  ModuleDocument document(
      "root", "flow exported { }\nstruct exported { value: string }\n");
  ASSERT_TRUE(document.SetExported(document.Symbols().front(), true).ok());
  EXPECT_NE(document.source().find("flow exported exported"),
            std::string::npos);
  ASSERT_TRUE(document.SetExported(document.Symbols().front(), false).ok());
  EXPECT_EQ(document.Symbols().front().name, "exported");
}

TEST(FlowModule, QualifiedNameGrowthIsBudgeted) {
  ModuleLimits limits;
  limits.max_linked_name_bytes = 1;
  const auto linked =
      LinkModules("import \"lib\" as lib\nflow f { run lib::work() }", "root",
                  {{"lib", "flow work exported {}"}}, {}, limits);
  EXPECT_TRUE(linked.parsed.HasErrors());
}

TEST(FlowModule, IntegerLiteralsAreExactAndCountsAreChecked) {
  const auto parsed = Parse("flow f { value = 9223372036854775807 }");
  ASSERT_FALSE(parsed.HasErrors());
  const auto* value =
      syntax::As<syntax::Bind>(parsed.flows.front()->body.front().get());
  ASSERT_NE(value, nullptr);
  const auto constant = syntax::ConstantValue(value->value.get());
  ASSERT_TRUE(constant.has_value());
  EXPECT_EQ(constant->integer, 9223372036854775807LL);
  EXPECT_TRUE(
      Parse("flow f { value = take (9223372036854775808) }").HasErrors());
  EXPECT_TRUE(
      Parse("flow f { repeat max 9223372036854775807 { } }").HasErrors());
}

TEST(FlowModule, EqualStructsIgnoreDescriptionsFieldOrderAndBuiltinAliases) {
  const std::string source = R"(struct Row { a: int "first"
 b: string }
struct Row exported { b: string "second"
 a: int }
)";
  const auto resolved = Resolve(source, Parse(source));
  ASSERT_FALSE(resolved.HasErrors())
      << DiagnosticsToJsonValue("", resolved.diagnostics);
  EXPECT_TRUE(resolved.program.Dto("Row")->exported);
}

TEST(FlowModule, HostFileResolverReadsUnsavedSourceWithoutAFile) {
  const auto root = FileModuleIdentity("/tmp/a11-flow-root-not-on-disk.flow");
  const auto library =
      FileModuleIdentity("/tmp/a11-flow-library-not-on-disk.flow");
  auto resolver =
      FileModuleResolver(1024, {{library, "flow work exported {}"}});
  const auto resolved = resolver("a11-flow-library-not-on-disk.flow", root);
  ASSERT_TRUE(resolved.ok()) << resolved.status();
  EXPECT_EQ(resolved->identity, library);
  EXPECT_EQ(resolved->source, "flow work exported {}");
}

TEST(FlowModule, FilesystemImportsRequireExplicitApprovedRoots) {
  auto resolver = FileModuleResolver();
  for (const auto* path : {"/etc/passwd", "/missing/never-existed.flow"}) {
    const auto result = resolver(path, "/root.flow");
    ASSERT_FALSE(result.ok());
    EXPECT_TRUE(absl::IsPermissionDenied(result.status()));
    EXPECT_NE(result.status().message().find("imports are disallowed"),
              std::string_view::npos);
  }
  auto confined = FileModuleResolver(1024, {}, {"/approved"});
  const auto existing = confined("/etc/passwd", "/approved/root.flow");
  const auto missing = confined("/never-existed.flow", "/approved/root.flow");
  EXPECT_EQ(existing.status(), missing.status());
  EXPECT_EQ(confined("../etc/passwd", "/approved/root.flow").status(),
            existing.status());
  EXPECT_EQ(confined("/approved-other/file", "/approved/root.flow").status(),
            existing.status());
}

#if defined(_WIN32)
bool CreateDirectoryJunction(const std::filesystem::path& link,
                             const std::filesystem::path& target) {
  if (!CreateDirectoryW(link.c_str(), nullptr)) {
    return false;
  }
  HANDLE directory = CreateFileW(
      link.c_str(), GENERIC_WRITE,
      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
      OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT,
      nullptr);
  if (directory == INVALID_HANDLE_VALUE) {
    RemoveDirectoryW(link.c_str());
    return false;
  }
  std::wstring substitute = L"\\??\\" + target.native();
  std::wstring print_name = target.native();
  const USHORT sub_bytes =
      static_cast<USHORT>(substitute.size() * sizeof(wchar_t));
  const USHORT print_bytes =
      static_cast<USHORT>(print_name.size() * sizeof(wchar_t));
  // REPARSE_DATA_BUFFER mount-point layout: 8-byte header + 8-byte mount header
  // + substitute + NUL + print_name + NUL.
  const size_t data_length =
      8 + sub_bytes + sizeof(wchar_t) + print_bytes + sizeof(wchar_t);
  std::vector<unsigned char> buffer(8 + data_length, 0);
  auto* tag = reinterpret_cast<DWORD*>(buffer.data());
  *tag = IO_REPARSE_TAG_MOUNT_POINT;
  auto* length = reinterpret_cast<USHORT*>(buffer.data() + 4);
  *length = static_cast<USHORT>(data_length);
  auto* sub_offset = reinterpret_cast<USHORT*>(buffer.data() + 8);
  *sub_offset = 0;
  auto* sub_len = reinterpret_cast<USHORT*>(buffer.data() + 10);
  *sub_len = sub_bytes;
  auto* print_offset = reinterpret_cast<USHORT*>(buffer.data() + 12);
  *print_offset = static_cast<USHORT>(sub_bytes + sizeof(wchar_t));
  auto* print_len = reinterpret_cast<USHORT*>(buffer.data() + 14);
  *print_len = print_bytes;
  std::memcpy(buffer.data() + 16, substitute.data(), sub_bytes);
  std::memcpy(buffer.data() + 16 + sub_bytes + sizeof(wchar_t),
              print_name.data(), print_bytes);
  DWORD returned = 0;
  const BOOL ok = DeviceIoControl(
      directory, FSCTL_SET_REPARSE_POINT, buffer.data(),
      static_cast<DWORD>(buffer.size()), nullptr, 0, &returned, nullptr);
  CloseHandle(directory);
  if (!ok) {
    RemoveDirectoryW(link.c_str());
    return false;
  }
  return true;
}
#endif

TEST(FlowModule, ApprovedImportsRejectSymlinksAndEnforceFileSize) {
  const auto base =
      std::filesystem::canonical(std::filesystem::temp_directory_path()) /
      absl::StrCat("a11-flow-roots-", ::getpid());
  std::filesystem::create_directories(base / "approved");

  struct Cleanup {
    std::filesystem::path path;

    ~Cleanup() { std::filesystem::remove_all(path); }
  } cleanup{base};

  const auto approved = base / "approved";
  std::ofstream(approved / "library.flow") << "flow work exported {}";
  std::ofstream(base / "secret.flow") << "secret";
  auto resolver = FileModuleResolver(1024, {}, {approved.string()});
  const auto source =
      resolver("library.flow", (approved / "root.flow").string());
  ASSERT_TRUE(source.ok()) << source.status();
  EXPECT_EQ(source->source, "flow work exported {}");
#if defined(_WIN32)
  // Directory junctions require no elevation on Windows and exercise the same
  // kernel OBJ_DONT_REPARSE / FILE_OPEN_REPARSE_POINT enforcement unconditionally.
  ASSERT_TRUE(CreateDirectoryJunction(approved / "junction", base));
  EXPECT_FALSE(
      resolver("junction/secret.flow", (approved / "root.flow").string()).ok());
  std::error_code file_symlink_error;
  std::filesystem::create_symlink(base / "secret.flow", approved / "link.flow",
                                  file_symlink_error);
  if (!file_symlink_error) {
    EXPECT_FALSE(resolver("link.flow", (approved / "root.flow").string()).ok());
  } else {
    EXPECT_EQ(file_symlink_error.value(), ERROR_PRIVILEGE_NOT_HELD)
        << file_symlink_error.message();
  }
  std::error_code dir_symlink_error;
  std::filesystem::create_directory_symlink(base, approved / "escape",
                                            dir_symlink_error);
  if (!dir_symlink_error) {
    EXPECT_FALSE(
        resolver("escape/secret.flow", (approved / "root.flow").string()).ok());
  } else {
    EXPECT_EQ(dir_symlink_error.value(), ERROR_PRIVILEGE_NOT_HELD)
        << dir_symlink_error.message();
  }
#else
  std::filesystem::create_symlink(base / "secret.flow", approved / "link.flow");
  std::filesystem::create_directory_symlink(base, approved / "escape");
  EXPECT_FALSE(resolver("link.flow", (approved / "root.flow").string()).ok());
  EXPECT_FALSE(
      resolver("escape/secret.flow", (approved / "root.flow").string()).ok());
#endif
  EXPECT_TRUE(absl::IsResourceExhausted(
      FileModuleResolver(1, {}, {approved.string()})(
          "library.flow", (approved / "root.flow").string())
          .status()));
}

TEST(FlowModule, ApprovedImportsReadUnicodePaths) {
  a11::testing::TempDir root("a11-flow δοκιμή 文件");
  const auto approved = std::filesystem::canonical(root.path());
  const auto approved_utf8 = approved.generic_u8string();
  const std::string path(approved_utf8.begin(), approved_utf8.end());
  std::ofstream(approved / std::filesystem::u8path("β.flow"))
      << "flow work exported {}";
  auto resolver = FileModuleResolver(1024, {}, {path});
  const auto source = resolver("β.flow", path + "/root.flow");
  ASSERT_TRUE(source.ok()) << source.status();
  EXPECT_EQ(source->source, "flow work exported {}");
  EXPECT_EQ(source->identity, FileModuleIdentity(path + "/β.flow"));
}

#if defined(_WIN32)
TEST(FlowModule, MalformedWindowsImportPathsReturnStatus) {
  const std::string invalid(1, static_cast<char>(0xff));
  auto resolver = FileModuleResolver(1024, {}, {"C:/"});
  EXPECT_TRUE(
      absl::IsInvalidArgument(resolver(invalid, "C:/root.flow").status()));
  EXPECT_TRUE(
      absl::IsInvalidArgument(resolver("library.flow", invalid).status()));
  auto invalid_root = FileModuleResolver(1024, {}, {invalid});
  EXPECT_TRUE(absl::IsInvalidArgument(
      invalid_root("library.flow", "C:/root.flow").status()));
}
#endif

TEST(FlowModule, CompilationBudgetsBoundParsingAndReexports) {
  CompilationLimits limits;
  limits.max_tokens = 4;
  EXPECT_TRUE(Parse("flow sample { value = 1 }", limits).HasErrors());
  limits = {};
  limits.max_nesting = 2;
  EXPECT_TRUE(Parse("mod a { mod b { mod c { flow sample {} } } }", limits)
                  .HasErrors());
  limits = {};
  limits.max_duration_ms = 0;
  auto stopped = LinkModules("flow sample {}", "root", {}, {}, limits);
  ASSERT_TRUE(stopped.parsed.HasErrors());
  EXPECT_EQ(stopped.parsed.FirstError()->code, "flow.form.resource-limit");
  limits = {};
  limits.max_work = 10;
  stopped = LinkModules("import \"a\"\nfrom a import * exported", "root",
                        {{"a", "import \"root\"\nfrom root import * exported"}},
                        {}, limits);
  EXPECT_TRUE(stopped.parsed.HasErrors());
}

TEST(FlowModule, LongReexportChainsConvergeWithoutAnArbitraryPassLimit) {
  std::string source = "flow original {}\n";
  for (int index = 50; index > 0; --index) {
    source += absl::StrCat("export alias", index - 1, " as alias", index, "\n");
  }
  source += "export original as alias0\n";
  const auto linked = LinkModules(source, "root");
  ASSERT_FALSE(linked.parsed.HasErrors())
      << DiagnosticsToJsonValue("root", linked.parsed.diagnostics);
  EXPECT_NE(linked.CatalogueAt(0).Action("alias50"), nullptr);
}
}  // namespace

TEST(FlowModule, PublicInterfacesUseTheirOwnModuleVisibility) {
  auto good = LinkModules(R"(
mod internal {
  struct Result exported { value: string }
  declare flow work exported { out result: Result }
}
flow main {}
)",
                          "root");
  EXPECT_FALSE(Resolve(good.source, good.parsed).HasErrors());
  auto bad = LinkModules(R"(
mod internal {
  struct Result exported { value: string }
  declare flow work exported { out result: Result }
}
export internal::work
flow main {}
)",
                         "root");
  EXPECT_TRUE(Resolve(bad.source, bad.parsed).HasErrors());
}

TEST(FlowDocument, ModuleScopedImportRenamingKeepsOtherScopesIntact) {
  ModuleDocument document("root", R"(
mod first {
  import "one.flow" as lib
  flow work { run lib::action() }
}
mod second {
  import "two.flow" as lib
  flow work { run lib::action() }
}
)");
  const auto symbols = document.Symbols();
  const auto scope =
      std::find_if(symbols.begin(), symbols.end(), [](const auto& symbol) {
        return symbol.kind == "module" && symbol.name == "first";
      });
  ASSERT_NE(scope, symbols.end());
  ASSERT_TRUE(document.RenameImport("lib", "tools", *scope).ok());
  EXPECT_NE(document.source().find("tools::action"), std::string::npos);
  EXPECT_NE(document.source().find("lib::action"), std::string::npos);
}

TEST(FlowDocument, PipelineInvocationBuilderUsesOrdinaryCallOptions) {
  auto input = Expression::Reference("rows");
  ASSERT_TRUE(input.ok());
  CallOptions options;
  options.remote = true;
  options.timeout = absl::Seconds(2);
  auto result = input->PipelineInvoke("tools::clean", {}, options);
  ASSERT_TRUE(result.ok()) << result.status();
  EXPECT_NE(result->source().find("| call tools::clean() timeout 2s"),
            std::string::npos);
}

TEST(FlowModule, NestedPipelineInvocationsRespectTheParsingDepthBudget) {
  std::string source = "flow main { 1";
  for (int index = 0; index < 1000; ++index) {
    source += " | run f(config: 1";
  }
  source += std::string(1000, ')') + " -> _\n}";
  CompilationLimits limits;
  limits.max_nesting = 8;
  const auto parsed = Parse(source, limits);
  ASSERT_TRUE(parsed.HasErrors());
  EXPECT_TRUE(std::any_of(
      parsed.diagnostics.begin(), parsed.diagnostics.end(),
      [](const auto& d) { return d.code == "flow.syntax.nesting-too-deep"; }));
}

TEST(FlowDocument, ScopeBarrierBuilderAndSubjectNamedAllRemainDistinct) {
  auto barrier = Statement::WaitAll();
  ASSERT_TRUE(barrier.ok());
  EXPECT_EQ(barrier->source(), "wait all");
  auto named = Expression::Reference("all");
  ASSERT_TRUE(named.ok());
  auto wait = Statement::Wait(*named);
  ASSERT_TRUE(wait.ok());
  EXPECT_EQ(wait->source(), "wait (all)");
}

}  // namespace a11::flow
