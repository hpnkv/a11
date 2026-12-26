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
#include <cstddef>
#include <cstdint>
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
#include "a11/stores/internal/chunk_store_common.h"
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

struct ChunkStoreReader::State final : public ChunkStoreReader {
  using NextResult = std::optional<data::NodeFragment>;

  struct Request {
    using DirectCallback =
        absl::AnyInvocable<void(absl::StatusOr<NextResult>) &&>;

    Request() : sink(std::in_place_type<a11::Promise<NextResult>>) {}

    explicit Request(DirectCallback callback)
        : sink(std::in_place_type<DirectCallback>, std::move(callback)) {}

    [[nodiscard]] bool TryClaim() {
      return !completed.exchange(true, std::memory_order_acq_rel);
    }

    void Deliver(absl::StatusOr<NextResult> result) {
      if (auto* promise = std::get_if<a11::Promise<NextResult>>(&sink);
          promise != nullptr) {
        promise->SetResult(std::move(result)).IgnoreError();
      } else if (auto* cb = std::get_if<DirectCallback>(&sink);
                 cb != nullptr && *cb != nullptr) {
        std::move (*cb)(std::move(result));
      }
    }

    std::atomic<bool> completed = false;
    std::variant<a11::Promise<NextResult>, DirectCallback> sink;
    // Guarded by State::mu while State is alive.
    thread::Timer timeout_timer;
  };

  enum class CompletionKind { kFragment, kEnd, kError };

  struct Completion {
    std::shared_ptr<Request> request;
    CompletionKind kind;
    std::optional<data::NodeFragment> fragment;
    absl::Status status;
    thread::Timer timeout_timer;
  };

  struct Fetch {
    std::uint64_t position;
    a11::Future<data::NodeFragment> future;
    std::shared_ptr<void> direct_handle;
  };

  enum class Operation { kNone, kFetch, kClear };

  State(std::shared_ptr<ChunkStore> chunk_store,
        ChunkStoreReaderOptions reader_options,
        std::shared_ptr<ReferenceResolver> resolver)
      : ChunkStoreReader(std::move(resolver)),
        store(std::move(chunk_store)),
        options(reader_options),
        position(reader_options.offset),
        next_fetch_position(reader_options.offset) {}

  std::shared_ptr<State> SharedSelf() {
    return std::static_pointer_cast<State>(shared_from_this());
  }

  std::weak_ptr<State> WeakSelf() {
    return std::static_pointer_cast<State>(shared_from_this());
  }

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
      Scheduler().Schedule([self = SharedSelf()] { self->Drive(); });
    }
  }

  void OnRequestAborted(Request* absl_nonnull request) {
    thread::Timer timer;
    bool schedule = false;
    {
      thread::MutexLock lock(&mu);
      timer = std::move(request->timeout_timer);
      if (!queued) {
        queued = true;
        schedule = true;
      }
    }
    timer.Cancel();
    if (schedule) {
      Scheduler().Schedule([self = SharedSelf()] { self->Drive(); });
    }
  }

  void CancelState() {
    absl::InlinedVector<Completion, 2> completions;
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
      if (fetch.direct_handle != nullptr) {
        store->CancelDirectRead(fetch.direct_handle);
      } else if (fetch.future.valid()) {
        (void)fetch.future.Cancel();
      }
    }
    MaybeCompleteDone();
  }

  void ApplyStickyMimetypeLocked(data::NodeFragment* absl_nonnull fragment)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu) {
    if (!options.ordered || !options.sticky_mimetype) {
      return;
    }
    data::Chunk* chunk = std::get_if<data::Chunk>(&fragment->data);
    if (chunk == nullptr) {
      return;
    }
    const std::string_view mimetype =
        chunk->metadata.has_value()
            ? std::string_view(chunk->metadata->mimetype)
            : std::string_view{};
    if (!mimetype.empty()) {
      if (mimetype != current_mimetype) {
        current_mimetype.assign(mimetype.data(), mimetype.size());
      }
    } else if (!current_mimetype.empty()) {
      if (!chunk->metadata.has_value()) {
        chunk->metadata.emplace();
      }
      chunk->metadata->mimetype = current_mimetype;
    }
  }

  void AdvanceStateAfterFragmentLocked(bool continued)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu) {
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
  }

  [[nodiscard]] bool ShouldConsumeOnce() const {
    return options.ordered && options.offset == 0 && !options.pop_chunks &&
           store->GetRetentionPolicy() == RetentionPolicy::kConsumeOnce;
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
    if (!taken.empty() && ShouldConsumeOnce() && taken.back().seq.has_value()) {
      store->ConsumeThrough(*taken.back().seq);
    }
    // The next caller's Drive() refills the buffer.
    return taken;
  }

  std::optional<data::NodeFragment> TryTakeSimpleBufferedImpl() {
    std::uint64_t pos = 0;
    std::uint64_t gen = 0;
    std::optional<data::NodeFragment> buffered_fragment;
    {
      thread::MutexLock lock(&mu);
      if (!pending_reads.empty()) {
        return std::nullopt;
      }
      if (!buffer.empty()) {
        const auto* chunk = std::get_if<data::Chunk>(&buffer.front().data);
        // A ready NextChunk continuation materializes inline; keep host
        // encoders on the asynchronous path.
        if (chunk == nullptr || chunk->HasObject()) {
          return std::nullopt;
        }
        buffered_fragment = std::move(buffer.front());
        buffer.pop_front();
      } else if (status.has_value() || !store->SupportsSyncFastPath() ||
                 options.pop_chunks || operation != Operation::kNone ||
                 fetches_in_flight > 0 || !arrived.empty() ||
                 next_fetch_position != position ||
                 position > std::numeric_limits<std::uint32_t>::max()) {
        return std::nullopt;
      } else if (options.max_chunks_to_read.has_value() &&
                 *options.max_chunks_to_read == 0) {
        return std::nullopt;
      } else {
        pos = next_fetch_position++;
        gen = fetch_generation;
        ++fetches_in_flight;
      }
    }
    if (buffered_fragment.has_value()) {
      if (buffered_fragment->seq.has_value() && ShouldConsumeOnce()) {
        store->ConsumeThrough(*buffered_fragment->seq);
      }
      return buffered_fragment;
    }

    std::optional<absl::StatusOr<data::NodeFragment>> sync =
        options.ordered ? store->TryGetSync(static_cast<std::uint32_t>(pos))
                        : store->TryGetByArrivalOrderSync(pos);
    bool terminal = false;
    std::optional<data::NodeFragment> accepted;
    {
      thread::MutexLock lock(&mu);
      if (gen != fetch_generation) {
        return std::nullopt;
      }
      if (sync.has_value() && sync->ok() && (*sync)->seq.has_value() &&
          !status.has_value() && arrived.empty() && pos == position &&
          pending_reads.empty()) {
        const auto* chunk = std::get_if<data::Chunk>(&(*sync)->data);
        if (chunk != nullptr && !chunk->HasObject()) {
          --fetches_in_flight;
          ApplyStickyMimetypeLocked(&**sync);
          const bool continued = (*sync)->continued;
          AdvanceStateAfterFragmentLocked(continued);
          terminal = status.has_value();
          accepted = std::move(**sync);
        } else {
          --fetches_in_flight;
          --next_fetch_position;
        }
      } else {
        --fetches_in_flight;
        --next_fetch_position;
      }
    }
    if (accepted.has_value() && accepted->seq.has_value() &&
        ShouldConsumeOnce()) {
      store->ConsumeThrough(*accepted->seq);
    }
    if (terminal) {
      MaybeCompleteDone();
    }
    return accepted;
  }

  std::optional<absl::StatusOr<NextResult>> TryNextSyncImpl() {
    std::uint64_t pos = 0;
    std::uint64_t gen = 0;
    bool refill_after_pop = false;
    bool complete_done = false;
    std::optional<absl::StatusOr<NextResult>> fast_result;
    {
      thread::MutexLock lock(&mu);
      if (!pending_reads.empty()) {
        return std::nullopt;
      }
      if (!buffer.empty()) {
        data::NodeFragment fragment = std::move(buffer.front());
        buffer.pop_front();
        refill_after_pop =
            !status.has_value() && !store->SupportsSyncFastPath();
        fast_result = absl::StatusOr<NextResult>(std::move(fragment));
      } else if (status.has_value()) {
        if (status->ok()) {
          fast_result = absl::StatusOr<NextResult>(NextResult{});
        } else {
          fast_result = *status;
        }
      } else if (options.max_chunks_to_read.has_value() &&
                 *options.max_chunks_to_read == 0) {
        status = absl::OkStatus();
        complete_done = true;
        fast_result = absl::StatusOr<NextResult>(NextResult{});
      } else if (!store->SupportsSyncFastPath() || options.pop_chunks ||
                 operation != Operation::kNone || fetches_in_flight > 0 ||
                 !arrived.empty() || next_fetch_position != position) {
        return std::nullopt;
      } else if (next_fetch_position >
                 std::numeric_limits<std::uint32_t>::max()) {
        status = absl::OutOfRangeError(
            "ChunkStoreReader position exceeds the sequence range");
        complete_done = true;
        fast_result = *status;
      } else {
        pos = next_fetch_position++;
        gen = fetch_generation;
        ++fetches_in_flight;
      }
    }
    if (fast_result.has_value()) {
      if (fast_result->ok() && ShouldConsumeOnce()) {
        const NextResult& next_fragment = **fast_result;
        if (next_fragment.has_value() && next_fragment->seq.has_value()) {
          store->ConsumeThrough(*next_fragment->seq);
        }
      }
      if (complete_done) {
        MaybeCompleteDone();
      } else if (refill_after_pop) {
        Drive();
      }
      return fast_result;
    }

    std::optional<absl::StatusOr<data::NodeFragment>> sync =
        options.ordered ? store->TryGetSync(static_cast<std::uint32_t>(pos))
                        : store->TryGetByArrivalOrderSync(pos);
    if (!sync.has_value()) {
      thread::MutexLock lock(&mu);
      if (gen == fetch_generation) {
        --fetches_in_flight;
        --next_fetch_position;
      }
      return std::nullopt;
    }

    bool hand_to_fetch_arrived = false;
    bool terminal = false;
    std::optional<absl::StatusOr<NextResult>> immediate;
    {
      thread::MutexLock lock(&mu);
      if (gen != fetch_generation) {
        return status.value_or(
            absl::AbortedError("ChunkStoreReader was cancelled"));
      }
      if (pending_reads.empty() && !status.has_value() && arrived.empty() &&
          pos == position) {
        --fetches_in_flight;
        if (!sync->ok()) {
          if (absl::IsNotFound(sync->status()) &&
              !options.max_chunks_to_read.has_value()) {
            status = absl::OkStatus();
            immediate = absl::StatusOr<NextResult>(NextResult{});
          } else {
            status = sync->status();
            immediate = *status;
          }
          terminal = true;
        } else if (!(*sync)->seq.has_value()) {
          status = absl::DataLossError(
              "ChunkStore returned a fragment without a sequence number");
          immediate = *status;
          terminal = true;
        } else {
          ApplyStickyMimetypeLocked(&**sync);
          const bool continued = (*sync)->continued;
          AdvanceStateAfterFragmentLocked(continued);
          terminal = status.has_value();
          immediate = absl::StatusOr<NextResult>(std::move(**sync));
        }
      } else {
        hand_to_fetch_arrived = true;
      }
    }
    if (hand_to_fetch_arrived) {
      if (FetchArrived(pos, gen, std::move(*sync))) {
        Drive();
      }
      return std::nullopt;
    }
    if (immediate.has_value() && immediate->ok() && ShouldConsumeOnce()) {
      const NextResult& next_fragment = **immediate;
      if (next_fragment.has_value() && next_fragment->seq.has_value()) {
        store->ConsumeThrough(*next_fragment->seq);
      }
    }
    if (terminal) {
      MaybeCompleteDone();
    }
    return immediate;
  }

  a11::Future<NextResult> NextImpl(absl::Duration timeout) {
    if (std::optional<absl::StatusOr<NextResult>> ready = TryNextSyncImpl();
        ready.has_value()) {
      return a11::CompletedFuture<NextResult>(std::move(*ready));
    }

    auto request = std::make_shared<Request>();
    a11::Promise<NextResult>& promise =
        std::get<a11::Promise<NextResult>>(request->sink);
    a11::Future<NextResult> future = promise.future();
    const std::weak_ptr<State> weak_state = WeakSelf();
    const std::weak_ptr<Request> weak_request = request;
    const absl::Status cancellation_callback =
        promise.SetCancellationCallback([weak_state, weak_request] {
          const std::shared_ptr<Request> pending = weak_request.lock();
          if (pending == nullptr || !pending->TryClaim()) {
            return;
          }
          pending->Deliver(
              absl::CancelledError("ChunkStoreReader Next was cancelled"));
          const std::shared_ptr<State> state = weak_state.lock();
          if (state != nullptr) {
            state->OnRequestAborted(pending.get());
          }
        });
    (void)cancellation_callback;

    EnqueueAndDriveRequest(request, timeout);
    return future;
  }

  void NextDirectImpl(
      absl::Duration timeout,
      absl::AnyInvocable<void(absl::StatusOr<NextResult>) &&> on_done) {
    if (std::optional<absl::StatusOr<NextResult>> ready = TryNextSyncImpl();
        ready.has_value()) {
      if (on_done != nullptr) {
        std::move(on_done)(std::move(*ready));
      }
      return;
    }
    auto request = std::make_shared<Request>(std::move(on_done));
    EnqueueAndDriveRequest(request, timeout);
  }

  void EnqueueAndDriveRequest(const std::shared_ptr<Request>& request,
                              absl::Duration timeout) {
    // Serve from the buffer on the caller's thread when it can be served.
    absl::InlinedVector<Completion, 2> completions;
    {
      thread::MutexLock lock(&mu);
      pending_reads.push_back(request);
      CollectAvailableLocked(&completions);
    }
    Complete(std::move(completions));

    // Fetch on the caller's thread before scheduling the pump.
    Drive();

    // Arm a cancellable timer only while the request remains outstanding.
    const bool settled = request->completed.load(std::memory_order_acquire);
    if (!settled && timeout != absl::InfiniteDuration()) {
      const std::weak_ptr<State> weak_state = WeakSelf();
      const std::weak_ptr<Request> weak_request = request;
      thread::Timer timer =
          thread::ScheduleAfter(timeout, [weak_state, weak_request] {
            const std::shared_ptr<Request> pending = weak_request.lock();
            if (pending == nullptr || !pending->TryClaim()) {
              return;
            }
            pending->Deliver(absl::DeadlineExceededError(
                "ChunkStoreReader Next timed out before a fragment was "
                "available"));
            const std::shared_ptr<State> state = weak_state.lock();
            if (state != nullptr) {
              state->OnRequestAborted(pending.get());
            }
          });
      {
        thread::MutexLock lock(&mu);
        if (!request->completed.load(std::memory_order_acquire)) {
          request->timeout_timer = std::move(timer);
        }
      }
      // If settled concurrently, ~Timer() cancels `timer` outside `mu`.
    }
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

  bool DriveOnceSync() {
    absl::InlinedVector<Completion, 2> completions;
    bool want_fetch = false;
    std::uint64_t pos = 0;
    std::uint64_t gen = 0;
    bool ordered = true;
    bool terminal = false;
    {
      thread::MutexLock lock(&mu);
      queued = false;
      CollectAvailableLocked(&completions);
      ordered = options.ordered;
      if (status.has_value() || operation != Operation::kNone ||
          fetches_in_flight > 0) {
        // Terminal requests were collected above; an active fetch or clear
        // will arrange the next wake-up from its completion callback.
      } else if (options.max_chunks_to_read.has_value() &&
                 *options.max_chunks_to_read == 0) {
        status = absl::OkStatus();
        CollectAvailableLocked(&completions);
      } else if (HasReadCapacityLocked(0)) {
        if (next_fetch_position > std::numeric_limits<std::uint32_t>::max()) {
          status = absl::OutOfRangeError(
              "ChunkStoreReader position exceeds the sequence range");
          CollectAvailableLocked(&completions);
        } else {
          pos = next_fetch_position++;
          gen = fetch_generation;
          ++fetches_in_flight;
          want_fetch = true;
        }
      }
      terminal = status.has_value();
    }
    Complete(std::move(completions));
    if (terminal) {
      MaybeCompleteDone();
    }
    if (!want_fetch) {
      return false;
    }

    std::optional<absl::StatusOr<data::NodeFragment>> sync =
        ordered ? store->TryGetSync(static_cast<std::uint32_t>(pos))
                : store->TryGetByArrivalOrderSync(pos);
    if (sync.has_value()) {
      return FetchArrived(pos, gen, std::move(*sync));
    }

    if (store->SupportsDirectRead()) {
      std::shared_ptr<void> handle = store->ReadDirect(
          ordered, pos,
          [self = SharedSelf(), pos,
           gen](absl::StatusOr<data::NodeFragment> result) {
            if (self->FetchArrived(pos, gen, std::move(result))) {
              self->Drive();
            }
          });
      if (handle != nullptr) {
        bool cancel = false;
        {
          thread::MutexLock lock(&mu);
          if (gen != fetch_generation || status.has_value()) {
            cancel = true;
          } else if (fetches_in_flight > 0 && pos >= position &&
                     arrived.find(pos) == arrived.end()) {
            active_fetches.push_back(
                Fetch{.position = pos, .direct_handle = handle});
          }
        }
        if (cancel) {
          store->CancelDirectRead(handle);
        }
      }
      return false;
    }

    a11::Future<data::NodeFragment> pending =
        ordered ? store->Get(static_cast<std::uint32_t>(pos),
                             absl::InfiniteFuture())
                : store->GetByArrivalOrder(pos, absl::InfiniteFuture());
    if (pending.IsReady()) {
      return FetchArrived(pos, gen, pending.Await());
    }
    InstallFetch(pending, pos, gen);
    return false;
  }

  /** @return Whether the caller should drive again without yielding. */
  bool DriveOnce() {
    if (store->SupportsSyncFastPath()) {
      return DriveOnceSync();
    }

    absl::InlinedVector<Completion, 2> completions;

    struct Wanted {
      std::uint64_t position;
      std::uint64_t generation;
    };

    absl::InlinedVector<Wanted, kMaxFetchesInFlight> to_issue;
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
    for (size_t index = 0; index < to_issue.size(); ++index) {
      const Wanted& wanted = to_issue[index];
      if (index > 0) {
        thread::MutexLock lock(&mu);
        if (status.has_value() || wanted.generation != fetch_generation) {
          const size_t unissued = to_issue.size() - index;
          if (wanted.generation == fetch_generation &&
              fetches_in_flight >= unissued) {
            fetches_in_flight -= unissued;
          }
          break;
        }
      }
      a11::Future<data::NodeFragment> pending =
          ordered ? store->Get(static_cast<std::uint32_t>(wanted.position),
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
    pending.OnReady([self = SharedSelf(), position_wanted, generation](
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
    absl::InlinedVector<Completion, 2> completions;
    bool start_clear = false;
    std::uint32_t clear_seq = 0;
    std::uint64_t clear_generation = 0;
    bool terminal = false;
    a11::Future<data::NodeFragment> completed_fetch;
    std::shared_ptr<void> completed_direct;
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
        completed_direct = std::move(completed->direct_handle);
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
    completed_direct.reset();
    Complete(std::move(completions));
    // Only when there is something for it to do.
    if (terminal) {
      MaybeCompleteDone();
    }

    if (start_clear) {
      a11::Future<data::NodeFragment> pending =
          options.preserve_popped_metadata ? store->ClearData(clear_seq)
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
    pending.OnReady([self = SharedSelf(), generation](
                        const absl::StatusOr<data::NodeFragment>& result) {
      self->ClearDone(generation, result);
    });
    if (cancel) {
      (void)pending.Cancel();
    }
  }

  void ClearDone(std::uint64_t generation,
                 const absl::StatusOr<data::NodeFragment>& result) {
    absl::InlinedVector<Completion, 2> completions;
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
    std::optional<a11::Promise<a11::Unit>> promise;
    {
      thread::MutexLock lock(&mu);
      if (status.has_value() && !done_completed) {
        done_completed = true;
        promise = std::exchange(done_promise, std::nullopt);
      }
    }
    if (promise.has_value()) {
      promise->SetValue(a11::Unit{}).IgnoreError();
    }
  }

  a11::Task DoneImpl() {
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
  void DrainArrivedLocked(
      absl::InlinedVector<Completion, 2>* absl_nonnull completions,
      bool* absl_nonnull start_clear, std::uint32_t* absl_nonnull clear_seq,
      std::uint64_t* absl_nonnull clear_generation)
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

  void FinishFragmentLocked(
      data::NodeFragment fragment,
      absl::InlinedVector<Completion, 2>* absl_nonnull completions)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu) {
    ApplyStickyMimetypeLocked(&fragment);
    const bool continued = fragment.continued;
    // Fetches are serialised through the operation guard, so fragments finish
    // in strictly increasing position order and the freshly read one always
    // belongs at the back of the ordered buffer.
    buffer.push_back(std::move(fragment));
    AdvanceStateAfterFragmentLocked(continued);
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

  void CollectAvailableLocked(
      absl::InlinedVector<Completion, 2>* absl_nonnull completions)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu) {
    while (!buffer.empty()) {
      std::shared_ptr<Request> request = PopPendingReadLocked();
      if (request == nullptr) {
        break;
      }
      data::NodeFragment fragment = std::move(buffer.front());
      buffer.pop_front();
      thread::Timer timer = std::move(request->timeout_timer);
      completions->push_back(Completion{
          .request = std::move(request),
          .kind = CompletionKind::kFragment,
          .fragment = std::move(fragment),
          .status = absl::OkStatus(),
          .timeout_timer = std::move(timer),
      });
    }
    if (!status.has_value() || !buffer.empty()) {
      return;
    }
    while (std::shared_ptr<Request> request = PopPendingReadLocked()) {
      thread::Timer timer = std::move(request->timeout_timer);
      completions->push_back(Completion{
          .request = std::move(request),
          .kind = status->ok() ? CompletionKind::kEnd : CompletionKind::kError,
          .fragment = std::nullopt,
          .status = *status,
          .timeout_timer = std::move(timer),
      });
    }
  }

  void Complete(absl::InlinedVector<Completion, 2> completions) {
    if (ShouldConsumeOnce()) {
      std::optional<std::uint32_t> max_consumed_seq;
      for (const Completion& completion : completions) {
        if (completion.kind == CompletionKind::kFragment &&
            completion.fragment.has_value() &&
            completion.fragment->seq.has_value()) {
          max_consumed_seq =
              max_consumed_seq.has_value()
                  ? std::max(*max_consumed_seq, *completion.fragment->seq)
                  : *completion.fragment->seq;
        }
      }
      if (max_consumed_seq.has_value()) {
        store->ConsumeThrough(*max_consumed_seq);
      }
    }
    for (Completion& completion : completions) {
      completion.timeout_timer.Cancel();
      switch (completion.kind) {
        case CompletionKind::kFragment:
          completion.request->Deliver(
              NextResult(std::move(*completion.fragment)));
          break;
        case CompletionKind::kEnd:
          completion.request->Deliver(NextResult{});
          break;
        case CompletionKind::kError:
          completion.request->Deliver(completion.status);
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
  internal::SmallFifo<data::NodeFragment, 2> buffer ABSL_GUARDED_BY(mu);
  internal::SmallFifo<std::shared_ptr<Request>, 2> pending_reads
      ABSL_GUARDED_BY(mu);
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

ChunkStoreReader::State* absl_nonnull ChunkStoreReader::state() {
  return static_cast<State*>(this);
}

const ChunkStoreReader::State* absl_nonnull ChunkStoreReader::state() const {
  return static_cast<const State*>(this);
}

absl::StatusOr<std::shared_ptr<ChunkStoreReader>>
ChunkStoreReader::CreateInternal(std::shared_ptr<ChunkStore> store,
                                 ChunkStoreReaderOptions options,
                                 std::shared_ptr<ReferenceResolver> resolver,
                                 bool start_immediately) {
  if (store == nullptr) {
    return absl::InvalidArgumentError("store must not be null");
  }
  absl::Status status = options.Validate();
  if (!status.ok()) {
    return status;
  }
  std::shared_ptr<ChunkStoreReader> reader =
      std::make_shared<State>(std::move(store), options, std::move(resolver));
  if (start_immediately) {
    reader->EnsureStarted();
  }
  return reader;
}

absl::StatusOr<std::shared_ptr<ChunkStoreReader>> ChunkStoreReader::Create(
    std::shared_ptr<ChunkStore> store, ChunkStoreReaderOptions options,
    std::shared_ptr<ReferenceResolver> resolver) {
  return CreateInternal(std::move(store), options, std::move(resolver),
                        /*start_immediately=*/true);
}

void ChunkStoreReader::EnsureStarted() {
  state()->Wake();
}

void ChunkStoreReader::Cancel() {
  CancelLogical();
  state()->CancelState();
}

absl::Status ChunkStoreReader::GetStatus() const {
  absl::Status logical_status = GetLogicalStatus();
  if (!logical_status.ok()) {
    return logical_status;
  }
  const State* self = state();
  thread::MutexLock lock(&self->mu);
  return self->status.value_or(absl::OkStatus());
}

a11::Task ChunkStoreReader::Done() const {
  return const_cast<State*>(state())->DoneImpl();
}

a11::Future<std::optional<data::NodeFragment>> ChunkStoreReader::Next(
    absl::Duration timeout) {
  if (timeout < absl::ZeroDuration() && timeout != absl::InfiniteDuration()) {
    return a11::FailedFuture<std::optional<data::NodeFragment>>(
        absl::InvalidArgumentError("timeout must be non-negative or infinite"));
  }
  return state()->NextImpl(timeout);
}

std::optional<data::NodeFragment> ChunkStoreReader::TryTakeSimpleBuffered() {
  return state()->TryTakeSimpleBufferedImpl();
}

std::optional<absl::StatusOr<std::optional<data::NodeFragment>>>
ChunkStoreReader::TryNextSync() {
  return state()->TryNextSyncImpl();
}

void ChunkStoreReader::NextDirect(
    absl::Duration timeout,
    absl::AnyInvocable<
        void(absl::StatusOr<std::optional<data::NodeFragment>>) &&>
        on_done) {
  if (timeout < absl::ZeroDuration() && timeout != absl::InfiniteDuration()) {
    if (on_done != nullptr) {
      std::move(on_done)(absl::InvalidArgumentError(
          "timeout must be non-negative or infinite"));
    }
    return;
  }
  state()->NextDirectImpl(timeout, std::move(on_done));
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

  State* self = state();
  std::vector<data::NodeFragment> buffered = self->TakeBuffered(limit);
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
  std::shared_ptr<State> shared = self->SharedSelf();
  return a11::ThenAfterWaiting(
      self->NextImpl(timeout), absl::InfiniteFuture(),
      [shared, limit](const absl::StatusOr<State::NextResult>& first)
          -> absl::StatusOr<Batch> {
        if (!first.ok()) {
          return first.status();
        }
        Batch batch;
        batch.push_back(*first);
        if (!batch.back().has_value()) {
          return batch;
        }
        for (data::NodeFragment& fragment : shared->TakeBuffered(limit - 1)) {
          batch.emplace_back(std::move(fragment));
        }
        return batch;
      });
}

std::shared_ptr<ChunkStore> ChunkStoreReader::store() const {
  return state()->store;
}

ChunkStoreReaderOptions ChunkStoreReader::options() const {
  return state()->options;
}

size_t ChunkStoreReader::buffer_size() const {
  const State* self = state();
  thread::MutexLock lock(&self->mu);
  return self->buffer.size();
}

}  // namespace a11::stores
