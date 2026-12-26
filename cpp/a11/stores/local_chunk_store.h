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
 * @brief
 *   The default in-memory ChunkStore implementation, whose state and
 *   synchronization live in C++.
 */

#ifndef A11_STORES_LOCAL_CHUNK_STORE_H_
#define A11_STORES_LOCAL_CHUNK_STORE_H_

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include <absl/base/nullability.h>
#include <absl/base/thread_annotations.h>
#include <absl/container/btree_map.h>
#include <absl/container/flat_hash_map.h>
#include <absl/container/inlined_vector.h>
#include <absl/status/status.h>
#include <absl/status/statusor.h>
#include <absl/time/time.h>

#include "a11/concurrency/future.h"
#include "a11/data/types.h"
#include "a11/factory.h"
#include "a11/stores/chunk_store.h"
#include "thread/boost_primitives.h"
#include "thread/executor.h"

namespace a11::stores {

/**
 * @brief
 *   The default in-memory ChunkStore: all reads and writes stay in local
 *   process memory.
 *
 * This is the store an agent uses when it runs in a single process. It
 * implements the full ChunkStore contract -- reads and writes still return
 * awaitables -- so it composes with the same async reader and writer as
 * remote stores. All fragment state and synchronization live directly inside
 * the instance; instances are created through CreateShared() in a single
 * allocation.
 */
class LocalChunkStore final
    : public ChunkStore,
      public std::enable_shared_from_this<LocalChunkStore>,
      public a11::Factory<LocalChunkStore> {
  friend class a11::Factory<LocalChunkStore>;

 private:
  struct PrivateTag {};

 public:
  static absl::StatusOr<std::shared_ptr<LocalChunkStore>> CreateShared(
      std::string node_id);
  /// Create a store for an already-validated node_id without re-validating.
  static std::shared_ptr<LocalChunkStore> CreateSharedValidated(
      std::string node_id);

  LocalChunkStore(PrivateTag, std::string node_id);
  ~LocalChunkStore() override = default;

  /// Borrowed view of the immutable node identifier (valid for store lifetime).
  [[nodiscard]] std::string_view id_view() const { return node_id_; }

  using ChunkStore::CloseWritesWithStatus;
  using ChunkStore::Get;
  using ChunkStore::GetByArrivalOrder;
  using ChunkStore::Next;

  /// Yes: this store hands back what it was given, in the same process, so a
  /// value never has to become bytes to be kept here. The reason the local fast
  /// path exists at all.
  [[nodiscard]] bool HoldsObjects() const override { return true; }

  [[nodiscard]] bool SupportsSyncFastPath() const override { return true; }

  std::optional<absl::StatusOr<data::NodeFragment>> TryGetSync(
      std::uint32_t seq) override;
  std::optional<absl::StatusOr<data::NodeFragment>> TryGetByArrivalOrderSync(
      std::uint64_t arrival_order) override;
  std::optional<absl::StatusOr<std::uint32_t>> TryPutSync(
      data::NodeFragment* absl_nonnull fragment) override;
  std::optional<absl::StatusOr<std::vector<std::uint32_t>>> TryPutManySync(
      std::vector<data::NodeFragment>* absl_nonnull fragments) override;
  std::optional<absl::StatusOr<absl::Status>> TryCloseWritesWithStatusSync(
      const absl::Status& status,
      bool return_status_if_already_closed) override;
  std::optional<absl::StatusOr<std::optional<std::uint32_t>>>
  TryGetFinalSeqSync() override;
  std::optional<std::optional<absl::Status>> TryGetWriteStatusSync()
      const override;

  // In-memory implementations of the ChunkStore contract; see chunk_store.h
  // for the semantics of each method.
  a11::Future<data::NodeFragment> Get(std::uint32_t seq,
                                      absl::Time deadline) override;
  a11::Future<data::NodeFragment> GetByArrivalOrder(
      std::uint64_t arrival_order, absl::Time deadline) override;
  a11::Future<std::vector<std::optional<data::NodeFragment>>> Next(
      absl::Time deadline, size_t limit) override;

  a11::Future<std::uint32_t> Put(data::NodeFragment fragment) override;
  a11::Future<std::vector<std::uint32_t>> PutMany(
      std::vector<data::NodeFragment> fragments) override;
  a11::Future<data::NodeFragment> ClearData(std::uint32_t seq) override;
  a11::Future<data::NodeFragment> ForgetData(std::uint32_t seq) override;
  a11::Future<std::uint32_t> GetSeqForArrivalOrder(
      std::uint64_t arrival_order) override;
  a11::Future<std::optional<std::uint32_t>> GetFinalSeq() override;
  a11::Future<std::optional<absl::Status>> GetWriteStatus() override;
  a11::Future<absl::Status> CloseWritesWithStatus(
      absl::Status status, bool return_status_if_already_closed) override;
  a11::Future<size_t> Size() override;
  absl::StatusOr<std::string> GetId() const override;

 private:
  static constexpr std::uint32_t kInlineSlots = 2;

  enum class ReadKind { kSequence, kArrivalOrder };
  using Payload = std::variant<data::Chunk, data::NodeRef>;

  struct ArrivalRun {
    std::uint64_t first_arrival = 0;
    std::uint32_t first_seq = 0;
    std::uint64_t length = 0;
  };

  struct ClearedRun {
    std::uint32_t last_seq = 0;
    Payload payload{};
  };

  struct ReadRequest {
    ReadRequest(ReadKind read_kind, std::uint64_t read_value)
        : kind(read_kind), value(read_value) {}

    [[nodiscard]] bool TryClaim() {
      return !completed.exchange(true, std::memory_order_acq_rel);
    }

    ReadKind kind;
    std::uint64_t value;
    std::atomic<bool> completed = false;
    a11::Promise<data::NodeFragment> promise;
    // Guarded by LocalChunkStore::mu_ while the store is alive.
    thread::Timer timeout_timer;
  };

  struct ReadCompletion {
    std::shared_ptr<ReadRequest> request;
    absl::StatusOr<data::NodeFragment> result;
    thread::Timer timeout_timer;
  };

  explicit LocalChunkStore(std::string node_id);
  absl::Status Initialize();

  Payload* absl_nullable FindLivePayloadLocked(std::uint32_t seq)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_);
  const Payload* absl_nullable FindLivePayloadLocked(std::uint32_t seq) const
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_);
  const Payload* absl_nullable FindPayloadLocked(std::uint32_t seq) const
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_);
  void StoreLivePayloadLocked(std::uint32_t seq, Payload payload)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_);
  void EraseLivePayloadLocked(std::uint32_t seq)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_);
  std::optional<std::uint32_t> SequenceForArrivalLocked(
      std::uint64_t arrival) const ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_);
  void AppendArrivalLocked(std::uint32_t seq)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_);
  void RememberClearedLocked(std::uint32_t seq,
                             const std::optional<data::ChunkMetadata>& metadata)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_);
  std::optional<absl::StatusOr<data::NodeFragment>> LookupReadLocked(
      ReadKind kind, std::uint64_t value) const
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_);
  void CollectReadsLocked(
      absl::InlinedVector<ReadCompletion, 2>* absl_nonnull completions)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_);
  void RemoveRead(ReadRequest* absl_nonnull request);
  static void CompleteReads(absl::InlinedVector<ReadCompletion, 2> completions);

  a11::Future<data::NodeFragment> Read(ReadKind kind, std::uint64_t value,
                                       absl::Time deadline);
  std::optional<absl::Status> CollectNextLocked(
      std::vector<std::optional<data::NodeFragment>>* absl_nonnull fragments,
      size_t limit) ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_);
  absl::StatusOr<std::uint32_t> PutOneSync(data::NodeFragment fragment);
  absl::StatusOr<std::vector<std::uint32_t>> PutManySync(
      std::vector<data::NodeFragment> fragments);
  absl::StatusOr<absl::Status> CloseWritesSync(
      absl::Status status, bool return_status_if_already_closed);

  mutable thread::Mutex mu_;
  const std::string node_id_;
  std::array<std::optional<Payload>, kInlineSlots> inline_chunks_
      ABSL_GUARDED_BY(mu_);
  absl::InlinedVector<ArrivalRun, 1> arrival_runs_ ABSL_GUARDED_BY(mu_);
  absl::btree_map<std::uint32_t, ClearedRun> cleared_runs_ ABSL_GUARDED_BY(mu_);
  absl::flat_hash_map<std::uint32_t, Payload> chunks_ ABSL_GUARDED_BY(mu_);
  std::optional<std::uint32_t> highest_seq_ ABSL_GUARDED_BY(mu_);
  std::optional<std::uint32_t> final_seq_ ABSL_GUARDED_BY(mu_);
  std::uint64_t total_chunks_put_ ABSL_GUARDED_BY(mu_) = 0;
  std::uint64_t total_chunks_read_ ABSL_GUARDED_BY(mu_) = 0;
  std::uint64_t forgotten_before_ ABSL_GUARDED_BY(mu_) = 0;
  std::optional<absl::Status> status_ ABSL_GUARDED_BY(mu_);
  std::vector<std::shared_ptr<ReadRequest>> pending_reads_ ABSL_GUARDED_BY(mu_);
  thread::CondVar changed_cv_;
};

}  // namespace a11::stores

#endif  // A11_STORES_LOCAL_CHUNK_STORE_H_
