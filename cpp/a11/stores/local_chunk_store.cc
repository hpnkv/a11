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

#include <absl/container/flat_hash_set.h>
#include <absl/container/inlined_vector.h>
#include <absl/status/status.h>
#include <absl/status/status_macros.h>
#include <absl/status/statusor.h>
#include <absl/strings/str_cat.h>
#include <absl/time/time.h>

#include "a11/concurrency/executor.h"
#include "a11/concurrency/future.h"
#include "a11/data/types.h"
#include "a11/stores/chunk_store.h"
#include "thread/boost_primitives.h"
#include "thread/executor.h"

namespace a11::stores {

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

absl::Status LocalChunkStore::Initialize() {
  return data::ValidateName(node_id_);
}

LocalChunkStore::Payload* absl_nullable LocalChunkStore::FindLivePayloadLocked(
    std::uint32_t seq) {
  if (seq < kInlineSlots) {
    return inline_chunks_[seq].has_value() ? &*inline_chunks_[seq] : nullptr;
  }
  const auto live = chunks_.find(seq);
  return live != chunks_.end() ? &live->second : nullptr;
}

const LocalChunkStore::Payload* absl_nullable
LocalChunkStore::FindLivePayloadLocked(std::uint32_t seq) const {
  if (seq < kInlineSlots) {
    return inline_chunks_[seq].has_value() ? &*inline_chunks_[seq] : nullptr;
  }
  const auto live = chunks_.find(seq);
  return live != chunks_.end() ? &live->second : nullptr;
}

const LocalChunkStore::Payload* absl_nullable
LocalChunkStore::FindPayloadLocked(std::uint32_t seq) const {
  if (const Payload* live = FindLivePayloadLocked(seq); live != nullptr) {
    return live;
  }
  if (cleared_runs_.empty()) {
    return nullptr;
  }
  auto cleared = cleared_runs_.upper_bound(seq);
  if (cleared == cleared_runs_.begin()) {
    return nullptr;
  }
  --cleared;
  return seq <= cleared->second.last_seq ? &cleared->second.payload : nullptr;
}

void LocalChunkStore::StoreLivePayloadLocked(std::uint32_t seq,
                                             Payload payload) {
  if (seq < kInlineSlots) {
    inline_chunks_[seq].emplace(std::move(payload));
  } else {
    chunks_.emplace(seq, std::move(payload));
  }
}

void LocalChunkStore::EraseLivePayloadLocked(std::uint32_t seq) {
  if (seq < kInlineSlots) {
    inline_chunks_[seq].reset();
  } else {
    chunks_.erase(seq);
  }
}

std::optional<std::uint32_t> LocalChunkStore::SequenceForArrivalLocked(
    std::uint64_t arrival) const {
  auto run =
      std::upper_bound(arrival_runs_.begin(), arrival_runs_.end(), arrival,
                       [](std::uint64_t value, const ArrivalRun& candidate) {
                         return value < candidate.first_arrival;
                       });
  if (run == arrival_runs_.begin()) {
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
  if (!arrival_runs_.empty() &&
      static_cast<std::uint64_t>(arrival_runs_.back().first_seq) +
              arrival_runs_.back().length ==
          seq) {
    ++arrival_runs_.back().length;
  } else {
    arrival_runs_.push_back(ArrivalRun{
        .first_arrival = total_chunks_put_, .first_seq = seq, .length = 1});
  }
  ++total_chunks_put_;
  highest_seq_ = highest_seq_.has_value() ? std::max(*highest_seq_, seq) : seq;
}

void LocalChunkStore::RememberClearedLocked(
    std::uint32_t seq, const std::optional<data::ChunkMetadata>& metadata) {
  auto next = cleared_runs_.lower_bound(seq);
  if (next != cleared_runs_.begin()) {
    auto previous = std::prev(next);
    if (static_cast<std::uint64_t>(previous->second.last_seq) + 1 == seq &&
        std::get<data::Chunk>(previous->second.payload).metadata == metadata) {
      previous->second.last_seq = seq;
      if (next != cleared_runs_.end() &&
          static_cast<std::uint64_t>(seq) + 1 == next->first &&
          std::get<data::Chunk>(next->second.payload).metadata == metadata) {
        previous->second.last_seq = next->second.last_seq;
        cleared_runs_.erase(next);
      }
      return;
    }
  }
  std::optional<std::uint32_t> next_key;
  std::uint32_t last_seq = seq;
  if (next != cleared_runs_.end() &&
      static_cast<std::uint64_t>(seq) + 1 == next->first &&
      std::get<data::Chunk>(next->second.payload).metadata == metadata) {
    next_key = next->first;
    last_seq = next->second.last_seq;
  }
  cleared_runs_.emplace(
      seq, ClearedRun{.last_seq = last_seq,
                      .payload = data::Chunk{.metadata = metadata,
                                             .ref = "__tombstone__"}});
  if (next_key.has_value()) {
    cleared_runs_.erase(*next_key);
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
        .data = *chunk,
        .seq = *seq,
        .continued = !final_seq_.has_value() || *seq < *final_seq_,
    };
  }
  if (!status_.has_value()) {
    return std::nullopt;
  }
  if (!status_->ok()) {
    return *status_;
  }
  return absl::NotFoundError(
      kind == ReadKind::kSequence
          ? absl::StrCat("Chunk store closed without seq ", value)
          : absl::StrCat("Chunk store closed without arrival order ", value));
}

void LocalChunkStore::CollectReadsLocked(
    absl::InlinedVector<ReadCompletion, 2>* absl_nonnull completions) {
  for (auto request = pending_reads_.begin();
       request != pending_reads_.end();) {
    if ((*request)->completed.load(std::memory_order_acquire)) {
      request = pending_reads_.erase(request);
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
    request = pending_reads_.erase(request);
  }
}

void LocalChunkStore::RemoveRead(ReadRequest* absl_nonnull request) {
  thread::Timer timer;
  {
    thread::MutexLock lock(&mu_);
    timer = std::move(request->timeout_timer);
    std::erase_if(pending_reads_,
                  [request](const std::shared_ptr<ReadRequest>& pending) {
                    return pending.get() == request;
                  });
  }
  timer.Cancel();
}

void LocalChunkStore::CompleteReads(
    absl::InlinedVector<ReadCompletion, 2> completions) {
  for (ReadCompletion& completion : completions) {
    completion.timeout_timer.Cancel();
    completion.request->promise.SetResult(std::move(completion.result))
        .IgnoreError();
  }
}

a11::Future<data::NodeFragment> LocalChunkStore::Read(ReadKind kind,
                                                      std::uint64_t value,
                                                      absl::Time deadline) {
  {
    thread::MutexLock lock(&mu_);
    std::optional<absl::StatusOr<data::NodeFragment>> result =
        LookupReadLocked(kind, value);
    if (result.has_value()) {
      return a11::CompletedFuture<data::NodeFragment>(std::move(*result));
    }
  }

  auto request = std::make_shared<ReadRequest>(kind, value);
  a11::Future<data::NodeFragment> future = request->promise.future();
  const std::weak_ptr<LocalChunkStore> weak_self = weak_from_this();
  const std::weak_ptr<ReadRequest> weak_request = request;
  const absl::Status callback_status =
      request->promise.SetCancellationCallback([weak_self, weak_request] {
        const std::shared_ptr<ReadRequest> pending = weak_request.lock();
        if (pending == nullptr || !pending->TryClaim()) {
          return;
        }
        pending->promise
            .SetStatus(absl::CancelledError("Chunk store read was cancelled"))
            .IgnoreError();
        const std::shared_ptr<LocalChunkStore> self = weak_self.lock();
        if (self != nullptr) {
          self->RemoveRead(pending.get());
        }
      });
  callback_status.IgnoreError();

  absl::InlinedVector<ReadCompletion, 2> completions;
  bool queued = false;
  {
    thread::MutexLock lock(&mu_);
    std::optional<absl::StatusOr<data::NodeFragment>> result =
        LookupReadLocked(kind, value);
    if (result.has_value() && request->TryClaim()) {
      completions.push_back(ReadCompletion{
          .request = request,
          .result = std::move(*result),
      });
    } else if (!request->completed.load(std::memory_order_acquire)) {
      pending_reads_.push_back(request);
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
          pending->promise
              .SetStatus(absl::DeadlineExceededError(
                  "Chunk store fragment was not available before the deadline"))
              .IgnoreError();
          const std::shared_ptr<LocalChunkStore> self = weak_self.lock();
          if (self != nullptr) {
            self->RemoveRead(pending.get());
          }
        });
    {
      thread::MutexLock lock(&mu_);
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
        final_seq_.has_value() && total_chunks_read_ > *final_seq_;
    if (final_was_read) {
      if (status_.has_value() && !status_->ok()) {
        if (!fragments->empty()) {
          return absl::OkStatus();
        }
        return *status_;
      }
      fragments->emplace_back(std::nullopt);
      return absl::OkStatus();
    }

    const Payload* found = FindPayloadLocked(expected_seq);
    if (found == nullptr && status_.has_value()) {
      if (status_->ok()) {
        fragments->emplace_back(std::nullopt);
        return absl::OkStatus();
      }
      if (!fragments->empty()) {
        return absl::OkStatus();
      }
      return *status_;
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
        .data = *found,
        .seq = expected_seq,
        .continued = !final_seq_.has_value() || expected_seq < *final_seq_,
    });
  }
}

absl::StatusOr<std::uint32_t> LocalChunkStore::PutOneSync(
    data::NodeFragment fragment) {
  ABSL_RETURN_IF_ERROR(fragment.Validate());

  std::uint32_t seq = 0;
  absl::InlinedVector<ReadCompletion, 2> read_completions;
  {
    thread::MutexLock lock(&mu_);
    if (status_.has_value()) {
      return absl::FailedPreconditionError(
          absl::StrCat("Chunk store ", node_id_, " is closed for writes"));
    }

    if (fragment.seq.has_value()) {
      seq = *fragment.seq;
    } else {
      std::uint64_t candidate = total_chunks_put_;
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
    if (batch_final.has_value() && final_seq_.has_value() &&
        batch_final != final_seq_) {
      return absl::FailedPreconditionError(
          "The chunk store already has a different final sequence");
    }
    const std::optional<std::uint32_t> pending_final =
        batch_final.has_value() ? batch_final : final_seq_;
    if (pending_final.has_value()) {
      if (seq > *pending_final) {
        return absl::InvalidArgumentError(
            "A fragment sequence exceeds the final sequence");
      }
      if (highest_seq_.has_value() && *highest_seq_ > *pending_final) {
        return absl::InvalidArgumentError(
            "An existing fragment exceeds the proposed final sequence");
      }
    }

    StoreLivePayloadLocked(seq, std::move(fragment.data));
    AppendArrivalLocked(seq);
    final_seq_ = pending_final;
    if (!pending_reads_.empty()) {
      CollectReadsLocked(&read_completions);
    }
  }
  if (!read_completions.empty()) {
    CompleteReads(std::move(read_completions));
  }
  changed_cv_.SignalAll();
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
  absl::InlinedVector<ReadCompletion, 2> read_completions;
  {
    thread::MutexLock lock(&mu_);
    if (status_.has_value()) {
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
      std::uint64_t candidate = total_chunks_put_;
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
    if (batch_final.has_value() && final_seq_.has_value() &&
        batch_final != final_seq_) {
      return absl::FailedPreconditionError(
          "The chunk store already has a different final sequence");
    }
    const std::optional<std::uint32_t> pending_final =
        batch_final.has_value() ? batch_final : final_seq_;
    if (pending_final.has_value()) {
      for (std::uint32_t seq : assigned) {
        if (seq > *pending_final) {
          return absl::InvalidArgumentError(
              "A fragment sequence exceeds the final sequence");
        }
      }
      const bool has_later =
          highest_seq_.has_value() && *highest_seq_ > *pending_final;
      if (has_later) {
        return absl::InvalidArgumentError(
            "An existing fragment exceeds the proposed final sequence");
      }
    }

    if (overflow_count > 0) {
      chunks_.reserve(chunks_.size() + overflow_count);
    }
    for (size_t index = 0; index < fragments.size(); ++index) {
      StoreLivePayloadLocked(assigned[index], std::move(fragments[index].data));
    }
    for (const std::uint32_t seq : assigned) {
      AppendArrivalLocked(seq);
    }
    final_seq_ = pending_final;
    if (!pending_reads_.empty()) {
      CollectReadsLocked(&read_completions);
    }
  }
  if (!read_completions.empty()) {
    CompleteReads(std::move(read_completions));
  }
  changed_cv_.SignalAll();
  return assigned;
}

absl::StatusOr<absl::Status> LocalChunkStore::CloseWritesSync(
    absl::Status status, bool return_status_if_already_closed) {
  absl::Status published;
  absl::InlinedVector<ReadCompletion, 2> read_completions;
  {
    thread::MutexLock lock(&mu_);
    if (status_.has_value()) {
      if (return_status_if_already_closed) {
        return absl::StatusOr<absl::Status>(std::in_place, *status_);
      }
      absl::StatusOr<absl::Status> result;
      result.AssignStatus(absl::FailedPreconditionError(
          "Chunk store is already closed for writes"));
      return result;
    }
    status_ = std::move(status);
    published = *status_;
    if (!pending_reads_.empty()) {
      CollectReadsLocked(&read_completions);
    }
  }
  if (!read_completions.empty()) {
    CompleteReads(std::move(read_completions));
  }
  changed_cv_.SignalAll();
  return absl::StatusOr<absl::Status>(std::in_place, std::move(published));
}

std::optional<absl::StatusOr<data::NodeFragment>> LocalChunkStore::TryGetSync(
    std::uint32_t seq) {
  thread::MutexLock lock(&mu_);
  return LookupReadLocked(ReadKind::kSequence, seq);
}

std::optional<absl::StatusOr<data::NodeFragment>>
LocalChunkStore::TryGetByArrivalOrderSync(std::uint64_t arrival_order) {
  thread::MutexLock lock(&mu_);
  return LookupReadLocked(ReadKind::kArrivalOrder, arrival_order);
}

std::optional<absl::StatusOr<std::uint32_t>> LocalChunkStore::TryPutSync(
    data::NodeFragment* absl_nonnull fragment) {
  return PutOneSync(std::move(*fragment));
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
  thread::MutexLock lock(&mu_);
  return final_seq_;
}

std::optional<std::optional<absl::Status>>
LocalChunkStore::TryGetWriteStatusSync() const {
  thread::MutexLock lock(&mu_);
  return status_;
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
  // it is answered on the caller's thread. Only a call that genuinely has to
  // wait pays for a fiber.
  std::vector<std::optional<data::NodeFragment>> fragments;
  fragments.reserve(limit + 1);
  {
    thread::MutexLock lock(&mu_);
    if (std::optional<absl::Status> settled =
            CollectNextLocked(&fragments, limit);
        settled.has_value()) {
      if (!settled->ok()) {
        return a11::FailedFuture<
            std::vector<std::optional<data::NodeFragment>>>(*settled);
      }
      return a11::CompletedFuture<
          std::vector<std::optional<data::NodeFragment>>>(std::move(fragments));
    }
  }

  std::shared_ptr<LocalChunkStore> self = shared_from_this();
  return a11::Submit<std::vector<std::optional<data::NodeFragment>>>(
      [self = std::move(self), deadline, limit,
       fragments = std::move(fragments)]() mutable
          -> absl::StatusOr<std::vector<std::optional<data::NodeFragment>>> {
        thread::MutexLock lock(&self->mu_);
        while (true) {
          if (std::optional<absl::Status> collected =
                  self->CollectNextLocked(&fragments, limit);
              collected.has_value()) {
            if (!collected->ok()) {
              return *collected;
            }
            return fragments;
          }
          const thread::WaitResult wait =
              self->changed_cv_.WaitCancelable(&self->mu_, deadline);
          if (wait == thread::WaitResult::kCancelled) {
            if (!fragments.empty()) {
              return fragments;
            }
            return absl::CancelledError("Chunk store operation was cancelled");
          }
          if (wait == thread::WaitResult::kTimedOut) {
            if (std::optional<absl::Status> collected =
                    self->CollectNextLocked(&fragments, limit);
                collected.has_value()) {
              if (!collected->ok()) {
                return *collected;
              }
              return fragments;
            }
            if (!fragments.empty()) {
              return fragments;
            }
            return absl::DeadlineExceededError(
                "Expected seq was not available before the deadline");
          }
        }
      });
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
  thread::MutexLock lock(&mu_);
  if (seq != forgotten_before_) {
    return a11::FailedFuture<data::NodeFragment>(absl::FailedPreconditionError(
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
  return a11::CompletedFuture<data::NodeFragment>(data::NodeFragment{
      .id = node_id_,
      .data = std::move(payload),
      .seq = seq,
      .continued = !final_seq_.has_value() || seq < *final_seq_,
  });
}

a11::Future<data::NodeFragment> LocalChunkStore::ClearData(std::uint32_t seq) {
  thread::MutexLock lock(&mu_);
  Payload* found = FindLivePayloadLocked(seq);
  if (found == nullptr) {
    if (const Payload* cleared = FindPayloadLocked(seq); cleared != nullptr) {
      return a11::CompletedFuture<data::NodeFragment>(data::NodeFragment{
          .id = node_id_,
          .data = *cleared,
          .seq = seq,
          .continued = !final_seq_.has_value() || seq < *final_seq_,
      });
    }
    return a11::FailedFuture<data::NodeFragment>(absl::NotFoundError(
        absl::StrCat("No fragment with seq ", seq, " exists")));
  }
  data::Chunk* chunk = std::get_if<data::Chunk>(found);
  if (chunk == nullptr) {
    return a11::FailedFuture<data::NodeFragment>(absl::UnimplementedError(
        "Clearing a reference fragment is unsupported"));
  }
  data::Chunk original = std::move(*chunk);
  RememberClearedLocked(seq, original.metadata);
  EraseLivePayloadLocked(seq);
  return a11::CompletedFuture<data::NodeFragment>(data::NodeFragment{
      .id = node_id_,
      .data = std::move(original),
      .seq = seq,
      .continued = !final_seq_.has_value() || seq < *final_seq_,
  });
}

a11::Future<std::uint32_t> LocalChunkStore::GetSeqForArrivalOrder(
    std::uint64_t arrival_order) {
  thread::MutexLock lock(&mu_);
  const std::optional<std::uint32_t> seq =
      SequenceForArrivalLocked(arrival_order);
  if (!seq.has_value()) {
    return a11::FailedFuture<std::uint32_t>(absl::NotFoundError(
        absl::StrCat("No fragment has arrival order ", arrival_order)));
  }
  return a11::CompletedFuture<std::uint32_t>(*seq);
}

a11::Future<std::optional<std::uint32_t>> LocalChunkStore::GetFinalSeq() {
  thread::MutexLock lock(&mu_);
  return a11::CompletedFuture<std::optional<std::uint32_t>>(final_seq_);
}

a11::Future<absl::Status> LocalChunkStore::CloseWritesWithStatus(
    absl::Status status, bool return_status_if_already_closed) {
  return a11::CompletedFuture<absl::Status>(
      CloseWritesSync(std::move(status), return_status_if_already_closed));
}

a11::Future<std::optional<absl::Status>> LocalChunkStore::GetWriteStatus() {
  thread::MutexLock lock(&mu_);
  return a11::CompletedFuture<std::optional<absl::Status>>(status_);
}

a11::Future<size_t> LocalChunkStore::Size() {
  thread::MutexLock lock(&mu_);
  return a11::CompletedFuture<size_t>(static_cast<size_t>(total_chunks_put_));
}

absl::StatusOr<std::string> LocalChunkStore::GetId() const {
  return node_id_;
}

}  // namespace a11::stores
