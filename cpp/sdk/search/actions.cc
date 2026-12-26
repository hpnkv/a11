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

#include "sdk/search/actions.h"

#include <algorithm>
#include <atomic>

#include <absl/status/status_macros.h>

#include "a11/exception_guard.h"
#include "sdk/flow/actions/options.h"
#include "sdk/flow/actions/ports.h"
#include "sdk/flow/actions/stop.h"
#include "thread/select.h"

namespace a11::sdk::search {
namespace {
namespace native = ::a11::search;
namespace ports = ::a11::sdk::flow;
using Action = actions::Action;
using Json = nlohmann::json;

struct Resources {
  SearchResources limits;
  decltype(exception_guard::WrapNoexcept(native::ProgressVisitor{},
                                         "")) progress;
  decltype(exception_guard::WrapNoexcept(native::IndexProgressVisitor{},
                                         "")) index_progress;
  decltype(exception_guard::WrapNoexcept(SourceFactory{}, "")) source;
  decltype(exception_guard::WrapNoexcept(TreeFactory{}, "")) tree;
  decltype(exception_guard::WrapNoexcept(SinkFactory{}, "")) sink;
};

struct Cancellation {
  std::atomic_flag requested = ATOMIC_FLAG_INIT;
  thread::PermanentEvent event;

  void Notify() {
    if (!requested.test_and_set(std::memory_order_acq_rel)) {
      event.Notify();
    }
  }
};

struct Signal {
  std::shared_ptr<Cancellation> cancel = std::make_shared<Cancellation>();
  std::shared_ptr<ports::StopSignal> stop;

  [[nodiscard]] io::Control control() const {
    return {&cancel->event, stop->deadline()};
  }
};

absl::StatusOr<Signal> Watch(const std::shared_ptr<Action>& action) {
  Signal signal;
  ABSL_ASSIGN_OR_RETURN(signal.stop, ports::StopSignal::Create(action));
  ABSL_RETURN_IF_ERROR(action->SetOnCancelled(
      [cancel = signal.cancel](const std::shared_ptr<Action>&) {
        cancel->Notify();
        return absl::OkStatus();
      }));
  if (action->Cancelled()) {
    signal.cancel->Notify();
  }
  return signal;
}

absl::StatusOr<ports::Options> ReadOptions(
    const std::shared_ptr<Action>& action) {
  ABSL_ASSIGN_OR_RETURN(bool supplied, action->InputWasSupplied("options"));
  if (!supplied) {
    return ports::Options{};
  }
  ABSL_ASSIGN_OR_RETURN(auto value, ports::ReadJsonInput(action, "options"));
  return ports::Options::Parse(value ? &*value : nullptr);
}

absl::StatusOr<native::ScanOptions> ScanSettings(
    const ports::Options& options, const native::ScanOptions& limits,
    const io::Control& control) {
  auto settings = limits;
  settings.control = control;
  settings.control.parent = &limits.control;
  ABSL_ASSIGN_OR_RETURN(auto maximum,
                        options.Bytes("max_bytes", settings.max_bytes));
  settings.max_bytes = std::min(maximum, settings.max_bytes);
  ABSL_ASSIGN_OR_RETURN(maximum,
                        options.Bytes("max_matches", settings.max_matches));
  settings.max_matches = std::min(maximum, settings.max_matches);
  ABSL_ASSIGN_OR_RETURN(
      auto mode, options.Enum("mode", "matches",
                              {"matches", "count", "exists", "sources"}));
  settings.mode = mode == "count"     ? native::ResultMode::kCount
                  : mode == "exists"  ? native::ResultMode::kExists
                  : mode == "sources" ? native::ResultMode::kSources
                                      : native::ResultMode::kMatches;
  ABSL_ASSIGN_OR_RETURN(settings.line_numbers,
                        options.Bool("line_numbers", settings.line_numbers));
  ABSL_ASSIGN_OR_RETURN(settings.captures,
                        options.Bool("captures", settings.captures));
  return settings;
}

absl::StatusOr<native::Query> Query(const std::shared_ptr<Action>& action,
                                    const ports::Options& options) {
  ABSL_ASSIGN_OR_RETURN(auto pattern,
                        ports::ReadRequiredTextInput(action, "pattern"));
  native::QueryOptions settings;
  ABSL_ASSIGN_OR_RETURN(auto literal, options.Bool("literal", false));
  settings.kind =
      literal ? native::PatternKind::kLiteral : native::PatternKind::kRegex;
  ABSL_ASSIGN_OR_RETURN(
      auto casing,
      options.Enum("case", "sensitive", {"sensitive", "insensitive", "smart"}));
  settings.case_mode = casing == "smart" ? native::CaseMode::kSmart
                       : casing == "insensitive"
                           ? native::CaseMode::kInsensitive
                           : native::CaseMode::kSensitive;
  ABSL_ASSIGN_OR_RETURN(settings.whole_word, options.Bool("whole_word", false));
  return native::Query::Compile(std::move(pattern), settings);
}

Json MatchValue(const native::Event& event) {
  Json result{{"source", event.source},
              {"offset", event.match.range.offset},
              {"length", event.match.range.length},
              {"record_offset", event.record_offset}};
  if (event.line) {
    result["line"] = *event.line;
  }
  if (!event.match.captures.empty()) {
    auto captures = Json::array();
    for (const auto& capture : event.match.captures) {
      captures.push_back(capture ? Json{{"offset", capture->offset},
                                        {"length", capture->length}}
                                 : Json(nullptr));
    }
    result["captures"] = std::move(captures);
  }
  return result;
}

class OutputSink final : public io::Sink {
 public:
  explicit OutputSink(ports::Sink output) : output_(output) {}

  absl::StatusOr<size_t> Write(io::Bytes bytes) override {
    ABSL_RETURN_IF_ERROR(output_.PutBytes(std::string(bytes)));
    return bytes.size();
  }

 private:
  ports::Sink output_;
};

absl::Status Run(const std::shared_ptr<Action>& action,
                 const Resources& resources, std::string_view operation) {
  ABSL_ASSIGN_OR_RETURN(auto options, ReadOptions(action));
  ABSL_ASSIGN_OR_RETURN(auto output, ports::OpenOutputs(action, options));
  ABSL_ASSIGN_OR_RETURN(auto signal, Watch(action));
  auto run = [&]() -> absl::Status {
    ABSL_ASSIGN_OR_RETURN(auto token,
                          ports::ReadRequiredTextInput(action, "source"));
    ABSL_ASSIGN_OR_RETURN(
        auto settings,
        ScanSettings(options, resources.limits.scan, signal.control()));
    if (operation == "index_tree") {
      ABSL_ASSIGN_OR_RETURN(auto tree, resources.tree(action, token));
      if (!tree) {
        return absl::DataLossError("Tree factory returned null");
      }
      auto execution = resources.limits.indexing;
      execution.traversal.control = settings.control;
      execution.traversal.max_entries =
          std::min(execution.traversal.max_entries,
                   resources.limits.traversal.max_sources);
      execution.traversal.max_depth = std::min(
          execution.traversal.max_depth, resources.limits.traversal.max_depth);
      execution.input = {settings.control, settings.buffer_bytes,
                         settings.max_bytes};
      execution.max_document_trigrams =
          std::min(execution.max_document_trigrams,
                   resources.limits.index.max_document_trigrams);
      execution.progress =
          [&](const native::IndexProgress& progress) -> absl::Status {
        if (resources.index_progress) {
          ABSL_RETURN_IF_ERROR(resources.index_progress(progress));
        }
        return output["progress"].PutValue(
            Json{{"discovered", progress.discovered},
                 {"completed", progress.completed},
                 {"indexed", progress.indexed},
                 {"reused", progress.reused},
                 {"bytes", progress.bytes_read},
                 {"issues", progress.issues}});
      };
      A11_CREATE_OR_RETURN(
          auto index, native::TrigramBuilder::Create(resources.limits.index));
      const auto result = native::IndexTree(
          *tree, *index, execution, {}, [&](const native::Issue& problem) {
            return output["issues"].PutValue(
                Json{{"identity", problem.identity},
                     {"path", problem.relative_path},
                     {"code", static_cast<int>(problem.status.code())},
                     {"message", problem.status.message()}});
          });
      ABSL_RETURN_IF_ERROR(result.status);
      ABSL_ASSIGN_OR_RETURN(auto snapshot, index->Finish(settings.control));
      OutputSink sink(output["bytes"]);
      ABSL_RETURN_IF_ERROR(snapshot.Write(sink, settings.control));
      return output["statistics"].PutOnly(
          Json{{"documents", snapshot.documents()},
               {"immutable", snapshot.immutable_documents()},
               {"postings", snapshot.posting_entries()},
               {"bytes", result.progress.bytes_read},
               {"complete", result.complete()}});
    }
    if (operation == "search_tree") {
      ABSL_ASSIGN_OR_RETURN(auto query, Query(action, options));
      ABSL_ASSIGN_OR_RETURN(auto tree, resources.tree(action, token));
      if (!tree) {
        return absl::DataLossError("Tree factory returned null");
      }
      auto execution = resources.limits.traversal;
      execution.scan = settings;
      execution.progress =
          [&](const native::TreeProgress& progress) -> absl::Status {
        if (resources.progress) {
          ABSL_RETURN_IF_ERROR(resources.progress(progress));
        }
        return output["progress"].PutValue(
            Json{{"discovered", progress.discovered},
                 {"completed", progress.files_scanned},
                 {"bytes", progress.bytes_read},
                 {"matches", progress.matches}});
      };
      const auto result = native::SearchTree(
          *tree, query,
          [&](const native::TreeMatch& match) -> absl::StatusOr<bool> {
            auto value = MatchValue(match.event);
            value["identity"] = match.entry.identity;
            value["path"] = match.relative_path;
            ABSL_RETURN_IF_ERROR(output["matches"].PutValue(value));
            return true;
          },
          execution, {},
          [&](const native::Issue& issue) {
            return output["issues"].PutValue(
                Json{{"identity", issue.identity},
                     {"path", issue.relative_path},
                     {"code", static_cast<int>(issue.status.code())},
                     {"message", issue.status.message()},
                     {"invalidates", issue.invalidates_matches}});
          });
      ABSL_RETURN_IF_ERROR(
          output["statistics"].PutOnly(Json{{"bytes", result.bytes_read},
                                            {"matches", result.matches},
                                            {"issues", result.issues},
                                            {"complete", result.complete()}}));
      return result.status;
    }
    ABSL_ASSIGN_OR_RETURN(auto lease, resources.source(action, token));
    if (!lease.source) {
      return absl::DataLossError("Source factory returned null");
    }
    if (operation == "search_content") {
      ABSL_ASSIGN_OR_RETURN(auto query, Query(action, options));
      const auto result = native::Scan(
          *lease.source, query,
          [&](const native::Event& event) -> absl::StatusOr<bool> {
            ABSL_RETURN_IF_ERROR(output["matches"].PutValue(MatchValue(event)));
            return true;
          },
          settings, token);
      ABSL_RETURN_IF_ERROR(output["statistics"].PutOnly(
          Json{{"bytes", result.bytes_read},
               {"matches", result.matches},
               {"complete", result.complete()},
               {"stop", static_cast<int>(result.stop)}}));
      return result.status;
    }
    io::TransferOptions transfer{settings.control, settings.buffer_bytes,
                                 settings.max_bytes};
    if (operation == "index_content") {
      if (!lease.id) {
        return absl::FailedPreconditionError(
            "Index source requires a stable document ID");
      }
      A11_CREATE_OR_RETURN(
          auto index, native::TrigramBuilder::Create(resources.limits.index));
      native::IndexSourceOptions index_options;
      index_options.input = transfer;
      const auto indexed = native::IndexSource(
          *lease.source, *index,
          {*lease.id, lease.revision,
           lease.revision.empty() ? native::IndexCoverage::kObserved
                                  : native::IndexCoverage::kImmutable},
          index_options);
      ABSL_RETURN_IF_ERROR(indexed.status);
      if (!indexed.indexed) {
        return absl::ResourceExhaustedError("Incomplete index source");
      }
      ABSL_ASSIGN_OR_RETURN(auto snapshot, index->Finish(settings.control));
      OutputSink sink(output["bytes"]);
      ABSL_RETURN_IF_ERROR(snapshot.Write(sink, settings.control));
      return output["statistics"].PutOnly(
          Json{{"documents", snapshot.documents()},
               {"postings", snapshot.posting_entries()},
               {"generation", snapshot.generation()}});
    }
    if (operation == "read_range") {
      ABSL_ASSIGN_OR_RETURN(auto offset, options.Bytes("offset", 0));
      ABSL_ASSIGN_OR_RETURN(auto length,
                            options.Bytes("length", settings.max_bytes));
      transfer.max_bytes = std::min(length, settings.max_bytes);
      OutputSink sink(output["bytes"]);
      if (auto* positioned =
              dynamic_cast<io::RandomAccess*>(lease.source.get())) {
        io::RangeSource range(*positioned, offset, transfer.max_bytes);
        auto result = io::Transfer(range, sink, transfer);
        ABSL_RETURN_IF_ERROR(result.status);
        return output["statistics"].PutOnly(
            Json{{"bytes", result.bytes_written}, {"offset", offset}});
      }
      if (offset != 0) {
        return absl::FailedPreconditionError("Source has no positioned access");
      }
      const auto result = io::Transfer(*lease.source, sink, transfer);
      ABSL_RETURN_IF_ERROR(result.status);
      return output["statistics"].PutOnly(
          Json{{"bytes", result.bytes_written}, {"eof", result.eof}});
    }
    ABSL_ASSIGN_OR_RETURN(auto destination,
                          ports::ReadRequiredTextInput(action, "destination"));
    ABSL_ASSIGN_OR_RETURN(auto sink, resources.sink(action, destination));
    if (!sink) {
      return absl::DataLossError("Sink factory returned null");
    }
    const auto result = io::Transfer(*lease.source, *sink, transfer);
    ABSL_RETURN_IF_ERROR(
        output["statistics"].PutOnly(Json{{"read", result.bytes_read},
                                          {"written", result.bytes_written},
                                          {"eof", result.eof}}));
    return result.status;
  };
  auto status = run();
  signal.stop->Join();
  if (!status.ok()) {
    output.Abort(status).IgnoreError();
    return status;
  }
  return output.Finish();
}

actions::ActionSchema Schema(std::string name) {
  actions::ActionSchema schema;
  schema.name = std::move(name);
  schema.description =
      "Process host-authorized byte sources through native I/O and search.";
  auto port = [](std::string name, std::string type, bool required,
                 bool unary) {
    actions::ActionPortSchema port;
    port.name = std::move(name);
    port.type = std::move(type);
    port.required = required;
    port.unary = unary;
    return port;
  };
  schema.inputs.emplace("source", port("source", "text/plain", true, true));
  schema.inputs.emplace("options",
                        port("options", "application/json", false, true));
  if (schema.name == "search_content" || schema.name == "search_tree") {
    schema.inputs.emplace("pattern", port("pattern", "text/plain", true, true));
    schema.outputs.emplace("matches",
                           port("matches", "application/json", false, false));
  } else if (schema.name == "transfer_bytes") {
    schema.inputs.emplace("destination",
                          port("destination", "text/plain", true, true));
  } else {
    schema.outputs.emplace(
        "bytes", port("bytes", "application/octet-stream", false, false));
  }
  if (schema.name == "search_tree" || schema.name == "index_tree") {
    schema.outputs.emplace("progress",
                           port("progress", "application/json", false, false));
    schema.outputs.emplace("issues",
                           port("issues", "application/json", false, false));
  }
  schema.outputs.emplace("statistics",
                         port("statistics", "application/json", false, true));
  return schema;
}
}  // namespace

absl::Status RegisterSearchActions(actions::ActionRegistry& registry,
                                   SearchResources resources) {
  if (!resources.pool) {
    return absl::InvalidArgumentError(
        "Search Actions require a caller-owned BlockingPool");
  }
  auto shared = std::make_shared<Resources>();
  shared->source = exception_guard::WrapNoexcept(std::move(resources.source),
                                                 "search source capability");
  shared->tree = exception_guard::WrapNoexcept(std::move(resources.tree),
                                               "search tree capability");
  shared->sink = exception_guard::WrapNoexcept(std::move(resources.sink),
                                               "search sink capability");
  shared->progress = exception_guard::WrapNoexcept(
      std::move(resources.traversal.progress), "search action progress");
  shared->index_progress = exception_guard::WrapNoexcept(
      std::move(resources.indexing.progress), "index action progress");
  shared->limits = std::move(resources);
  for (std::string name : {"search_content", "search_tree", "index_content",
                           "index_tree", "read_range", "transfer_bytes"}) {
    const bool needs_tree = name == "search_tree" || name == "index_tree";
    if ((needs_tree && !shared->tree) || (!needs_tree && !shared->source) ||
        (name == "transfer_bytes" && !shared->sink)) {
      continue;
    }
    auto schema = Schema(name);
    ABSL_RETURN_IF_ERROR(registry.RegisterSync(
        name, std::move(schema),
        [shared, name](const std::shared_ptr<Action>& action) {
          struct Completion {
            thread::PermanentEvent done;
            absl::Status status;
          };
          auto completion = std::make_shared<Completion>();
          auto posted =
              shared->limits.pool->TryPost([completion, shared, name, action] {
                completion->status = Run(action, *shared, name);
                completion->done.Notify();
              });
          if (!posted.ok()) {
            return posted;
          }
          // Omitting OnCancel keeps the worker's resources alive through
          // completion.
          thread::Select({completion->done.OnEvent()});
          return completion->status;
        }));
  }
  return absl::OkStatus();
}
}  // namespace a11::sdk::search
