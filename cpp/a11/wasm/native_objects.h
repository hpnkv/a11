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

#ifndef A11_WASM_NATIVE_OBJECTS_H_
#define A11_WASM_NATIVE_OBJECTS_H_

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include <absl/container/flat_hash_map.h>
#include <absl/container/flat_hash_set.h>
#include <absl/status/status.h>

#include "a11/actions/action.h"
#include "a11/actions/registry.h"
#include "a11/data/types.h"
#include "a11/flow/runtime.h"
#include "a11/nodes/node_map.h"
#include "a11/service/session.h"
#include "a11/net/wire_stream_with_recv.h"
#include "graph_snapshot.h"
#include "host_settings.h"
#include "host_stream.h"
#include "host_binary_channel.h"
#include "thread/boost_primitives.h"

namespace a11::wasm {

struct CachedFlowEntry {
  actions::ActionSchema schema;
  actions::ActionHandler handler;
};

struct CachedFlowProgram {
  std::string source;
  std::uint64_t modules_generation = 0;
  bool may_call_http = false;
  std::shared_ptr<const flow::CompiledProgram> program;
  absl::flat_hash_map<std::string, CachedFlowEntry> entries;
};

struct FlowBinaryRequest {
  std::string source;
  std::string flow_name;
  std::vector<std::pair<std::string, std::vector<data::Chunk>>> inputs;
  std::uint64_t timeout_ms = 30000;
  size_t max_chunks = 4096;
  size_t max_bytes = 8 * 1024 * 1024;
  bool stream_outputs = false;
};

using FlowBinaryOutputCallback =
    std::function<void(const std::string& port, const data::Chunk& chunk)>;
using FlowBinaryResult =
    std::vector<std::pair<std::string, std::vector<data::Chunk>>>;

struct NativeGraph {
  std::shared_ptr<nodes::NodeMap> nodes;
  std::shared_ptr<StoreRegistry> stores;
  std::shared_ptr<actions::ActionRegistry> registry;
  thread::Mutex mu;
  bool initialized ABSL_GUARDED_BY(mu) = false;
  std::atomic<bool> initialized_atomic{false};
  bool importing_snapshot ABSL_GUARDED_BY(mu) = false;
  std::atomic<bool> importing_snapshot_atomic{false};
  absl::Status startup ABSL_GUARDED_BY(mu);
  HostSettings host_settings ABSL_GUARDED_BY(mu);
  std::uint64_t flow_modules_generation ABSL_GUARDED_BY(mu) = 0;
  std::vector<std::shared_ptr<CachedFlowProgram>> compiled_flows
      ABSL_GUARDED_BY(mu);
  std::string cached_base_registry_key ABSL_GUARDED_BY(mu);
  std::shared_ptr<actions::ActionRegistry> cached_base_registry
      ABSL_GUARDED_BY(mu);
  std::string storage_id ABSL_GUARDED_BY(mu) = "local";
  absl::flat_hash_map<std::string, std::shared_ptr<actions::Action>>
      actions ABSL_GUARDED_BY(mu);
  // JS port wrappers borrow these handles until their Action is released.
  absl::flat_hash_map<
      std::string,
      absl::flat_hash_map<std::string, std::shared_ptr<nodes::AsyncNode>>>
      action_nodes ABSL_GUARDED_BY(mu);
  absl::flat_hash_map<std::string, std::shared_ptr<service::Session>>
      sessions ABSL_GUARDED_BY(mu);
  std::vector<std::shared_ptr<nodes::NodeMap>> flow_nodes ABSL_GUARDED_BY(mu);
  absl::flat_hash_map<std::string, std::shared_ptr<nodes::NodeMap>>
      retained_flows ABSL_GUARDED_BY(mu);
  absl::flat_hash_map<std::string, std::shared_ptr<HostStreamPair>>
      host_streams ABSL_GUARDED_BY(mu);
  absl::flat_hash_set<std::string> pending_host_streams ABSL_GUARDED_BY(mu);
  absl::flat_hash_map<std::string, std::shared_ptr<HostBinaryChannel>>
      binary_channels ABSL_GUARDED_BY(mu);
  absl::flat_hash_map<std::string, std::shared_ptr<HostChannelWireStream>>
      channel_streams ABSL_GUARDED_BY(mu);
  absl::flat_hash_map<std::string,
                      std::shared_ptr<net::WireStreamWithRecv>>
      channel_receivers ABSL_GUARDED_BY(mu);
  std::atomic<std::uint32_t> next_bin_op_key{1};
  absl::flat_hash_map<std::uint32_t, std::function<void()>>
      pending_bin_ops ABSL_GUARDED_BY(mu);
  // 1-indexed fast handle table for AsyncNode/ChunkStore hot operations.
  std::atomic_flag node_handles_lock = ATOMIC_FLAG_INIT;
  std::vector<std::shared_ptr<nodes::AsyncNode>> node_handles;
  std::vector<std::uint32_t> free_node_handles;
  std::atomic_flag store_handles_lock = ATOMIC_FLAG_INIT;
  std::vector<TrackedStoreHandle> store_handles;
  std::vector<std::uint32_t> free_store_handles;
  absl::flat_hash_map<std::string, std::vector<std::uint32_t>>
      action_node_handles ABSL_GUARDED_BY(mu);
};

struct NativeObjects {
  std::shared_ptr<NativeGraph> graph;
};

absl::Status EnsureGraphInitialized(const std::shared_ptr<NativeGraph>& graph);
void CancelFastDirectRead(const nodes::AsyncNode* node, bool is_reset);
void ClearFastStoreHandles(NativeGraph* graph);

absl::Status RegisterHostAction(actions::ActionRegistry& registry,
                                actions::ActionSchema schema,
                                const std::shared_ptr<NativeGraph>& graph);

absl::Status HostInvokeSessionCallback(const std::string& session_id,
                                       const std::string& payload);

absl::StatusOr<FlowBinaryResult> RunFlowBinary(
    const std::shared_ptr<NativeGraph>& graph, FlowBinaryRequest request,
    FlowBinaryOutputCallback on_output = {});

}  // namespace a11::wasm

#endif  // A11_WASM_NATIVE_OBJECTS_H_
