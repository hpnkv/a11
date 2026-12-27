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

#include "bridge_core.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <absl/log/check.h>
#include <absl/status/status.h>
#include <absl/status/statusor.h>

#include "a11/data/json.h"
#include "a11/data/types.h"
#include "a11/flow/service.h"
#include "a11/json_codec.h"
#include "a11/net/byte_chunking.h"
#include "a11/status.h"
#include "runtime.h"

Result* Failure(const absl::Status& status) {
  auto encoded = a11::DumpJson(a11::StatusToJsonOrEmptyDetails(status),
                               "WASM status");
  return new Result{static_cast<int>(status.code()),
                    encoded.ok() ? std::move(*encoded)
                                 : std::string(status.message())};
}

std::string_view View(const std::uint8_t* data, size_t size) {
  CHECK(data != nullptr || size == 0);
  return {data == nullptr ? "" : reinterpret_cast<const char*>(data), size};
}

std::string_view View(const char* data, size_t size) {
  CHECK(data != nullptr || size == 0);
  return {data == nullptr ? "" : data, size};
}

Result* Success() {
  return new Result{};
}

namespace {
thread_local FastOutHeader g_fast_out{};
thread_local std::string g_fast_buf;
}  // namespace

std::string& FastOutBuffer() {
  return g_fast_buf;
}

std::int32_t ReturnFastOk() {
  g_fast_out.ptr = static_cast<std::uint32_t>(
      reinterpret_cast<std::uintptr_t>(g_fast_buf.data()));
  g_fast_out.len = static_cast<std::uint32_t>(g_fast_buf.size());
  g_fast_out.code = 0;
  g_fast_out.ready = 1;
  return 0;
}

std::int32_t ReturnFastBytes(std::string bytes) {
  g_fast_buf = std::move(bytes);
  return ReturnFastOk();
}

std::int32_t ReturnFastNotReady() {
  g_fast_out.ptr = 0;
  g_fast_out.len = 0;
  g_fast_out.code = 0;
  g_fast_out.ready = 0;
  return 0;
}

std::int32_t ReturnFastError(const absl::Status& status) {
  auto encoded = a11::DumpJson(a11::StatusToJsonOrEmptyDetails(status),
                               "WASM status");
  g_fast_buf = encoded.ok() ? std::move(*encoded)
                            : std::string(status.message());
  const std::int32_t code = static_cast<std::int32_t>(status.code());
  g_fast_out.ptr = static_cast<std::uint32_t>(
      reinterpret_cast<std::uintptr_t>(g_fast_buf.data()));
  g_fast_out.len = static_cast<std::uint32_t>(g_fast_buf.size());
  g_fast_out.code = code;
  g_fast_out.ready = 1;
  return code;
}

Result* FromStatus(const absl::Status& status) {
  return status.ok() ? Success() : Failure(status);
}

extern "C" {
FastOutHeader* a11_wasm_out_header() {
  return &g_fast_out;
}

const std::uint8_t* a11_wasm_result_data(const Result* result) {
  return reinterpret_cast<const std::uint8_t*>(result->bytes.data());
}

size_t a11_wasm_result_size(const Result* result) {
  return result->bytes.size();
}

int a11_wasm_result_code(const Result* result) {
  return result->code;
}

int a11_wasm_result_ready(const Result* result) {
  return result->ready ? 1 : 0;
}

void a11_wasm_result_free(Result* result) {
  delete result;
}

}  // extern "C"
