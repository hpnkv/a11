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

#ifndef A11_WASM_SHIMS_THREAD_INTERNAL_STRIPED_RW_LOCK_H_
#define A11_WASM_SHIMS_THREAD_INTERNAL_STRIPED_RW_LOCK_H_

#include <cstddef>

#include <absl/base/nullability.h>

// The unthreaded WASM module is entered synchronously on one JS agent.
namespace thread::internal {

class StripedRwLock {
 public:
  StripedRwLock() = default;
  StripedRwLock(const StripedRwLock&) = delete;
  StripedRwLock& operator=(const StripedRwLock&) = delete;

  size_t ReadLock() noexcept { return 0; }
  void ReadUnlock(size_t) noexcept {}
  void WriteLock() noexcept {}
  void WriteUnlock() noexcept {}
};

class StripedReadLockGuard {
 public:
  explicit StripedReadLockGuard(StripedRwLock* absl_nonnull) noexcept {}
  ~StripedReadLockGuard() = default;

  StripedReadLockGuard(const StripedReadLockGuard&) = delete;
  StripedReadLockGuard& operator=(const StripedReadLockGuard&) = delete;
};

class StripedWriteLockGuard {
 public:
  explicit StripedWriteLockGuard(StripedRwLock* absl_nonnull) noexcept {}
  ~StripedWriteLockGuard() = default;

  StripedWriteLockGuard(const StripedWriteLockGuard&) = delete;
  StripedWriteLockGuard& operator=(const StripedWriteLockGuard&) = delete;
};

}  // namespace thread::internal

#endif  // A11_WASM_SHIMS_THREAD_INTERNAL_STRIPED_RW_LOCK_H_
