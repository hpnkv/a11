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

#include "host_binary_channel.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

#include <absl/status/status.h>
#include <absl/status/status_macros.h>
#include <absl/strings/escaping.h>
#include <emscripten.h>
#include <emscripten/threading.h>

#include "a11/json_codec.h"
#include "a11/status.h"
#include "bridge_core.h"
#include "completion_signal.h"

extern "C" FastOutHeader* a11_wasm_out_header();

namespace a11::wasm {
namespace {

struct PendingSend {
  std::string channel_id;
  std::string bytes;
};

struct SendSpinGuard {
  std::atomic_flag* flag;
  explicit SendSpinGuard(std::atomic_flag* f) : flag(f) {
    while (flag->test_and_set(std::memory_order_acquire)) {
    }
  }
  ~SendSpinGuard() { flag->clear(std::memory_order_release); }
};

std::atomic<bool> g_fast_binary_channel{false};
alignas(4) std::atomic<std::int32_t> g_has_pending_sends{0};
bool g_in_js_fast_call = false;
std::atomic_flag g_send_queue_lock = ATOMIC_FLAG_INIT;
std::vector<PendingSend> g_send_queue;
std::string g_packed_sends;

std::int32_t TakePendingSendsPacked() {
  if (g_has_pending_sends.load(std::memory_order_acquire) == 0) {
    return ReturnFastNotReady();
  }
  std::vector<PendingSend> batch;
  {
    SendSpinGuard guard(&g_send_queue_lock);
    if (g_send_queue.empty()) {
      g_has_pending_sends.store(0, std::memory_order_release);
      return ReturnFastNotReady();
    }
    batch.swap(g_send_queue);
    g_has_pending_sends.store(0, std::memory_order_release);
  }
  size_t total = 4;
  for (const auto& item : batch) {
    total += 8 + item.channel_id.size() + item.bytes.size();
  }
  g_packed_sends.resize(total);
  char* dst = g_packed_sends.data();
  const auto count = static_cast<std::uint32_t>(batch.size());
  std::memcpy(dst, &count, 4);
  dst += 4;
  for (const auto& item : batch) {
    const auto id_len = static_cast<std::uint32_t>(item.channel_id.size());
    const auto data_len = static_cast<std::uint32_t>(item.bytes.size());
    std::memcpy(dst, &id_len, 4);
    dst += 4;
    if (id_len > 0) {
      std::memcpy(dst, item.channel_id.data(), id_len);
      dst += id_len;
    }
    std::memcpy(dst, &data_len, 4);
    dst += 4;
    if (data_len > 0) {
      std::memcpy(dst, item.bytes.data(), data_len);
      dst += data_len;
    }
  }
  auto* hdr = a11_wasm_out_header();
  hdr->ptr = static_cast<std::uint32_t>(
      reinterpret_cast<std::uintptr_t>(g_packed_sends.data()));
  hdr->len = static_cast<std::uint32_t>(g_packed_sends.size());
  hdr->code = 0;
  hdr->ready = 1;
  return 0;
}

}  // namespace

absl::StatusOr<nlohmann::json> HostBinaryChannel::Call(
    std::string_view kind, const nlohmann::json& payload) const {
  constexpr size_t kCapacity = 16 * 1024;
  constexpr int kInternalCode = static_cast<int>(absl::StatusCode::kInternal);
  ABSL_ASSIGN_OR_RETURN(auto encoded_payload,
                        a11::DumpJson(payload, "binary channel event"));
  const std::string kind_text(kind);
  CompletionSignal completion;
  std::array<char, kCapacity> encoded{};
  // clang-format off
  MAIN_THREAD_ASYNC_EM_ASM({
    const complete = value => {
      let text;
      try {
        text = JSON.stringify(value);
      } catch {
        text = JSON.stringify({
          status: {
            code: $5,
            message: 'Binary channel response could not be serialized'
          }
        });
      }
      if (typeof text !== 'string' || lengthBytesUTF8(text) >= $4) {
        text = JSON.stringify({
          status: {
            code: $5,
            message: 'Binary channel response exceeds bridge limit'
          }
        });
      }
      stringToUTF8(text, $3, $4);
      (Module.__a11WasmCompletion ?? globalThis.__a11WasmCompletion)($6);
    };
    Promise.resolve().then(() => (Module.__a11WasmBinaryEvent ??
      globalThis.__a11WasmBinaryEvent)(
      UTF8ToString($0), UTF8ToString($1),
      JSON.parse(UTF8ToString($2)))).then(complete,
      error => complete({status: {code: $5,
        message: String(error?.message ?? error)}}));
  }, id_.c_str(), kind_text.c_str(), encoded_payload.c_str(), encoded.data(),
     encoded.size(), kInternalCode, &completion);
  // clang-format on
  completion.Wait();
  ABSL_ASSIGN_OR_RETURN(auto answer,
                        a11::ParseJson(encoded.data(), "binary channel reply"));
  if (!answer.is_object()) {
    return absl::InvalidArgumentError("Binary channel reply must be an object");
  }
  const auto status_value = answer.find("status");
  if (status_value == answer.end()) {
    return absl::InvalidArgumentError("Binary channel reply has no status");
  }
  ABSL_ASSIGN_OR_RETURN(auto status, a11::StatusFromJson(*status_value));
  ABSL_RETURN_IF_ERROR(status);
  const auto value = answer.find("value");
  return value == answer.end() ? nlohmann::json() : *value;
}

absl::Status HostBinaryChannel::SetCallbacks(
    net::internal::BinaryChannelCallbacks callbacks) {
  std::optional<absl::Status> pending;
  {
    thread::MutexLock lock(&mu_);
    callbacks_ = callbacks;
    pending = std::move(pending_error_);
    pending_error_.reset();
  }
  if (pending.has_value() && callbacks.on_error) {
    callbacks.on_error(std::move(*pending));
  }
  return absl::OkStatus();
}

absl::Status HostBinaryChannel::ResetCallbacks() {
  {
    thread::MutexLock lock(&mu_);
    callbacks_ = {};
  }
  return Call("reset", nullptr).status();
}

absl::Status HostBinaryChannel::Open() {
  return Call("open", nullptr).status();
}

absl::Status HostBinaryChannel::Send(std::string bytes) {
  if (fast_send_failed_.load(std::memory_order_acquire)) {
    thread::MutexLock lock(&mu_);
    if (send_error_.has_value()) {
      return *send_error_;
    }
  }
  if (g_fast_binary_channel.load(std::memory_order_acquire)) {
    const bool on_main = emscripten_is_main_runtime_thread();
    {
      SendSpinGuard guard(&g_send_queue_lock);
      g_send_queue.push_back(PendingSend{id_, std::move(bytes)});
      g_has_pending_sends.store(1, std::memory_order_release);
    }
    if (!on_main || !g_in_js_fast_call) {
      NotifyMainDrain();
    }
    if (!on_main) {
      // Yield once so queued peer/sender fibers can fold adjacent frames.
      thread::SleepFor(absl::ZeroDuration());
    }
    return absl::OkStatus();
  }
  return Call("send", absl::Base64Escape(bytes)).status();
}

absl::StatusOr<size_t> HostBinaryChannel::BufferedAmount() const {
  ABSL_ASSIGN_OR_RETURN(auto value, Call("buffered_amount", nullptr));
  if (!value.is_number_unsigned()) {
    return absl::InvalidArgumentError(
        "Binary channel buffered amount must be unsigned");
  }
  return value.get<size_t>();
}

absl::StatusOr<bool> HostBinaryChannel::IsOpen() const {
  ABSL_ASSIGN_OR_RETURN(auto value, Call("is_open", nullptr));
  if (!value.is_boolean()) {
    return absl::InvalidArgumentError(
        "Binary channel open state must be boolean");
  }
  return value.get<bool>();
}

absl::Status HostBinaryChannel::Close() {
  return Call("close", nullptr).status();
}

absl::Status HostBinaryChannel::Abort(absl::Status status) {
  return Call("abort", a11::StatusToJsonOrEmptyDetails(status)).status();
}

absl::Status HostBinaryChannel::Emit(std::string_view kind,
                                     const nlohmann::json& payload) {
  net::internal::BinaryChannelCallbacks callbacks;
  {
    thread::MutexLock lock(&mu_);
    callbacks = callbacks_;
  }
  if (kind == "open") {
    if (callbacks.on_open) {
      callbacks.on_open();
    }
  } else if (kind == "message") {
    if (!payload.is_string()) {
      return absl::InvalidArgumentError("Binary packet must be base64 text");
    }
    std::string packet;
    if (!absl::Base64Unescape(payload.get<std::string>(), &packet)) {
      return absl::InvalidArgumentError("Binary packet base64 is invalid");
    }
    if (callbacks.on_message) {
      callbacks.on_message(std::move(packet));
    }
  } else if (kind == "error") {
    ABSL_ASSIGN_OR_RETURN(auto status, a11::StatusFromJson(payload));
    if (callbacks.on_error) {
      callbacks.on_error(std::move(status));
    } else {
      thread::MutexLock lock(&mu_);
      pending_error_ = std::move(status);
    }
  } else if (kind == "closed") {
    if (callbacks.on_closed) {
      callbacks.on_closed();
    }
  } else if (kind == "buffered_amount_low") {
    if (callbacks.on_buffered_amount_low) {
      callbacks.on_buffered_amount_low();
    }
  } else {
    return absl::UnimplementedError("Unknown binary channel event");
  }
  return absl::OkStatus();
}

void HostBinaryChannel::EmitBinaryMessage(std::string packet) {
  std::function<void(std::string)> on_message;
  {
    thread::MutexLock lock(&mu_);
    on_message = callbacks_.on_message;
  }
  if (on_message) {
    on_message(std::move(packet));
  }
}

void HostBinaryChannel::EmitError(absl::Status status) {
  net::internal::BinaryChannelCallbacks callbacks;
  {
    thread::MutexLock lock(&mu_);
    send_error_ = status;
    fast_send_failed_.store(true, std::memory_order_release);
    callbacks = callbacks_;
    if (!callbacks.on_error) {
      pending_error_ = status;
    }
  }
  if (callbacks.on_error) {
    callbacks.on_error(std::move(status));
  }
}

namespace {

void NotifyChannelDone(const std::string& bridge_id,
                       const absl::Status& status) {
  const std::string status_json =
      a11::StatusToJsonOrEmptyDetails(status).dump();
  if (emscripten_is_main_runtime_thread()) {
    // clang-format off
    EM_ASM({
      (Module.__a11WasmChannelDone ?? globalThis.__a11WasmChannelDone)?.(
          UTF8ToString($0), UTF8ToString($1));
    }, bridge_id.c_str(), status_json.c_str());
    // clang-format on
    return;
  }
  auto* id_copy = new std::string(bridge_id);
  auto* status_copy = new std::string(status_json);
  // clang-format off
  MAIN_THREAD_ASYNC_EM_ASM({
    const id = UTF8ToString($0);
    const status = UTF8ToString($1);
    Module._a11_wasm_string_free($2);
    Module._a11_wasm_string_free($3);
    (Module.__a11WasmChannelDone ?? globalThis.__a11WasmChannelDone)?.(
        id, status);
  }, id_copy->c_str(), status_copy->c_str(), id_copy, status_copy);
  // clang-format on
}

}  // namespace

absl::StatusOr<std::shared_ptr<HostChannelWireStream>>
HostChannelWireStream::Create(const std::shared_ptr<HostBinaryChannel>& channel,
                              std::string id, net::ChannelEndpointRole role,
                              net::WireStreamOptions options,
                              net::ChannelFramingOptions framing) {
  std::string bridge_id = channel->bridge_id();
  ABSL_ASSIGN_OR_RETURN(auto state, MakeState(
                                        channel, std::move(id), role,
                                        [channel]() { return channel->Open(); },
                                        options, framing));
  return CreateShared(std::move(state), std::move(bridge_id));
}

net::OnDone HostChannelWireStream::WrapOnDone(net::OnDone on_done) {
  std::string bridge_id = bridge_id_;
  return [this, bridge_id = std::move(bridge_id),
          on_done = std::move(on_done)]() mutable -> a11::Task {
    NotifyChannelDone(bridge_id, GetStatus());
    return on_done ? on_done() : a11::ReadyTask();
  };
}

a11::Task HostChannelWireStream::Start(net::OnMessage on_message,
                                       net::OnDone on_done) {
  return ChannelWireStream::Start(std::move(on_message),
                                  WrapOnDone(std::move(on_done)));
}

a11::Task HostChannelWireStream::Accept(net::OnMessage on_message,
                                        net::OnDone on_done) {
  return ChannelWireStream::Accept(std::move(on_message),
                                   WrapOnDone(std::move(on_done)));
}

void SetInJsFastCall(bool active) {
  g_in_js_fast_call = active;
}

}  // namespace a11::wasm

extern "C" std::int32_t a11_wasm_channel_drain_sends() {
  return a11::wasm::TakePendingSendsPacked();
}

extern "C" std::int32_t* a11_wasm_has_pending_sends_ptr() {
  return reinterpret_cast<std::int32_t*>(&a11::wasm::g_has_pending_sends);
}

extern "C" void a11_wasm_enable_fast_binary_channel(int enabled) {
  a11::wasm::g_fast_binary_channel.store(enabled != 0,
                                         std::memory_order_release);
}

extern "C" void a11_wasm_string_free(std::string* value) {
  delete value;
}
