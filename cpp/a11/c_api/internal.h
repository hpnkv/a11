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

#ifndef A11_C_API_INTERNAL_H_
#define A11_C_API_INTERNAL_H_

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <new>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

#include <absl/base/nullability.h>
#include <absl/base/optimization.h>
#include <absl/status/status.h>
#include <absl/time/time.h>

#include "a11/c_api/concurrency.h"
#include "a11/c_api/core.h"
#include "a11/concurrency/future.h"

namespace a11::c_api::internal {

// Cache-line-padded handle counters to prevent false sharing across cores.
struct HandleCounters {
  alignas(64) std::atomic<uint64_t> statuses{0};
  alignas(64) std::atomic<uint64_t> buffers{0};
  alignas(64) std::atomic<uint64_t> futures{0};
  alignas(64) std::atomic<uint64_t> promises{0};
  alignas(64) std::atomic<uint64_t> runtime_handles{0};
};

HandleCounters& Counters();

// Placement helpers mapping inline opaque C structs to C++ types with compile-
// time size and alignment verification.
template <typename CppT, typename CT>
inline CppT* absl_nonnull Place(CT* absl_nonnull dst) {
  static_assert(sizeof(CppT) <= sizeof(CT), "C storage too small for C++ type");
  static_assert(alignof(CppT) <= alignof(CT),
                "C storage alignment smaller than C++ type");
  return std::launder(reinterpret_cast<CppT*>(dst));
}

template <typename CppT, typename CT>
inline const CppT* absl_nonnull Place(const CT* absl_nonnull src) {
  static_assert(sizeof(CppT) <= sizeof(CT), "C storage too small for C++ type");
  static_assert(alignof(CppT) <= alignof(CT),
                "C storage alignment smaller than C++ type");
  return std::launder(reinterpret_cast<const CppT*>(src));
}

template <typename CppT, typename CT, typename... Args>
inline CppT* absl_nonnull ConstructIn(CT* absl_nonnull dst, Args&&... args) {
  static_assert(sizeof(CppT) <= sizeof(CT), "C storage too small for C++ type");
  static_assert(alignof(CppT) <= alignof(CT),
                "C storage alignment smaller than C++ type");
  if constexpr (sizeof(CppT) < sizeof(CT)) {
    std::memset(reinterpret_cast<uint8_t*>(dst) + sizeof(CppT), 0,
                sizeof(CT) - sizeof(CppT));
  }
  return ::new (static_cast<void*>(dst)) CppT(std::forward<Args>(args)...);
}

template <typename CppT, typename CT>
inline void DestroyIn(CT* absl_nonnull dst) {
  static_assert(sizeof(CppT) <= sizeof(CT), "C storage too small for C++ type");
  static_assert(alignof(CppT) <= alignof(CT),
                "C storage alignment smaller than C++ type");
  Place<CppT>(dst)->~CppT();
  std::memset(dst, 0, sizeof(CT));
}

template <typename CT>
inline bool IsZeroed(const CT* absl_nullable src) {
  if (ABSL_PREDICT_FALSE(src == nullptr)) {
    return true;
  }
  if constexpr (sizeof(CT) % sizeof(uint64_t) == 0 &&
                alignof(CT) >= alignof(uint64_t)) {
    const auto* words = reinterpret_cast<const uint64_t*>(src);
    uint64_t acc = 0;
    for (size_t i = 0; i < sizeof(CT) / sizeof(uint64_t); ++i) {
      acc |= words[i];
    }
    return acc == 0;
  } else {
    const auto* bytes = reinterpret_cast<const uint8_t*>(src);
    uint8_t acc = 0;
    for (size_t i = 0; i < sizeof(CT); ++i) {
      acc |= bytes[i];
    }
    return acc == 0;
  }
}

// Inline std::shared_ptr<T> helpers for 16-byte handle value types.
template <typename T, typename CT>
inline void InitSharedHandle(
    CT* absl_nonnull dst, std::shared_ptr<T> ptr,
    std::atomic<uint64_t>* absl_nullable counter = nullptr) {
  static_assert(sizeof(std::shared_ptr<T>) == sizeof(CT),
                "Shared handle C storage size mismatch");
  static_assert(alignof(std::shared_ptr<T>) == alignof(CT),
                "Shared handle C storage alignment mismatch");
  ::new (static_cast<void*>(dst)) std::shared_ptr<T>(std::move(ptr));
  if (counter != nullptr) {
    counter->fetch_add(1, std::memory_order_relaxed);
  }
}

template <typename T, typename CT>
inline std::shared_ptr<T>& RefSharedHandle(CT* absl_nonnull src) {
  return *Place<std::shared_ptr<T>>(src);
}

template <typename T, typename CT>
inline const std::shared_ptr<T>& RefSharedHandle(const CT* absl_nonnull src) {
  return *Place<std::shared_ptr<T>>(src);
}

template <typename T, typename CT>
inline void DestroySharedHandle(
    CT* absl_nullable dst,
    std::atomic<uint64_t>* absl_nullable counter = nullptr) {
  if (dst == nullptr || IsZeroed(dst)) {
    return;
  }
  Place<std::shared_ptr<T>>(dst)->~shared_ptr();
  std::memset(dst, 0, sizeof(CT));
  if (counter != nullptr) {
    counter->fetch_sub(1, std::memory_order_relaxed);
  }
}

// Strictly typed inline a11::Future<T> placement helpers so C/C++ type
// mismatches are compile errors.
template <typename T, typename CT>
inline void InitFutureExact(CT* absl_nonnull dst, a11::Future<T> fut) {
  ConstructIn<a11::Future<T>>(dst, std::move(fut));
  Counters().futures.fetch_add(1, std::memory_order_relaxed);
}

template <typename T>
inline a11::Future<a11::Unit> ToUnitFuture(a11::Future<T> fut) {
  if constexpr (std::is_same_v<T, a11::Unit>) {
    return fut;
  } else {
    if (const auto* ready = fut.TryGetReady(); ready != nullptr) {
      if (!ready->ok()) {
        return a11::CompletedFuture<a11::Unit>(ready->status());
      }
      return a11::CompletedFuture<a11::Unit>(a11::Unit{});
    }
    a11::SharedPromise<a11::Unit> prom;
    auto out = prom.future();
    (void)prom.SetCancellationCallback(
        [fut]() mutable { (void)fut.Cancel(); });
    fut.OnReady([prom = std::move(prom)](const absl::StatusOr<T>& res) mutable {
      if (!res.ok()) {
        (void)prom.SetStatus(res.status());
      } else {
        (void)prom.SetValue(a11::Unit{});
      }
    });
    return out;
  }
}

template <typename CT>
inline void InitFuture(CT* absl_nonnull dst, a11::Future<a11::Unit> fut) {
  static_assert(std::is_same_v<CT, a11_future_unit_t>,
                "Future<Unit> must target a11_future_unit_t");
  InitFutureExact<a11::Unit>(dst, std::move(fut));
}

template <typename CT>
inline void InitFuture(CT* absl_nonnull dst, a11::Future<absl::Status> fut) {
  static_assert(std::is_same_v<CT, a11_future_status_t>,
                "Future<Status> must target a11_future_status_t");
  InitFutureExact<absl::Status>(dst, std::move(fut));
}

template <typename CT>
inline void InitFuture(CT* absl_nonnull dst, a11::Future<int64_t> fut) {
  static_assert(std::is_same_v<CT, a11_future_int64_t>,
                "Future<int64_t> must target a11_future_int64_t");
  InitFutureExact<int64_t>(dst, std::move(fut));
}

template <typename T, typename CT>
inline void DestroyFuture(CT* absl_nullable dst) {
  if (dst == nullptr) {
    return;
  }
  DestroyIn<a11::Future<T>>(dst);
  Counters().futures.fetch_sub(1, std::memory_order_relaxed);
}

a11_status_t WrapErrorStatus(absl::Status status);

inline a11_status_t WrapStatus(absl::Status status) {
  if (ABSL_PREDICT_TRUE(status.ok())) {
    return A11_STATUS_OK_VALUE;
  }
  return WrapErrorStatus(std::move(status));
}

inline absl::Status UnwrapStatus(a11_status_t status) {
  if (ABSL_PREDICT_TRUE(status._opaque == 0)) {
    return absl::OkStatus();
  }
  return *Place<absl::Status>(&status);
}

inline absl::Status UnwrapStatusCopy(const a11_status_t* absl_nullable status) {
  if (ABSL_PREDICT_TRUE(status == nullptr || status->_opaque == 0)) {
    return absl::OkStatus();
  }
  return *Place<absl::Status>(status);
}

a11_status_t CopyStringToCaller(std::string_view src, char* absl_nullable dst,
                                size_t cap, size_t* absl_nullable out_len);
void InitOwnedString(a11_owned_string_t* absl_nonnull dst, std::string value);

inline std::string_view ToStringView(a11_string_view_t view) {
  if (view.data == nullptr || view.size == 0) {
    return {};
  }
  return {view.data, view.size};
}

inline absl::Time ToAbslTime(a11_time_t t) {
  if (t.kind == A11_TIME_INFINITE_FUTURE) {
    return absl::InfiniteFuture();
  }
  if (t.kind == A11_TIME_INFINITE_PAST) {
    return absl::InfinitePast();
  }
  return absl::FromUnixNanos(t.unix_nanos);
}

inline a11_time_t FromAbslTime(absl::Time t) {
  a11_time_t out{};
  if (t == absl::InfiniteFuture()) {
    out.kind = A11_TIME_INFINITE_FUTURE;
  } else if (t == absl::InfinitePast()) {
    out.kind = A11_TIME_INFINITE_PAST;
  } else {
    out.kind = A11_TIME_FINITE;
    out.unix_nanos = absl::ToUnixNanos(t);
  }
  return out;
}

inline absl::Duration ToAbslDuration(a11_duration_t d) {
  if (d.kind == A11_TIME_INFINITE_FUTURE) {
    return absl::InfiniteDuration();
  }
  if (d.kind == A11_TIME_INFINITE_PAST) {
    return -absl::InfiniteDuration();
  }
  return absl::Nanoseconds(d.nanos);
}

inline a11_duration_t FromAbslDuration(absl::Duration d) {
  a11_duration_t out{};
  if (d == absl::InfiniteDuration()) {
    out.kind = A11_TIME_INFINITE_FUTURE;
  } else if (d == -absl::InfiniteDuration()) {
    out.kind = A11_TIME_INFINITE_PAST;
  } else {
    out.kind = A11_TIME_FINITE;
    out.nanos = absl::ToInt64Nanoseconds(d);
  }
  return out;
}

}  // namespace a11::c_api::internal

#endif  // A11_C_API_INTERNAL_H_
