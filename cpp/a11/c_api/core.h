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

#ifndef A11_C_API_CORE_H_
#define A11_C_API_CORE_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#if defined(__cplusplus) && defined(__has_include)
#if __has_include("absl/base/nullability.h")
#include "absl/base/nullability.h"
#endif
#endif

#if defined(absl_nonnull)
#define A11_NONNULL absl_nonnull
#define A11_NULLABLE absl_nullable
#define A11_NULLABILITY_UNKNOWN absl_nullability_unknown
#elif defined(__clang__) && defined(__has_feature)
#if __has_feature(nullability)
#define A11_NONNULL _Nonnull
#define A11_NULLABLE _Nullable
#define A11_NULLABILITY_UNKNOWN _Null_unspecified
#else
#define A11_NONNULL
#define A11_NULLABLE
#define A11_NULLABILITY_UNKNOWN
#endif
#else
#define A11_NONNULL
#define A11_NULLABLE
#define A11_NULLABILITY_UNKNOWN
#endif

#if defined(__cplusplus) || \
    (defined(__STDC_VERSION__) && __STDC_VERSION__ >= 202311L)
#define A11_ALIGNAS(n) alignas(n)
#elif defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
#define A11_ALIGNAS(n) _Alignas(n)
#elif defined(__GNUC__) || defined(__clang__)
#define A11_ALIGNAS(n) __attribute__((aligned(n)))
#elif defined(_MSC_VER)
#define A11_ALIGNAS(n) __declspec(align(n))
#else
#define A11_ALIGNAS(n)
#endif

#ifdef __cplusplus
extern "C" {
#endif

#if defined(_WIN32)
#if defined(A11_C_API_BUILDING_SHARED)
#define A11_C_API __declspec(dllexport)
#elif defined(A11_C_API_USING_SHARED)
#define A11_C_API __declspec(dllimport)
#else
#define A11_C_API
#endif
#elif defined(__GNUC__) || defined(__clang__)
#define A11_C_API __attribute__((visibility("default")))
#else
#define A11_C_API
#endif

#define A11_C_ABI_MAJOR 2u
#define A11_C_ABI_MINOR 2u

typedef enum a11_feature_bits {
  A11_FEATURE_NONE = 0,
  A11_FEATURE_FOUNDATIONS = 1ull << 0,
  A11_FEATURE_SEARCH = 1ull << 1,
  A11_FEATURE_SEARCH_GIT = 1ull << 2,
  A11_FEATURE_RUNTIME = 1ull << 3,
  A11_FEATURE_SQLITE = 1ull << 4,
  A11_FEATURE_REDIS = 1ull << 5,
  A11_FEATURE_HTTP = 1ull << 6,
  A11_FEATURE_WEBRTC = 1ull << 7,
  A11_FEATURE_AUDIO = 1ull << 8,
  A11_FEATURE_FLOW_ACTIONS = 1ull << 9,
  A11_FEATURE_OTLP_HTTP = 1ull << 10,
  A11_FEATURE_PROCESS_LOCAL = 1ull << 11,
  A11_FEATURE_IO_SHM = 1ull << 12,
  A11_FEATURE_SHM_WIRE_STREAM = 1ull << 13,
  A11_FEATURE_ZSTD = 1ull << 14,
  A11_FEATURE_SEARCH_ACTIONS = 1ull << 15,
} a11_feature_bits_t;

typedef struct a11_abi_info {
  uint32_t struct_size;
  uint32_t abi_major;
  uint32_t abi_minor;
  uint32_t pointer_size;
  uint64_t features;
  uint64_t page_size;
  const char* A11_NULLABLE version;
  const char* A11_NULLABLE target_os;
  const char* A11_NULLABLE target_arch;
} a11_abi_info_t;

/* Canonical Abseil status codes. */
typedef enum a11_status_code {
  A11_STATUS_OK = 0,
  A11_STATUS_CANCELLED = 1,
  A11_STATUS_UNKNOWN = 2,
  A11_STATUS_INVALID_ARGUMENT = 3,
  A11_STATUS_DEADLINE_EXCEEDED = 4,
  A11_STATUS_NOT_FOUND = 5,
  A11_STATUS_ALREADY_EXISTS = 6,
  A11_STATUS_PERMISSION_DENIED = 7,
  A11_STATUS_RESOURCE_EXHAUSTED = 8,
  A11_STATUS_FAILED_PRECONDITION = 9,
  A11_STATUS_ABORTED = 10,
  A11_STATUS_OUT_OF_RANGE = 11,
  A11_STATUS_UNIMPLEMENTED = 12,
  A11_STATUS_INTERNAL = 13,
  A11_STATUS_UNAVAILABLE = 14,
  A11_STATUS_DATA_LOSS = 15,
  A11_STATUS_UNAUTHENTICATED = 16,
} a11_status_code_t;

typedef struct a11_bytes_view {
  const uint8_t* A11_NULLABLE data;
  size_t size;
} a11_bytes_view_t;

typedef struct a11_string_view {
  const char* A11_NULLABLE data;
  size_t size;
} a11_string_view_t;

typedef struct a11_kv_bytes {
  a11_string_view_t key;
  a11_bytes_view_t value;
} a11_kv_bytes_t;

typedef struct a11_kv_string {
  a11_string_view_t key;
  a11_string_view_t value;
} a11_kv_string_t;

typedef enum a11_time_kind {
  A11_TIME_FINITE = 0,
  A11_TIME_INFINITE_FUTURE = 1,
  A11_TIME_INFINITE_PAST = 2,
} a11_time_kind_t;

typedef struct a11_time {
  int64_t unix_nanos;
  int32_t kind;
  int32_t reserved;
} a11_time_t;

typedef struct a11_duration {
  int64_t nanos;
  int32_t kind;
  int32_t reserved;
} a11_duration_t;

static inline a11_time_t a11_time_infinite_future(void) {
  a11_time_t t = {0, A11_TIME_INFINITE_FUTURE, 0};
  return t;
}

static inline a11_time_t a11_time_from_unix_nanos(int64_t unix_nanos) {
  a11_time_t t = {unix_nanos, A11_TIME_FINITE, 0};
  return t;
}

/*
 * Inline value-type status holding absl::Status directly (zero wrapper heap
 * allocation). _opaque == 0 represents OK and needs no destroy call.
 */
typedef struct a11_status {
  uintptr_t _opaque;
} a11_status_t;

#ifdef __cplusplus
#define A11_STATUS_OK_VALUE (a11_status_t{0})
#else
#define A11_STATUS_OK_VALUE ((a11_status_t){0})
#endif

static inline bool a11_status_is_ok(a11_status_t status) {
  return status._opaque == 0;
}

/* Inline value-type owned string holding std::string directly. */
typedef struct a11_owned_string {
  A11_ALIGNAS(8) uint8_t _opaque[32];
} a11_owned_string_t;

/* Queries ABI version, page size, build capabilities, and target metadata. */
A11_C_API a11_status_t
a11_query_abi_info(a11_abi_info_t* A11_NONNULL out_info);

/* Constructs a by-value status. Returns OK (rep == 0) when code == 0. */
A11_C_API a11_status_t a11_status_make(int32_t code, a11_string_view_t message);

/* Constructs a by-value status carrying a structured detail payload. */
A11_C_API a11_status_t a11_status_make_with_payload(
    int32_t code, a11_string_view_t message, a11_string_view_t type_url,
    a11_bytes_view_t payload);

A11_C_API int32_t a11_status_code(a11_status_t status);
A11_C_API a11_string_view_t
a11_status_message(const a11_status_t* A11_NULLABLE status);
A11_C_API size_t
a11_status_payload_count(const a11_status_t* A11_NULLABLE status);

/*
 * Copies payload metadata/bytes at `index` into caller-provided buffers.
 * Writes required sizes to *out_url_len and *out_payload_len even if dst is
 * NULL or smaller than required.
 */
A11_C_API a11_status_t a11_status_copy_payload_at(
    const a11_status_t* A11_NONNULL status, size_t index,
    char* A11_NULLABLE url_dst, size_t url_cap,
    size_t* A11_NULLABLE out_url_len, uint8_t* A11_NULLABLE payload_dst,
    size_t payload_cap, size_t* A11_NULLABLE out_payload_len);

A11_C_API a11_status_t
a11_status_clone(const a11_status_t* A11_NULLABLE status);
A11_C_API void a11_status_destroy(a11_status_t* A11_NULLABLE status);

/* Owned string value helpers. */
A11_C_API a11_status_t a11_owned_string_init(
    a11_string_view_t src, a11_owned_string_t* A11_NONNULL out_str);
A11_C_API a11_string_view_t
a11_owned_string_view(const a11_owned_string_t* A11_NULLABLE str);
A11_C_API void a11_owned_string_destroy(a11_owned_string_t* A11_NULLABLE str);

/* Captures the live parked-fiber introspection report into caller storage. */
A11_C_API a11_status_t
a11_format_fiber_report(a11_owned_string_t* A11_NONNULL out_report);
A11_C_API a11_status_t a11_format_fiber_report_copy(
    char* A11_NULLABLE dst, size_t cap, size_t* A11_NULLABLE out_len);

/* Enables or disables the fiber stall watchdog (0 disables). */
A11_C_API void a11_set_fiber_watchdog_seconds(uint32_t seconds);

/* Returns live C ABI handle counts for leak verification. */
typedef struct a11_handle_counters {
  uint32_t struct_size;
  uint32_t reserved;
  uint64_t live_statuses;
  uint64_t live_buffers;
  uint64_t live_futures;
  uint64_t live_promises;
  uint64_t live_runtime_handles;
} a11_handle_counters_t;

A11_C_API a11_status_t
a11_get_handle_counters(a11_handle_counters_t* A11_NONNULL out_counters);

#ifdef __cplusplus
}  // extern "C"
#endif

#endif  // A11_C_API_CORE_H_
