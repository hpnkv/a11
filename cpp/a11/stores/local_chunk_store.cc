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

#include "a11/stores/local_chunk_store.h"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include <absl/container/btree_map.h>
#include <absl/container/flat_hash_map.h>
#include <absl/container/flat_hash_set.h>
#include <absl/container/inlined_vector.h>
#include <absl/status/status.h>
#include <absl/status/status_macros.h>
#include <absl/status/statusor.h>
#include <absl/strings/str_cat.h>
#include <absl/time/time.h>

#include "a11/concurrency/future.h"
#include "a11/data/types.h"
#include "a11/stores/chunk_store.h"
#include "thread/executor.h"
#include "thread/internal/spinlock.h"

namespace a11::stores {
namespace {

using StoredPayload =
    std::variant<std::monostate, data::Chunk, std::unique_ptr<data::NodeRef>>;

bool HasPayload(const StoredPayload& payload) {
  return !std::holds_alternative<std::monostate>(payload);
}

StoredPayload WrapPayload(std::variant<data::Chunk, data::NodeRef> data) {
  if (auto* chunk = std::get_if<data::Chunk>(&data)) {
    return StoredPayload(std::in_place_type<data::Chunk>, std::move(*chunk));
  }
  return StoredPayload(std::in_place_type<std::unique_ptr<data::NodeRef>>,
                       std::make_unique<data::NodeRef>(
                           std::get<data::NodeRef>(std::move(data))));
}

std::variant<data::Chunk, data::NodeRef> CopyPayloadOut(
    const StoredPayload& payload) {
  if (const auto* chunk = std::get_if<data::Chunk>(&payload)) {
    return *chunk;
  }
  return *std::get<std::unique_ptr<data::NodeRef>>(payload);
}

std::variant<data::Chunk, data::NodeRef> MovePayloadOut(StoredPayload payload) {
  if (auto* chunk = std::get_if<data::Chunk>(&payload)) {
    return std::move(*chunk);
  }
  return std::move(*std::get<std::unique_ptr<data::NodeRef>>(payload));
}

std::optional<std::uint32_t> LastDeliveredSeq(
    const std::vector<std::optional<data::NodeFragment>>& fragments) {
  for (auto it = fragments.rbegin(); it != fragments.rend(); ++it) {
    if (it->has_value() && (*it)->seq.has_value()) {
      return (*it)->seq;
    }
  }
  return std::nullopt;
}

}  // namespace

struct LocalChunkStore::ColdState {
  absl::flat_hash_map<std::uint32_t, Payload> chunks;
  absl::btree_map<std::uint32_t, ClearedRun> cleared_runs;
  std::vector<ArrivalRun> arrival_runs;
  std::vector<std::shared_ptr<ReadRequest>> pending_reads;
  std::vector<std::shared_ptr<NextRequest>> pending_next;
  std::uint64_t compacted_arrivals_before = 0;
};

absl::StatusOr<std::shared_ptr<LocalChunkStore>> LocalChunkStore::CreateShared(
    std::string node_id) {
  ABSL_RETURN_IF_ERROR(data::ValidateName(node_id));
  return std::make_shared<LocalChunkStore>(PrivateTag{}, std::move(node_id));
}

std::shared_ptr<LocalChunkStore> LocalChunkStore::CreateSharedValidated(
    std::string node_id) {
  return std::make_shared<LocalChunkStore>(PrivateTag{}, std::move(node_id));
}

LocalChunkStore::LocalChunkStore(PrivateTag, std::string node_id)
    : node_id_(std::move(node_id)) {}

LocalChunkStore::LocalChunkStore(std::string node_id)
    : node_id_(std::move(node_id)) {}

LocalChunkStore::~LocalChunkStore() = default;

absl::Status LocalChunkStore::Initialize() {
  return data::ValidateName(node_id_);
}

LocalChunkStore::ColdState* absl_nonnull LocalChunkStore::EnsureColdLocked() {
  if (cold_ == nullptr) {
    cold_ = std::make_unique<ColdState>();
  }
  return cold_.get();
}

LocalChunkStore::Payload* absl_nullable LocalChunkStore::FindLivePayloadLocked(
    std::uint32_t seq) {
  if (seq < kInlineSlots) {
    return HasPayload(inline_chunk_) ? &inline_chunk_ : nullptr;
  }
  if (cold_ == nullptr) {
    return nullptr;
  }
  const auto live = cold_->chunks.find(seq);
  return live != cold_->chunks.end() ? &live->second : nullptr;
}

const LocalChunkStore::Payload* absl_nullable
LocalChunkStore::FindLivePayloadLocked(std::uint32_t seq) const {
  if (seq < kInlineSlots) {
    return HasPayload(inline_chunk_) ? &inline_chunk_ : nullptr;
  }
  if (cold_ == nullptr) {
    return nullptr;
  }
  const auto live = cold_->chunks.find(seq);
  return live != cold_->chunks.end() ? &live->second : nullptr;
}

const LocalChunkStore::Payload* absl_nullable
LocalChunkStore::FindPayloadLocked(std::uint32_t seq) const {
  if (const Payload* live = FindLivePayloadLocked(seq); live != nullptr) {
    return live;
  }
  if (cold_ == nullptr || cold_->cleared_runs.empty()) {
    return nullptr;
  }
  auto cleared = cold_->cleared_runs.upper_bound(seq);
  if (cleared == cold_->cleared_runs.begin()) {
    return nullptr;
  }
  --cleared;
  return seq <= cleared->second.last_seq ? &cleared->second.payload : nullptr;
}

void LocalChunkStore::StoreLivePayloadLocked(std::uint32_t seq,
                                             Payload payload) {
  if (seq < kInlineSlots) {
    inline_chunk_ = std::move(payload);
  } else {
    EnsureColdLocked()->chunks.emplace(seq, std::move(payload));
  }
}

void LocalChunkStore::EraseLivePayloadLocked(std::uint32_t seq) {
  if (seq < kInlineSlots) {
    inline_chunk_.emplace<std::monostate>();
  } else if (cold_ != nullptr) {
    cold_->chunks.erase(seq);
  }
}

void LocalChunkStore::MaybeCompactChunksLocked() {
  if (cold_ == nullptr) {
    return;
  }
  constexpr size_t kCompactBucketThreshold = 256;
  if (cold_->chunks.empty()) {
    if (cold_->chunks.capacity() > kCompactBucketThreshold) {
      absl::flat_hash_map<std::uint32_t, Payload>().swap(cold_->chunks);
    }
    return;
  }
  if (cold_->chunks.capacity() > kCompactBucketThreshold &&
      cold_->chunks.size() * 8 < cold_->chunks.capacity()) {
    cold_->chunks.rehash(0);
  }
}

bool LocalChunkStore::ConsumeThroughLocked(
    std::uint32_t seq, absl::InlinedVector<Payload, 8>* absl_nonnull dropped) {
  const std::uint64_t new_forgotten_before =
      static_cast<std::uint64_t>(seq) + 1;
  if (new_forgotten_before <= forgotten_before_) {
    return false;
  }
  const std::uint64_t old_forgotten_before = forgotten_before_;
  forgotten_before_ = new_forgotten_before;

  // Release inline slot 0 if covered by [old_forgotten_before,
  // new_forgotten_before).
  if (old_forgotten_before < kInlineSlots &&
      new_forgotten_before > old_forgotten_before &&
      HasPayload(inline_chunk_)) {
    dropped->push_back(std::move(inline_chunk_));
    inline_chunk_.emplace<std::monostate>();
  }

  if (cold_ == nullptr) {
    return true;
  }

  // Release overflow live payloads in [range_start, new_forgotten_before).
  const std::uint64_t range_start =
      std::max<std::uint64_t>(old_forgotten_before, kInlineSlots);
  if (!cold_->chunks.empty() && new_forgotten_before > range_start) {
    const std::uint64_t range_count = new_forgotten_before - range_start;
    if (range_count <= cold_->chunks.size() * 2) {
      for (std::uint64_t cursor = range_start; cursor < new_forgotten_before;
           ++cursor) {
        const auto live =
            cold_->chunks.find(static_cast<std::uint32_t>(cursor));
        if (live != cold_->chunks.end()) {
          dropped->push_back(std::move(live->second));
          cold_->chunks.erase(live);
        }
      }
    } else {
      for (auto it = cold_->chunks.begin(); it != cold_->chunks.end();) {
        if (it->first < new_forgotten_before) {
          dropped->push_back(std::move(it->second));
          cold_->chunks.erase(it++);
        } else {
          ++it;
        }
      }
    }
    MaybeCompactChunksLocked();
  }

  // Prune any cleared_runs covered by [0, new_forgotten_before).
  while (!cold_->cleared_runs.empty()) {
    auto first = cold_->cleared_runs.begin();
    if (first->first >= new_forgotten_before) {
      break;
    }
    if (first->second.last_seq < new_forgotten_before) {
      cold_->cleared_runs.erase(first);
    } else {
      ClearedRun remaining = std::move(first->second);
      cold_->cleared_runs.erase(first);
      cold_->cleared_runs.emplace(
          static_cast<std::uint32_t>(new_forgotten_before),
          std::move(remaining));
      break;
    }
  }

  // Compact out-of-order prefix arrival_runs whose sequences are all
  // forgotten. Sequential streams never allocate arrival_runs.
  if (cold_->arrival_runs.size() > 1) {
    size_t consumed_prefix = 0;
    while (consumed_prefix < cold_->arrival_runs.size()) {
      const ArrivalRun& run = cold_->arrival_runs[consumed_prefix];
      if (static_cast<std::uint64_t>(run.first_seq) + run.length >
          new_forgotten_before) {
        break;
      }
      cold_->compacted_arrivals_before = run.first_arrival + run.length;
      ++consumed_prefix;
    }
    if (consumed_prefix > 0) {
      cold_->arrival_runs.erase(
          cold_->arrival_runs.begin(),
          cold_->arrival_runs.begin() +
              static_cast<std::ptrdiff_t>(consumed_prefix));
      if (cold_->arrival_runs.empty() && cold_->arrival_runs.capacity() > 64) {
        std::vector<ArrivalRun>().swap(cold_->arrival_runs);
      }
    }
  }
  return true;
}

void LocalChunkStore::SetRetentionPolicy(RetentionPolicy policy) {
  thread::internal::SpinLockGuard lock(&mu_);
  retention_policy_.store(static_cast<std::uint8_t>(policy),
                          std::memory_order_release);
}

RetentionPolicy LocalChunkStore::GetRetentionPolicy() const {
  return static_cast<RetentionPolicy>(
      retention_policy_.load(std::memory_order_acquire));
}

void LocalChunkStore::ConsumeThrough(std::uint32_t seq) {
  if (GetRetentionPolicy() != RetentionPolicy::kConsumeOnce) {
    return;
  }
  absl::InlinedVector<Payload, 8> dropped;
  absl::InlinedVector<ReadCompletion, 2> read_completions;
  absl::InlinedVector<NextCompletion, 2> next_completions;
  {
    thread::internal::SpinLockGuard lock(&mu_);
    if (GetRetentionPolicy() != RetentionPolicy::kConsumeOnce) {
      return;
    }
    if (ConsumeThroughLocked(seq, &dropped)) {
      CollectWaitersLocked(&read_completions, &next_completions, &dropped);
    }
  }
  // Destroy dropped payloads and complete woken waiters outside `mu_`.
  dropped.clear();
  if (!read_completions.empty()) {
    CompleteReads(std::move(read_completions));
  }
  if (!next_completions.empty()) {
    CompleteNexts(std::move(next_completions));
  }
}

size_t LocalChunkStore::LivePayloadCount() const {
  thread::internal::SpinLockGuard lock(&mu_);
  size_t count = HasPayload(inline_chunk_) ? 1 : 0;
  if (cold_ != nullptr) {
    count += cold_->chunks.size();
  }
  return count;
}

std::optional<std::uint32_t> LocalChunkStore::SequenceForArrivalLocked(
    std::uint64_t arrival) const {
  if (IsSequentialArrivalsLocked()) {
    return arrival < total_chunks_put_
               ? std::optional<std::uint32_t>(
                     static_cast<std::uint32_t>(arrival))
               : std::nullopt;
  }
  if (cold_ == nullptr || cold_->arrival_runs.empty()) {
    return std::nullopt;
  }
  auto run = std::upper_bound(
      cold_->arrival_runs.begin(), cold_->arrival_runs.end(), arrival,
      [](std::uint64_t value, const ArrivalRun& candidate) {
        return value < candidate.first_arrival;
      });
  if (run == cold_->arrival_runs.begin()) {
    return std::nullopt;
  }
  --run;
  const std::uint64_t offset = arrival - run->first_arrival;
  if (offset >= run->length) {
    return std::nullopt;
  }
  return static_cast<std::uint32_t>(run->first_seq + offset);
}

void LocalChunkStore::AppendArrivalLocked(std::uint32_t seq) {
  if (IsSequentialArrivalsLocked()) {
    if (static_cast<std::uint64_t>(seq) == total_chunks_put_) {
      ++total_chunks_put_;
      highest_seq_ = seq;
      flags_ |= kHasHighestSeq;
      return;
    }
    flags_ &= static_cast<std::uint16_t>(~kSequentialArrivals);
    ColdState* cold = EnsureColdLocked();
    if (total_chunks_put_ > 0) {
      cold->arrival_runs.push_back(ArrivalRun{
          .first_arrival = 0, .first_seq = 0, .length = total_chunks_put_});
    }
    cold->arrival_runs.push_back(ArrivalRun{
        .first_arrival = total_chunks_put_, .first_seq = seq, .length = 1});
  } else {
    ColdState* cold = EnsureColdLocked();
    if (!cold->arrival_runs.empty() &&
        static_cast<std::uint64_t>(cold->arrival_runs.back().first_seq) +
                cold->arrival_runs.back().length ==
            seq) {
      ++cold->arrival_runs.back().length;
    } else {
      cold->arrival_runs.push_back(ArrivalRun{
          .first_arrival = total_chunks_put_, .first_seq = seq, .length = 1});
    }
  }
  ++total_chunks_put_;
  highest_seq_ = HasHighestSeqLocked() ? std::max(highest_seq_, seq) : seq;
  flags_ |= kHasHighestSeq;
}

void LocalChunkStore::RememberClearedLocked(
    std::uint32_t seq,
    const data::BoxedOptional<data::ChunkMetadata>& metadata) {
  ColdState* cold = EnsureColdLocked();
  auto next = cold->cleared_runs.lower_bound(seq);
  if (next != cold->cleared_runs.begin()) {
    auto previous = std::prev(next);
    if (static_cast<std::uint64_t>(previous->second.last_seq) + 1 == seq &&
        std::get<data::Chunk>(previous->second.payload).metadata == metadata) {
      previous->second.last_seq = seq;
      if (next != cold->cleared_runs.end() &&
          static_cast<std::uint64_t>(seq) + 1 == next->first &&
          std::get<data::Chunk>(next->second.payload).metadata == metadata) {
        previous->second.last_seq = next->second.last_seq;
        cold->cleared_runs.erase(next);
      }
      return;
    }
  }
  std::optional<std::uint32_t> next_key;
  std::uint32_t last_seq = seq;
  if (next != cold->cleared_runs.end() &&
      static_cast<std::uint64_t>(seq) + 1 == next->first &&
      std::get<data::Chunk>(next->second.payload).metadata == metadata) {
    next_key = next->first;
    last_seq = next->second.last_seq;
  }
  cold->cleared_runs.emplace(
      seq, ClearedRun{.last_seq = last_seq,
                      .payload = data::Chunk{.metadata = metadata,
                                             .ref = "__tombstone__"}});
  if (next_key.has_value()) {
    cold->cleared_runs.erase(*next_key);
  }
}

std::optional<absl::StatusOr<data::NodeFragment>>
LocalChunkStore::LookupReadLocked(ReadKind kind, std::uint64_t value) const {
  std::optional<std::uint32_t> seq;
  if (kind == ReadKind::kSequence) {
    const auto requested_seq = static_cast<std::uint32_t>(value);
    if (requested_seq < forgotten_before_) {
      return absl::FailedPreconditionError("Fragment was exclusively consumed");
    }
    if (FindPayloadLocked(requested_seq) != nullptr) {
      seq = requested_seq;
    }
  } else {
    const std::uint64_t compacted_before =
        cold_ != nullptr ? cold_->compacted_arrivals_before : 0;
    if (value < compacted_before) {
      return absl::FailedPreconditionError("Fragment was exclusively consumed");
    }
    seq = SequenceForArrivalLocked(value);
    if (seq.has_value()) {
      if (*seq < forgotten_before_) {
        return absl::FailedPreconditionError(
            "Fragment was exclusively consumed");
      }
      if (FindPayloadLocked(*seq) == nullptr) {
        return absl::DataLossError(
            "Chunk store index references a missing chunk");
      }
    }
  }

  if (seq.has_value()) {
    const Payload* chunk = FindPayloadLocked(*seq);
    return data::NodeFragment{
        .id = node_id_,
        .data = CopyPayloadOut(*chunk),
        .seq = *seq,
        .continued = !HasFinalSeqLocked() || *seq < final_seq_,
    };
  }
  if (!HasStatusLocked()) {
    return std::nullopt;
  }
  if (!status_.ok()) {
    return status_;
  }
  return absl::NotFoundError(
      kind == ReadKind::kSequence
          ? absl::StrCat("Chunk store closed without seq ", value)
          : absl::StrCat("Chunk store closed without arrival order ", value));
}

void LocalChunkStore::CollectReadsLocked(
    absl::InlinedVector<ReadCompletion, 2>* absl_nonnull completions) {
  if (cold_ == nullptr) {
    return;
  }
  for (auto request = cold_->pending_reads.begin();
       request != cold_->pending_reads.end();) {
    if ((*request)->completed.load(std::memory_order_acquire)) {
      request = cold_->pending_reads.erase(request);
      continue;
    }
    std::optional<absl::StatusOr<data::NodeFragment>> result =
        LookupReadLocked((*request)->kind, (*request)->value);
    if (!result.has_value() || !(*request)->TryClaim()) {
      ++request;
      continue;
    }
    completions->push_back(ReadCompletion{
        .request = *request,
        .result = std::move(*result),
        .timeout_timer = std::move((*request)->timeout_timer),
    });
    request = cold_->pending_reads.erase(request);
  }
}

void LocalChunkStore::CollectWaitersLocked(
    absl::InlinedVector<ReadCompletion, 2>* absl_nonnull read_completions,
    absl::InlinedVector<NextCompletion, 2>* absl_nonnull next_completions,
    absl::InlinedVector<Payload, 8>* absl_nonnull dropped) {
  if (cold_ == nullptr) {
    return;
  }
  bool consumed_more = true;
  while (consumed_more) {
    consumed_more = false;
    if (!cold_->pending_next.empty()) {
      for (auto it = cold_->pending_next.begin();
           it != cold_->pending_next.end();) {
        if ((*it)->completed.load(std::memory_order_acquire)) {
          it = cold_->pending_next.erase(it);
          continue;
        }
        std::optional<absl::Status> settled =
            CollectNextLocked(&(*it)->fragments, (*it)->limit);
        if (!settled.has_value()) {
          ++it;
          continue;
        }
        if (!(*it)->TryClaim()) {
          it = cold_->pending_next.erase(it);
          continue;
        }
        absl::StatusOr<std::vector<std::optional<data::NodeFragment>>> result;
        if (settled->ok()) {
          result = std::move((*it)->fragments);
        } else {
          result = *settled;
        }
        if (result.ok() &&
            GetRetentionPolicy() == RetentionPolicy::kConsumeOnce) {
          if (const std::optional<std::uint32_t> last_seq =
                  LastDeliveredSeq(*result);
              last_seq.has_value() &&
              ConsumeThroughLocked(*last_seq, dropped)) {
            consumed_more = true;
          }
        }
        next_completions->push_back(NextCompletion{
            .request = *it,
            .result = std::move(result),
            .timeout_timer = std::move((*it)->timeout_timer),
        });
        it = cold_->pending_next.erase(it);
      }
    }
    if (!cold_->pending_reads.empty()) {
      CollectReadsLocked(read_completions);
    }
  }
}

void LocalChunkStore::RemoveRead(ReadRequest* absl_nonnull request) {
  thread::Timer timer;
  {
    thread::internal::SpinLockGuard lock(&mu_);
    timer = std::move(request->timeout_timer);
    if (cold_ != nullptr) {
      std::erase_if(cold_->pending_reads,
                    [request](const std::shared_ptr<ReadRequest>& pending) {
                      return pending.get() == request;
                    });
    }
  }
  timer.Cancel();
}

void LocalChunkStore::FinishNextOnCancelOrTimeout(
    const std::shared_ptr<NextRequest>& request, bool is_timeout) {
  absl::InlinedVector<Payload, 8> dropped;
  absl::InlinedVector<ReadCompletion, 2> read_completions;
  absl::InlinedVector<NextCompletion, 2> next_completions;
  {
    thread::internal::SpinLockGuard lock(&mu_);
    if (!request->TryClaim()) {
      return;
    }
    absl::StatusOr<std::vector<std::optional<data::NodeFragment>>> result;
    if (is_timeout) {
      if (std::optional<absl::Status> settled =
              CollectNextLocked(&request->fragments, request->limit);
          settled.has_value()) {
        if (settled->ok()) {
          result = std::move(request->fragments);
        } else {
          result = *settled;
        }
      } else if (!request->fragments.empty()) {
        result = std::move(request->fragments);
      } else {
        result = absl::DeadlineExceededError(
            "Expected seq was not available before the deadline");
      }
    } else {
      if (!request->fragments.empty()) {
        result = std::move(request->fragments);
      } else {
        result = absl::CancelledError("Chunk store operation was cancelled");
      }
    }
    if (result.ok() && GetRetentionPolicy() == RetentionPolicy::kConsumeOnce) {
      if (const std::optional<std::uint32_t> last_seq =
              LastDeliveredSeq(*result);
          last_seq.has_value() && ConsumeThroughLocked(*last_seq, &dropped)) {
        CollectWaitersLocked(&read_completions, &next_completions, &dropped);
      }
    }
    next_completions.push_back(NextCompletion{
        .request = request,
        .result = std::move(result),
        .timeout_timer = std::move(request->timeout_timer),
    });
    if (cold_ != nullptr) {
      std::erase_if(
          cold_->pending_next,
          [raw = request.get()](const std::shared_ptr<NextRequest>& pending) {
            return pending.get() == raw;
          });
    }
  }
  dropped.clear();
  if (!read_completions.empty()) {
    CompleteReads(std::move(read_completions));
  }
  if (!next_completions.empty()) {
    CompleteNexts(std::move(next_completions));
  }
}

void LocalChunkStore::CompleteReads(
    absl::InlinedVector<ReadCompletion, 2> completions) {
  for (ReadCompletion& completion : completions) {
    completion.timeout_timer.Cancel();
    completion.request->Deliver(std::move(completion.result));
  }
}

std::shared_ptr<void> LocalChunkStore::ReadDirect(
    bool ordered, std::uint64_t position,
    absl::AnyInvocable<void(absl::StatusOr<data::NodeFragment>) &&> callback) {
  const ReadKind kind = ordered ? ReadKind::kSequence : ReadKind::kArrivalOrder;
  std::optional<absl::StatusOr<data::NodeFragment>> immediate;
  std::shared_ptr<ReadRequest> request;
  {
    thread::internal::SpinLockGuard lock(&mu_);
    immediate = LookupReadLocked(kind, position);
    if (!immediate.has_value()) {
      request =
          std::make_shared<ReadRequest>(kind, position, std::move(callback));
      EnsureColdLocked()->pending_reads.push_back(request);
    }
  }
  if (immediate.has_value()) {
    if (callback != nullptr) {
      std::move(callback)(std::move(*immediate));
    }
    return nullptr;
  }
  return request;
}

void LocalChunkStore::CancelDirectRead(const std::shared_ptr<void>& handle) {
  if (handle == nullptr) {
    return;
  }
  auto request = std::static_pointer_cast<ReadRequest>(handle);
  if (!request->TryClaim()) {
    return;
  }
  RemoveRead(request.get());
  request->Deliver(absl::CancelledError("Chunk store read was cancelled"));
}

void LocalChunkStore::CompleteNexts(
    absl::InlinedVector<NextCompletion, 2> completions) {
  for (NextCompletion& completion : completions) {
    completion.timeout_timer.Cancel();
    completion.request->promise.SetResult(std::move(completion.result))
        .IgnoreError();
  }
}

a11::Future<data::NodeFragment> LocalChunkStore::Read(ReadKind kind,
                                                      std::uint64_t value,
                                                      absl::Time deadline) {
  {
    thread::internal::SpinLockGuard lock(&mu_);
    std::optional<absl::StatusOr<data::NodeFragment>> result =
        LookupReadLocked(kind, value);
    if (result.has_value()) {
      return a11::CompletedFuture<data::NodeFragment>(std::move(*result));
    }
  }

  auto request = std::make_shared<ReadRequest>(kind, value);
  a11::Promise<data::NodeFragment>& promise =
      std::get<a11::Promise<data::NodeFragment>>(request->sink);
  a11::Future<data::NodeFragment> future = promise.future();
  const std::weak_ptr<LocalChunkStore> weak_self = weak_from_this();
  const std::weak_ptr<ReadRequest> weak_request = request;
  const absl::Status callback_status =
      promise.SetCancellationCallback([weak_self, weak_request] {
        const std::shared_ptr<ReadRequest> pending = weak_request.lock();
        if (pending == nullptr || !pending->TryClaim()) {
          return;
        }
        pending->Deliver(
            absl::CancelledError("Chunk store read was cancelled"));
        const std::shared_ptr<LocalChunkStore> self = weak_self.lock();
        if (self != nullptr) {
          self->RemoveRead(pending.get());
        }
      });
  callback_status.IgnoreError();

  absl::InlinedVector<ReadCompletion, 2> completions;
  bool queued = false;
  {
    thread::internal::SpinLockGuard lock(&mu_);
    std::optional<absl::StatusOr<data::NodeFragment>> result =
        LookupReadLocked(kind, value);
    if (result.has_value() && request->TryClaim()) {
      completions.push_back(ReadCompletion{
          .request = request,
          .result = std::move(*result),
      });
    } else if (!request->completed.load(std::memory_order_acquire)) {
      EnsureColdLocked()->pending_reads.push_back(request);
      queued = true;
    }
  }
  if (!completions.empty()) {
    CompleteReads(std::move(completions));
  }

  if (queued && !request->completed.load(std::memory_order_acquire) &&
      deadline != absl::InfiniteFuture()) {
    thread::Timer timer =
        thread::ScheduleAt(deadline, [weak_self, weak_request] {
          const std::shared_ptr<ReadRequest> pending = weak_request.lock();
          if (pending == nullptr || !pending->TryClaim()) {
            return;
          }
          pending->Deliver(absl::DeadlineExceededError(
              "Chunk store fragment was not available before the deadline"));
          const std::shared_ptr<LocalChunkStore> self = weak_self.lock();
          if (self != nullptr) {
            self->RemoveRead(pending.get());
          }
        });
    {
      thread::internal::SpinLockGuard lock(&mu_);
      if (!request->completed.load(std::memory_order_acquire)) {
        request->timeout_timer = std::move(timer);
      }
    }
    // If settled concurrently, ~Timer() cancels `timer` outside `mu_`.
  }
  return future;
}

std::optional<absl::Status> LocalChunkStore::CollectNextLocked(
    std::vector<std::optional<data::NodeFragment>>* absl_nonnull fragments,
    size_t limit) {
  while (true) {
    if (total_chunks_read_ > std::numeric_limits<std::uint32_t>::max()) {
      fragments->emplace_back(std::nullopt);
      return absl::OkStatus();
    }
    const auto expected_seq = static_cast<std::uint32_t>(total_chunks_read_);
    if (expected_seq < forgotten_before_) {
      return absl::FailedPreconditionError("Fragment was exclusively consumed");
    }
    const bool final_was_read =
        HasFinalSeqLocked() && total_chunks_read_ > final_seq_;
    if (final_was_read) {
      if (HasStatusLocked() && !status_.ok()) {
        if (!fragments->empty()) {
          return absl::OkStatus();
        }
        return status_;
      }
      fragments->emplace_back(std::nullopt);
      return absl::OkStatus();
    }

    const Payload* found = FindPayloadLocked(expected_seq);
    if (found == nullptr && HasStatusLocked()) {
      if (status_.ok()) {
        fragments->emplace_back(std::nullopt);
        return absl::OkStatus();
      }
      if (!fragments->empty()) {
        return absl::OkStatus();
      }
      return status_;
    }
    if (fragments->size() == limit) {
      return absl::OkStatus();
    }
    if (found == nullptr) {
      return std::nullopt;
    }
    ++total_chunks_read_;
    fragments->emplace_back(data::NodeFragment{
        .id = node_id_,
        .data = CopyPayloadOut(*found),
        .seq = expected_seq,
        .continued = !HasFinalSeqLocked() || expected_seq < final_seq_,
    });
  }
}

absl::StatusOr<std::uint32_t> LocalChunkStore::PutOneSync(
    data::NodeFragment fragment, bool already_validated) {
  if (!already_validated) {
    ABSL_RETURN_IF_ERROR(fragment.Validate());
  }

  std::uint32_t seq = 0;
  absl::InlinedVector<Payload, 8> dropped;
  absl::InlinedVector<ReadCompletion, 2> read_completions;
  absl::InlinedVector<NextCompletion, 2> next_completions;
  {
    thread::internal::SpinLockGuard lock(&mu_);
    if (HasStatusLocked()) {
      return absl::FailedPreconditionError(
          absl::StrCat("Chunk store ", node_id_, " is closed for writes"));
    }

    if (fragment.seq.has_value()) {
      seq = *fragment.seq;
    } else {
      std::uint64_t candidate = std::max(total_chunks_put_, forgotten_before_);
      while (candidate <= std::numeric_limits<std::uint32_t>::max() &&
             FindPayloadLocked(static_cast<std::uint32_t>(candidate)) !=
                 nullptr) {
        ++candidate;
      }
      if (candidate > std::numeric_limits<std::uint32_t>::max()) {
        return absl::ResourceExhaustedError(
            "Maximum implicit sequence number exceeded");
      }
      seq = static_cast<std::uint32_t>(candidate);
    }

    if (seq < forgotten_before_) {
      return absl::FailedPreconditionError(
          "Cannot rewrite an exclusively consumed fragment");
    }
    if (FindPayloadLocked(seq) != nullptr) {
      return absl::AlreadyExistsError(
          absl::StrCat("A fragment with seq ", seq, " already exists"));
    }

    const std::optional<std::uint32_t> batch_final =
        fragment.continued ? std::nullopt : std::optional<std::uint32_t>(seq);
    if (batch_final.has_value() && HasFinalSeqLocked() &&
        *batch_final != final_seq_) {
      return absl::FailedPreconditionError(
          "The chunk store already has a different final sequence");
    }
    const std::optional<std::uint32_t> pending_final =
        batch_final.has_value() ? batch_final : FinalSeqLocked();
    if (pending_final.has_value()) {
      if (seq > *pending_final) {
        return absl::InvalidArgumentError(
            "A fragment sequence exceeds the final sequence");
      }
      if (HasHighestSeqLocked() && highest_seq_ > *pending_final) {
        return absl::InvalidArgumentError(
            "An existing fragment exceeds the proposed final sequence");
      }
    }

    StoreLivePayloadLocked(seq, WrapPayload(std::move(fragment.data)));
    AppendArrivalLocked(seq);
    if (pending_final.has_value()) {
      final_seq_ = *pending_final;
      flags_ |= kHasFinalSeq;
    }
    if (cold_ != nullptr) {
      CollectWaitersLocked(&read_completions, &next_completions, &dropped);
    }
  }
  dropped.clear();
  if (!read_completions.empty()) {
    CompleteReads(std::move(read_completions));
  }
  if (!next_completions.empty()) {
    CompleteNexts(std::move(next_completions));
  }
  return seq;
}

absl::StatusOr<std::vector<std::uint32_t>> LocalChunkStore::PutManySync(
    std::vector<data::NodeFragment> fragments) {
  if (fragments.size() == 1) {
    ABSL_ASSIGN_OR_RETURN(const std::uint32_t seq,
                          PutOneSync(std::move(fragments.front())));
    return std::vector<std::uint32_t>{seq};
  }

  bool any_explicit = false;
  bool all_explicit = true;
  absl::flat_hash_set<std::uint32_t> explicit_sequences;
  for (const data::NodeFragment& fragment : fragments) {
    ABSL_RETURN_IF_ERROR(fragment.Validate());
    any_explicit = any_explicit || fragment.seq.has_value();
    all_explicit = all_explicit && fragment.seq.has_value();
    if (fragment.seq.has_value() &&
        !explicit_sequences.insert(*fragment.seq).second) {
      return absl::InvalidArgumentError(absl::StrCat(
          "Explicit seq ", *fragment.seq, " occurs more than once"));
    }
  }
  if (any_explicit != all_explicit) {
    return absl::InvalidArgumentError(
        "Sequence numbers must be set on every fragment or none");
  }

  std::vector<std::uint32_t> assigned;
  absl::InlinedVector<Payload, 8> dropped;
  absl::InlinedVector<ReadCompletion, 2> read_completions;
  absl::InlinedVector<NextCompletion, 2> next_completions;
  {
    thread::internal::SpinLockGuard lock(&mu_);
    if (HasStatusLocked()) {
      return absl::FailedPreconditionError(
          absl::StrCat("Chunk store ", node_id_, " is closed for writes"));
    }
    if (fragments.empty()) {
      return std::vector<std::uint32_t>{};
    }

    assigned.reserve(fragments.size());
    if (all_explicit) {
      for (const data::NodeFragment& fragment : fragments) {
        assigned.push_back(*fragment.seq);
      }
    } else {
      std::uint64_t candidate = std::max(total_chunks_put_, forgotten_before_);
      for (size_t index = 0; index < fragments.size(); ++index) {
        while (candidate <= std::numeric_limits<std::uint32_t>::max() &&
               FindPayloadLocked(static_cast<std::uint32_t>(candidate)) !=
                   nullptr) {
          ++candidate;
        }
        if (candidate > std::numeric_limits<std::uint32_t>::max()) {
          return absl::ResourceExhaustedError(
              "Maximum implicit sequence number exceeded");
        }
        assigned.push_back(static_cast<std::uint32_t>(candidate++));
      }
    }
    size_t overflow_count = 0;
    for (std::uint32_t seq : assigned) {
      if (seq < forgotten_before_) {
        return absl::FailedPreconditionError(
            "Cannot rewrite an exclusively consumed fragment");
      }
      if (FindPayloadLocked(seq) != nullptr) {
        return absl::AlreadyExistsError(
            absl::StrCat("A fragment with seq ", seq, " already exists"));
      }
      if (seq >= kInlineSlots) {
        ++overflow_count;
      }
    }

    std::optional<std::uint32_t> batch_final;
    bool saw_final = false;
    for (size_t index = 0; index < fragments.size(); ++index) {
      if (fragments[index].continued) {
        if (saw_final && !all_explicit) {
          return absl::InvalidArgumentError(
              "The final implicit fragment must be last");
        }
        continue;
      }
      if (saw_final) {
        return absl::InvalidArgumentError(
            "More than one fragment in the batch is marked final");
      }
      saw_final = true;
      batch_final = assigned[index];
    }
    if (batch_final.has_value() && HasFinalSeqLocked() &&
        *batch_final != final_seq_) {
      return absl::FailedPreconditionError(
          "The chunk store already has a different final sequence");
    }
    const std::optional<std::uint32_t> pending_final =
        batch_final.has_value() ? batch_final : FinalSeqLocked();
    if (pending_final.has_value()) {
      for (std::uint32_t seq : assigned) {
        if (seq > *pending_final) {
          return absl::InvalidArgumentError(
              "A fragment sequence exceeds the final sequence");
        }
      }
      if (HasHighestSeqLocked() && highest_seq_ > *pending_final) {
        return absl::InvalidArgumentError(
            "An existing fragment exceeds the proposed final sequence");
      }
    }

    if (overflow_count > 0) {
      ColdState* cold = EnsureColdLocked();
      cold->chunks.reserve(cold->chunks.size() + overflow_count);
    }
    for (size_t index = 0; index < fragments.size(); ++index) {
      StoreLivePayloadLocked(assigned[index],
                             WrapPayload(std::move(fragments[index].data)));
    }
    for (const std::uint32_t seq : assigned) {
      AppendArrivalLocked(seq);
    }
    if (pending_final.has_value()) {
      final_seq_ = *pending_final;
      flags_ |= kHasFinalSeq;
    }
    if (cold_ != nullptr) {
      CollectWaitersLocked(&read_completions, &next_completions, &dropped);
    }
  }
  dropped.clear();
  if (!read_completions.empty()) {
    CompleteReads(std::move(read_completions));
  }
  if (!next_completions.empty()) {
    CompleteNexts(std::move(next_completions));
  }
  return assigned;
}

absl::StatusOr<absl::Status> LocalChunkStore::CloseWritesSync(
    absl::Status status, bool return_status_if_already_closed) {
  absl::Status published;
  absl::InlinedVector<Payload, 8> dropped;
  absl::InlinedVector<ReadCompletion, 2> read_completions;
  absl::InlinedVector<NextCompletion, 2> next_completions;
  {
    thread::internal::SpinLockGuard lock(&mu_);
    if (HasStatusLocked()) {
      if (return_status_if_already_closed) {
        return absl::StatusOr<absl::Status>(std::in_place, status_);
      }
      absl::StatusOr<absl::Status> result;
      result.AssignStatus(absl::FailedPreconditionError(
          "Chunk store is already closed for writes"));
      return result;
    }
    status_ = std::move(status);
    flags_ |= kHasStatus;
    published = status_;
    if (cold_ != nullptr) {
      CollectWaitersLocked(&read_completions, &next_completions, &dropped);
    }
  }
  dropped.clear();
  if (!read_completions.empty()) {
    CompleteReads(std::move(read_completions));
  }
  if (!next_completions.empty()) {
    CompleteNexts(std::move(next_completions));
  }
  return absl::StatusOr<absl::Status>(std::in_place, std::move(published));
}

std::optional<absl::StatusOr<data::NodeFragment>> LocalChunkStore::TryGetSync(
    std::uint32_t seq) {
  thread::internal::SpinLockGuard lock(&mu_);
  return LookupReadLocked(ReadKind::kSequence, seq);
}

std::optional<absl::StatusOr<data::NodeFragment>>
LocalChunkStore::TryGetByArrivalOrderSync(std::uint64_t arrival_order) {
  thread::internal::SpinLockGuard lock(&mu_);
  return LookupReadLocked(ReadKind::kArrivalOrder, arrival_order);
}

std::optional<absl::StatusOr<std::uint32_t>> LocalChunkStore::TryPutSync(
    data::NodeFragment* absl_nonnull fragment) {
  return PutOneSync(std::move(*fragment), /*already_validated=*/false);
}

std::optional<absl::StatusOr<std::uint32_t>>
LocalChunkStore::TryPutSyncValidated(
    data::NodeFragment* absl_nonnull fragment) {
  return PutOneSync(std::move(*fragment), /*already_validated=*/true);
}

std::optional<absl::StatusOr<std::vector<std::uint32_t>>>
LocalChunkStore::TryPutManySync(
    std::vector<data::NodeFragment>* absl_nonnull fragments) {
  return PutManySync(std::move(*fragments));
}

std::optional<absl::StatusOr<absl::Status>>
LocalChunkStore::TryCloseWritesWithStatusSync(
    const absl::Status& status, bool return_status_if_already_closed) {
  return CloseWritesSync(status, return_status_if_already_closed);
}

std::optional<absl::StatusOr<std::optional<std::uint32_t>>>
LocalChunkStore::TryGetFinalSeqSync() {
  thread::internal::SpinLockGuard lock(&mu_);
  return FinalSeqLocked();
}

std::optional<std::optional<absl::Status>>
LocalChunkStore::TryGetWriteStatusSync() const {
  thread::internal::SpinLockGuard lock(&mu_);
  return StatusLocked();
}

a11::Future<data::NodeFragment> LocalChunkStore::Get(std::uint32_t seq,
                                                     absl::Time deadline) {
  return Read(ReadKind::kSequence, seq, deadline);
}

a11::Future<data::NodeFragment> LocalChunkStore::GetByArrivalOrder(
    std::uint64_t arrival_order, absl::Time deadline) {
  return Read(ReadKind::kArrivalOrder, arrival_order, deadline);
}

a11::Future<std::vector<std::optional<data::NodeFragment>>>
LocalChunkStore::Next(absl::Time deadline, size_t limit) {
  if (limit == 0) {
    return a11::FailedFuture<std::vector<std::optional<data::NodeFragment>>>(
        absl::InvalidArgumentError("limit must be positive"));
  }

  // The overwhelmingly common case is that the fragments are already here, and
  // it is answered inline on the caller's thread. A call that has to wait
  // queues a stackless Promise in ColdState::pending_next without spawning a
  // fiber.
  std::vector<std::optional<data::NodeFragment>> fragments;
  fragments.reserve(limit + 1);
  absl::InlinedVector<Payload, 8> dropped;
  absl::InlinedVector<ReadCompletion, 2> read_completions;
  absl::InlinedVector<NextCompletion, 2> next_completions;
  std::optional<absl::Status> settled;
  {
    thread::internal::SpinLockGuard lock(&mu_);
    settled = CollectNextLocked(&fragments, limit);
    if (settled.has_value() && settled->ok() &&
        GetRetentionPolicy() == RetentionPolicy::kConsumeOnce) {
      if (const std::optional<std::uint32_t> last_seq =
              LastDeliveredSeq(fragments);
          last_seq.has_value() && ConsumeThroughLocked(*last_seq, &dropped) &&
          cold_ != nullptr) {
        CollectWaitersLocked(&read_completions, &next_completions, &dropped);
      }
    }
  }
  dropped.clear();
  if (!read_completions.empty()) {
    CompleteReads(std::move(read_completions));
  }
  if (!next_completions.empty()) {
    CompleteNexts(std::move(next_completions));
  }
  if (settled.has_value()) {
    if (!settled->ok()) {
      return a11::FailedFuture<std::vector<std::optional<data::NodeFragment>>>(
          *settled);
    }
    return a11::CompletedFuture<std::vector<std::optional<data::NodeFragment>>>(
        std::move(fragments));
  }

  auto request = std::make_shared<NextRequest>(limit, std::move(fragments));
  a11::Future<std::vector<std::optional<data::NodeFragment>>> future =
      request->promise.future();
  const std::weak_ptr<LocalChunkStore> weak_self = weak_from_this();
  const std::weak_ptr<NextRequest> weak_request = request;
  const absl::Status callback_status =
      request->promise.SetCancellationCallback([weak_self, weak_request] {
        const std::shared_ptr<NextRequest> pending = weak_request.lock();
        if (pending == nullptr) {
          return;
        }
        const std::shared_ptr<LocalChunkStore> self = weak_self.lock();
        if (self != nullptr) {
          self->FinishNextOnCancelOrTimeout(pending, /*is_timeout=*/false);
        } else if (pending->TryClaim()) {
          pending->promise
              .SetStatus(
                  absl::CancelledError("Chunk store operation was cancelled"))
              .IgnoreError();
        }
      });
  callback_status.IgnoreError();

  bool queued = false;
  {
    thread::internal::SpinLockGuard lock(&mu_);
    if (!request->completed.load(std::memory_order_acquire)) {
      std::optional<absl::Status> retry =
          CollectNextLocked(&request->fragments, request->limit);
      if (retry.has_value() && request->TryClaim()) {
        absl::StatusOr<std::vector<std::optional<data::NodeFragment>>> result;
        if (retry->ok()) {
          result = std::move(request->fragments);
        } else {
          result = *retry;
        }
        if (result.ok() &&
            GetRetentionPolicy() == RetentionPolicy::kConsumeOnce) {
          if (const std::optional<std::uint32_t> last_seq =
                  LastDeliveredSeq(*result);
              last_seq.has_value() &&
              ConsumeThroughLocked(*last_seq, &dropped) && cold_ != nullptr) {
            CollectWaitersLocked(&read_completions, &next_completions,
                                 &dropped);
          }
        }
        next_completions.push_back(NextCompletion{
            .request = request,
            .result = std::move(result),
        });
      } else if (!request->completed.load(std::memory_order_acquire)) {
        EnsureColdLocked()->pending_next.push_back(request);
        queued = true;
      }
    }
  }
  dropped.clear();
  if (!read_completions.empty()) {
    CompleteReads(std::move(read_completions));
  }
  if (!next_completions.empty()) {
    CompleteNexts(std::move(next_completions));
  }

  if (queued && !request->completed.load(std::memory_order_acquire) &&
      deadline != absl::InfiniteFuture()) {
    thread::Timer timer =
        thread::ScheduleAt(deadline, [weak_self, weak_request] {
          const std::shared_ptr<NextRequest> pending = weak_request.lock();
          if (pending == nullptr) {
            return;
          }
          const std::shared_ptr<LocalChunkStore> self = weak_self.lock();
          if (self != nullptr) {
            self->FinishNextOnCancelOrTimeout(pending, /*is_timeout=*/true);
          } else if (pending->TryClaim()) {
            pending->promise
                .SetStatus(absl::DeadlineExceededError(
                    "Expected seq was not available before the deadline"))
                .IgnoreError();
          }
        });
    {
      thread::internal::SpinLockGuard lock(&mu_);
      if (!request->completed.load(std::memory_order_acquire)) {
        request->timeout_timer = std::move(timer);
      }
    }
    // If settled concurrently, ~Timer() cancels `timer` outside `mu_`.
  }
  return future;
}

a11::Future<std::uint32_t> LocalChunkStore::Put(data::NodeFragment fragment) {
  return a11::CompletedFuture<std::uint32_t>(PutOneSync(std::move(fragment)));
}

a11::Future<std::vector<std::uint32_t>> LocalChunkStore::PutMany(
    std::vector<data::NodeFragment> fragments) {
  return a11::CompletedFuture<std::vector<std::uint32_t>>(
      PutManySync(std::move(fragments)));
}

a11::Future<data::NodeFragment> LocalChunkStore::ForgetData(std::uint32_t seq) {
  data::NodeFragment result;
  {
    thread::internal::SpinLockGuard lock(&mu_);
    if (seq != forgotten_before_) {
      return a11::FailedFuture<data::NodeFragment>(
          absl::FailedPreconditionError(
              "Exclusive consumption requires sequential fragments from zero"));
    }
    Payload* found = FindLivePayloadLocked(seq);
    if (found == nullptr) {
      return a11::FailedFuture<data::NodeFragment>(
          absl::NotFoundError("Fragment to consume does not exist"));
    }
    Payload payload = std::move(*found);
    EraseLivePayloadLocked(seq);
    ++forgotten_before_;
    MaybeCompactChunksLocked();
    result = data::NodeFragment{
        .id = node_id_,
        .data = MovePayloadOut(std::move(payload)),
        .seq = seq,
        .continued = !HasFinalSeqLocked() || seq < final_seq_,
    };
  }
  return a11::CompletedFuture<data::NodeFragment>(std::move(result));
}

a11::Future<data::NodeFragment> LocalChunkStore::ClearData(std::uint32_t seq) {
  data::NodeFragment result;
  {
    thread::internal::SpinLockGuard lock(&mu_);
    Payload* found = FindLivePayloadLocked(seq);
    if (found == nullptr) {
      if (const Payload* cleared = FindPayloadLocked(seq); cleared != nullptr) {
        result = data::NodeFragment{
            .id = node_id_,
            .data = CopyPayloadOut(*cleared),
            .seq = seq,
            .continued = !HasFinalSeqLocked() || seq < final_seq_,
        };
      } else {
        return a11::FailedFuture<data::NodeFragment>(absl::NotFoundError(
            absl::StrCat("No fragment with seq ", seq, " exists")));
      }
    } else {
      data::Chunk* chunk = std::get_if<data::Chunk>(found);
      if (chunk == nullptr) {
        return a11::FailedFuture<data::NodeFragment>(absl::UnimplementedError(
            "Clearing a reference fragment is unsupported"));
      }
      data::Chunk original = std::move(*chunk);
      RememberClearedLocked(seq, original.metadata);
      EraseLivePayloadLocked(seq);
      MaybeCompactChunksLocked();
      result = data::NodeFragment{
          .id = node_id_,
          .data = std::move(original),
          .seq = seq,
          .continued = !HasFinalSeqLocked() || seq < final_seq_,
      };
    }
  }
  return a11::CompletedFuture<data::NodeFragment>(std::move(result));
}

a11::Future<std::uint32_t> LocalChunkStore::GetSeqForArrivalOrder(
    std::uint64_t arrival_order) {
  thread::internal::SpinLockGuard lock(&mu_);
  const std::uint64_t compacted_before =
      cold_ != nullptr ? cold_->compacted_arrivals_before : 0;
  if (arrival_order < compacted_before) {
    return a11::FailedFuture<std::uint32_t>(
        absl::FailedPreconditionError("Fragment was exclusively consumed"));
  }
  const std::optional<std::uint32_t> seq =
      SequenceForArrivalLocked(arrival_order);
  if (!seq.has_value()) {
    return a11::FailedFuture<std::uint32_t>(absl::NotFoundError(
        absl::StrCat("No fragment has arrival order ", arrival_order)));
  }
  return a11::CompletedFuture<std::uint32_t>(*seq);
}

a11::Future<std::optional<std::uint32_t>> LocalChunkStore::GetFinalSeq() {
  thread::internal::SpinLockGuard lock(&mu_);
  return a11::CompletedFuture<std::optional<std::uint32_t>>(FinalSeqLocked());
}

a11::Future<absl::Status> LocalChunkStore::CloseWritesWithStatus(
    absl::Status status, bool return_status_if_already_closed) {
  return a11::CompletedFuture<absl::Status>(
      CloseWritesSync(std::move(status), return_status_if_already_closed));
}

a11::Future<std::optional<absl::Status>> LocalChunkStore::GetWriteStatus() {
  thread::internal::SpinLockGuard lock(&mu_);
  return a11::CompletedFuture<std::optional<absl::Status>>(StatusLocked());
}

a11::Future<size_t> LocalChunkStore::Size() {
  thread::internal::SpinLockGuard lock(&mu_);
  return a11::CompletedFuture<size_t>(static_cast<size_t>(total_chunks_put_));
}

absl::StatusOr<std::string> LocalChunkStore::GetId() const {
  return node_id_;
}

}  // namespace a11::stores
