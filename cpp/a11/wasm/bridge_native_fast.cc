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

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <absl/status/status.h>
#include <absl/status/status_macros.h>
#include <absl/status/statusor.h>
#include <absl/time/clock.h>
#include <absl/time/time.h>
#include <emscripten.h>
#include <emscripten/threading.h>

#include "a11/actions/action.h"
#include "a11/actions/schema.h"
#include "a11/concurrency/future.h"
#include "a11/data/types.h"
#include "a11/json_codec.h"
#include "a11/nodes/async_node.h"
#include "a11/nodes/node_map.h"
#include "a11/service/session.h"
#include "a11/status.h"
#include "a11/stores/chunk_store.h"
#include "bin_codec.h"
#include "bridge_core.h"
#include "host_binary_channel.h"
#include "native_objects.h"

extern "C" FastOutHeader* a11_wasm_out_header();

namespace {

constexpr std::uint32_t kOpStorePutMany = 1;
constexpr std::uint32_t kOpStoreNext = 2;
constexpr std::uint32_t kOpNodePutChunk = 3;
constexpr std::uint32_t kOpNodeNextChunk = 4;
constexpr std::uint32_t kOpNodePutFragment = 5;
constexpr std::uint32_t kOpNodeNextFragment = 6;
constexpr std::uint32_t kOpNodeFinalize = 7;
constexpr std::uint32_t kOpActionCreate = 8;
constexpr std::uint32_t kOpActionPort = 9;
constexpr std::uint32_t kOpActionRun = 10;
constexpr std::uint32_t kOpActionCall = 11;
constexpr std::uint32_t kOpActionWait = 12;
constexpr std::uint32_t kOpActionRelease = 13;
constexpr std::uint32_t kOpNodeOpenHandle = 14;
constexpr std::uint32_t kOpActionWaitDispatch = 15;
constexpr std::uint32_t kOpStorePutManyBatch = 16;
constexpr std::uint32_t kOpStoreNextBatch = 17;
constexpr std::uint32_t kOpFlowRun = 18;

struct SpinGuard {
  std::atomic_flag* flag;
  explicit SpinGuard(std::atomic_flag* f) : flag(f) {
    while (flag->test_and_set(std::memory_order_acquire)) {
    }
  }
  ~SpinGuard() { flag->clear(std::memory_order_release); }
};

struct PendingDone {
  std::uint32_t key = 0;
  std::int32_t code = 0;
  std::uint32_t ready = 1;
  std::string bytes;
};

std::atomic_flag g_done_queue_lock = ATOMIC_FLAG_INIT;
std::vector<PendingDone> g_done_queue;
std::atomic<bool> g_has_pending_done{false};

struct PendingFlowOutput {
  std::uint32_t stream_id = 0;
  std::string port;
  std::string chunk_bytes;
};

std::atomic_flag g_flow_output_lock = ATOMIC_FLAG_INIT;
std::vector<PendingFlowOutput> g_flow_output_queue;
std::atomic<bool> g_has_pending_flow_outputs{false};
std::string g_packed_flow_outputs;

std::int32_t TakePendingFlowOutputsPacked() {
  if (!g_has_pending_flow_outputs.load(std::memory_order_acquire)) {
    return ReturnFastNotReady();
  }
  std::vector<PendingFlowOutput> batch;
  {
    SpinGuard guard(&g_flow_output_lock);
    if (g_flow_output_queue.empty()) {
      g_has_pending_flow_outputs.store(false, std::memory_order_release);
      return ReturnFastNotReady();
    }
    batch.swap(g_flow_output_queue);
    g_has_pending_flow_outputs.store(false, std::memory_order_release);
  }
  size_t total = 4;
  for (const auto& item : batch) {
    total += 12 + item.port.size() + item.chunk_bytes.size();
  }
  g_packed_flow_outputs.resize(total);
  char* dst = g_packed_flow_outputs.data();
  const auto count = static_cast<std::uint32_t>(batch.size());
  std::memcpy(dst, &count, 4);
  dst += 4;
  for (const auto& item : batch) {
    const auto port_len = static_cast<std::uint32_t>(item.port.size());
    const auto data_len = static_cast<std::uint32_t>(item.chunk_bytes.size());
    std::memcpy(dst, &item.stream_id, 4);
    std::memcpy(dst + 4, &port_len, 4);
    dst += 8;
    if (port_len > 0) {
      std::memcpy(dst, item.port.data(), port_len);
      dst += port_len;
    }
    std::memcpy(dst, &data_len, 4);
    dst += 4;
    if (data_len > 0) {
      std::memcpy(dst, item.chunk_bytes.data(), data_len);
      dst += data_len;
    }
  }
  auto* hdr = a11_wasm_out_header();
  hdr->ptr = static_cast<std::uint32_t>(
      reinterpret_cast<std::uintptr_t>(g_packed_flow_outputs.data()));
  hdr->len = static_cast<std::uint32_t>(g_packed_flow_outputs.size());
  hdr->code = 0;
  hdr->ready = 1;
  return 0;
}
std::atomic<bool> g_main_drain_scheduled{false};
alignas(4) std::atomic<std::int32_t> g_drain_seq{0};
std::atomic<bool> g_use_futex_drain{false};
bool g_draining_done = false;
bool g_inline_done_busy = false;
std::string g_inline_done_buf;

constexpr size_t kPendingPoolSize = 256;

struct PendingSlot {
  std::atomic_flag lock = ATOMIC_FLAG_INIT;
  bool in_use = false;
  bool installing = false;
  bool has_inline = false;
  std::uint32_t key = 0;
  std::function<void()> cancel;
  PendingDone inline_done;
};

std::atomic_flag g_pool_lock = ATOMIC_FLAG_INIT;
std::array<PendingSlot, kPendingPoolSize> g_pending_pool;
std::array<std::uint16_t, kPendingPoolSize> g_pending_free;
size_t g_pending_free_top = 0;
bool g_pending_pool_init = false;

int AllocPendingSlot(std::uint32_t key, std::function<void()> cancel) {
  SpinGuard guard(&g_pool_lock);
  if (!g_pending_pool_init) {
    g_pending_pool_init = true;
    for (size_t i = 0; i < kPendingPoolSize; ++i) {
      g_pending_free[i] = static_cast<std::uint16_t>(kPendingPoolSize - 1 - i);
    }
    g_pending_free_top = kPendingPoolSize;
  }
  if (g_pending_free_top == 0) return -1;
  const int idx = g_pending_free[--g_pending_free_top];
  PendingSlot& slot = g_pending_pool[idx];
  slot.in_use = true;
  slot.installing = true;
  slot.has_inline = false;
  slot.key = key;
  slot.cancel = std::move(cancel);
  return idx;
}

void ReleasePendingSlot(int idx) {
  SpinGuard guard(&g_pool_lock);
  PendingSlot& slot = g_pending_pool[idx];
  slot.in_use = false;
  slot.key = 0;
  slot.cancel = nullptr;
  slot.inline_done.bytes.clear();
  g_pending_free[g_pending_free_top++] = static_cast<std::uint16_t>(idx);
}

std::function<void()> TakePoolCancelByKey(std::uint32_t key) {
  SpinGuard guard(&g_pool_lock);
  if (!g_pending_pool_init) return nullptr;
  for (size_t i = 0; i < kPendingPoolSize; ++i) {
    if (g_pending_pool[i].in_use && g_pending_pool[i].key == key) {
      return std::move(g_pending_pool[i].cancel);
    }
  }
  return nullptr;
}

void EncodeErrorBytes(const absl::Status& status, std::string* out) {
  auto dumped = a11::DumpJson(a11::StatusToJsonOrEmptyDetails(status),
                              "WASM error status");
  if (dumped.ok()) {
    *out = std::move(*dumped);
  } else {
    *out = std::string(status.message());
  }
}

std::int32_t ReturnPendingDoneInline(PendingDone* done) {
  if (done->code != 0) {
    auto& buf = FastOutBuffer();
    buf = std::move(done->bytes);
    auto* hdr = a11_wasm_out_header();
    hdr->ptr = static_cast<std::uint32_t>(
        reinterpret_cast<std::uintptr_t>(buf.data()));
    hdr->len = static_cast<std::uint32_t>(buf.size());
    hdr->code = done->code;
    hdr->ready = 1;
    return done->code;
  }
  if (done->ready == 0) return ReturnFastNotReady();
  return ReturnFastBytes(std::move(done->bytes));
}

std::string g_packed_done;

std::int32_t TakePendingDonePacked() {
  if (!g_has_pending_done.load(std::memory_order_acquire)) {
    return ReturnFastNotReady();
  }
  std::vector<PendingDone> batch;
  {
    SpinGuard guard(&g_done_queue_lock);
    if (g_done_queue.empty()) {
      g_has_pending_done.store(false, std::memory_order_release);
      return ReturnFastNotReady();
    }
    batch.swap(g_done_queue);
    g_has_pending_done.store(false, std::memory_order_release);
  }
  size_t total = 4;
  for (const auto& item : batch) {
    total += 16 + item.bytes.size();
  }
  g_packed_done.resize(total);
  char* dst = g_packed_done.data();
  const auto count = static_cast<std::uint32_t>(batch.size());
  std::memcpy(dst, &count, 4);
  dst += 4;
  for (const auto& item : batch) {
    const auto len = static_cast<std::uint32_t>(item.bytes.size());
    std::memcpy(dst, &item.key, 4);
    std::memcpy(dst + 4, &item.code, 4);
    std::memcpy(dst + 8, &item.ready, 4);
    std::memcpy(dst + 12, &len, 4);
    dst += 16;
    if (len > 0) {
      std::memcpy(dst, item.bytes.data(), len);
      dst += len;
    }
  }
  auto* hdr = a11_wasm_out_header();
  hdr->ptr = static_cast<std::uint32_t>(
      reinterpret_cast<std::uintptr_t>(g_packed_done.data()));
  hdr->len = static_cast<std::uint32_t>(g_packed_done.size());
  hdr->code = 0;
  hdr->ready = 1;
  return 0;
}

void ClearDrainScheduled() {
  g_main_drain_scheduled.store(false, std::memory_order_release);
}

template <typename T, typename EncodeSync, typename EncodeBuf>
std::int32_t ResolveOrAttach(
    const std::shared_ptr<a11::wasm::NativeGraph>& graph, a11::Future<T> fut,
    std::uint32_t* out_async_key, EncodeSync&& encode_sync,
    EncodeBuf&& encode_buf) {
  if (const auto* ready = fut.TryGetReady(); ready != nullptr) {
    if (!ready->ok()) return ReturnFastError(ready->status());
    return encode_sync(**ready);
  }
  const std::uint32_t key =
      graph->next_bin_op_key.fetch_add(1, std::memory_order_relaxed);
  const int slot_idx =
      AllocPendingSlot(key, [fut]() mutable { (void)fut.Cancel(); });
  if (slot_idx >= 0) {
    PendingSlot* slot = &g_pending_pool[slot_idx];
    fut.OnReady([slot_idx, slot, key,
                 encode_buf = std::forward<EncodeBuf>(encode_buf)](
                    const absl::StatusOr<T>& res) mutable {
      bool handled_inline = false;
      {
        SpinGuard guard(&slot->lock);
        if (slot->installing) {
          slot->has_inline = true;
          slot->inline_done.key = key;
          if (res.ok()) {
            slot->inline_done.code = 0;
            slot->inline_done.ready =
                encode_buf(*res, &slot->inline_done.bytes) ? 1 : 0;
          } else {
            slot->inline_done.code =
                static_cast<std::int32_t>(res.status().code());
            slot->inline_done.ready = 1;
            EncodeErrorBytes(res.status(), &slot->inline_done.bytes);
          }
          handled_inline = true;
        }
      }
      if (handled_inline) return;
      ReleasePendingSlot(slot_idx);
      if (emscripten_is_main_runtime_thread()) {
        std::string stack_buf;
        const bool use_static = !g_inline_done_busy;
        if (use_static) g_inline_done_busy = true;
        std::string* target = use_static ? &g_inline_done_buf : &stack_buf;
        target->clear();
        std::int32_t code = 0;
        std::uint32_t ready = 1;
        if (res.ok()) {
          ready = encode_buf(*res, target) ? 1 : 0;
        } else {
          code = static_cast<std::int32_t>(res.status().code());
          EncodeErrorBytes(res.status(), target);
        }
        // clang-format off
        EM_ASM({
          (Module.__a11WasmBinDone ?? globalThis.__a11WasmBinDone)?.($0, $1, $2, $3, $4);
        }, key, code, ready, target->data(), target->size());
        // clang-format on
        if (use_static) g_inline_done_busy = false;
      } else {
        PendingDone item;
        item.key = key;
        if (res.ok()) {
          item.code = 0;
          item.ready = encode_buf(*res, &item.bytes) ? 1 : 0;
        } else {
          item.code = static_cast<std::int32_t>(res.status().code());
          item.ready = 1;
          EncodeErrorBytes(res.status(), &item.bytes);
        }
        {
          SpinGuard guard(&g_done_queue_lock);
          g_done_queue.push_back(std::move(item));
          g_has_pending_done.store(true, std::memory_order_release);
        }
        a11::wasm::NotifyMainDrain();
      }
    });
    bool has_inline = false;
    PendingDone inline_copy;
    {
      SpinGuard guard(&slot->lock);
      slot->installing = false;
      has_inline = slot->has_inline;
      if (has_inline) {
        inline_copy = std::move(slot->inline_done);
      }
    }
    if (has_inline) {
      ReleasePendingSlot(slot_idx);
      return ReturnPendingDoneInline(&inline_copy);
    }
    *out_async_key = key;
    return -1;
  }
  struct State {
    std::atomic_flag lock = ATOMIC_FLAG_INIT;
    bool installing = true;
    bool has_inline = false;
    PendingDone inline_done;
    std::shared_ptr<a11::wasm::NativeGraph> graph;
    std::uint32_t key = 0;
  };
  auto st = std::make_shared<State>();
  st->graph = graph;
  st->key = key;
  {
    thread::MutexLock lock(&graph->mu);
    graph->pending_bin_ops.emplace(key, [fut]() mutable { (void)fut.Cancel(); });
  }
  fut.OnReady([st, encode_buf = std::forward<EncodeBuf>(encode_buf)](
                  const absl::StatusOr<T>& res) mutable {
    {
      thread::MutexLock lock(&st->graph->mu);
      st->graph->pending_bin_ops.erase(st->key);
    }
    bool handled_inline = false;
    {
      SpinGuard guard(&st->lock);
      if (st->installing) {
        st->has_inline = true;
        st->inline_done.key = st->key;
        if (res.ok()) {
          st->inline_done.code = 0;
          st->inline_done.ready =
              encode_buf(*res, &st->inline_done.bytes) ? 1 : 0;
        } else {
          st->inline_done.code = static_cast<std::int32_t>(res.status().code());
          st->inline_done.ready = 1;
          EncodeErrorBytes(res.status(), &st->inline_done.bytes);
        }
        handled_inline = true;
      }
    }
    if (handled_inline) return;
    if (emscripten_is_main_runtime_thread()) {
      std::string stack_buf;
      const bool use_static = !g_inline_done_busy;
      if (use_static) g_inline_done_busy = true;
      std::string* target = use_static ? &g_inline_done_buf : &stack_buf;
      target->clear();
      std::int32_t code = 0;
      std::uint32_t ready = 1;
      if (res.ok()) {
        ready = encode_buf(*res, target) ? 1 : 0;
      } else {
        code = static_cast<std::int32_t>(res.status().code());
        EncodeErrorBytes(res.status(), target);
      }
      // clang-format off
      EM_ASM({
        (Module.__a11WasmBinDone ?? globalThis.__a11WasmBinDone)?.($0, $1, $2, $3, $4);
      }, st->key, code, ready, target->data(), target->size());
      // clang-format on
      if (use_static) g_inline_done_busy = false;
    } else {
      PendingDone item;
      item.key = st->key;
      if (res.ok()) {
        item.code = 0;
        item.ready = encode_buf(*res, &item.bytes) ? 1 : 0;
      } else {
        item.code = static_cast<std::int32_t>(res.status().code());
        item.ready = 1;
        EncodeErrorBytes(res.status(), &item.bytes);
      }
      {
        SpinGuard guard(&g_done_queue_lock);
        g_done_queue.push_back(std::move(item));
        g_has_pending_done.store(true, std::memory_order_release);
      }
      a11::wasm::NotifyMainDrain();
    }
  });
  bool has_inline = false;
  {
    SpinGuard guard(&st->lock);
    st->installing = false;
    has_inline = st->has_inline;
  }
  if (has_inline) {
    return ReturnPendingDoneInline(&st->inline_done);
  }
  *out_async_key = key;
  return -1;
}

std::uint32_t AllocNodeHandleLocked(
    a11::wasm::NativeGraph* graph,
    std::shared_ptr<a11::nodes::AsyncNode> node)
    ABSL_EXCLUSIVE_LOCKS_REQUIRED(graph->mu) {
  if (!graph->free_node_handles.empty()) {
    const std::uint32_t idx = graph->free_node_handles.back();
    graph->free_node_handles.pop_back();
    graph->node_handles[idx - 1] = std::move(node);
    return idx;
  }
  graph->node_handles.push_back(std::move(node));
  return static_cast<std::uint32_t>(graph->node_handles.size());
}

void ReleaseActionHandlesLocked(a11::wasm::NativeGraph* graph,
                                std::string_view action_id)
    ABSL_EXCLUSIVE_LOCKS_REQUIRED(graph->mu) {
  const auto it = graph->action_node_handles.find(action_id);
  if (it == graph->action_node_handles.end()) return;
  for (const std::uint32_t h : it->second) {
    if (h > 0 && h <= graph->node_handles.size()) {
      graph->node_handles[h - 1].reset();
      graph->free_node_handles.push_back(h);
    }
  }
  graph->action_node_handles.erase(it);
}

absl::StatusOr<std::shared_ptr<a11::nodes::AsyncNode>> ResolveNodeByHandle(
    const std::shared_ptr<a11::wasm::NativeGraph>& graph,
    std::uint32_t handle) {
  thread::MutexLock lock(&graph->mu);
  if (graph->importing_snapshot) {
    return absl::FailedPreconditionError("snapshot import is in progress");
  }
  if (handle == 0 || handle > graph->node_handles.size() ||
      graph->node_handles[handle - 1] == nullptr) {
    return absl::NotFoundError("Action port owner was released");
  }
  return graph->node_handles[handle - 1];
}

void EncodeStatus(std::string* out, const absl::Status& status) {
  out->clear();
  if (status.ok()) {
    a11::wasm::bin::Writer w(out);
    w.WriteI32(0);
    w.WriteU32(0);
    w.WriteU32(0);
    return;
  }
  size_t payload_count = 0;
  bool only_structured = false;
  std::string_view single_payload;
  std::string single_storage;
  status.ForEachPayload(
      [&](std::string_view url, const absl::Cord& payload) {
        ++payload_count;
        if (payload_count == 1 && url == a11::kStatusDetailsPayloadUrl) {
          if (auto flat = payload.TryFlat(); flat.has_value()) {
            single_payload = *flat;
          } else {
            single_storage = std::string(payload);
            single_payload = single_storage;
          }
          only_structured = !single_payload.empty() && single_payload[0] == '[';
        } else {
          only_structured = false;
        }
      });
  std::string details_json;
  std::string_view details_view;
  if (only_structured) {
    details_view = single_payload;
  } else if (payload_count > 0) {
    const auto full = a11::StatusToJsonOrEmptyDetails(status);
    const auto found = full.find("details");
    if (found != full.end() && found->is_array() && !found->empty()) {
      auto dumped = a11::DumpJson(*found, "Status details JSON");
      if (dumped.ok()) {
        details_json = std::move(*dumped);
        details_view = details_json;
      }
    }
  }
  out->reserve(12 + status.message().size() + details_view.size());
  a11::wasm::bin::Writer w(out);
  w.WriteI32(static_cast<std::int32_t>(status.code()));
  w.WriteBytes(status.message());
  w.WriteBytes(details_view);
}

absl::StatusOr<std::shared_ptr<a11::nodes::AsyncNode>> ResolveNode(
    const std::shared_ptr<a11::wasm::NativeGraph>& graph,
    std::string_view node_id, std::string_view owner_action_id,
    std::string_view scope_id) {
  if (!owner_action_id.empty()) {
    if (!scope_id.empty()) {
      return absl::InvalidArgumentError("invalid Action port owner");
    }
    thread::MutexLock lock(&graph->mu);
    const auto ports = graph->action_nodes.find(owner_action_id);
    if (ports == graph->action_nodes.end()) {
      return absl::NotFoundError("Action port owner was released");
    }
    const auto port = ports->second.find(node_id);
    if (port == ports->second.end()) {
      return absl::NotFoundError("Action port handle is unknown");
    }
    return port->second;
  }
  std::shared_ptr<a11::nodes::NodeMap> node_map = graph->nodes;
  if (!scope_id.empty()) {
    thread::MutexLock lock(&graph->mu);
    const auto found = graph->retained_flows.find(scope_id);
    if (found == graph->retained_flows.end()) {
      return absl::NotFoundError("Flow scope id is unknown");
    }
    node_map = found->second;
  } else {
    thread::MutexLock lock(&graph->mu);
    if (!graph->flow_nodes.empty()) {
      for (const auto& candidate : graph->flow_nodes) {
        if (candidate->Contains(node_id)) {
          node_map = candidate;
          break;
        }
      }
    }
  }
  return node_map->Get(std::string(node_id));
}

void EncodeSeqList(std::string* out, const std::vector<std::uint32_t>& seqs) {
  out->clear();
  out->resize(4 + seqs.size() * 4);
  const auto count = static_cast<std::uint32_t>(seqs.size());
  std::memcpy(out->data(), &count, 4);
  if (!seqs.empty()) {
    std::memcpy(out->data() + 4, seqs.data(), seqs.size() * 4);
  }
}

void EncodeFragmentList(
    std::string* out,
    const std::vector<std::optional<a11::data::NodeFragment>>& fragments) {
  out->clear();
  out->reserve(fragments.size() * 96 + 16);
  a11::wasm::bin::Writer writer(out);
  writer.WriteU32(static_cast<std::uint32_t>(fragments.size()));
  for (const auto& frag : fragments) {
    if (!frag.has_value()) {
      writer.WriteU8(0);
    } else {
      writer.WriteU8(1);
      a11::wasm::bin::WriteNodeFragment(&writer, *frag);
    }
  }
}

void EncodeU32(std::string* out, std::uint32_t value) {
  out->resize(4);
  std::memcpy(out->data(), &value, 4);
}

}  // namespace

namespace a11::wasm {

void NotifyMainDrain() {
  if (g_use_futex_drain.load(std::memory_order_acquire)) {
    g_drain_seq.fetch_add(1, std::memory_order_release);
    emscripten_futex_wake(reinterpret_cast<void*>(&g_drain_seq), 1);
    return;
  }
  if (!g_main_drain_scheduled.exchange(true, std::memory_order_acq_rel)) {
    // clang-format off
    MAIN_THREAD_ASYNC_EM_ASM({
      (Module.__a11WasmDrainAll ?? globalThis.__a11WasmDrainAll)?.();
    });
    // clang-format on
  }
}

}  // namespace a11::wasm

namespace {

std::int32_t ExecBinImpl(a11::wasm::NativeObjects* state, std::uint32_t op,
                         const std::uint8_t* data, size_t size,
                         std::uint32_t* out_async_key) {
  if (state == nullptr) {
    return ReturnFastError(
        absl::InvalidArgumentError("native state is null"));
  }
  const auto& graph = state->graph;
  const absl::Status init_status = a11::wasm::EnsureGraphInitialized(graph);
  if (!init_status.ok()) return ReturnFastError(init_status);
  {
    thread::MutexLock lock(&graph->mu);
    if (graph->importing_snapshot) {
      return ReturnFastError(
          absl::FailedPreconditionError("snapshot import is in progress"));
    }
  }
  a11::wasm::bin::Reader r(data, size);

  switch (op) {
    case kOpNodeOpenHandle: {
      std::string_view node_id;
      std::string_view owner_action_id;
      std::string_view scope_id;
      if (auto s = r.ReadBytesView(&node_id); !s.ok()) return ReturnFastError(s);
      if (auto s = r.ReadBytesView(&owner_action_id); !s.ok()) {
        return ReturnFastError(s);
      }
      if (auto s = r.ReadBytesView(&scope_id); !s.ok()) return ReturnFastError(s);
      auto node = ResolveNode(graph, node_id, owner_action_id, scope_id);
      if (!node.ok()) return ReturnFastError(node.status());
      std::uint32_t handle = 0;
      {
        thread::MutexLock lock(&graph->mu);
        handle = AllocNodeHandleLocked(graph.get(), std::move(*node));
        if (!owner_action_id.empty()) {
          graph->action_node_handles[std::string(owner_action_id)].push_back(
              handle);
        }
      }
      EncodeU32(&FastOutBuffer(), handle);
      return ReturnFastOk();
    }

    case kOpStorePutMany: {
      std::uint32_t handle = 0;
      if (auto s = r.ReadU32(&handle); !s.ok()) return ReturnFastError(s);
      std::string_view node_id;
      std::string_view scope_id;
      absl::StatusOr<std::shared_ptr<a11::nodes::AsyncNode>> node;
      if (handle != 0) {
        if (auto s = r.ReadBytesView(&node_id); !s.ok()) return ReturnFastError(s);
        node = ResolveNodeByHandle(graph, handle);
      } else {
        if (auto s = r.ReadBytesView(&node_id); !s.ok()) return ReturnFastError(s);
        if (auto s = r.ReadBytesView(&scope_id); !s.ok()) return ReturnFastError(s);
        node = ResolveNode(graph, node_id, {}, scope_id);
      }
      if (!node.ok()) return ReturnFastError(node.status());
      std::uint32_t count = 0;
      if (auto s = r.ReadU32(&count); !s.ok()) return ReturnFastError(s);
      std::vector<a11::data::NodeFragment> fragments;
      fragments.reserve(count);
      for (std::uint32_t i = 0; i < count; ++i) {
        auto frag = a11::wasm::bin::ReadNodeFragment(&r);
        if (!frag.ok()) return ReturnFastError(frag.status());
        if (frag->id != node_id) {
          return ReturnFastError(
              absl::InvalidArgumentError("fragment belongs to another node"));
        }
        fragments.push_back(std::move(*frag));
      }
      auto fut = (*node)->GetChunkStore()->PutMany(std::move(fragments));
      return ResolveOrAttach(
          graph, std::move(fut), out_async_key,
          [](const std::vector<std::uint32_t>& seqs) {
            EncodeSeqList(&FastOutBuffer(), seqs);
            return ReturnFastOk();
          },
          [](const std::vector<std::uint32_t>& seqs, std::string* out) {
            EncodeSeqList(out, seqs);
            return true;
          });
    }

    case kOpStorePutManyBatch: {
      std::uint32_t handle = 0;
      if (auto s = r.ReadU32(&handle); !s.ok()) return ReturnFastError(s);
      std::string_view node_id;
      std::string_view scope_id;
      absl::StatusOr<std::shared_ptr<a11::nodes::AsyncNode>> node;
      if (handle != 0) {
        if (auto s = r.ReadBytesView(&node_id); !s.ok()) return ReturnFastError(s);
        node = ResolveNodeByHandle(graph, handle);
      } else {
        if (auto s = r.ReadBytesView(&node_id); !s.ok()) return ReturnFastError(s);
        if (auto s = r.ReadBytesView(&scope_id); !s.ok()) return ReturnFastError(s);
        node = ResolveNode(graph, node_id, {}, scope_id);
      }
      if (!node.ok()) return ReturnFastError(node.status());
      std::uint32_t count = 0;
      if (auto s = r.ReadU32(&count); !s.ok()) return ReturnFastError(s);
      static std::vector<a11::data::NodeFragment> g_batch_frags;
      g_batch_frags.clear();
      g_batch_frags.reserve(count);
      std::string last_mime;
      for (std::uint32_t i = 0; i < count; ++i) {
        a11::data::NodeFragment frag;
        frag.id.assign(node_id.data(), node_id.size());
        std::uint8_t flags = 0;
        if (auto s = r.ReadU8(&flags); !s.ok()) return ReturnFastError(s);
        frag.continued = (flags & 1u) != 0;
        if ((flags & 2u) != 0) {
          std::uint32_t seq = 0;
          if (auto s = r.ReadU32(&seq); !s.ok()) return ReturnFastError(s);
          frag.seq = seq;
        }
        if ((flags & 4u) != 0) {
          auto ref = a11::wasm::bin::ReadNodeRef(&r);
          if (!ref.ok()) return ReturnFastError(ref.status());
          frag.data = std::move(*ref);
        } else if ((flags & 8u) != 0) {
          // Simple chunk fast layout: bit 4 = same mime, bit 5 = has data.
          a11::data::Chunk chunk;
          if ((flags & 16u) != 0) {
            chunk.metadata = a11::data::ChunkMetadata{};
            chunk.metadata->mimetype = last_mime;
          } else {
            std::string_view mime;
            if (auto s = r.ReadBytesView(&mime); !s.ok()) return ReturnFastError(s);
            last_mime.assign(mime.data(), mime.size());
            chunk.metadata = a11::data::ChunkMetadata{};
            chunk.metadata->mimetype = last_mime;
          }
          if ((flags & 32u) != 0) {
            std::string_view payload;
            if (auto s = r.ReadBytesView(&payload); !s.ok()) {
              return ReturnFastError(s);
            }
            chunk.data.assign(payload.data(), payload.size());
          }
          frag.data = std::move(chunk);
        } else {
          auto chunk = a11::wasm::bin::ReadChunk(&r);
          if (!chunk.ok()) return ReturnFastError(chunk.status());
          if (chunk->metadata.has_value()) {
            last_mime = chunk->metadata->mimetype;
          }
          frag.data = std::move(*chunk);
        }
        g_batch_frags.push_back(std::move(frag));
      }
      auto* store = (*node)->GetChunkStore().get();
      if (auto sync = store->TryPutManySync(&g_batch_frags); sync.has_value()) {
        if (!sync->ok()) return ReturnFastError(sync->status());
        EncodeSeqList(&FastOutBuffer(), **sync);
        return ReturnFastOk();
      }
      std::vector<a11::data::NodeFragment> async_frags(
          std::make_move_iterator(g_batch_frags.begin()),
          std::make_move_iterator(g_batch_frags.end()));
      g_batch_frags.clear();
      auto fut = store->PutMany(std::move(async_frags));
      return ResolveOrAttach(
          graph, std::move(fut), out_async_key,
          [](const std::vector<std::uint32_t>& seqs) {
            EncodeSeqList(&FastOutBuffer(), seqs);
            return ReturnFastOk();
          },
          [](const std::vector<std::uint32_t>& seqs, std::string* out) {
            EncodeSeqList(out, seqs);
            return true;
          });
    }

    case kOpStoreNext: {
      std::uint32_t handle = 0;
      if (auto s = r.ReadU32(&handle); !s.ok()) return ReturnFastError(s);
      absl::StatusOr<std::shared_ptr<a11::nodes::AsyncNode>> node;
      if (handle != 0) {
        node = ResolveNodeByHandle(graph, handle);
      } else {
        std::string_view node_id;
        std::string_view scope_id;
        if (auto s = r.ReadBytesView(&node_id); !s.ok()) return ReturnFastError(s);
        if (auto s = r.ReadBytesView(&scope_id); !s.ok()) return ReturnFastError(s);
        node = ResolveNode(graph, node_id, {}, scope_id);
      }
      if (!node.ok()) return ReturnFastError(node.status());
      std::uint32_t limit = 0;
      std::uint8_t has_deadline = 0;
      double deadline_ms = 0;
      if (auto s = r.ReadU32(&limit); !s.ok()) return ReturnFastError(s);
      if (limit == 0) {
        return ReturnFastError(
            absl::InvalidArgumentError("limit must be positive"));
      }
      if (auto s = r.ReadU8(&has_deadline); !s.ok()) return ReturnFastError(s);
      absl::Time deadline = absl::InfiniteFuture();
      if (has_deadline != 0) {
        if (auto s = r.ReadF64(&deadline_ms); !s.ok()) return ReturnFastError(s);
        deadline = absl::FromUnixMillis(static_cast<std::int64_t>(deadline_ms));
      }
      auto fut = (*node)->GetChunkStore()->Next(deadline, limit);
      return ResolveOrAttach(
          graph, std::move(fut), out_async_key,
          [](const std::vector<std::optional<a11::data::NodeFragment>>& frags) {
            EncodeFragmentList(&FastOutBuffer(), frags);
            return ReturnFastOk();
          },
          [](const std::vector<std::optional<a11::data::NodeFragment>>& frags,
             std::string* out) {
            EncodeFragmentList(out, frags);
            return true;
          });
    }

    case kOpStoreNextBatch: {
      std::uint32_t handle = 0;
      if (auto s = r.ReadU32(&handle); !s.ok()) return ReturnFastError(s);
      absl::StatusOr<std::shared_ptr<a11::nodes::AsyncNode>> node;
      if (handle != 0) {
        node = ResolveNodeByHandle(graph, handle);
      } else {
        std::string_view node_id;
        std::string_view scope_id;
        if (auto s = r.ReadBytesView(&node_id); !s.ok()) return ReturnFastError(s);
        if (auto s = r.ReadBytesView(&scope_id); !s.ok()) return ReturnFastError(s);
        node = ResolveNode(graph, node_id, {}, scope_id);
      }
      if (!node.ok()) return ReturnFastError(node.status());
      std::uint32_t limit = 0;
      std::uint8_t has_deadline = 0;
      double deadline_ms = 0;
      if (auto s = r.ReadU32(&limit); !s.ok()) return ReturnFastError(s);
      if (limit == 0) {
        return ReturnFastError(
            absl::InvalidArgumentError("limit must be positive"));
      }
      if (auto s = r.ReadU8(&has_deadline); !s.ok()) return ReturnFastError(s);
      absl::Time deadline = absl::InfiniteFuture();
      if (has_deadline != 0) {
        if (auto s = r.ReadF64(&deadline_ms); !s.ok()) return ReturnFastError(s);
        deadline = absl::FromUnixMillis(static_cast<std::int64_t>(deadline_ms));
      }
      auto encode_batch =
          [](const std::vector<std::optional<a11::data::NodeFragment>>& frags,
             std::string* out) {
            out->clear();
            out->reserve(frags.size() * 80 + 32);
            a11::wasm::bin::Writer w(out);
            w.WriteU32(static_cast<std::uint32_t>(frags.size()));
            std::string_view last_id;
            std::string_view last_mime;
            bool has_last_id = false;
            bool has_last_mime = false;
            for (const auto& opt : frags) {
              if (!opt.has_value()) {
                w.WriteU8(0);
                continue;
              }
              const auto& frag = *opt;
              const bool same_id = has_last_id && frag.id == last_id;
              if (std::holds_alternative<a11::data::Chunk>(frag.data)) {
                const auto& chunk = std::get<a11::data::Chunk>(frag.data);
                const bool simple =
                    chunk.metadata.has_value() &&
                    !chunk.metadata->timestamp.has_value() &&
                    chunk.metadata->attributes.empty() && chunk.ref.empty();
                if (simple) {
                  const bool same_mime =
                      has_last_mime && chunk.metadata->mimetype == last_mime;
                  const bool has_data = !chunk.data.empty();
                  std::uint8_t tag = 2u;  // 2 = simple chunk fragment
                  if (frag.continued) tag |= 4u;
                  if (frag.seq.has_value()) tag |= 8u;
                  if (same_id) tag |= 16u;
                  if (same_mime) tag |= 32u;
                  if (has_data) tag |= 64u;
                  w.WriteU8(tag);
                  if (!same_id) {
                    w.WriteBytes(frag.id);
                    last_id = frag.id;
                    has_last_id = true;
                  }
                  if (frag.seq.has_value()) w.WriteU32(*frag.seq);
                  if (!same_mime) {
                    w.WriteBytes(chunk.metadata->mimetype);
                    last_mime = chunk.metadata->mimetype;
                    has_last_mime = true;
                  }
                  if (has_data) w.WriteBytes(chunk.data);
                  continue;
                }
              }
              w.WriteU8(1);
              a11::wasm::bin::WriteNodeFragment(&w, frag);
              last_id = frag.id;
              has_last_id = true;
            }
          };
      auto fut = (*node)->GetChunkStore()->Next(deadline, limit);
      return ResolveOrAttach(
          graph, std::move(fut), out_async_key,
          [encode_batch](
              const std::vector<std::optional<a11::data::NodeFragment>>& frags) {
            encode_batch(frags, &FastOutBuffer());
            return ReturnFastOk();
          },
          [encode_batch](
              const std::vector<std::optional<a11::data::NodeFragment>>& frags,
              std::string* out) {
            encode_batch(frags, out);
            return true;
          });
    }

    case kOpNodePutChunk: {
      std::uint32_t handle = 0;
      if (auto s = r.ReadU32(&handle); !s.ok()) return ReturnFastError(s);
      absl::StatusOr<std::shared_ptr<a11::nodes::AsyncNode>> node;
      if (handle != 0) {
        node = ResolveNodeByHandle(graph, handle);
      } else {
        std::string_view node_id;
        std::string_view owner_action_id;
        std::string_view scope_id;
        if (auto s = r.ReadBytesView(&node_id); !s.ok()) return ReturnFastError(s);
        if (auto s = r.ReadBytesView(&owner_action_id); !s.ok()) {
          return ReturnFastError(s);
        }
        if (auto s = r.ReadBytesView(&scope_id); !s.ok()) return ReturnFastError(s);
        node = ResolveNode(graph, node_id, owner_action_id, scope_id);
      }
      if (!node.ok()) return ReturnFastError(node.status());
      std::uint8_t flags = 0;
      if (auto s = r.ReadU8(&flags); !s.ok()) return ReturnFastError(s);
      std::optional<std::uint32_t> seq;
      if ((flags & 1u) != 0) {
        std::uint32_t raw_seq = 0;
        if (auto s = r.ReadU32(&raw_seq); !s.ok()) return ReturnFastError(s);
        seq = raw_seq;
      }
      const bool final_flag = (flags & 2u) != 0;
      auto chunk = a11::wasm::bin::ReadChunk(&r);
      if (!chunk.ok()) return ReturnFastError(chunk.status());
      auto fut = (*node)->PutChunk(std::move(*chunk), seq, final_flag);
      return ResolveOrAttach(
          graph, std::move(fut), out_async_key,
          [](std::uint32_t written) {
            EncodeU32(&FastOutBuffer(), written);
            return ReturnFastOk();
          },
          [](std::uint32_t written, std::string* out) {
            EncodeU32(out, written);
            return true;
          });
    }

    case kOpNodeNextChunk: {
      std::uint32_t handle = 0;
      if (auto s = r.ReadU32(&handle); !s.ok()) return ReturnFastError(s);
      absl::StatusOr<std::shared_ptr<a11::nodes::AsyncNode>> node;
      if (handle != 0) {
        node = ResolveNodeByHandle(graph, handle);
      } else {
        std::string_view node_id;
        std::string_view owner_action_id;
        std::string_view scope_id;
        if (auto s = r.ReadBytesView(&node_id); !s.ok()) return ReturnFastError(s);
        if (auto s = r.ReadBytesView(&owner_action_id); !s.ok()) {
          return ReturnFastError(s);
        }
        if (auto s = r.ReadBytesView(&scope_id); !s.ok()) return ReturnFastError(s);
        node = ResolveNode(graph, node_id, owner_action_id, scope_id);
      }
      if (!node.ok()) return ReturnFastError(node.status());
      std::uint8_t has_timeout = 0;
      if (auto s = r.ReadU8(&has_timeout); !s.ok()) return ReturnFastError(s);
      if (has_timeout != 0) {
        double unused = 0;
        if (auto s = r.ReadF64(&unused); !s.ok()) return ReturnFastError(s);
      }
      auto fut = (*node)->NextChunk();
      return ResolveOrAttach(
          graph, std::move(fut), out_async_key,
          [](const std::optional<a11::data::Chunk>& chunk) {
            if (!chunk.has_value()) return ReturnFastNotReady();
            auto& out = FastOutBuffer();
            out.clear();
            out.reserve(chunk->data.size() + 64);
            a11::wasm::bin::Writer w(&out);
            a11::wasm::bin::WriteChunk(&w, *chunk);
            return ReturnFastOk();
          },
          [](const std::optional<a11::data::Chunk>& chunk, std::string* out) {
            if (!chunk.has_value()) return false;
            out->clear();
            out->reserve(chunk->data.size() + 64);
            a11::wasm::bin::Writer w(out);
            a11::wasm::bin::WriteChunk(&w, *chunk);
            return true;
          });
    }

    case kOpNodePutFragment: {
      std::uint32_t handle = 0;
      if (auto s = r.ReadU32(&handle); !s.ok()) return ReturnFastError(s);
      absl::StatusOr<std::shared_ptr<a11::nodes::AsyncNode>> node;
      if (handle != 0) {
        node = ResolveNodeByHandle(graph, handle);
      } else {
        std::string_view node_id;
        std::string_view owner_action_id;
        std::string_view scope_id;
        if (auto s = r.ReadBytesView(&node_id); !s.ok()) return ReturnFastError(s);
        if (auto s = r.ReadBytesView(&owner_action_id); !s.ok()) {
          return ReturnFastError(s);
        }
        if (auto s = r.ReadBytesView(&scope_id); !s.ok()) return ReturnFastError(s);
        node = ResolveNode(graph, node_id, owner_action_id, scope_id);
      }
      if (!node.ok()) return ReturnFastError(node.status());
      auto frag = a11::wasm::bin::ReadNodeFragment(&r);
      if (!frag.ok()) return ReturnFastError(frag.status());
      auto actual_id = (*node)->GetId();
      if (!actual_id.ok()) return ReturnFastError(actual_id.status());
      if (frag->id != *actual_id) {
        return ReturnFastError(absl::InvalidArgumentError(
            "fragment id differs from destination node"));
      }
      auto fut = (*node)->PutFragment(std::move(*frag));
      return ResolveOrAttach(
          graph, std::move(fut), out_async_key,
          [](std::uint32_t written) {
            EncodeU32(&FastOutBuffer(), written);
            return ReturnFastOk();
          },
          [](std::uint32_t written, std::string* out) {
            EncodeU32(out, written);
            return true;
          });
    }

    case kOpNodeNextFragment: {
      std::uint32_t handle = 0;
      if (auto s = r.ReadU32(&handle); !s.ok()) return ReturnFastError(s);
      absl::StatusOr<std::shared_ptr<a11::nodes::AsyncNode>> node;
      if (handle != 0) {
        node = ResolveNodeByHandle(graph, handle);
      } else {
        std::string_view node_id;
        std::string_view owner_action_id;
        std::string_view scope_id;
        if (auto s = r.ReadBytesView(&node_id); !s.ok()) return ReturnFastError(s);
        if (auto s = r.ReadBytesView(&owner_action_id); !s.ok()) {
          return ReturnFastError(s);
        }
        if (auto s = r.ReadBytesView(&scope_id); !s.ok()) return ReturnFastError(s);
        node = ResolveNode(graph, node_id, owner_action_id, scope_id);
      }
      if (!node.ok()) return ReturnFastError(node.status());
      std::uint8_t has_timeout = 0;
      double timeout_ms = 0;
      if (auto s = r.ReadU8(&has_timeout); !s.ok()) return ReturnFastError(s);
      absl::Duration timeout = absl::InfiniteDuration();
      if (has_timeout != 0) {
        if (auto s = r.ReadF64(&timeout_ms); !s.ok()) return ReturnFastError(s);
        timeout = absl::Milliseconds(static_cast<std::int64_t>(timeout_ms));
      }
      auto fut = (*node)->NextFragment(timeout);
      return ResolveOrAttach(
          graph, std::move(fut), out_async_key,
          [](const std::optional<a11::data::NodeFragment>& frag) {
            if (!frag.has_value()) return ReturnFastNotReady();
            auto& out = FastOutBuffer();
            out.clear();
            a11::wasm::bin::Writer w(&out);
            a11::wasm::bin::WriteNodeFragment(&w, *frag);
            return ReturnFastOk();
          },
          [](const std::optional<a11::data::NodeFragment>& frag,
             std::string* out) {
            if (!frag.has_value()) return false;
            out->clear();
            a11::wasm::bin::Writer w(out);
            a11::wasm::bin::WriteNodeFragment(&w, *frag);
            return true;
          });
    }

    case kOpNodeFinalize: {
      std::uint32_t handle = 0;
      if (auto s = r.ReadU32(&handle); !s.ok()) return ReturnFastError(s);
      absl::StatusOr<std::shared_ptr<a11::nodes::AsyncNode>> node;
      if (handle != 0) {
        node = ResolveNodeByHandle(graph, handle);
      } else {
        std::string_view node_id;
        std::string_view owner_action_id;
        std::string_view scope_id;
        if (auto s = r.ReadBytesView(&node_id); !s.ok()) return ReturnFastError(s);
        if (auto s = r.ReadBytesView(&owner_action_id); !s.ok()) {
          return ReturnFastError(s);
        }
        if (auto s = r.ReadBytesView(&scope_id); !s.ok()) return ReturnFastError(s);
        node = ResolveNode(graph, node_id, owner_action_id, scope_id);
      }
      if (!node.ok()) return ReturnFastError(node.status());
      std::uint8_t flags = 0;
      if (auto s = r.ReadU8(&flags); !s.ok()) return ReturnFastError(s);
      a11::nodes::FinalizeOptions opts;
      opts.close = (flags & 1u) != 0;
      opts.wait = (flags & 2u) != 0;
      if ((flags & 4u) != 0) {
        std::uint32_t seq = 0;
        if (auto s = r.ReadU32(&seq); !s.ok()) return ReturnFastError(s);
        opts.seq = seq;
      }
      a11::Task fut;
      if ((flags & 8u) != 0) {
        auto chunk = a11::wasm::bin::ReadChunk(&r);
        if (!chunk.ok()) return ReturnFastError(chunk.status());
        fut = (*node)->Finalize(std::move(*chunk), opts);
      } else {
        fut = (*node)->Finalize(opts);
      }
      return ResolveOrAttach(
          graph, std::move(fut), out_async_key,
          [](a11::Unit) {
            FastOutBuffer().clear();
            return ReturnFastOk();
          },
          [](a11::Unit, std::string* out) {
            out->clear();
            return true;
          });
    }

    case kOpActionCreate: {
      std::string id;
      std::string name;
      std::string session_id;
      std::string stream_id;
      std::uint8_t schema_mode = 0;
      if (auto s = r.ReadString(&id); !s.ok()) return ReturnFastError(s);
      if (auto s = r.ReadString(&name); !s.ok()) return ReturnFastError(s);
      if (auto s = r.ReadString(&session_id); !s.ok()) return ReturnFastError(s);
      if (auto s = r.ReadString(&stream_id); !s.ok()) return ReturnFastError(s);
      if (auto s = r.ReadU8(&schema_mode); !s.ok()) return ReturnFastError(s);
      const bool registered = graph->registry->IsRegistered(name);
      if (schema_mode == 2 && !registered) {
        return -2;
      }
      std::optional<a11::actions::ActionSchema> inline_schema;
      if (schema_mode == 1 && !registered) {
        a11::actions::ActionSchema schema;
        if (auto s = r.ReadString(&schema.name); !s.ok()) {
          return ReturnFastError(s);
        }
        if (auto s = r.ReadString(&schema.description); !s.ok()) {
          return ReturnFastError(s);
        }
        auto read_ports =
            [&r](absl::flat_hash_map<std::string,
                                     a11::actions::ActionPortSchema>* dst)
            -> absl::Status {
          std::uint32_t n = 0;
          ABSL_RETURN_IF_ERROR(r.ReadU32(&n));
          for (std::uint32_t i = 0; i < n; ++i) {
            a11::actions::ActionPortSchema port;
            ABSL_RETURN_IF_ERROR(r.ReadString(&port.name));
            ABSL_RETURN_IF_ERROR(r.ReadString(&port.type));
            ABSL_RETURN_IF_ERROR(r.ReadString(&port.description));
            std::uint8_t flags = 0;
            ABSL_RETURN_IF_ERROR(r.ReadU8(&flags));
            port.required = (flags & 1u) != 0;
            port.unary = (flags & 2u) != 0;
            std::string key = port.name;
            dst->emplace(std::move(key), std::move(port));
          }
          return absl::OkStatus();
        };
        if (auto s = read_ports(&schema.inputs); !s.ok()) {
          return ReturnFastError(s);
        }
        if (auto s = read_ports(&schema.outputs); !s.ok()) {
          return ReturnFastError(s);
        }
        std::uint32_t header_count = 0;
        if (auto s = r.ReadU32(&header_count); !s.ok()) {
          return ReturnFastError(s);
        }
        for (std::uint32_t i = 0; i < header_count; ++i) {
          a11::actions::ActionHeaderSchema hdr;
          if (auto s = r.ReadString(&hdr.name); !s.ok()) {
            return ReturnFastError(s);
          }
          if (auto s = r.ReadString(&hdr.description); !s.ok()) {
            return ReturnFastError(s);
          }
          std::string key = hdr.name;
          schema.headers.emplace(std::move(key), std::move(hdr));
        }
        std::uint32_t map_count = 0;
        if (auto s = r.ReadU32(&map_count); !s.ok()) {
          return ReturnFastError(s);
        }
        for (std::uint32_t i = 0; i < map_count; ++i) {
          std::string k;
          std::string v;
          if (auto s = r.ReadString(&k); !s.ok()) return ReturnFastError(s);
          if (auto s = r.ReadString(&v); !s.ok()) return ReturnFastError(s);
          schema.output_to_json_field.emplace(std::move(k), std::move(v));
        }
        if (schema.name != name) {
          return ReturnFastError(
              absl::InvalidArgumentError("action schema name differs from name"));
        }
        if (auto s = schema.Validate(); !s.ok()) return ReturnFastError(s);
        inline_schema = std::move(schema);
      }
      std::shared_ptr<a11::service::Session> session;
      std::shared_ptr<a11::net::WireStream> stream;
      if (!session_id.empty()) {
        thread::MutexLock lock(&graph->mu);
        const auto existing = graph->sessions.find(session_id);
        if (existing == graph->sessions.end()) {
          return ReturnFastError(absl::NotFoundError("session id is unknown"));
        }
        session = existing->second;
      }
      if (!stream_id.empty()) {
        if (session == nullptr) {
          return ReturnFastError(absl::InvalidArgumentError(
              "streamId requires a session and must be a string"));
        }
        auto st = session->GetStream(stream_id);
        if (!st.ok()) return ReturnFastError(st.status());
        stream = std::move(*st);
      } else if (session != nullptr) {
        auto streams = session->Streams();
        if (!streams.ok()) return ReturnFastError(streams.status());
        if (streams->size() == 1) {
          stream = std::move(streams->front().second);
        }
      }
      absl::StatusOr<std::shared_ptr<a11::actions::Action>> action =
          inline_schema.has_value()
              ? a11::actions::Action::Create(std::move(*inline_schema), id, {},
                                             graph->nodes, stream, session,
                                             graph->registry)
              : graph->registry->MakeAction(name, id, graph->nodes, stream,
                                            session);
      if (!action.ok()) return ReturnFastError(action.status());
      {
        thread::MutexLock lock(&graph->mu);
        if (graph->actions.find(id) != graph->actions.end()) {
          return ReturnFastError(
              absl::AlreadyExistsError("action id already exists"));
        }
        graph->actions.emplace(std::move(id), std::move(*action));
      }
      FastOutBuffer().clear();
      return ReturnFastOk();
    }

    case kOpActionPort: {
      std::string_view action_id;
      std::string port_name;
      std::uint8_t direction = 0;
      std::uint8_t bind_mode = 0;
      if (auto s = r.ReadBytesView(&action_id); !s.ok()) {
        return ReturnFastError(s);
      }
      if (auto s = r.ReadString(&port_name); !s.ok()) return ReturnFastError(s);
      if (auto s = r.ReadU8(&direction); !s.ok()) return ReturnFastError(s);
      if (auto s = r.ReadU8(&bind_mode); !s.ok()) return ReturnFastError(s);
      std::shared_ptr<a11::actions::Action> action;
      {
        thread::MutexLock lock(&graph->mu);
        const auto found = graph->actions.find(action_id);
        if (found == graph->actions.end()) {
          return ReturnFastError(absl::NotFoundError("action id is unknown"));
        }
        action = found->second;
      }
      std::optional<bool> bind_stream;
      if (bind_mode == 1) bind_stream = false;
      else if (bind_mode == 2) bind_stream = true;
      absl::StatusOr<std::shared_ptr<a11::nodes::AsyncNode>> port =
          direction == 0   ? action->GetInput(port_name, bind_stream)
          : direction == 1 ? action->GetOutput(port_name, bind_stream)
          : direction == 2 ? action->GetPort(port_name)
                           : absl::InvalidArgumentError("invalid direction");
      if (!port.ok()) return ReturnFastError(port.status());
      auto node_id = (*port)->GetId();
      if (!node_id.ok()) return ReturnFastError(node_id.status());
      const std::string owner_id = action->GetId();
      std::uint32_t handle = 0;
      {
        thread::MutexLock lock(&graph->mu);
        const auto owner = graph->actions.find(owner_id);
        if (owner == graph->actions.end() || owner->second != action) {
          return ReturnFastError(
              absl::NotFoundError("Action port owner was released"));
        }
        handle = AllocNodeHandleLocked(graph.get(), *port);
        graph->action_node_handles[owner_id].push_back(handle);
        graph->action_nodes[owner_id].insert_or_assign(*node_id,
                                                       std::move(*port));
      }
      auto& out = FastOutBuffer();
      out.clear();
      a11::wasm::bin::Writer w(&out);
      w.WriteBytes(*node_id);
      w.WriteBytes(owner_id);
      w.WriteU32(handle);
      return ReturnFastOk();
    }

    case kOpActionRun: {
      std::string_view action_id;
      if (auto s = r.ReadBytesView(&action_id); !s.ok()) {
        return ReturnFastError(s);
      }
      std::shared_ptr<a11::actions::Action> action;
      {
        thread::MutexLock lock(&graph->mu);
        const auto found = graph->actions.find(action_id);
        if (found == graph->actions.end()) {
          return ReturnFastError(absl::NotFoundError("action id is unknown"));
        }
        action = found->second;
      }
      const absl::Status status = action->Run().status();
      if (!status.ok()) return ReturnFastError(status);
      FastOutBuffer().clear();
      return ReturnFastOk();
    }

    case kOpActionCall: {
      std::string_view action_id;
      if (auto s = r.ReadBytesView(&action_id); !s.ok()) {
        return ReturnFastError(s);
      }
      std::shared_ptr<a11::actions::Action> action;
      {
        thread::MutexLock lock(&graph->mu);
        const auto found = graph->actions.find(action_id);
        if (found == graph->actions.end()) {
          return ReturnFastError(absl::NotFoundError("action id is unknown"));
        }
        action = found->second;
      }
      if (action->GetSession() != nullptr && action->GetStream() == nullptr &&
          !action->GetSchema().inputs.empty()) {
        return ReturnFastError(absl::FailedPreconditionError(
            "a streamed action call requires an attached streamId"));
      }
      auto fut = action->Call();
      return ResolveOrAttach(
          graph, std::move(fut), out_async_key,
          [](const auto&) {
            FastOutBuffer().clear();
            return ReturnFastOk();
          },
          [](const auto&, std::string* out) {
            out->clear();
            return true;
          });
    }

    case kOpActionWait: {
      std::string_view action_id;
      std::uint8_t has_timeout = 0;
      double timeout_ms = 0;
      if (auto s = r.ReadBytesView(&action_id); !s.ok()) {
        return ReturnFastError(s);
      }
      if (auto s = r.ReadU8(&has_timeout); !s.ok()) return ReturnFastError(s);
      absl::Duration timeout = absl::InfiniteDuration();
      if (has_timeout != 0) {
        if (auto s = r.ReadF64(&timeout_ms); !s.ok()) return ReturnFastError(s);
        timeout = absl::Milliseconds(static_cast<std::int64_t>(timeout_ms));
      }
      std::shared_ptr<a11::actions::Action> action;
      {
        thread::MutexLock lock(&graph->mu);
        const auto found = graph->actions.find(action_id);
        if (found == graph->actions.end()) {
          return ReturnFastError(absl::NotFoundError("action id is unknown"));
        }
        action = found->second;
      }
      auto fut = action->Wait(timeout);
      return ResolveOrAttach(
          graph, std::move(fut), out_async_key,
          [action](const auto&) {
            EncodeStatus(&FastOutBuffer(), action->GetStatus());
            return ReturnFastOk();
          },
          [action](const auto&, std::string* out) {
            EncodeStatus(out, action->GetStatus());
            return true;
          });
    }

    case kOpActionWaitDispatch: {
      std::string_view action_id;
      std::uint8_t has_timeout = 0;
      double timeout_ms = 0;
      if (auto s = r.ReadBytesView(&action_id); !s.ok()) {
        return ReturnFastError(s);
      }
      if (auto s = r.ReadU8(&has_timeout); !s.ok()) return ReturnFastError(s);
      absl::Duration timeout = absl::InfiniteDuration();
      if (has_timeout != 0) {
        if (auto s = r.ReadF64(&timeout_ms); !s.ok()) return ReturnFastError(s);
        timeout = absl::Milliseconds(static_cast<std::int64_t>(timeout_ms));
      }
      std::shared_ptr<a11::actions::Action> action;
      {
        thread::MutexLock lock(&graph->mu);
        const auto found = graph->actions.find(action_id);
        if (found == graph->actions.end()) {
          return ReturnFastError(absl::NotFoundError("action id is unknown"));
        }
        action = found->second;
      }
      auto fut = action->WaitForDispatch(timeout);
      return ResolveOrAttach(
          graph, std::move(fut), out_async_key,
          [](const absl::Status& dispatch) {
            EncodeStatus(&FastOutBuffer(), dispatch);
            return ReturnFastOk();
          },
          [](const absl::Status& dispatch, std::string* out) {
            EncodeStatus(out, dispatch);
            return true;
          });
    }

    case kOpActionRelease: {
      std::string action_id;
      if (auto s = r.ReadString(&action_id); !s.ok()) return ReturnFastError(s);
      std::shared_ptr<a11::actions::Action> action;
      {
        thread::MutexLock lock(&graph->mu);
        const auto found = graph->actions.find(action_id);
        if (found == graph->actions.end()) {
          return ReturnFastError(absl::NotFoundError("action id is unknown"));
        }
        action = found->second;
      }
      if (!action->IsDone()) {
        return ReturnFastError(absl::FailedPreconditionError(
            "action must finish before release"));
      }
      auto fut = action->WaitForCleanup(absl::Seconds(30));
      return ResolveOrAttach(
          graph, std::move(fut), out_async_key,
          [graph, action_id](a11::Unit) {
            thread::MutexLock lock(&graph->mu);
            ReleaseActionHandlesLocked(graph.get(), action_id);
            graph->action_nodes.erase(action_id);
            graph->actions.erase(action_id);
            FastOutBuffer().clear();
            return ReturnFastOk();
          },
          [graph, action_id](a11::Unit, std::string* out) {
            thread::MutexLock lock(&graph->mu);
            ReleaseActionHandlesLocked(graph.get(), action_id);
            graph->action_nodes.erase(action_id);
            graph->actions.erase(action_id);
            out->clear();
            return true;
          });
    }

    case kOpFlowRun: {
      a11::wasm::FlowBinaryRequest req;
      double timeout_ms = 30000.0;
      std::uint32_t max_chunks = 4096;
      std::uint32_t max_bytes = 8 * 1024 * 1024;
      std::uint32_t stream_id = 0;
      std::uint32_t input_ports = 0;
      if (auto s = r.ReadString(&req.source); !s.ok()) return ReturnFastError(s);
      if (auto s = r.ReadString(&req.flow_name); !s.ok()) return ReturnFastError(s);
      if (auto s = r.ReadF64(&timeout_ms); !s.ok()) return ReturnFastError(s);
      if (auto s = r.ReadU32(&max_chunks); !s.ok()) return ReturnFastError(s);
      if (auto s = r.ReadU32(&max_bytes); !s.ok()) return ReturnFastError(s);
      if (auto s = r.ReadU32(&stream_id); !s.ok()) return ReturnFastError(s);
      if (auto s = r.ReadU32(&input_ports); !s.ok()) return ReturnFastError(s);
      if (!std::isfinite(timeout_ms) || timeout_ms <= 0.0 || timeout_ms > 86400000.0) {
        return ReturnFastError(absl::InvalidArgumentError("Flow timeoutMs out of range"));
      }
      req.timeout_ms = static_cast<std::uint64_t>(timeout_ms);
      req.max_chunks = max_chunks;
      req.max_bytes = max_bytes;
      req.stream_outputs = stream_id != 0;
      req.inputs.reserve(input_ports);
      for (std::uint32_t i = 0; i < input_ports; ++i) {
        std::string port_name;
        std::uint32_t chunk_count = 0;
        if (auto s = r.ReadString(&port_name); !s.ok()) return ReturnFastError(s);
        if (auto s = r.ReadU32(&chunk_count); !s.ok()) return ReturnFastError(s);
        std::vector<a11::data::Chunk> chunks;
        chunks.reserve(chunk_count);
        for (std::uint32_t j = 0; j < chunk_count; ++j) {
          auto chunk = a11::wasm::bin::ReadChunk(&r);
          if (!chunk.ok()) return ReturnFastError(chunk.status());
          chunks.push_back(std::move(*chunk));
        }
        req.inputs.emplace_back(std::move(port_name), std::move(chunks));
      }
      auto fut = a11::Submit<a11::wasm::FlowBinaryResult>(
          [graph, req = std::move(req), stream_id]() mutable
              -> absl::StatusOr<a11::wasm::FlowBinaryResult> {
            a11::wasm::FlowBinaryOutputCallback on_output;
            if (stream_id != 0) {
              on_output = [stream_id](const std::string& port,
                                      const a11::data::Chunk& chunk) {
                std::string encoded;
                encoded.reserve(chunk.data.size() + 64);
                a11::wasm::bin::Writer w(&encoded);
                a11::wasm::bin::WriteChunk(&w, chunk);
                {
                  SpinGuard guard(&g_flow_output_lock);
                  g_flow_output_queue.push_back(
                      PendingFlowOutput{stream_id, port, std::move(encoded)});
                  g_has_pending_flow_outputs.store(true,
                                                   std::memory_order_release);
                }
                a11::wasm::NotifyMainDrain();
              };
            }
            return a11::wasm::RunFlowBinary(graph, std::move(req),
                                            std::move(on_output));
          });
      auto encode_result = [](const a11::wasm::FlowBinaryResult& res,
                              std::string* out) {
        out->clear();
        a11::wasm::bin::Writer w(out);
        w.WriteU32(static_cast<std::uint32_t>(res.size()));
        for (const auto& [port, chunks] : res) {
          w.WriteBytes(port);
          w.WriteU32(static_cast<std::uint32_t>(chunks.size()));
          for (const auto& chunk : chunks) {
            a11::wasm::bin::WriteChunk(&w, chunk);
          }
        }
        return true;
      };
      return ResolveOrAttach(
          graph, std::move(fut), out_async_key,
          [encode_result](const a11::wasm::FlowBinaryResult& res) {
            encode_result(res, &FastOutBuffer());
            return ReturnFastOk();
          },
          encode_result);
    }

    default:
      return -2;
  }
}

}  // namespace

extern "C" {

std::int32_t a11_wasm_native_bin_exec(a11::wasm::NativeObjects* state,
                                      std::uint32_t op,
                                      const std::uint8_t* data, size_t size,
                                      std::uint32_t* out_async_key) {
  const std::int32_t rc = ExecBinImpl(state, op, data, size, out_async_key);
  a11_wasm_out_header()->rc = rc;
  return rc;
}

std::int32_t a11_wasm_native_drain_bin_done() {
  return TakePendingDonePacked();
}

std::int32_t a11_wasm_flow_drain_outputs() {
  return TakePendingFlowOutputsPacked();
}

void a11_wasm_native_drain_all() {
  ClearDrainScheduled();
}

std::int32_t* a11_wasm_drain_seq_ptr() {
  return reinterpret_cast<std::int32_t*>(&g_drain_seq);
}

void a11_wasm_enable_futex_drain(int enabled) {
  g_use_futex_drain.store(enabled != 0, std::memory_order_release);
}

std::int32_t a11_wasm_node_put_chunk_fast(
    a11::wasm::NativeObjects* state, std::uint32_t handle, std::uint32_t flags,
    std::uint32_t seq, const char* mime_ptr, size_t mime_len,
    const std::uint8_t* data_ptr, size_t data_len,
    std::uint32_t* out_seq_or_key) {
  if (state == nullptr || handle == 0) {
    const std::int32_t rc =
        ReturnFastError(absl::InvalidArgumentError("invalid node handle"));
    a11_wasm_out_header()->rc = rc;
    return rc;
  }
  const auto& graph = state->graph;
  auto node = ResolveNodeByHandle(graph, handle);
  if (!node.ok()) {
    const std::int32_t rc = ReturnFastError(node.status());
    a11_wasm_out_header()->rc = rc;
    return rc;
  }
  a11::data::Chunk chunk;
  if ((flags & 4u) != 0) {
    chunk.metadata = a11::data::ChunkMetadata{};
    if (mime_len > 0 && mime_ptr != nullptr) {
      chunk.metadata->mimetype.assign(mime_ptr, mime_len);
    }
  }
  if (data_len > 0 && data_ptr != nullptr) {
    chunk.data.assign(reinterpret_cast<const char*>(data_ptr), data_len);
  }
  std::optional<std::uint32_t> opt_seq;
  if ((flags & 1u) != 0) opt_seq = seq;
  const bool final_flag = (flags & 2u) != 0;
  auto fut = (*node)->PutChunk(std::move(chunk), opt_seq, final_flag);
  if (const auto* ready = fut.TryGetReady(); ready != nullptr) {
    if (!ready->ok()) {
      const std::int32_t rc = ReturnFastError(ready->status());
      a11_wasm_out_header()->rc = rc;
      return rc;
    }
    *out_seq_or_key = **ready;
    a11_wasm_out_header()->rc = 0;
    return 0;
  }
  const std::int32_t rc = ResolveOrAttach(
      graph, std::move(fut), out_seq_or_key,
      [out_seq_or_key](std::uint32_t written) {
        *out_seq_or_key = written;
        return 0;
      },
      [](std::uint32_t written, std::string* out) {
        EncodeU32(out, written);
        return true;
      });
  if (rc == 0 && FastOutBuffer().size() == 4) {
    std::memcpy(out_seq_or_key, FastOutBuffer().data(), 4);
  }
  a11_wasm_out_header()->rc = rc;
  return rc;
}

std::int32_t a11_wasm_node_next_chunk_fast(a11::wasm::NativeObjects* state,
                                           std::uint32_t handle,
                                           std::uint32_t* out_async_key) {
  if (state == nullptr || handle == 0) {
    const std::int32_t rc =
        ReturnFastError(absl::InvalidArgumentError("invalid node handle"));
    a11_wasm_out_header()->rc = rc;
    return rc;
  }
  const auto& graph = state->graph;
  auto node = ResolveNodeByHandle(graph, handle);
  if (!node.ok()) {
    const std::int32_t rc = ReturnFastError(node.status());
    a11_wasm_out_header()->rc = rc;
    return rc;
  }
  auto fut = (*node)->NextChunk();
  const std::int32_t rc = ResolveOrAttach(
      graph, std::move(fut), out_async_key,
      [](const std::optional<a11::data::Chunk>& chunk) {
        if (!chunk.has_value()) return ReturnFastNotReady();
        auto& out = FastOutBuffer();
        out.clear();
        out.reserve(chunk->data.size() + 64);
        a11::wasm::bin::Writer w(&out);
        a11::wasm::bin::WriteChunk(&w, *chunk);
        return ReturnFastOk();
      },
      [](const std::optional<a11::data::Chunk>& chunk, std::string* out) {
        if (!chunk.has_value()) return false;
        out->clear();
        out->reserve(chunk->data.size() + 64);
        a11::wasm::bin::Writer w(out);
        a11::wasm::bin::WriteChunk(&w, *chunk);
        return true;
      });
  a11_wasm_out_header()->rc = rc;
  return rc;
}

void a11_wasm_native_bin_cancel(a11::wasm::NativeObjects* state,
                                std::uint32_t key) {
  if (state == nullptr) return;
  std::function<void()> cancel = TakePoolCancelByKey(key);
  if (!cancel) {
    thread::MutexLock lock(&state->graph->mu);
    const auto found = state->graph->pending_bin_ops.find(key);
    if (found != state->graph->pending_bin_ops.end()) {
      cancel = std::move(found->second);
      state->graph->pending_bin_ops.erase(found);
    }
  }
  if (cancel) cancel();
}

std::int32_t a11_wasm_channel_emit_message(a11::wasm::NativeObjects* state,
                                           const char* id_data, size_t id_size,
                                           const std::uint8_t* data,
                                           size_t size) {
  if (state == nullptr) return static_cast<std::int32_t>(absl::StatusCode::kInvalidArgument);
  std::shared_ptr<a11::wasm::HostBinaryChannel> channel;
  {
    thread::MutexLock lock(&state->graph->mu);
    const auto found = state->graph->binary_channels.find(View(id_data, id_size));
    if (found == state->graph->binary_channels.end()) {
      return static_cast<std::int32_t>(absl::StatusCode::kNotFound);
    }
    channel = found->second;
  }
  channel->EmitBinaryMessage(std::string(View(data, size)));
  return 0;
}

void a11_wasm_channel_emit_error(a11::wasm::NativeObjects* state,
                                 const char* id_data, size_t id_size,
                                 std::int32_t code, const char* msg_data,
                                 size_t msg_size) {
  if (state == nullptr) return;
  std::shared_ptr<a11::wasm::HostBinaryChannel> channel;
  {
    thread::MutexLock lock(&state->graph->mu);
    const auto found = state->graph->binary_channels.find(View(id_data, id_size));
    if (found == state->graph->binary_channels.end()) return;
    channel = found->second;
  }
  const auto status_code =
      (code > 0 && code <= 16) ? static_cast<absl::StatusCode>(code)
                               : absl::StatusCode::kInternal;
  channel->EmitError(absl::Status(status_code, View(msg_data, msg_size)));
}

}  // extern "C"
