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

/**
 * @file
 * @brief Administer optional process-lifetime POSIX shared-memory leases.
 *
 * The optional a11::io_shm component supplies a same-user manager for named
 * regions. It unlinks regions after the last lease or disconnected client.
 * Mapped views and administration leases have distinct lifetimes. Callers
 * synchronize interprocess mutation. Manager SIGKILL and reboot have no
 * durable recovery guarantee.
 */

#ifndef A11_IO_SHM_MANAGER_H_
#define A11_IO_SHM_MANAGER_H_

#include <memory>
#include <optional>
#include <string>

#include "a11/factory.h"
#include "a11/io/source.h"

namespace a11::io {
class SharedMemoryClient;

/// A retained writable mapping and one manager lease. Copies share this lease;
/// interprocess mutation requires caller-provided synchronization. The region
/// retains its client connection, and remains mapped until the final copy
/// drops.
class ManagedRegion {
 public:
  ManagedRegion() = default;
  /// Borrows the shared writable mapping, or empty bytes for a default region.
  /// The last retained region copy owns both unmapping and lease release.
  MutableBytes bytes() const;
  /// Borrows the manager-issued name through the retained region's lifetime.
  std::string_view name() const;

 private:
  friend class SharedMemoryClient;
  struct State;

  explicit ManagedRegion(std::shared_ptr<State> state)
      : state_(std::move(state)) {}

  std::shared_ptr<State> state_;
};

/// Optional POSIX named-memory administration client. Calls serialize on one
/// connection, with a bounded transport timeout. Region destruction attempts a
/// release; a failed connection releases every lease at the server. No
/// automatic spawning, retries or global process registry. Use a private
/// manager endpoint. IPC waits can block an OS worker; fiber consumers offload
/// these administration calls to their blocking resources.
class SharedMemoryClient final
    : public std::enable_shared_from_this<SharedMemoryClient>,
      public a11::Factory<SharedMemoryClient> {
  friend class a11::Factory<SharedMemoryClient>;

 public:
  using a11::Factory<SharedMemoryClient>::CreateShared;

  static absl::StatusOr<std::shared_ptr<SharedMemoryClient>> Connect(
      std::string_view endpoint, absl::Duration timeout = absl::Seconds(5));
  ~SharedMemoryClient();
  /// Allocates one logical writable extent and acquires its initial lease.
  /// The server accounts page-rounded bytes against its configured quota.
  absl::StatusOr<ManagedRegion> Create(size_t bytes);
  /// Attach while another client still holds a lease. Only manager-issued
  /// names.
  absl::StatusOr<ManagedRegion> Attach(std::string_view name);

 private:
  friend struct ManagedRegion::State;
  struct Impl;

  struct PendingConnect {
    std::string_view endpoint;
    absl::Duration timeout;
  };

  SharedMemoryClient(std::string_view endpoint, absl::Duration timeout);
  absl::Status Initialize();
  absl::StatusOr<ManagedRegion> Acquire(std::string_view request);
  void Release(std::string_view name);

  std::optional<PendingConnect> pending_;
  std::unique_ptr<Impl> impl_;
};

struct SharedMemoryManagerOptions {
  /// Must name a nonexistent socket in a caller-owned private directory.
  std::string endpoint;
  size_t max_clients = 128;
  size_t max_regions = 4096;
  Offset max_bytes = Offset{64} << 30U;
  /// Idle time with no connected clients; InfiniteDuration keeps serving.
  absl::Duration idle_timeout = absl::Seconds(2);
  Control control = {};
};

/// Serves until idle timeout or cancellation. Releases registered names on
/// exit. Client death releases its leases. SIGKILL of the manager may leave
/// names; this process-lifetime administration service has no durable recovery
/// log.
absl::Status RunSharedMemoryManager(const SharedMemoryManagerOptions& options);

}  // namespace a11::io
#endif  // A11_IO_SHM_MANAGER_H_
