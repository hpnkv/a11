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

#include "a11/stores/chunk_store_reader.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <deque>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include <absl/base/no_destructor.h>
#include <absl/container/inlined_vector.h>
#include <absl/log/log.h>
#include <absl/status/status.h>
#include <absl/status/statusor.h>
#include <absl/strings/str_cat.h>
#include <absl/time/clock.h>
#include <absl/time/time.h>

#include "a11/concurrency/callback_scheduler.h"
#include "a11/concurrency/executor.h"
#include "a11/concurrency/future.h"
#include "a11/concurrency/inline_pump.h"
#include "a11/data/types.h"
#include "a11/stores/chunk_store.h"
#include "thread/boost_primitives.h"
#include "thread/executor.h"

namespace a11::stores {

absl::Status ChunkStoreReaderOptions::Validate() const {
  constexpr std::uint64_t kMaximum = std::uint64_t{1} << 32U;
  if (!preserve_popped_metadata && (!pop_chunks || !ordered || offset != 0)) {
    return absl::InvalidArgumentError(
        "Forgetting consumed metadata requires exclusive ordered reads from "
        "zero");
  }
  if (follow_node_refs && (!ordered || pop_chunks)) {
    return absl::InvalidArgumentError(
        "Following references requires ordered, non-destructive reads");
  }
  if (max_ref_depth == 0 || max_ref_depth > 64 || max_ref_breadth == 0 ||
      max_ref_breadth > 64) {
    return absl::OutOfRangeError("Reference depth and breadth must be 1..64");
  }
  if (num_chunks_to_buffer > kMaximum) {
    return absl::OutOfRangeError("num_chunks_to_buffer exceeds 2^32");
  }
  if (max_chunks_to_read.has_value() && *max_chunks_to_read > kMaximum) {
    return absl::OutOfRangeError("max_chunks_to_read exceeds 2^32");
  }
  return absl::OkStatus();
}

struct ChunkStoreReader::State
    : public std::enable_shared_from_this<ChunkStoreReader::State> {
  using NextResult = std::optional<data::NodeFragment>;

  struct Request {
    [[nodiscard]] bool TryClaim() {
      return !completed.exchange(true, std::memory_order_acq_rel);
    }

    std::atomic<bool> completed = false;
    a11::Promise<NextResult> promise;
  };

  enum class CompletionKind { kFragment, kEnd, kError };

  struct Completion {
    std::shared_ptr<Request> request;
    CompletionKind kind;
    std::optional<data::NodeFragment> fragment;
    absl::Status status;
  };

  struct Fetch {
    std::uint64_t position;
    a11::Future<data::NodeFragment> future;
  };

  enum class Operation { kNone, kFetch, kClear };

  State(std::shared_ptr<ChunkStore> chunk_store,
        ChunkStoreReaderOptions reader_options)
      : store(std::move(chunk_store)),
        options(reader_options),
        position(reader_options.offset),
        next_fetch_position(reader_options.offset) {}

  static a11::internal::CallbackScheduler& Scheduler() {
    static absl::NoDestructor<a11::internal::CallbackScheduler> scheduler;
    return *scheduler;
  }

  void Wake() {
    bool schedule = false;
    {
      thread::MutexLock lock(&mu);
      if (!queued) {
        queued = true;
        schedule = true;
      }
    }
    if (schedule) {
      Scheduler().Schedule([self = shared_from_this()] { self->Drive(); });
    }
  }

  void Cancel() {
    std::vector<Completion> completions;
    a11::Future<data::NodeFragment> active;
    absl::InlinedVector<Fetch, 1> outstanding;
    {
      thread::MutexLock lock(&mu);
      if (!status.has_value()) {
        status = absl::AbortedError("ChunkStoreReader was cancelled");
      }
      CollectAvailableLocked(&completions);
      active = active_operation;
      // Bumping the generation makes every outstanding fetch's completion a
      // no-op, so a late arrival cannot resurrect a cancelled reader.
      ++fetch_generation;
      fetches_in_flight = 0;
      arrived.clear();
      outstanding.swap(active_fetches);
    }
    Complete(std::move(completions));
    if (active.valid()) {
      (void)active.Cancel();
    }
    for (Fetch& fetch : outstanding) {
      if (fetch.future.valid()) {
        (void)fetch.future.Cancel();
      }
    }
    MaybeCompleteDone();
  }

  /**
   * @brief Pops up to `limit` prefetched fragments without waiting.
   *
   * Returns none while earlier reads are queued, preserving request order.
   * NextMany handles terminal states through the single-fragment path.
   */
  std::vector<data::NodeFragment> TakeBuffered(size_t limit) {
    // Drive pending work on the caller's thread before taking fragments.
    Drive();
    std::vector<data::NodeFragment> taken;
    {
      thread::MutexLock lock(&mu);
      if (!pending_reads.empty()) {
        return taken;
      }
      taken.reserve(std::min(limit, buffer.size()));
      while (taken.size() < limit && !buffer.empty()) {
        taken.push_back(std::move(buffer.front()));
        buffer.pop_front();
      }
    }
    // The next caller's Drive() refills the buffer.
    return taken;
  }

  std::optional<data::NodeFragment> TryTakeSimpleBuffered() {
    thread::MutexLock lock(&mu);
    if (!pending_reads.empty() || buffer.empty()) {
      return std::nullopt;
    }
    const auto* chunk = std::get_if<data::Chunk>(&buffer.front().data);
    // A ready NextChunk continuation materializes inline; keep host encoders
    // on the asynchronous path.
    if (chunk == nullptr || chunk->HasObject()) {
      return std::nullopt;
    }
    data::NodeFragment fragment = std::move(buffer.front());
    buffer.pop_front();
    return fragment;
  }

  a11::Future<NextResult> Next(absl::Duration timeout) {
    auto request = std::make_shared<Request>();
    a11::Future<NextResult> future = request->promise.future();
    const std::weak_ptr<State> weak_state = weak_from_this();
    const std::weak_ptr<Request> weak_request = request;
    const absl::Status cancellation_callback =
        request->promise.SetCancellationCallback([weak_state, weak_request] {
          const std::shared_ptr<Request> pending = weak_request.lock();
          if (pending == nullptr || !pending->TryClaim()) {
            return;
          }
          pending->promise
              .SetStatus(
                  absl::CancelledError("ChunkStoreReader Next was cancelled"))
              .IgnoreError();
          const std::shared_ptr<State> state = weak_state.lock();
          if (state != nullptr) {
            state->Wake();
          }
        });
    (void)cancellation_callback;

    // Serve from the buffer on the caller's thread when it can be served.
    std::vector<Completion> completions;
    {
      thread::MutexLock lock(&mu);
      pending_reads.push_back(request);
      CollectAvailableLocked(&completions);
    }
    Complete(std::move(completions));

    // Fetch on the caller's thread before scheduling the pump.
    Drive();

    // Arm a timer only while the request remains outstanding.
    const bool settled = request->completed.load(std::memory_order_acquire);
    if (!settled && timeout != absl::InfiniteDuration()) {
      thread::PostAt(absl::Now() + timeout, [weak_state, weak_request] {
        const std::shared_ptr<Request> pending = weak_request.lock();
        if (pending == nullptr || !pending->TryClaim()) {
          return;
        }
        pending->promise
            .SetStatus(absl::DeadlineExceededError(
                "ChunkStoreReader Next timed out before a fragment was "
                "available"))
            .IgnoreError();
        const std::shared_ptr<State> state = weak_state.lock();
        if (state != nullptr) {
          state->Wake();
        }
      });
    }
    if (settled) {
      // Drive() already refilled the buffer after this request completed.
      return future;
    }
    return future;
  }

  /**
   * @brief Pump ready fragments inline without waiting.
   *
   * Inline completion fills the prefetch buffer for NextMany. The loop bounds
   * stack use on pooled fibers.
   */
  void Drive() {
    DriveInline(&mu, &pump, "ChunkStoreReader", [this] {
      while (DriveOnce()) {}
    });
  }

  /** Maximum concurrent fetches, bounding the prefetch and reorder buffers. */
  static constexpr size_t kMaxFetchesInFlight = 16;

  /** @return Whether the caller should drive again without yielding. */
  bool DriveOnce() {
    std::vector<Completion> completions;

    struct Wanted {
      std::uint64_t position;
      std::uint64_t generation;
    };

    std::vector<Wanted> to_issue;
    bool ordered = true;
    bool terminal = false;
    {
      thread::MutexLock lock(&mu);
      queued = false;
      CollectAvailableLocked(&completions);
      ordered = options.ordered;
      // `pop_chunks` clears each fragment after reading it, which is a second
      // operation per fragment sequenced behind the first.
      const size_t ceiling = options.pop_chunks ? 1 : kMaxFetchesInFlight;
      if (status.has_value() || operation != Operation::kNone) {
        // Terminal requests were collected above; a clear in progress will
        // arrange the next wake-up from its completion callback.
      } else if (options.max_chunks_to_read.has_value() &&
                 *options.max_chunks_to_read == 0) {
        status = absl::OkStatus();
        CollectAvailableLocked(&completions);
      } else {
        while (fetches_in_flight + to_issue.size() < ceiling &&
               HasReadCapacityLocked(to_issue.size())) {
          if (next_fetch_position > std::numeric_limits<std::uint32_t>::max()) {
            if (to_issue.empty() && fetches_in_flight == 0) {
              status = absl::OutOfRangeError(
                  "ChunkStoreReader position exceeds the sequence range");
              CollectAvailableLocked(&completions);
            }
            break;
          }
          // A read this reader has asked for but not yet delivered. Counted
          // against capacity so the prefetch window is the buffer size, not
          // the buffer size plus everything in flight.
          to_issue.push_back(Wanted{.position = next_fetch_position++,
                                    .generation = fetch_generation});
        }
        fetches_in_flight += to_issue.size();
      }
      terminal = status.has_value();
    }
    Complete(std::move(completions));
    // As in FetchArrived: the predicate was already answered under the lock, so
    // taking it again to re-ask is a per-pass acquisition for nothing.
    if (terminal) {
      MaybeCompleteDone();
    }
    if (to_issue.empty()) {
      return false;
    }

    bool drive_again = false;
    for (const Wanted& wanted : to_issue) {
      a11::Future<data::NodeFragment> pending;
      pending = ordered
                    ? store->Get(static_cast<std::uint32_t>(wanted.position),
                                 absl::InfiniteFuture())
                    : store->GetByArrivalOrder(wanted.position,
                                               absl::InfiniteFuture());
      if (pending.IsReady()) {
        // Account for ready fetches in this scheduler pass.
        drive_again =
            FetchArrived(wanted.position, wanted.generation, pending.Await()) ||
            drive_again;
      } else {
        InstallFetch(pending, wanted.position, wanted.generation);
      }
    }
    return drive_again;
  }

  void InstallFetch(const a11::Future<data::NodeFragment>& pending,
                    std::uint64_t position_wanted, std::uint64_t generation) {
    bool cancel = false;
    {
      thread::MutexLock lock(&mu);
      if (generation != fetch_generation) {
        cancel = true;
      } else {
        active_fetches.push_back(
            Fetch{.position = position_wanted, .future = pending});
        cancel = status.has_value();
      }
    }
    pending.OnReady([self = shared_from_this(), position_wanted, generation](
                        const absl::StatusOr<data::NodeFragment>& result) {
      if (self->FetchArrived(position_wanted, generation, result)) {
        self->Drive();
      }
    });
    if (cancel) {
      (void)pending.Cancel();
    }
  }

  // Reorder completed fetches, including errors, before delivery. Returns
  // whether the caller can drive another turn; pending clears resume the pump
  // from their own completion callback.
  bool FetchArrived(std::uint64_t arrived_position, std::uint64_t generation,
                    absl::StatusOr<data::NodeFragment> result) {
    std::vector<Completion> completions;
    bool start_clear = false;
    std::uint32_t clear_seq = 0;
    std::uint64_t clear_generation = 0;
    bool terminal = false;
    a11::Future<data::NodeFragment> completed_fetch;
    {
      thread::MutexLock lock(&mu);
      if (generation != fetch_generation) {
        return false;
      }
      const auto completed =
          std::find_if(active_fetches.begin(), active_fetches.end(),
                       [arrived_position](const Fetch& fetch) {
                         return fetch.position == arrived_position;
                       });
      if (completed != active_fetches.end()) {
        completed_fetch = std::move(completed->future);
        active_fetches.erase(completed);
      }
      if (fetches_in_flight > 0) {
        --fetches_in_flight;
      }
      // Straight through when this arrival is the one being waited for and
      // nothing about it needs the reorder map's judgement.
      const bool straight_through = !status.has_value() &&
                                    !options.pop_chunks && arrived.empty() &&
                                    arrived_position == position &&
                                    result.ok() && result->seq.has_value();
      if (straight_through) {
        // Advances `position` and collects waiters, exactly as the drain would.
        FinishFragmentLocked(std::move(*result), &completions);
      } else {
        // Move fragments into the reorder map to avoid copying payload bytes.
        arrived.insert_or_assign(arrived_position, std::move(result));
        DrainArrivedLocked(&completions, &start_clear, &clear_seq,
                           &clear_generation);
      }
      terminal = status.has_value();
    }
    completed_fetch = {};
    Complete(std::move(completions));
    // Only when there is something for it to do.
    if (terminal) {
      MaybeCompleteDone();
    }

    if (start_clear) {
      a11::Future<data::NodeFragment> pending;
      pending = options.preserve_popped_metadata ? store->ClearData(clear_seq)
                                                 : store->ForgetData(clear_seq);
      InstallClear(pending, clear_generation);
      return false;
    }
    return true;
  }

  void InstallClear(const a11::Future<data::NodeFragment>& pending,
                    std::uint64_t generation) {
    bool cancel = false;
    {
      thread::MutexLock lock(&mu);
      if (operation != Operation::kClear ||
          operation_generation != generation) {
        cancel = true;
      } else {
        active_operation = pending;
        cancel = status.has_value();
      }
    }
    pending.OnReady([self = shared_from_this(), generation](
                        const absl::StatusOr<data::NodeFragment>& result) {
      self->ClearDone(generation, result);
    });
    if (cancel) {
      (void)pending.Cancel();
    }
  }

  void ClearDone(std::uint64_t generation,
                 const absl::StatusOr<data::NodeFragment>& result) {
    std::vector<Completion> completions;
    {
      thread::MutexLock lock(&mu);
      if (operation != Operation::kClear ||
          operation_generation != generation) {
        return;
      }
      active_operation = {};
      operation = Operation::kNone;
      if (status.has_value()) {
        CollectAvailableLocked(&completions);
      } else if (!result.ok()) {
        status = result.status();
        CollectAvailableLocked(&completions);
      } else {
        FinishFragmentLocked(*result, &completions);
      }
    }
    Complete(std::move(completions));
    MaybeCompleteDone();
    Drive();
  }

  void MaybeCompleteDone() {
    a11::Promise<a11::Unit>* promise = nullptr;
    {
      thread::MutexLock lock(&mu);
      if (status.has_value() && !done_completed) {
        done_completed = true;
        if (done_promise.has_value()) {
          promise = &*done_promise;
        }
      }
    }
    if (promise != nullptr) {
      promise->SetValue(a11::Unit{}).IgnoreError();
    }
  }

  a11::Task Done() {
    thread::MutexLock lock(&mu);
    if (!done_promise.has_value()) {
      if (done_completed) {
        return a11::ReadyTask();
      }
      done_promise.emplace();
    }
    return done_promise->future();
  }

  /**
   * @brief Apply arrived fetches in position order.
   *
   * Stops at the first gap or terminal result; later arrivals are discarded.
   */
  void DrainArrivedLocked(std::vector<Completion>* completions,
                          bool* start_clear, std::uint32_t* clear_seq,
                          std::uint64_t* clear_generation)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu) {
    while (!status.has_value()) {
      const auto head = arrived.find(position);
      if (head == arrived.end()) {
        break;
      }
      const absl::StatusOr<data::NodeFragment> result = std::move(head->second);
      arrived.erase(head);

      if (!result.ok()) {
        if (absl::IsNotFound(result.status()) &&
            !options.max_chunks_to_read.has_value()) {
          status = absl::OkStatus();
        } else {
          status = result.status();
        }
        break;
      }
      if (!result->seq.has_value()) {
        status = absl::DataLossError(
            "ChunkStore returned a fragment without a sequence number");
        break;
      }
      if (options.pop_chunks) {
        // One clear at a time, sequenced ahead of any further delivery; the
        // fetch ceiling is 1 in this mode so there is nothing queued behind.
        operation = Operation::kClear;
        *clear_generation = ++operation_generation;
        *clear_seq = *result->seq;
        *start_clear = true;
        return;
      }
      // Advances `position`, which is what lets the next arrival be the head.
      FinishFragmentLocked(*result, completions);
    }
    CollectAvailableLocked(completions);
    if (status.has_value()) {
      // Nothing after a terminal status can be delivered, and holding it only
      // keeps fragments alive.
      arrived.clear();
    }
  }

  void FinishFragmentLocked(data::NodeFragment fragment,
                            std::vector<Completion>* completions)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu) {
    if (options.ordered && options.sticky_mimetype) {
      data::Chunk* chunk = std::get_if<data::Chunk>(&fragment.data);
      if (chunk != nullptr) {
        const std::string mimetype = chunk->GetMimetype();
        if (!mimetype.empty()) {
          if (mimetype != current_mimetype) {
            current_mimetype = mimetype;
          }
        } else if (!current_mimetype.empty()) {
          if (!chunk->metadata.has_value()) {
            chunk->metadata.emplace();
          }
          chunk->metadata->mimetype = current_mimetype;
        }
      }
    }
    const bool continued = fragment.continued;
    // Fetches are serialised through the operation guard, so fragments finish
    // in strictly increasing position order and the freshly read one always
    // belongs at the back of the ordered buffer.
    buffer.push_back(std::move(fragment));

    ++chunks_read;
    ++position;
    if (options.max_chunks_to_read.has_value() &&
        chunks_read == *options.max_chunks_to_read) {
      status = absl::OkStatus();
    } else if (options.ordered && !continued) {
      if (!options.max_chunks_to_read.has_value()) {
        status = absl::OkStatus();
      } else {
        status = absl::OutOfRangeError(
            absl::StrCat("The final fragment arrived after ", chunks_read,
                         " chunks, before max_chunks_to_read=",
                         *options.max_chunks_to_read));
      }
    }
    CollectAvailableLocked(completions);
  }

  [[nodiscard]] size_t ActivePendingReadCountLocked() const
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu) {
    size_t count = 0;
    for (const std::shared_ptr<Request>& request : pending_reads) {
      if (!request->completed.load(std::memory_order_acquire)) {
        ++count;
      }
    }
    return count;
  }

  [[nodiscard]] bool HasReadCapacityLocked(size_t about_to_issue = 0) const
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu) {
    const size_t pending_count = ActivePendingReadCountLocked();
    const size_t capacity =
        static_cast<size_t>(options.num_chunks_to_buffer) + pending_count;
    // Reads already in flight, and results parked waiting for their turn, are
    // fragments this reader has committed to holding.
    const size_t committed =
        buffer.size() + fetches_in_flight + arrived.size() + about_to_issue;
    return committed < capacity;
  }

  std::shared_ptr<Request> PopPendingReadLocked()
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu) {
    while (!pending_reads.empty()) {
      std::shared_ptr<Request> request = std::move(pending_reads.front());
      pending_reads.pop_front();
      if (request->TryClaim()) {
        return request;
      }
    }
    return nullptr;
  }

  void CollectAvailableLocked(std::vector<Completion>* completions)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu) {
    while (!buffer.empty()) {
      std::shared_ptr<Request> request = PopPendingReadLocked();
      if (request == nullptr) {
        break;
      }
      data::NodeFragment fragment = std::move(buffer.front());
      buffer.pop_front();
      completions->push_back(Completion{
          .request = std::move(request),
          .kind = CompletionKind::kFragment,
          .fragment = std::move(fragment),
          .status = absl::OkStatus(),
      });
    }
    if (!status.has_value() || !buffer.empty()) {
      return;
    }
    while (std::shared_ptr<Request> request = PopPendingReadLocked()) {
      completions->push_back(Completion{
          .request = std::move(request),
          .kind = status->ok() ? CompletionKind::kEnd : CompletionKind::kError,
          .fragment = std::nullopt,
          .status = *status,
      });
    }
  }

  static void Complete(std::vector<Completion> completions) {
    for (Completion& completion : completions) {
      switch (completion.kind) {
        case CompletionKind::kFragment:
          completion.request->promise
              .SetValue(NextResult(std::move(*completion.fragment)))
              .IgnoreError();
          break;
        case CompletionKind::kEnd:
          completion.request->promise.SetValue(std::nullopt).IgnoreError();
          break;
        case CompletionKind::kError:
          completion.request->promise.SetStatus(completion.status)
              .IgnoreError();
          break;
      }
    }
  }

  const std::shared_ptr<ChunkStore> store;
  const ChunkStoreReaderOptions options;
  mutable thread::Mutex mu;
  std::uint64_t position ABSL_GUARDED_BY(mu);
  std::uint64_t chunks_read ABSL_GUARDED_BY(mu) = 0;
  std::string current_mimetype ABSL_GUARDED_BY(mu);
  std::optional<absl::Status> status ABSL_GUARDED_BY(mu);
  std::deque<data::NodeFragment> buffer ABSL_GUARDED_BY(mu);
  std::deque<std::shared_ptr<Request>> pending_reads ABSL_GUARDED_BY(mu);
  bool queued ABSL_GUARDED_BY(mu) = false;
  // Re-entry bookkeeping for Drive(); read and written only under mu.
  InlinePumpState pump;
  Operation operation ABSL_GUARDED_BY(mu) = Operation::kNone;
  std::uint64_t operation_generation ABSL_GUARDED_BY(mu) = 0;
  a11::Future<data::NodeFragment> active_operation ABSL_GUARDED_BY(mu);
  // Multi-fetch state.
  std::uint64_t next_fetch_position ABSL_GUARDED_BY(mu);
  size_t fetches_in_flight ABSL_GUARDED_BY(mu) = 0;
  std::uint64_t fetch_generation ABSL_GUARDED_BY(mu) = 0;
  std::map<std::uint64_t, absl::StatusOr<data::NodeFragment>> arrived
      ABSL_GUARDED_BY(mu);
  absl::InlinedVector<Fetch, 1> active_fetches ABSL_GUARDED_BY(mu);
  std::optional<a11::Promise<a11::Unit>> done_promise ABSL_GUARDED_BY(mu);
  bool done_completed ABSL_GUARDED_BY(mu) = false;
};

absl::StatusOr<std::shared_ptr<ChunkStoreReader>> ChunkStoreReader::Create(
    std::shared_ptr<ChunkStore> store, ChunkStoreReaderOptions options,
    std::shared_ptr<ReferenceResolver> resolver) {
  if (store == nullptr) {
    return absl::InvalidArgumentError("store must not be null");
  }
  absl::Status status = options.Validate();
  if (!status.ok()) {
    return status;
  }

  struct MakeSharedEnabler final : ChunkStoreReader {
    explicit MakeSharedEnabler(std::shared_ptr<State> state)
        : ChunkStoreReader(std::move(state)) {}
  };

  std::shared_ptr<ChunkStoreReader> reader =
      std::make_shared<MakeSharedEnabler>(
          std::make_shared<State>(std::move(store), options));
  reader->resolver_ = std::move(resolver);
  reader->EnsureStarted();
  return reader;
}

void ChunkStoreReader::EnsureStarted() {
  state_->Wake();
}

void ChunkStoreReader::Cancel() {
  CancelLogical();
  state_->Cancel();
}

absl::Status ChunkStoreReader::GetStatus() const {
  absl::Status logical_status = GetLogicalStatus();
  if (!logical_status.ok()) {
    return logical_status;
  }
  thread::MutexLock lock(&state_->mu);
  return state_->status.value_or(absl::OkStatus());
}

a11::Task ChunkStoreReader::Done() const {
  return state_->Done();
}

a11::Future<std::optional<data::NodeFragment>> ChunkStoreReader::Next(
    absl::Duration timeout) {
  if (timeout < absl::ZeroDuration() && timeout != absl::InfiniteDuration()) {
    return a11::FailedFuture<std::optional<data::NodeFragment>>(
        absl::InvalidArgumentError("timeout must be non-negative or infinite"));
  }
  return state_->Next(timeout);
}

std::optional<data::NodeFragment> ChunkStoreReader::TryTakeSimpleBuffered() {
  return state_->TryTakeSimpleBuffered();
}

a11::Future<std::vector<std::optional<data::NodeFragment>>>
ChunkStoreReader::NextMany(size_t limit, absl::Duration timeout) {
  using Batch = std::vector<std::optional<data::NodeFragment>>;
  if (limit == 0) {
    return a11::FailedFuture<Batch>(
        absl::InvalidArgumentError("limit must be positive"));
  }
  if (timeout < absl::ZeroDuration() && timeout != absl::InfiniteDuration()) {
    return a11::FailedFuture<Batch>(
        absl::InvalidArgumentError("timeout must be non-negative or infinite"));
  }

  std::vector<data::NodeFragment> buffered = state_->TakeBuffered(limit);
  if (!buffered.empty()) {
    Batch batch;
    batch.reserve(buffered.size());
    for (data::NodeFragment& fragment : buffered) {
      batch.emplace_back(std::move(fragment));
    }
    return a11::CompletedFuture<Batch>(std::move(batch));
  }

  // Nothing prefetched. The fiber disappears from the common path without
  // moving the pump anywhere it was not already driven.
  std::shared_ptr<State> state = state_;
  return a11::ThenAfterWaiting(
      state->Next(timeout), absl::InfiniteFuture(),
      [state, limit](const absl::StatusOr<State::NextResult>& first)
          -> absl::StatusOr<Batch> {
        if (!first.ok()) {
          return first.status();
        }
        Batch batch;
        batch.push_back(*first);
        if (!batch.back().has_value()) {
          return batch;
        }
        for (data::NodeFragment& fragment : state->TakeBuffered(limit - 1)) {
          batch.emplace_back(std::move(fragment));
        }
        return batch;
      });
}

std::shared_ptr<ChunkStore> ChunkStoreReader::store() const {
  return state_->store;
}

ChunkStoreReaderOptions ChunkStoreReader::options() const {
  return state_->options;
}

size_t ChunkStoreReader::buffer_size() const {
  thread::MutexLock lock(&state_->mu);
  return state_->buffer.size();
}

}  // namespace a11::stores
