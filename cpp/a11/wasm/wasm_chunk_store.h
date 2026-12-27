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

#ifndef A11_WASM_WASM_CHUNK_STORE_H_
#define A11_WASM_WASM_CHUNK_STORE_H_

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <absl/functional/any_invocable.h>
#include <absl/status/status.h>
#include <absl/status/statusor.h>
#include <absl/time/time.h>

#include "a11/concurrency/future.h"
#include "a11/data/types.h"
#include "a11/stores/chunk_store.h"
#include "a11/stores/local_chunk_store.h"
#include "thread/internal/spinlock.h"

namespace a11::wasm {

// Packed contiguous ChunkStore for sequential simple batches; lazily
// materializes a full LocalChunkStore on any non-trivial or async operation.
class WasmChunkStore final : public stores::ChunkStore {
 public:
  static absl::StatusOr<std::shared_ptr<WasmChunkStore>> CreateShared(
      std::string node_id);

  explicit WasmChunkStore(std::string node_id);
  ~WasmChunkStore() override = default;

  // Fast batch write from native-store binary wire format (after count field).
  // Returns nullopt if the batch requires LocalChunkStore fallback semantics.
  std::optional<absl::Status> TryPutManyPacked(const std::uint8_t* data,
                                               size_t size,
                                               std::uint32_t count,
                                               std::string* out_seqs);

  // Fast batch read straight into native-store binary wire format.
  // Returns nullopt if fallback or async waiting is needed.
  std::optional<absl::Status> TryNextPacked(size_t limit,
                                            std::string* out_batch);

  [[nodiscard]] bool HoldsObjects() const override { return true; }
  [[nodiscard]] bool SupportsSyncFastPath() const override { return true; }
  [[nodiscard]] bool SupportsDirectRead() const override { return true; }

  std::shared_ptr<void> ReadDirect(
      bool ordered, std::uint64_t position,
      absl::AnyInvocable<void(absl::StatusOr<data::NodeFragment>) &&> callback)
      override;
  void CancelDirectRead(const std::shared_ptr<void>& handle) override;

  void SetRetentionPolicy(stores::RetentionPolicy policy) override;
  [[nodiscard]] stores::RetentionPolicy GetRetentionPolicy() const override;
  void ConsumeThrough(std::uint32_t seq) override;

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
  struct Entry {
    std::uint32_t offset = 0;
    std::uint32_t len = 0;
    std::uint32_t mime_idx = 0;
    bool continued = true;
  };

  std::shared_ptr<stores::LocalChunkStore> EnsureFallback();
  std::uint32_t InternMimeLocked(std::string_view mime);

  mutable thread::internal::SpinLock mu_;
  std::string node_id_;
  std::shared_ptr<stores::LocalChunkStore> fallback_;
  std::vector<Entry> entries_;
  std::vector<std::string> mimes_;
  std::string blob_;
  std::uint64_t next_cursor_ = 0;
  bool has_final_ = false;
  std::uint32_t final_seq_ = 0;
};

}  // namespace a11::wasm

#endif  // A11_WASM_WASM_CHUNK_STORE_H_
