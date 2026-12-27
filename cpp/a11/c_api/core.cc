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

#include "a11/c_api/core.h"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <new>
#include <string>
#include <utility>

#include <absl/base/no_destructor.h>
#include <absl/status/status.h>
#include <absl/strings/cord.h>
#include <absl/time/time.h>

#include "a11/c_api/internal.h"
#include "thread/introspect.h"

#if defined(_WIN32)
#include <windows.h>
#else
#include <unistd.h>
#endif

#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif

namespace a11::c_api::internal {
namespace {

uint64_t DetectPageSize() {
#if defined(_WIN32)
  SYSTEM_INFO info{};
  GetSystemInfo(&info);
  return info.dwPageSize > 0 ? static_cast<uint64_t>(info.dwPageSize) : 4096u;
#else
  const long sz = ::sysconf(_SC_PAGESIZE);
  return sz > 0 ? static_cast<uint64_t>(sz) : 4096u;
#endif
}

const char* TargetOsName() {
#if defined(__APPLE__)
#if TARGET_OS_SIMULATOR
  return "ios-simulator";
#elif TARGET_OS_IPHONE
  return "ios";
#else
  return "macos";
#endif
#elif defined(__ANDROID__)
  return "android";
#elif defined(__linux__)
  return "linux";
#elif defined(_WIN32)
  return "windows";
#else
  return "unknown";
#endif
}

const char* TargetArchName() {
#if defined(__aarch64__) || defined(_M_ARM64)
  return "arm64";
#elif defined(__x86_64__) || defined(_M_X64)
  return "x86_64";
#elif defined(__arm__)
  return "arm";
#else
  return "unknown";
#endif
}

uint64_t BuildFeatures() {
  uint64_t bits = A11_FEATURE_FOUNDATIONS;
#if defined(A11_C_API_HAS_SEARCH)
  bits |= A11_FEATURE_SEARCH;
#endif
#if defined(A11_C_API_HAS_SEARCH_GIT)
  bits |= A11_FEATURE_SEARCH_GIT;
#endif
#if defined(A11_C_API_WITH_RUNTIME)
  bits |= A11_FEATURE_RUNTIME;
#endif
#if defined(A11_C_API_HAS_SQLITE)
  bits |= A11_FEATURE_SQLITE;
#endif
#if defined(A11_C_API_HAS_REDIS)
  bits |= A11_FEATURE_REDIS;
#endif
#if defined(A11_C_API_HAS_HTTP)
  bits |= A11_FEATURE_HTTP;
#endif
#if defined(A11_C_API_HAS_WEBRTC)
  bits |= A11_FEATURE_WEBRTC;
#endif
#if defined(A11_C_API_HAS_AUDIO)
  bits |= A11_FEATURE_AUDIO;
#endif
#if defined(A11_C_API_HAS_FLOW_ACTIONS)
  bits |= A11_FEATURE_FLOW_ACTIONS;
#endif
#if defined(A11_C_API_HAS_OTLP_HTTP)
  bits |= A11_FEATURE_OTLP_HTTP;
#endif
#if defined(A11_C_API_HAS_PROCESS_LOCAL)
  bits |= A11_FEATURE_PROCESS_LOCAL;
#endif
#if defined(A11_C_API_HAS_IO_SHM)
  bits |= A11_FEATURE_IO_SHM;
#endif
#if defined(A11_C_API_HAS_SHM_WIRE_STREAM)
  bits |= A11_FEATURE_SHM_WIRE_STREAM;
#endif
#if defined(A11_HAS_ZSTD)
  bits |= A11_FEATURE_ZSTD;
#endif
#if defined(A11_C_API_HAS_SEARCH_ACTIONS)
  bits |= A11_FEATURE_SEARCH_ACTIONS;
#endif
  return bits;
}

}  // namespace

HandleCounters& Counters() {
  static absl::NoDestructor<HandleCounters> counters;
  return *counters;
}

a11_status_t WrapErrorStatus(absl::Status status) {
  static_assert(sizeof(absl::Status) == sizeof(a11_status_t),
                "a11_status_t size must match absl::Status");
  static_assert(alignof(absl::Status) == alignof(a11_status_t),
                "a11_status_t alignment must match absl::Status");
  if (status.ok()) {
    return A11_STATUS_OK_VALUE;
  }
  a11_status_t out{};
  ::new (static_cast<void*>(&out._opaque)) absl::Status(std::move(status));
  Counters().statuses.fetch_add(1, std::memory_order_relaxed);
  return out;
}

a11_status_t CopyStringToCaller(std::string_view src, char* dst, size_t cap,
                                size_t* out_len) {
  if (out_len != nullptr) {
    *out_len = src.size();
  }
  if (src.empty()) {
    if (dst != nullptr && cap > 0) {
      dst[0] = '\0';
    }
    return A11_STATUS_OK_VALUE;
  }
  if (dst == nullptr || cap < src.size()) {
    return WrapStatus(absl::OutOfRangeError("destination buffer too small"));
  }
  std::memcpy(dst, src.data(), src.size());
  if (cap > src.size()) {
    dst[src.size()] = '\0';
  }
  return A11_STATUS_OK_VALUE;
}

void InitOwnedString(a11_owned_string_t* dst, std::string value) {
  ConstructIn<std::string>(dst, std::move(value));
  Counters().runtime_handles.fetch_add(1, std::memory_order_relaxed);
}

}  // namespace a11::c_api::internal

using a11::c_api::internal::CopyStringToCaller;
using a11::c_api::internal::Counters;
using a11::c_api::internal::DestroyIn;
using a11::c_api::internal::InitOwnedString;
using a11::c_api::internal::IsZeroed;
using a11::c_api::internal::Place;
using a11::c_api::internal::ToStringView;
using a11::c_api::internal::WrapStatus;

extern "C" {

A11_C_API a11_status_t a11_query_abi_info(a11_abi_info_t* out_info) {
  if (out_info == nullptr) {
    return WrapStatus(absl::InvalidArgumentError("out_info must not be null"));
  }
  if (out_info->struct_size != 0 &&
      out_info->struct_size < sizeof(a11_abi_info_t)) {
    return WrapStatus(
        absl::InvalidArgumentError("out_info->struct_size is too small"));
  }
  out_info->struct_size = static_cast<uint32_t>(sizeof(a11_abi_info_t));
  out_info->abi_major = A11_C_ABI_MAJOR;
  out_info->abi_minor = A11_C_ABI_MINOR;
  out_info->pointer_size = static_cast<uint32_t>(sizeof(void*));
  out_info->features = a11::c_api::internal::BuildFeatures();
  out_info->page_size = a11::c_api::internal::DetectPageSize();
#if defined(A11_VERSION)
  out_info->version = A11_VERSION;
#else
  out_info->version = "0.0.0";
#endif
  out_info->target_os = a11::c_api::internal::TargetOsName();
  out_info->target_arch = a11::c_api::internal::TargetArchName();
  return A11_STATUS_OK_VALUE;
}

A11_C_API a11_status_t a11_status_make(int32_t code,
                                       a11_string_view_t message) {
  if (code == A11_STATUS_OK) {
    return A11_STATUS_OK_VALUE;
  }
  if (code < A11_STATUS_OK || code > A11_STATUS_UNAUTHENTICATED) {
    code = A11_STATUS_UNKNOWN;
  }
  return WrapStatus(absl::Status(static_cast<absl::StatusCode>(code),
                                 ToStringView(message)));
}

A11_C_API a11_status_t a11_status_make_with_payload(
    int32_t code, a11_string_view_t message, a11_string_view_t type_url,
    a11_bytes_view_t payload) {
  if (code == A11_STATUS_OK) {
    return A11_STATUS_OK_VALUE;
  }
  if (code < A11_STATUS_OK || code > A11_STATUS_UNAUTHENTICATED) {
    code = A11_STATUS_UNKNOWN;
  }
  absl::Status s(static_cast<absl::StatusCode>(code), ToStringView(message));
  const std::string_view url = ToStringView(type_url);
  if (!url.empty()) {
    const std::string_view bytes =
        (payload.data != nullptr && payload.size > 0)
            ? std::string_view(reinterpret_cast<const char*>(payload.data),
                               payload.size)
            : std::string_view{};
    s.SetPayload(url, absl::Cord(bytes));
  }
  return WrapStatus(std::move(s));
}

A11_C_API int32_t a11_status_code(a11_status_t status) {
  if (status._opaque == 0) {
    return A11_STATUS_OK;
  }
  return static_cast<int32_t>(Place<absl::Status>(&status)->code());
}

A11_C_API a11_string_view_t a11_status_message(const a11_status_t* status) {
  if (status == nullptr || status->_opaque == 0) {
    return {nullptr, 0};
  }
  const absl::string_view msg = Place<absl::Status>(status)->message();
  return {msg.data(), msg.size()};
}

A11_C_API size_t a11_status_payload_count(const a11_status_t* status) {
  if (status == nullptr || status->_opaque == 0) {
    return 0;
  }
  size_t count = 0;
  Place<absl::Status>(status)->ForEachPayload(
      [&count](absl::string_view, const absl::Cord&) { ++count; });
  return count;
}

A11_C_API a11_status_t a11_status_copy_payload_at(
    const a11_status_t* status, size_t index, char* url_dst, size_t url_cap,
    size_t* out_url_len, uint8_t* payload_dst, size_t payload_cap,
    size_t* out_payload_len) {
  if (status == nullptr || status->_opaque == 0) {
    return WrapStatus(absl::OutOfRangeError("status has no payloads"));
  }
  size_t cur = 0;
  bool found = false;
  a11_status_t result = A11_STATUS_OK_VALUE;
  Place<absl::Status>(status)->ForEachPayload(
      [&](absl::string_view url, const absl::Cord& payload) {
        if (cur++ != index) {
          return;
        }
        found = true;
        if (out_url_len != nullptr) {
          *out_url_len = url.size();
        }
        if (out_payload_len != nullptr) {
          *out_payload_len = payload.size();
        }
        if (url_dst != nullptr && url_cap >= url.size()) {
          if (!url.empty()) {
            std::memcpy(url_dst, url.data(), url.size());
          }
          if (url_cap > url.size()) {
            url_dst[url.size()] = '\0';
          }
        } else if (url_dst != nullptr) {
          result = WrapStatus(absl::OutOfRangeError("url_dst too small"));
          return;
        }
        if (payload_dst != nullptr && payload_cap >= payload.size()) {
          size_t pos = 0;
          for (const auto chunk : payload.Chunks()) {
            if (!chunk.empty()) {
              std::memcpy(payload_dst + pos, chunk.data(), chunk.size());
              pos += chunk.size();
            }
          }
        } else if (payload_dst != nullptr) {
          result = WrapStatus(absl::OutOfRangeError("payload_dst too small"));
        }
      });
  if (!found) {
    return WrapStatus(absl::OutOfRangeError("payload index out of range"));
  }
  return result;
}

A11_C_API a11_status_t a11_status_clone(const a11_status_t* status) {
  if (status == nullptr || status->_opaque == 0) {
    return A11_STATUS_OK_VALUE;
  }
  return WrapStatus(*Place<absl::Status>(status));
}

A11_C_API void a11_status_destroy(a11_status_t* status) {
  if (status == nullptr || status->_opaque == 0) {
    return;
  }
  Place<absl::Status>(status)->~Status();
  status->_opaque = 0;
  Counters().statuses.fetch_sub(1, std::memory_order_relaxed);
}

A11_C_API a11_status_t a11_owned_string_init(a11_string_view_t src,
                                             a11_owned_string_t* out_str) {
  if (out_str == nullptr) {
    return WrapStatus(absl::InvalidArgumentError("out_str must not be null"));
  }
  InitOwnedString(out_str, std::string(ToStringView(src)));
  return A11_STATUS_OK_VALUE;
}

A11_C_API a11_string_view_t
a11_owned_string_view(const a11_owned_string_t* str) {
  if (str == nullptr || IsZeroed(str)) {
    return {nullptr, 0};
  }
  const auto* s = Place<std::string>(str);
  return {s->data(), s->size()};
}

A11_C_API void a11_owned_string_destroy(a11_owned_string_t* str) {
  if (str == nullptr || IsZeroed(str)) {
    return;
  }
  DestroyIn<std::string>(str);
  Counters().runtime_handles.fetch_sub(1, std::memory_order_relaxed);
}

A11_C_API a11_status_t
a11_format_fiber_report(a11_owned_string_t* out_report) {
  if (out_report == nullptr) {
    return WrapStatus(
        absl::InvalidArgumentError("out_report must not be null"));
  }
  InitOwnedString(out_report, thread::FormatFiberReport());
  return A11_STATUS_OK_VALUE;
}

A11_C_API a11_status_t a11_format_fiber_report_copy(char* dst, size_t cap,
                                                    size_t* out_len) {
  const std::string report = thread::FormatFiberReport();
  return CopyStringToCaller(report, dst, cap, out_len);
}

A11_C_API void a11_set_fiber_watchdog_seconds(uint32_t seconds) {
  if (seconds > 0) {
    thread::InstallFiberWatchdog(absl::Seconds(seconds), false);
  }
}

A11_C_API a11_status_t
a11_get_handle_counters(a11_handle_counters_t* out_counters) {
  if (out_counters == nullptr) {
    return WrapStatus(
        absl::InvalidArgumentError("out_counters must not be null"));
  }
  if (out_counters->struct_size != 0 &&
      out_counters->struct_size < sizeof(a11_handle_counters_t)) {
    return WrapStatus(
        absl::InvalidArgumentError("out_counters->struct_size is too small"));
  }
  const auto& c = Counters();
  out_counters->struct_size =
      static_cast<uint32_t>(sizeof(a11_handle_counters_t));
  out_counters->reserved = 0;
  out_counters->live_statuses = c.statuses.load(std::memory_order_relaxed);
  out_counters->live_buffers = c.buffers.load(std::memory_order_relaxed);
  out_counters->live_futures = c.futures.load(std::memory_order_relaxed);
  out_counters->live_promises = c.promises.load(std::memory_order_relaxed);
  out_counters->live_runtime_handles =
      c.runtime_handles.load(std::memory_order_relaxed);
  return A11_STATUS_OK_VALUE;
}

}  // extern "C"
