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
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <absl/container/flat_hash_map.h>
#include <absl/status/status.h>
#include <absl/status/status_macros.h>
#include <absl/status/statusor.h>
#include <absl/time/clock.h>
#include <absl/time/time.h>
#include <emscripten.h>
#include <emscripten/threading.h>
#include <nlohmann/json.hpp>

#include "a11/actions/action.h"
#include "a11/actions/describe.h"
#include "a11/actions/registry.h"
#include "a11/concurrency/executor.h"
#include "a11/concurrency/future.h"
#include "a11/data/json.h"
#include "a11/flow/runtime.h"
#include "a11/json_codec.h"
#include "a11/nodes/async_node.h"
#include "a11/nodes/node_map.h"
#include "a11/status.h"
#include "async_task.h"
#include "bridge_core.h"
#include "completion_signal.h"
#include "host_settings.h"
#include "native_objects.h"
#include "sdk/flow/actions/time_actions.h"
#include "thread/wasm_system_actions.h"

// Direct WASM->JS import skips EM_ASM varargs packing on main-thread actions.
// clang-format off
EM_JS(void, a11_wasm_invoke_action_async_js,
      (void* pending, const char* id_ptr, const char* name_ptr,
       const char* flow_ptr), {
  const id = UTF8ToString(id_ptr);
  const name = UTF8ToString(name_ptr);
  const flowId = UTF8ToString(flow_ptr);
  const invoke = Module.__a11WasmInvokeActionAsync;
  if (typeof invoke === 'function') {
    invoke(pending, id, name, flowId);
  } else {
    Promise.resolve().then(() => (Module.__a11WasmInvokeAction ??
      globalThis.__a11WasmInvokeAction)(id, name, flowId)).then(
      res => Module._a11_wasm_host_action_complete(pending,
        Number.isInteger(res?.code) ? res.code : 13, 0, 0, 0, 0),
      err => Module._a11_wasm_host_action_complete(pending, 13, 0, 0, 0, 0));
  }
});
// clang-format on

namespace {

absl::Status HostInvokeCallback(const std::string& callback_id,
                                const std::string& payload,
                                bool session_callback,
                                const std::string& flow_id = "") {
  constexpr size_t kMessageCapacity = 16 * 1024;
  constexpr int kInternalCode = static_cast<int>(absl::StatusCode::kInternal);
  constexpr int kResourceExhaustedCode =
      static_cast<int>(absl::StatusCode::kResourceExhausted);
  a11::wasm::CompletionSignal completion;
  std::atomic<int> code{kInternalCode};
  std::array<char, kMessageCapacity> message{};
  // clang-format off
  MAIN_THREAD_ASYNC_EM_ASM({
    const complete = (result) => {
      let code = Number.isInteger(result?.code) ? result.code : $6;
      let encoded;
      try {
        encoded = JSON.stringify(result);
      } catch (error) {
        code = $6;
        encoded = JSON.stringify({
          code,
          message: "Host callback status could not be serialized",
          details: []
        });
      }
      if (typeof encoded !== "string") {
        code = $6;
        encoded = JSON.stringify({
          code,
          message: "Host callback returned no status",
          details: []
        });
      }
      if (lengthBytesUTF8(encoded) >= $5) {
        code = $7;
        encoded = JSON.stringify({
          code: $7,
          message: "Host callback status exceeds the WASM bridge limit",
          details: []
        });
      }
      stringToUTF8(encoded, $4, $5);
      Atomics.store(HEAP32, $3 >> 2, code);
      (Module.__a11WasmCompletion ?? globalThis.__a11WasmCompletion)($2);
    };
    Promise.resolve().then(() => ($8
      ? (Module.__a11WasmInvokeSession ?? globalThis.__a11WasmInvokeSession)
      : (Module.__a11WasmInvokeAction ?? globalThis.__a11WasmInvokeAction))(
      UTF8ToString($0), UTF8ToString($1), UTF8ToString($9))).then(complete,
      error => complete({code: $6, message: String(error?.message ?? error)}));
  }, callback_id.c_str(), payload.c_str(), &completion, &code, message.data(),
     message.size(), kInternalCode, kResourceExhaustedCode, session_callback,
     flow_id.c_str());
  // clang-format on
  completion.Wait();
  const int final_code = code.load(std::memory_order_acquire);
  if (final_code < static_cast<int>(absl::StatusCode::kOk) ||
      final_code > static_cast<int>(absl::StatusCode::kUnauthenticated)) {
    return absl::InternalError("host callback returned an invalid status code");
  }
  ABSL_ASSIGN_OR_RETURN(auto encoded,
                        a11::ParseJson(message.data(), "host callback status"));
  ABSL_ASSIGN_OR_RETURN(auto status, a11::StatusFromJson(encoded));
  if (static_cast<int>(status.code()) != final_code) {
    return absl::DataLossError("host callback status code changed in transit");
  }
  return status;
}

absl::Status HostInvokeAction(const std::string& action_id,
                              const std::string& action_name,
                              const std::string& flow_id) {
  return HostInvokeCallback(action_id, action_name, false, flow_id);
}

class FlowMapGuard {
 public:
  FlowMapGuard(std::shared_ptr<a11::wasm::NativeGraph> graph,
               std::shared_ptr<a11::nodes::NodeMap> nodes)
      : graph_(std::move(graph)), nodes_(std::move(nodes)) {
    thread::MutexLock lock(&graph_->mu);
    graph_->flow_nodes.push_back(nodes_);
  }

  ~FlowMapGuard() {
    if (retained_) {
      return;
    }
    thread::MutexLock lock(&graph_->mu);
    auto& maps = graph_->flow_nodes;
    maps.erase(std::remove(maps.begin(), maps.end(), nodes_), maps.end());
  }

  absl::Status Retain(std::string id) {
    thread::MutexLock lock(&graph_->mu);
    if (graph_->retained_flows.find(id) != graph_->retained_flows.end()) {
      return absl::AlreadyExistsError("Flow scope id already exists");
    }
    auto& maps = graph_->flow_nodes;
    maps.erase(std::remove(maps.begin(), maps.end(), nodes_), maps.end());
    graph_->retained_flows.emplace(std::move(id), nodes_);
    retained_ = true;
    return absl::OkStatus();
  }

 private:
  std::shared_ptr<a11::wasm::NativeGraph> graph_;
  std::shared_ptr<a11::nodes::NodeMap> nodes_;
  bool retained_ = false;
};

struct PendingHostAction {
  std::shared_ptr<a11::wasm::NativeGraph> graph;
  std::string action_id;
  bool inserted = false;
  a11::SharedPromise<a11::Unit> promise;
};

absl::Status RegisterHostActionImpl(
    a11::actions::ActionRegistry& registry, a11::actions::ActionSchema schema,
    const std::shared_ptr<a11::wasm::NativeGraph>& graph,
    std::string flow_id = "") {
  const std::string name = schema.name;
  const auto inputs = schema.inputs;
  const auto outputs = schema.outputs;
  auto handler = [graph, name, inputs, outputs,
                  flow_id](std::shared_ptr<a11::actions::Action> called)
      -> a11::Task {
    for (const auto& [port, unused] : inputs) {
      const absl::Status status = called->GetInput(port, false).status();
      if (!status.ok()) return a11::FailedTask(status);
    }
    for (const auto& [port, unused] : outputs) {
      const absl::Status status = called->GetOutput(port, false).status();
      if (!status.ok()) return a11::FailedTask(status);
    }
    const std::string id = called->GetId();
    bool inserted = false;
    {
      thread::MutexLock lock(&graph->mu);
      const auto [found, created] = graph->actions.emplace(id, called);
      if (!created && found->second != called) {
        return a11::FailedTask(
            absl::AlreadyExistsError("host action id is already active"));
      }
      inserted = created;
    }
    const absl::Status cancel_status = called->SetOnCancelled(
        [id](std::shared_ptr<a11::actions::Action>) {
          MAIN_THREAD_EM_ASM(
              {
                (Module.__a11WasmActionCancelled ??
                 globalThis.__a11WasmActionCancelled)?.(UTF8ToString($0));
              },
              id.c_str());
          return absl::OkStatus();
        });
    if (!cancel_status.ok()) {
      if (inserted) {
        thread::MutexLock lock(&graph->mu);
        graph->action_nodes.erase(id);
        graph->actions.erase(id);
      }
      return a11::FailedTask(cancel_status);
    }
    a11::Promise<a11::Unit> promise;
    // Cancellation reaches JS via SetOnCancelled; keep task.Cancel() OK.
    promise.SetCancellationCallback([] {}).IgnoreError();
    a11::Task task = promise.future();
    auto* pending = new PendingHostAction{
        graph, id, inserted, promise.Share()};
    if (emscripten_is_main_runtime_thread()) {
      a11_wasm_invoke_action_async_js(pending, id.c_str(), name.c_str(),
                                      flow_id.c_str());
    } else {
      auto* args = new std::array<std::string, 3>{id, name, flow_id};
      // clang-format off
      MAIN_THREAD_ASYNC_EM_ASM({
        const actionId = UTF8ToString($1);
        const actionName = UTF8ToString($2);
        const flowId = UTF8ToString($3);
        Module._a11_wasm_host_action_args_free($4);
        const invoke = Module.__a11WasmInvokeActionAsync;
        if (typeof invoke === 'function') {
          invoke($0, actionId, actionName, flowId);
        } else {
          Promise.resolve().then(() => (Module.__a11WasmInvokeAction ??
            globalThis.__a11WasmInvokeAction)(
            actionId, actionName, flowId)).then(
            res => Module._a11_wasm_host_action_complete($0,
              Number.isInteger(res?.code) ? res.code : 13, 0, 0, 0, 0),
            err => Module._a11_wasm_host_action_complete($0, 13, 0, 0, 0, 0));
        }
      }, pending, (*args)[0].c_str(), (*args)[1].c_str(), (*args)[2].c_str(),
         args);
      // clang-format on
    }
    return task;
  };
  return registry.Register(name, std::move(schema), std::move(handler));
}

absl::StatusOr<size_t> Limit(const nlohmann::json& request,
                             std::string_view key, size_t fallback) {
  const auto found = request.find(std::string(key));
  if (found == request.end()) {
    return fallback;
  }
  if (!found->is_number_unsigned()) {
    return absl::InvalidArgumentError(std::string(key) + " must be positive");
  }
  const auto value = found->get<std::uint64_t>();
  if (value == 0 || value > 1'000'000'000) {
    return absl::InvalidArgumentError(std::string(key) + " is out of range");
}

return static_cast<size_t>(value);
}

std::string BaseRegistryKey(const a11::wasm::HostSettings& settings) {
  std::string key = settings.register_environment ? "1:" : "0:";
  if (settings.environment != nullptr) {
    std::vector<std::pair<std::string, std::string>> sorted_env(
        settings.environment->values.begin(),
        settings.environment->values.end());
    std::sort(sorted_env.begin(), sorted_env.end());
    for (const auto& [k, v] : sorted_env) {
      key.append(k);
      key.push_back('=');
      key.append(v);
      key.push_back('\0');
    }
    key.push_back('|');
    std::vector<std::string> sorted_allowed(
        settings.environment->allowed_names.begin(),
        settings.environment->allowed_names.end());
    std::sort(sorted_allowed.begin(), sorted_allowed.end());
    for (const auto& name : sorted_allowed) {
      key.append(name);
      key.push_back('\0');
    }
  }
  return key;
}

absl::StatusOr<nlohmann::json> Run(
    const nlohmann::json& request,
    const std::shared_ptr<a11::wasm::NativeObjects>& state) {
  if (!request.is_object()) {
    return absl::InvalidArgumentError("Flow run request must be an object");
  }
  const auto source = request.find("source");
  const auto flow_name = request.find("flow");
  if (source == request.end() || !source->is_string() ||
      flow_name == request.end() || !flow_name->is_string()) {
    return absl::InvalidArgumentError("Flow run requires source and flow");
  }
  ABSL_ASSIGN_OR_RETURN(const size_t timeout_ms,
                        Limit(request, "timeoutMs", 30'000));
  ABSL_ASSIGN_OR_RETURN(const size_t max_chunks,
                        Limit(request, "maxOutputChunks", 1024));
  ABSL_ASSIGN_OR_RETURN(const size_t max_bytes,
                        Limit(request, "maxOutputBytes", 32 * 1024 * 1024));
  bool stream_outputs = false;
  std::string stream_id;
  std::string host_flow_id;
  bool retain_nodes = false;
  std::string run_id;
  if (const auto id = request.find("hostFlowId"); id != request.end()) {
    if (!id->is_string()) {
      return absl::InvalidArgumentError("hostFlowId must be a string");
    }
    host_flow_id = id->get<std::string>();
  }
  if (auto enabled = request.find("streamOutputs");
      enabled != request.end()) {
    if (!enabled->is_boolean()) {
      return absl::InvalidArgumentError("streamOutputs must be boolean");
    }
    stream_outputs = enabled->get<bool>();
  }
  if (stream_outputs) {
    const auto id = request.find("streamId");
    if (id == request.end() || !id->is_string() ||
        id->get_ref<const std::string&>().empty()) {
      return absl::InvalidArgumentError("streamId must be a nonempty string");
    }
    stream_id = id->get<std::string>();
  }
  if (auto enabled = request.find("retainNodes"); enabled != request.end()) {
    if (!enabled->is_boolean()) {
      return absl::InvalidArgumentError("retainNodes must be boolean");
    }
    retain_nodes = enabled->get<bool>();
  }
  if (retain_nodes) {
    const auto id = request.find("runId");
    if (id == request.end() || !id->is_string() ||
        id->get_ref<const std::string&>().empty()) {
      return absl::InvalidArgumentError("runId must be a nonempty string");
    }
    run_id = id->get<std::string>();
  }
  const auto inputs = request.find("inputs");
  if (inputs != request.end() && !inputs->is_object()) {
    return absl::InvalidArgumentError("Flow inputs must be an object");
  }

  a11::flow::ModuleEnvironment modules;
  std::uint64_t modules_gen = 0;
  {
    thread::MutexLock lock(&state->graph->mu);
    modules = state->graph->host_settings.flow_modules;
    modules_gen = state->graph->flow_modules_generation;
  }
  const std::string& source_text = source->get_ref<const std::string&>();
  const std::string& flow_id = flow_name->get_ref<const std::string&>();
  std::shared_ptr<a11::wasm::CachedFlowProgram> cached_program;
  {
    thread::MutexLock lock(&state->graph->mu);
    auto& cache = state->graph->compiled_flows;
    for (auto it = cache.begin(); it != cache.end(); ++it) {
      if ((*it)->modules_generation == modules_gen &&
          (*it)->source == source_text) {
        cached_program = *it;
        if (it + 1 != cache.end()) {
          std::rotate(it, it + 1, cache.end());
        }
        break;
      }
    }
  }
  if (cached_program == nullptr) {
    ABSL_ASSIGN_OR_RETURN(
        auto compiled,
        a11::flow::CompiledProgram::Compile(
            source_text, "wasm.flow", modules.sources, modules.resolver, {},
            true, modules.imports));
    auto entry = std::make_shared<a11::wasm::CachedFlowProgram>();
    entry->source = source_text;
    entry->modules_generation = modules_gen;
    entry->may_call_http =
        !modules.sources.empty() ||
        source_text.find("make_http_request") != std::string::npos ||
        source_text.find("web-fetch") != std::string::npos;
    entry->program = std::move(compiled);
    thread::MutexLock lock(&state->graph->mu);
    if (state->graph->flow_modules_generation == modules_gen) {
      constexpr size_t kMaxCachedFlows = 32;
      if (state->graph->compiled_flows.size() >= kMaxCachedFlows) {
        state->graph->compiled_flows.erase(
            state->graph->compiled_flows.begin());
      }
      state->graph->compiled_flows.push_back(entry);
    }
    cached_program = std::move(entry);
  }
  a11::actions::ActionSchema schema;
  a11::actions::ActionHandler handler;
  bool found_entry = false;
  {
    thread::MutexLock lock(&state->graph->mu);
    if (const auto found = cached_program->entries.find(flow_id);
        found != cached_program->entries.end()) {
      schema = found->second.schema;
      handler = found->second.handler;
      found_entry = true;
    }
  }
  if (!found_entry) {
    const auto* flow = cached_program->program->Flow(flow_id);
    if (flow == nullptr) {
      return absl::NotFoundError("Flow name is not present in source");
    }
    ABSL_ASSIGN_OR_RETURN(schema, a11::flow::FlowSchema(flow->plan));
    ABSL_ASSIGN_OR_RETURN(
        handler, a11::flow::MakeHandler(cached_program->program, flow_id));
    thread::MutexLock lock(&state->graph->mu);
    cached_program->entries.try_emplace(
        flow_id, a11::wasm::CachedFlowEntry{schema, handler});
  }
  ABSL_ASSIGN_OR_RETURN(auto map, a11::nodes::NodeMap::CreateShared());
  FlowMapGuard flow_map(state->graph, map);
  const auto host = request.find("host");
  ABSL_ASSIGN_OR_RETURN(
      auto settings,
      a11::wasm::ParseHostSettings(
          host == request.end() ? nlohmann::json::object() : *host));
  const auto host_actions = request.find("hostActions");
  const bool has_host_actions =
      host_actions != request.end() && !host_actions->empty();
  if (host_actions != request.end() && !host_actions->is_array()) {
    return absl::InvalidArgumentError("hostActions must be an array");
  }
  const bool needs_http =
      cached_program->may_call_http &&
      (settings.register_make_http_request || settings.register_web_fetch);
  std::shared_ptr<a11::actions::ActionRegistry> registry;
  if (!has_host_actions && !needs_http) {
    std::string key = BaseRegistryKey(settings);
    {
      thread::MutexLock lock(&state->graph->mu);
      if (state->graph->cached_base_registry != nullptr &&
          state->graph->cached_base_registry_key == key) {
        registry = state->graph->cached_base_registry;
      }
    }
    if (registry == nullptr) {
      auto built = std::make_shared<a11::actions::ActionRegistry>();
      ABSL_RETURN_IF_ERROR(a11::sdk::flow::RegisterTimeActions(*built));
      ABSL_RETURN_IF_ERROR(a11::wasm::RegisterSystemActions(
          *built, settings.environment, settings.register_environment));
      thread::MutexLock lock(&state->graph->mu);
      state->graph->cached_base_registry_key = std::move(key);
      state->graph->cached_base_registry = built;
      registry = std::move(built);
    }
  } else {
    registry = std::make_shared<a11::actions::ActionRegistry>();
    ABSL_RETURN_IF_ERROR(a11::sdk::flow::RegisterTimeActions(*registry));
    ABSL_RETURN_IF_ERROR(a11::wasm::RegisterSystemActions(
        *registry, settings.environment, settings.register_environment));
    for (const std::string_view name : {"make_http_request", "web-fetch"}) {
      const bool enabled = name == "make_http_request"
                               ? settings.register_make_http_request
                               : settings.register_web_fetch;
      if (enabled) {
        ABSL_ASSIGN_OR_RETURN(auto http_schema,
                              a11::wasm::SchemaFromCatalogue(name));
        ABSL_RETURN_IF_ERROR(RegisterHostActionImpl(
            *registry, std::move(http_schema), state->graph, host_flow_id));
      }
    }
    if (has_host_actions) {
      for (const auto& description : *host_actions) {
        ABSL_ASSIGN_OR_RETURN(auto host_schema,
                              a11::actions::SchemaFromJson(description));
        ABSL_RETURN_IF_ERROR(RegisterHostActionImpl(
            *registry, std::move(host_schema), state->graph, host_flow_id));
      }
    }
  }
  if (const auto precompile = request.find("precompileOnly");
      precompile != request.end() && precompile->is_boolean() &&
      precompile->get<bool>()) {
    return nlohmann::json::object();
  }
  ABSL_ASSIGN_OR_RETURN(auto action,
                        a11::actions::Action::Create(
                            schema, "wasm-flow", handler, map, nullptr,
                            nullptr, registry));

  absl::flat_hash_map<std::string, std::shared_ptr<a11::nodes::AsyncNode>>
      outputs;
  for (const auto& [name, unused] : schema.outputs) {
    ABSL_ASSIGN_OR_RETURN(auto node, action->GetOutput(name, false));
    outputs.emplace(name, std::move(node));
  }
  ABSL_RETURN_IF_ERROR(action->Run().status());
  for (const auto& [name, unused] : schema.inputs) {
    ABSL_ASSIGN_OR_RETURN(auto node, action->GetInput(name, false));
    if (inputs != request.end()) {
      const auto values = inputs->find(name);
      if (values != inputs->end()) {
        if (!values->is_array()) {
          return absl::InvalidArgumentError("Flow input must be a chunk array");
        }
        for (const auto& value : *values) {
          ABSL_ASSIGN_OR_RETURN(auto chunk,
                                a11::data::ChunkFromJsonValue(value));
          ABSL_RETURN_IF_ERROR(
              node->PutChunk(std::move(chunk)).Await().status());
        }
      }
    }
    ABSL_RETURN_IF_ERROR(node->Finalize({.wait = true}).Await().status());
  }
  const absl::Duration timeout = absl::Milliseconds(timeout_ms);
  const absl::Time deadline = absl::Now() + timeout;
  nlohmann::json result = nlohmann::json::object();
  thread::Mutex output_mu;
  size_t total_chunks = 0;
  size_t total_bytes = 0;
  std::vector<a11::Task> drains;
  drains.reserve(outputs.size());
  for (auto& [name, node] : outputs) {
    result[name] = nlohmann::json::array();
    drains.push_back(a11::SubmitTask([name, node, action, &result, &output_mu,
                                      &total_chunks, &total_bytes, max_chunks,
                                      max_bytes, deadline, stream_outputs,
                                      stream_id]() -> absl::Status {
      for (;;) {
        ABSL_ASSIGN_OR_RETURN(auto chunk, node->NextChunk().Await(deadline));
        if (!chunk.has_value()) {
          return absl::OkStatus();
        }
        ABSL_ASSIGN_OR_RETURN(auto json, a11::data::ChunkToJsonValue(*chunk));
        bool exceeded = false;
        {
          thread::MutexLock lock(&output_mu);
          exceeded = total_chunks >= max_chunks ||
                     chunk->data.size() > max_bytes - total_bytes;
          if (!exceeded) {
            ++total_chunks;
            total_bytes += chunk->data.size();
            result[name].push_back(json);
          }
        }
        if (exceeded) {
          (void)action->Cancel();
          return absl::ResourceExhaustedError("Flow output limit exceeded");
        }
        if (stream_outputs) {
          ABSL_ASSIGN_OR_RETURN(auto encoded,
                                a11::DumpJson(json, "Flow output event"));
          MAIN_THREAD_EM_ASM(
              {
                (Module.__a11WasmFlowOutput ?? globalThis.__a11WasmFlowOutput)(
                    UTF8ToString($0), UTF8ToString($1),
                    JSON.parse(UTF8ToString($2)));
              },
              stream_id.c_str(), name.c_str(), encoded.c_str());
        }
      }
    }));
  }
  const absl::Status action_status =
      action->Wait(timeout).Await(deadline).status();
  if (!action_status.ok()) {
    for (const auto& drain : drains) {
      if (!drain.IsReady()) {
        (void)drain.Cancel();
      }
    }
  }
  absl::Status output_status;
  for (const auto& drain : drains) {
    const absl::Status status = drain.Await(deadline).status();
    if (output_status.ok() && !status.ok()) {
      output_status = status;
    }
  }
  if (output_status.code() == absl::StatusCode::kResourceExhausted) {
    return output_status;
  }
  ABSL_RETURN_IF_ERROR(action_status);
  ABSL_RETURN_IF_ERROR(output_status);
  if (retain_nodes) ABSL_RETURN_IF_ERROR(flow_map.Retain(run_id));
  return result;
}

}  // namespace

absl::Status a11::wasm::RegisterHostAction(
    actions::ActionRegistry& registry, actions::ActionSchema schema,
    const std::shared_ptr<NativeGraph>& graph) {
  return RegisterHostActionImpl(registry, std::move(schema), graph);
}

absl::Status a11::wasm::HostInvokeSessionCallback(const std::string& session_id,
                                                  const std::string& payload) {
  return HostInvokeCallback(session_id, payload, true);
}

absl::StatusOr<a11::wasm::FlowBinaryResult> a11::wasm::RunFlowBinary(
    const std::shared_ptr<NativeGraph>& graph, FlowBinaryRequest request,
    FlowBinaryOutputCallback on_output) {
  a11::flow::ModuleEnvironment modules;
  HostSettings settings;
  std::uint64_t modules_gen = 0;
  {
    thread::MutexLock lock(&graph->mu);
    modules = graph->host_settings.flow_modules;
    settings = graph->host_settings;
    modules_gen = graph->flow_modules_generation;
  }
  std::shared_ptr<CachedFlowProgram> cached_program;
  {
    thread::MutexLock lock(&graph->mu);
    auto& cache = graph->compiled_flows;
    for (auto it = cache.begin(); it != cache.end(); ++it) {
      if ((*it)->modules_generation == modules_gen &&
          (*it)->source == request.source) {
        cached_program = *it;
        if (it + 1 != cache.end()) {
          std::rotate(it, it + 1, cache.end());
        }
        break;
      }
    }
  }
  if (cached_program == nullptr) {
    ABSL_ASSIGN_OR_RETURN(
        auto compiled,
        a11::flow::CompiledProgram::Compile(
            request.source, "wasm.flow", modules.sources, modules.resolver, {},
            true, modules.imports));
    auto entry = std::make_shared<CachedFlowProgram>();
    entry->source = request.source;
    entry->modules_generation = modules_gen;
    entry->may_call_http =
        !modules.sources.empty() ||
        request.source.find("make_http_request") != std::string::npos ||
        request.source.find("web-fetch") != std::string::npos;
    entry->program = std::move(compiled);
    thread::MutexLock lock(&graph->mu);
    if (graph->flow_modules_generation == modules_gen) {
      constexpr size_t kMaxCachedFlows = 32;
      if (graph->compiled_flows.size() >= kMaxCachedFlows) {
        graph->compiled_flows.erase(graph->compiled_flows.begin());
      }
      graph->compiled_flows.push_back(entry);
    }
    cached_program = std::move(entry);
  }
  a11::actions::ActionSchema schema;
  a11::actions::ActionHandler handler;
  bool found_entry = false;
  {
    thread::MutexLock lock(&graph->mu);
    if (const auto found = cached_program->entries.find(request.flow_name);
        found != cached_program->entries.end()) {
      schema = found->second.schema;
      handler = found->second.handler;
      found_entry = true;
    }
  }
  if (!found_entry) {
    const auto* flow = cached_program->program->Flow(request.flow_name);
    if (flow == nullptr) {
      return absl::NotFoundError("Flow name is not present in source");
    }
    ABSL_ASSIGN_OR_RETURN(schema, a11::flow::FlowSchema(flow->plan));
    ABSL_ASSIGN_OR_RETURN(
        handler, a11::flow::MakeHandler(cached_program->program,
                                        request.flow_name));
    thread::MutexLock lock(&graph->mu);
    cached_program->entries.try_emplace(
        request.flow_name, CachedFlowEntry{schema, handler});
  }
  if (cached_program->may_call_http &&
      (settings.register_make_http_request || settings.register_web_fetch)) {
    return absl::UnimplementedError("HTTP Flow requires host action bridge");
  }
  std::string key = BaseRegistryKey(settings);
  std::shared_ptr<a11::actions::ActionRegistry> registry;
  {
    thread::MutexLock lock(&graph->mu);
    if (graph->cached_base_registry != nullptr &&
        graph->cached_base_registry_key == key) {
      registry = graph->cached_base_registry;
    }
  }
  if (registry == nullptr) {
    auto built = std::make_shared<a11::actions::ActionRegistry>();
    ABSL_RETURN_IF_ERROR(a11::sdk::flow::RegisterTimeActions(*built));
    ABSL_RETURN_IF_ERROR(a11::wasm::RegisterSystemActions(
        *built, settings.environment, settings.register_environment));
    thread::MutexLock lock(&graph->mu);
    graph->cached_base_registry_key = std::move(key);
    graph->cached_base_registry = built;
    registry = std::move(built);
  }
  ABSL_ASSIGN_OR_RETURN(auto map, a11::nodes::NodeMap::CreateShared());
  FlowMapGuard flow_map(graph, map);
  ABSL_ASSIGN_OR_RETURN(auto action,
                        a11::actions::Action::Create(
                            schema, "wasm-flow", handler, map, nullptr,
                            nullptr, registry));
  absl::flat_hash_map<std::string, std::shared_ptr<a11::nodes::AsyncNode>>
      outputs;
  outputs.reserve(schema.outputs.size());
  for (const auto& [name, unused] : schema.outputs) {
    ABSL_ASSIGN_OR_RETURN(auto node, action->GetOutput(name, false));
    outputs.emplace(name, std::move(node));
  }
  absl::flat_hash_map<std::string_view, std::vector<a11::data::Chunk>*>
      input_map;
  input_map.reserve(request.inputs.size());
  for (auto& [name, chunks] : request.inputs) {
    input_map.emplace(name, &chunks);
  }
  for (const auto& [name, unused] : schema.inputs) {
    ABSL_ASSIGN_OR_RETURN(auto node, action->GetInput(name, false));
    if (const auto found = input_map.find(name); found != input_map.end()) {
      auto& chunks = *found->second;
      if (chunks.size() == 1) {
        ABSL_RETURN_IF_ERROR(
            node->Finalize(std::move(chunks[0]),
                           {.wait = true, .close = true})
                .Await()
                .status());
        continue;
      }
      for (auto& chunk : chunks) {
        ABSL_RETURN_IF_ERROR(
            node->PutChunk(std::move(chunk)).Await().status());
      }
    }
    ABSL_RETURN_IF_ERROR(node->Finalize({.wait = true}).Await().status());
  }
  ABSL_RETURN_IF_ERROR(action->Run().status());
  const absl::Duration timeout = absl::Milliseconds(request.timeout_ms);
  const absl::Time deadline = absl::Now() + timeout;
  FlowBinaryResult result;
  result.reserve(outputs.size());
  if (outputs.size() == 1) {
    auto& [name, node] = *outputs.begin();
    std::vector<a11::data::Chunk> collected;
    size_t total_chunks = 0;
    size_t total_bytes = 0;
    absl::Status output_status;
    for (;;) {
      auto next = node->NextChunk().Await(deadline);
      if (!next.ok()) {
        output_status = next.status();
        break;
      }
      if (!next->has_value()) break;
      a11::data::Chunk chunk = std::move(**next);
      if (total_chunks >= request.max_chunks ||
          chunk.data.size() > request.max_bytes - total_bytes) {
        (void)action->Cancel();
        output_status =
            absl::ResourceExhaustedError("Flow output limit exceeded");
        break;
      }
      ++total_chunks;
      total_bytes += chunk.data.size();
      if (request.stream_outputs && on_output) {
        on_output(name, chunk);
      }
      collected.push_back(std::move(chunk));
    }
    const absl::Status action_status =
        action->Wait(timeout).Await(deadline).status();
    if (output_status.code() == absl::StatusCode::kResourceExhausted) {
      return output_status;
    }
    ABSL_RETURN_IF_ERROR(action_status);
    ABSL_RETURN_IF_ERROR(output_status);
    result.emplace_back(name, std::move(collected));
    return result;
  }
  absl::flat_hash_map<std::string, std::vector<a11::data::Chunk>> by_port;
  by_port.reserve(outputs.size());
  thread::Mutex output_mu;
  size_t total_chunks = 0;
  size_t total_bytes = 0;
  std::vector<a11::Task> drains;
  drains.reserve(outputs.size());
  for (auto& [name, node] : outputs) {
    by_port.emplace(name, std::vector<a11::data::Chunk>{});
    drains.push_back(a11::SubmitTask(
        [name, node, action, &by_port, &output_mu, &total_chunks, &total_bytes,
         max_chunks = request.max_chunks, max_bytes = request.max_bytes,
         deadline, stream_outputs = request.stream_outputs,
         &on_output]() -> absl::Status {
          for (;;) {
            ABSL_ASSIGN_OR_RETURN(auto chunk,
                                  node->NextChunk().Await(deadline));
            if (!chunk.has_value()) return absl::OkStatus();
            bool exceeded = false;
            {
              thread::MutexLock lock(&output_mu);
              exceeded = total_chunks >= max_chunks ||
                         chunk->data.size() > max_bytes - total_bytes;
              if (!exceeded) {
                ++total_chunks;
                total_bytes += chunk->data.size();
                if (stream_outputs && on_output) {
                  on_output(name, *chunk);
                }
                by_port[name].push_back(std::move(*chunk));
              }
            }
            if (exceeded) {
              (void)action->Cancel();
              return absl::ResourceExhaustedError("Flow output limit exceeded");
            }
          }
        }));
  }
  const absl::Status action_status =
      action->Wait(timeout).Await(deadline).status();
  if (!action_status.ok()) {
    for (const auto& drain : drains) {
      if (!drain.IsReady()) (void)drain.Cancel();
    }
  }
  absl::Status output_status;
  for (const auto& drain : drains) {
    const absl::Status status = drain.Await(deadline).status();
    if (output_status.ok() && !status.ok()) output_status = status;
  }
  if (output_status.code() == absl::StatusCode::kResourceExhausted) {
    return output_status;
  }
  ABSL_RETURN_IF_ERROR(action_status);
  ABSL_RETURN_IF_ERROR(output_status);
  for (auto& [name, chunks] : by_port) {
    result.emplace_back(name, std::move(chunks));
  }
  return result;
}

extern "C" std::shared_ptr<a11::wasm::AsyncTask>* a11_wasm_native_flow_start(
    a11::wasm::NativeObjects* state, const std::uint8_t* data, size_t size) {
  if (state == nullptr) {
    return nullptr;
  }
  auto retained = std::make_shared<a11::wasm::NativeObjects>(*state);
  auto task = a11::wasm::AsyncTask::Start(
      [request_bytes = std::string(View(data, size)),
       retained]() -> absl::StatusOr<std::string> {
        ABSL_ASSIGN_OR_RETURN(
            auto request, a11::ParseJson(request_bytes, "Flow run request"));
        ABSL_ASSIGN_OR_RETURN(auto output, Run(request, retained));
        return a11::DumpJson(output, "Flow run result");
      });
  return new std::shared_ptr<a11::wasm::AsyncTask>(std::move(task));
}

extern "C" std::uintptr_t a11_wasm_task_key(
    std::shared_ptr<a11::wasm::AsyncTask>* task) {
  return task == nullptr ? 0 : reinterpret_cast<std::uintptr_t>(task->get());
}

extern "C" Result* a11_wasm_task_take(
    std::shared_ptr<a11::wasm::AsyncTask>* task) {
  if (task == nullptr) {
    return Failure(absl::InvalidArgumentError("Task handle is null"));
  }
  return (*task)->Take();
}

extern "C" void a11_wasm_task_launch(
    std::shared_ptr<a11::wasm::AsyncTask>* task) {
  if (task != nullptr) {
    (*task)->Launch();
  }
}

extern "C" void a11_wasm_task_cancel(
    std::shared_ptr<a11::wasm::AsyncTask>* task) {
  if (task != nullptr) {
    (*task)->Cancel();
  }
}

extern "C" void a11_wasm_task_free(
    std::shared_ptr<a11::wasm::AsyncTask>* task) {
  delete task;
}

extern "C" void a11_wasm_host_action_args_free(
    std::array<std::string, 3>* args) {
  delete args;
}

extern "C" void a11_wasm_host_action_complete(
    PendingHostAction* pending, std::int32_t code, const char* msg_data,
    size_t msg_size, const char* details_data, size_t details_size) {
  if (pending == nullptr) return;
  std::unique_ptr<PendingHostAction> owned(pending);
  if (owned->inserted) {
    thread::MutexLock lock(&owned->graph->mu);
    owned->graph->action_nodes.erase(owned->action_id);
    owned->graph->actions.erase(owned->action_id);
  }
  absl::Status status;
  if (code == 0) {
    status = absl::OkStatus();
  } else if (code < 0 || code > 16) {
    status = absl::InternalError("host callback returned an invalid status code");
  } else if (details_size == 0) {
    status = absl::Status(static_cast<absl::StatusCode>(code),
                          View(msg_data, msg_size));
  } else {
    auto details = a11::ParseJson(View(details_data, details_size),
                                  "host callback status details");
    if (!details.ok()) {
      status = absl::Status(static_cast<absl::StatusCode>(code),
                            View(msg_data, msg_size));
    } else {
      nlohmann::json obj = {{"code", code},
                            {"message", std::string(View(msg_data, msg_size))},
                            {"details", std::move(*details)}};
      auto parsed = a11::StatusFromJson(obj);
      status = parsed.ok() ? std::move(*parsed)
                           : absl::Status(static_cast<absl::StatusCode>(code),
                                          View(msg_data, msg_size));
    }
  }
  a11::ResolveTask(&owned->promise, std::move(status)).IgnoreError();
}
