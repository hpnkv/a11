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
#include <absl/container/inlined_vector.h>
#include <absl/functional/any_invocable.h>
#include <absl/status/status.h>
#include <absl/status/statusor.h>
#include <absl/time/time.h>

#include "a11/concurrency/future.h"
#include "a11/data/types.h"
#include "a11/factory.h"
#include "a11/stores/chunk_store.h"
#include "thread/executor.h"
#include "thread/internal/spinlock.h"

namespace a11::stores {

/**
 * @brief
 *   The default in-memory ChunkStore: all reads and writes stay in local
 *   process memory.
 *
 * This is the store an agent uses when it runs in a single process. It
 * implements the full ChunkStore contract -- reads and writes still return
 * awaitables -- so it composes with the same async reader and writer as
 * remote stores. Unary streams stay completely inline with zero secondary
 * allocations; multi-chunk, out-of-order, cleared, and blocking-waiter state is
 * lazily allocated on demand.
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
  ~LocalChunkStore() override;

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

  [[nodiscard]] bool SupportsDirectRead() const override { return true; }

  std::shared_ptr<void> ReadDirect(
      bool ordered, std::uint64_t position,
      absl::AnyInvocable<void(absl::StatusOr<data::NodeFragment>) &&> callback)
      override;
  void CancelDirectRead(const std::shared_ptr<void>& handle) override;

  void SetRetentionPolicy(RetentionPolicy policy) override;
  [[nodiscard]] RetentionPolicy GetRetentionPolicy() const override;
  void ConsumeThrough(std::uint32_t seq) override;

  /// Number of live (unconsumed, uncleared) fragment payloads currently held
  /// in memory. Under RetentionPolicy::kConsumeOnce this stays bounded by the
  /// unread in-flight window.
  [[nodiscard]] size_t LivePayloadCount() const;

  std::optional<absl::StatusOr<data::NodeFragment>> TryGetSync(
      std::uint32_t seq) override;
  std::optional<absl::StatusOr<data::NodeFragment>> TryGetByArrivalOrderSync(
      std::uint64_t arrival_order) override;
  std::optional<absl::StatusOr<std::uint32_t>> TryPutSync(
      data::NodeFragment* absl_nonnull fragment) override;
  std::optional<absl::StatusOr<std::uint32_t>> TryPutSyncValidated(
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
  static constexpr std::uint32_t kInlineSlots = 1;
  static constexpr std::uint16_t kHasHighestSeq = 1U << 0;
  static constexpr std::uint16_t kHasFinalSeq = 1U << 1;
  static constexpr std::uint16_t kHasStatus = 1U << 2;
  static constexpr std::uint16_t kSequentialArrivals = 1U << 3;

  enum class ReadKind { kSequence, kArrivalOrder };
  using Payload =
      std::variant<std::monostate, data::Chunk, std::unique_ptr<data::NodeRef>>;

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
    using DirectCallback =
        absl::AnyInvocable<void(absl::StatusOr<data::NodeFragment>) &&>;

    ReadRequest(ReadKind read_kind, std::uint64_t read_value)
        : kind(read_kind),
          value(read_value),
          sink(std::in_place_type<a11::Promise<data::NodeFragment>>) {}

    ReadRequest(ReadKind read_kind, std::uint64_t read_value,
                DirectCallback callback)
        : kind(read_kind),
          value(read_value),
          sink(std::in_place_type<DirectCallback>, std::move(callback)) {}

    [[nodiscard]] bool TryClaim() {
      return !completed.exchange(true, std::memory_order_acq_rel);
    }

    void Deliver(absl::StatusOr<data::NodeFragment> result) {
      if (auto* promise = std::get_if<a11::Promise<data::NodeFragment>>(&sink);
          promise != nullptr) {
        promise->SetResult(std::move(result)).IgnoreError();
      } else if (auto* cb = std::get_if<DirectCallback>(&sink);
                 cb != nullptr && *cb != nullptr) {
        std::move (*cb)(std::move(result));
      }
    }

    ReadKind kind;
    std::uint64_t value;
    std::atomic<bool> completed = false;
    std::variant<a11::Promise<data::NodeFragment>, DirectCallback> sink;
    // Guarded by LocalChunkStore::mu_ while the store is alive.
    thread::Timer timeout_timer;
  };

  struct ReadCompletion {
    std::shared_ptr<ReadRequest> request;
    absl::StatusOr<data::NodeFragment> result;
    thread::Timer timeout_timer;
  };

  struct NextRequest {
    NextRequest(size_t read_limit,
                std::vector<std::optional<data::NodeFragment>> partial)
        : limit(read_limit), fragments(std::move(partial)) {}

    [[nodiscard]] bool TryClaim() {
      return !completed.exchange(true, std::memory_order_acq_rel);
    }

    size_t limit;
    std::atomic<bool> completed = false;
    // Guarded by LocalChunkStore::mu_ while the store is alive.
    std::vector<std::optional<data::NodeFragment>> fragments;
    a11::Promise<std::vector<std::optional<data::NodeFragment>>> promise;
    // Guarded by LocalChunkStore::mu_ while the store is alive.
    thread::Timer timeout_timer;
  };

  struct NextCompletion {
    std::shared_ptr<NextRequest> request;
    absl::StatusOr<std::vector<std::optional<data::NodeFragment>>> result;
    thread::Timer timeout_timer;
  };

  struct ColdState;

  explicit LocalChunkStore(std::string node_id);
  absl::Status Initialize();

  ColdState* absl_nonnull EnsureColdLocked() ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_);

  [[nodiscard]] bool HasHighestSeqLocked() const
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
    return (flags_ & kHasHighestSeq) != 0;
  }

  [[nodiscard]] bool HasFinalSeqLocked() const
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
    return (flags_ & kHasFinalSeq) != 0;
  }

  [[nodiscard]] bool HasStatusLocked() const
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
    return (flags_ & kHasStatus) != 0;
  }

  [[nodiscard]] bool IsSequentialArrivalsLocked() const
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
    return (flags_ & kSequentialArrivals) != 0;
  }

  [[nodiscard]] std::optional<std::uint32_t> FinalSeqLocked() const
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
    return HasFinalSeqLocked() ? std::optional<std::uint32_t>(final_seq_)
                               : std::nullopt;
  }

  [[nodiscard]] std::optional<absl::Status> StatusLocked() const
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_) {
    return HasStatusLocked() ? std::optional<absl::Status>(status_)
                             : std::nullopt;
  }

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
  void MaybeCompactChunksLocked() ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_);
  bool ConsumeThroughLocked(
      std::uint32_t seq, absl::InlinedVector<Payload, 8>* absl_nonnull dropped)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_);
  std::optional<std::uint32_t> SequenceForArrivalLocked(
      std::uint64_t arrival) const ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_);
  void AppendArrivalLocked(std::uint32_t seq)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_);
  void RememberClearedLocked(
      std::uint32_t seq,
      const data::BoxedOptional<data::ChunkMetadata>& metadata)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_);
  std::optional<absl::StatusOr<data::NodeFragment>> LookupReadLocked(
      ReadKind kind, std::uint64_t value) const
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_);
  void CollectReadsLocked(
      absl::InlinedVector<ReadCompletion, 2>* absl_nonnull completions)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_);
  void CollectWaitersLocked(
      absl::InlinedVector<ReadCompletion, 2>* absl_nonnull read_completions,
      absl::InlinedVector<NextCompletion, 2>* absl_nonnull next_completions,
      absl::InlinedVector<Payload, 8>* absl_nonnull dropped)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_);
  void RemoveRead(ReadRequest* absl_nonnull request);
  void FinishNextOnCancelOrTimeout(const std::shared_ptr<NextRequest>& request,
                                   bool is_timeout);
  static void CompleteReads(absl::InlinedVector<ReadCompletion, 2> completions);
  static void CompleteNexts(absl::InlinedVector<NextCompletion, 2> completions);

  a11::Future<data::NodeFragment> Read(ReadKind kind, std::uint64_t value,
                                       absl::Time deadline);
  std::optional<absl::Status> CollectNextLocked(
      std::vector<std::optional<data::NodeFragment>>* absl_nonnull fragments,
      size_t limit) ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu_);
  absl::StatusOr<std::uint32_t> PutOneSync(data::NodeFragment fragment,
                                           bool already_validated = false);
  absl::StatusOr<std::vector<std::uint32_t>> PutManySync(
      std::vector<data::NodeFragment> fragments);
  absl::StatusOr<absl::Status> CloseWritesSync(
      absl::Status status, bool return_status_if_already_closed);

  const std::string node_id_;
  Payload inline_chunk_ ABSL_GUARDED_BY(mu_);
  std::unique_ptr<ColdState> cold_ ABSL_GUARDED_BY(mu_);
  std::uint64_t total_chunks_put_ ABSL_GUARDED_BY(mu_) = 0;
  std::uint64_t total_chunks_read_ ABSL_GUARDED_BY(mu_) = 0;
  std::uint64_t forgotten_before_ ABSL_GUARDED_BY(mu_) = 0;
  absl::Status status_ ABSL_GUARDED_BY(mu_) = absl::OkStatus();
  std::uint32_t highest_seq_ ABSL_GUARDED_BY(mu_) = 0;
  std::uint32_t final_seq_ ABSL_GUARDED_BY(mu_) = 0;
  mutable thread::internal::SpinLock mu_;
  std::uint16_t flags_ ABSL_GUARDED_BY(mu_) = kSequentialArrivals;
  std::atomic<std::uint8_t> retention_policy_{
      static_cast<std::uint8_t>(RetentionPolicy::kReplayable)};
};

}  // namespace a11::stores

#endif  // A11_STORES_LOCAL_CHUNK_STORE_H_
