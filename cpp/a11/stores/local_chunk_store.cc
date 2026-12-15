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
#include <exception>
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
#include <absl/time/clock.h>
#include <absl/time/time.h>

#include "a11/concurrency/executor.h"
#include "a11/concurrency/future.h"
#include "a11/data/types.h"
#include "a11/stores/chunk_store.h"
#include "a11/stores/internal/chunk_store_common.h"
#include "thread/boost_primitives.h"
#include "thread/executor.h"
#include "thread/fiber.h"
#include "thread/select.h"
#include "thread/selectables.h"

namespace a11::stores {
namespace {

using internal::CompleteInline;
using internal::WaitForChange;

}  // namespace

struct LocalChunkStore::State
    : public std::enable_shared_from_this<LocalChunkStore::State> {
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
  };

  struct ReadCompletion {
    std::shared_ptr<ReadRequest> request;
    absl::StatusOr<data::NodeFragment> result;
  };

  explicit State(std::string id) : node_id(std::move(id)) {}

  const Payload* absl_nullable FindPayloadLocked(std::uint32_t seq) const
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu) {
    if (const auto live = chunks.find(seq); live != chunks.end()) {
      return &live->second;
    }
    auto cleared = cleared_runs.upper_bound(seq);
    if (cleared == cleared_runs.begin()) {
      return nullptr;
    }
    --cleared;
    return seq <= cleared->second.last_seq ? &cleared->second.payload : nullptr;
  }

  std::optional<std::uint32_t> SequenceForArrivalLocked(
      std::uint64_t arrival) const ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu) {
    auto run =
        std::upper_bound(arrival_runs.begin(), arrival_runs.end(), arrival,
                         [](std::uint64_t value, const ArrivalRun& candidate) {
                           return value < candidate.first_arrival;
                         });
    if (run == arrival_runs.begin()) {
      return std::nullopt;
    }
    --run;
    const std::uint64_t offset = arrival - run->first_arrival;
    if (offset >= run->length) {
      return std::nullopt;
    }
    return static_cast<std::uint32_t>(run->first_seq + offset);
  }

  void AppendArrivalLocked(std::uint32_t seq)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu) {
    if (!arrival_runs.empty() &&
        static_cast<std::uint64_t>(arrival_runs.back().first_seq) +
                arrival_runs.back().length ==
            seq) {
      ++arrival_runs.back().length;
    } else {
      arrival_runs.push_back(ArrivalRun{
          .first_arrival = total_chunks_put, .first_seq = seq, .length = 1});
    }
    ++total_chunks_put;
    highest_seq = highest_seq.has_value() ? std::max(*highest_seq, seq) : seq;
  }

  void RememberClearedLocked(std::uint32_t seq,
                             const std::optional<data::ChunkMetadata>& metadata)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu) {
    auto next = cleared_runs.lower_bound(seq);
    if (next != cleared_runs.begin()) {
      auto previous = std::prev(next);
      if (static_cast<std::uint64_t>(previous->second.last_seq) + 1 == seq &&
          std::get<data::Chunk>(previous->second.payload).metadata ==
              metadata) {
        previous->second.last_seq = seq;
        if (next != cleared_runs.end() &&
            static_cast<std::uint64_t>(seq) + 1 == next->first &&
            std::get<data::Chunk>(next->second.payload).metadata == metadata) {
          previous->second.last_seq = next->second.last_seq;
          cleared_runs.erase(next);
        }
        return;
      }
    }
    std::optional<std::uint32_t> next_key;
    std::uint32_t last_seq = seq;
    if (next != cleared_runs.end() &&
        static_cast<std::uint64_t>(seq) + 1 == next->first &&
        std::get<data::Chunk>(next->second.payload).metadata == metadata) {
      next_key = next->first;
      last_seq = next->second.last_seq;
    }
    cleared_runs.emplace(
        seq, ClearedRun{.last_seq = last_seq,
                        .payload = data::Chunk{.metadata = metadata,
                                               .ref = "__tombstone__"}});
    if (next_key.has_value()) {
      cleared_runs.erase(*next_key);
    }
  }

  a11::Future<data::NodeFragment> Read(ReadKind kind, std::uint64_t value,
                                       absl::Time deadline) {
    {
      thread::MutexLock lock(&mu);
      auto result = LookupReadLocked(kind, value);
      if (result.has_value()) {
        return a11::CompletedFuture<data::NodeFragment>(std::move(*result));
      }
    }

    auto request = std::make_shared<ReadRequest>(kind, value);
    a11::Future<data::NodeFragment> future = request->promise.future();
    const std::weak_ptr<State> weak_state = weak_from_this();
    const std::weak_ptr<ReadRequest> weak_request = request;
    const absl::Status callback_status =
        request->promise.SetCancellationCallback([weak_state, weak_request] {
          const std::shared_ptr<ReadRequest> pending = weak_request.lock();
          if (pending == nullptr || !pending->TryClaim()) {
            return;
          }
          pending->promise
              .SetStatus(absl::CancelledError("Chunk store read was cancelled"))
              .IgnoreError();
          const std::shared_ptr<State> state = weak_state.lock();
          if (state != nullptr) {
            state->RemoveRead(pending.get());
          }
        });
    callback_status.IgnoreError();

    std::vector<ReadCompletion> completions;
    {
      thread::MutexLock lock(&mu);
      std::optional<absl::StatusOr<data::NodeFragment>> result =
          LookupReadLocked(kind, value);
      if (result.has_value() && request->TryClaim()) {
        completions.push_back(ReadCompletion{
            .request = request,
            .result = std::move(*result),
        });
      } else {
        pending_reads.push_back(request);
      }
    }
    CompleteReads(std::move(completions));

    if (!request->completed.load(std::memory_order_acquire) &&
        deadline != absl::InfiniteFuture()) {
      thread::PostAt(deadline, [weak_state, weak_request] {
        const std::shared_ptr<ReadRequest> pending = weak_request.lock();
        if (pending == nullptr || !pending->TryClaim()) {
          return;
        }
        pending->promise
            .SetStatus(absl::DeadlineExceededError(
                "Chunk store fragment was not available before the deadline"))
            .IgnoreError();
        const std::shared_ptr<State> state = weak_state.lock();
        if (state != nullptr) {
          state->RemoveRead(pending.get());
        }
      });
    }
    return future;
  }

  std::optional<absl::StatusOr<data::NodeFragment>> LookupReadLocked(
      ReadKind kind, std::uint64_t value) const
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu) {
    std::optional<std::uint32_t> seq;
    if (kind == ReadKind::kSequence) {
      const auto requested_seq = static_cast<std::uint32_t>(value);
      if (requested_seq < forgotten_before) {
        return absl::FailedPreconditionError(
            "Fragment was exclusively consumed");
      }
      if (FindPayloadLocked(requested_seq) != nullptr) {
        seq = requested_seq;
      }
    } else {
      seq = SequenceForArrivalLocked(value);
      if (seq.has_value()) {
        if (*seq < forgotten_before) {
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
      const auto* chunk = FindPayloadLocked(*seq);
      return data::NodeFragment{
          .id = node_id,
          .data = *chunk,
          .seq = *seq,
          .continued = !final_seq.has_value() || *seq < *final_seq,
      };
    }
    if (!status.has_value()) {
      return std::nullopt;
    }
    if (!status->ok()) {
      return *status;
    }
    return absl::NotFoundError(
        kind == ReadKind::kSequence
            ? absl::StrCat("Chunk store closed without seq ", value)
            : absl::StrCat("Chunk store closed without arrival order ", value));
  }

  void CollectReadsLocked(std::vector<ReadCompletion>* completions)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu) {
    for (auto request = pending_reads.begin();
         request != pending_reads.end();) {
      if ((*request)->completed.load(std::memory_order_acquire)) {
        request = pending_reads.erase(request);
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
      });
      request = pending_reads.erase(request);
    }
  }

  void RemoveRead(const ReadRequest* absl_nonnull request) {
    thread::MutexLock lock(&mu);
    std::erase_if(pending_reads,
                  [request](const std::shared_ptr<ReadRequest>& pending) {
                    return pending.get() == request;
                  });
  }

  static void CompleteReads(std::vector<ReadCompletion> completions) {
    for (ReadCompletion& completion : completions) {
      completion.request->promise.SetResult(std::move(completion.result))
          .IgnoreError();
    }
  }

  /**
   * @brief
   *   Append whatever `Next` can return right now, without ever blocking.
   *
   * Split out of Next() so the common case -- the fragments are already here --
   * can run on the caller's thread. Wrapping the whole loop in a Submit() would
   * spawn a fiber even when nothing needs waiting for, and a fiber spawn costs
   * more than an order of magnitude what the read itself does.
   *
   * @param fragments
   *   Accumulator, appended to. Carries across waits, so a partial batch
   *   collected before a wait is still there after it.
   * @param limit
   *   Maximum fragments to accumulate, counting what is already there.
   * @param waiter
   *   Set to the generation event only when the caller must wait. It is
   *   snapshotted *inside* the lock, which is what closes the lost-wakeup
   *   window -- see WaitForChange().
   * @return
   *   An engaged status when the call has its answer: OK means `fragments` is
   *   that answer, and a non-OK status is the terminal one to fail with.
   *   `std::nullopt` means the caller must wait on `*waiter` and try again.
   */
  std::optional<absl::Status> CollectNext(
      std::vector<std::optional<data::NodeFragment>>& fragments, size_t limit,
      std::shared_ptr<thread::PermanentEvent>* waiter) ABSL_LOCKS_EXCLUDED(mu) {
    thread::MutexLock lock(&mu);
    while (true) {
      if (total_chunks_read > std::numeric_limits<std::uint32_t>::max()) {
        fragments.emplace_back(std::nullopt);
        return absl::OkStatus();
      }
      const auto expected_seq = static_cast<std::uint32_t>(total_chunks_read);
      if (expected_seq < forgotten_before) {
        return absl::FailedPreconditionError(
            "Fragment was exclusively consumed");
      }
      const bool final_was_read =
          final_seq.has_value() && total_chunks_read > *final_seq;
      if (final_was_read) {
        if (status.has_value() && !status->ok()) {
          if (!fragments.empty()) {
            return absl::OkStatus();
          }
          return *status;
        }
        fragments.emplace_back(std::nullopt);
        return absl::OkStatus();
      }

      const auto* found = FindPayloadLocked(expected_seq);
      if (found == nullptr && status.has_value()) {
        if (status->ok()) {
          fragments.emplace_back(std::nullopt);
          return absl::OkStatus();
        }
        if (!fragments.empty()) {
          return absl::OkStatus();
        }
        return *status;
      }
      if (fragments.size() == limit) {
        return absl::OkStatus();
      }
      if (found == nullptr) {
        *waiter = changed.lock();
        if (*waiter == nullptr) {
          *waiter = std::make_shared<thread::PermanentEvent>();
          changed = *waiter;
        }
        return std::nullopt;
      }
      ++total_chunks_read;
      fragments.emplace_back(data::NodeFragment{
          .id = node_id,
          .data = *found,
          .seq = expected_seq,
          .continued = !final_seq.has_value() || expected_seq < *final_seq,
      });
    }
  }

  thread::Mutex mu;
  const std::string node_id;
  absl::InlinedVector<ArrivalRun, 1> arrival_runs ABSL_GUARDED_BY(mu);
  absl::btree_map<std::uint32_t, ClearedRun> cleared_runs ABSL_GUARDED_BY(mu);
  absl::flat_hash_map<std::uint32_t, Payload> chunks ABSL_GUARDED_BY(mu);
  std::optional<std::uint32_t> highest_seq ABSL_GUARDED_BY(mu);
  std::optional<std::uint32_t> final_seq ABSL_GUARDED_BY(mu);
  std::uint64_t total_chunks_put ABSL_GUARDED_BY(mu) = 0;
  std::uint64_t total_chunks_read ABSL_GUARDED_BY(mu) = 0;
  std::uint64_t forgotten_before ABSL_GUARDED_BY(mu) = 0;
  std::optional<absl::Status> status ABSL_GUARDED_BY(mu);
  std::vector<std::shared_ptr<ReadRequest>> pending_reads ABSL_GUARDED_BY(mu);
  std::weak_ptr<thread::PermanentEvent> changed ABSL_GUARDED_BY(mu);
};

absl::StatusOr<std::shared_ptr<LocalChunkStore>> LocalChunkStore::Create(
    std::string node_id) {
  ABSL_RETURN_IF_ERROR(data::ValidateName(node_id));
  return std::make_shared<LocalChunkStore>(
      ConstructorToken{}, std::make_shared<State>(std::move(node_id)));
}

a11::Future<data::NodeFragment> LocalChunkStore::Get(std::uint32_t seq,
                                                     absl::Time deadline) {
  return state_->Read(State::ReadKind::kSequence, seq, deadline);
}

a11::Future<data::NodeFragment> LocalChunkStore::GetByArrivalOrder(
    std::uint64_t arrival_order, absl::Time deadline) {
  return state_->Read(State::ReadKind::kArrivalOrder, arrival_order, deadline);
}

a11::Future<std::vector<std::optional<data::NodeFragment>>>
LocalChunkStore::Next(absl::Time deadline, size_t limit) {
  if (limit == 0) {
    return a11::FailedFuture<std::vector<std::optional<data::NodeFragment>>>(
        absl::InvalidArgumentError("limit must be positive"));
  }
  std::shared_ptr<State> state = state_;

  // The overwhelmingly common case is that the fragments are already here, and
  // it is answered on the caller's thread. Only a call that genuinely has to
  // wait pays for a fiber.
  std::vector<std::optional<data::NodeFragment>> fragments;
  fragments.reserve(limit + 1);
  std::shared_ptr<thread::PermanentEvent> changed;
  std::optional<absl::Status> settled =
      state->CollectNext(fragments, limit, &changed);
  if (settled.has_value()) {
    if (!settled->ok()) {
      return a11::FailedFuture<std::vector<std::optional<data::NodeFragment>>>(
          *settled);
    }
    return a11::CompletedFuture<std::vector<std::optional<data::NodeFragment>>>(
        std::move(fragments));
  }

  return a11::Submit<std::vector<std::optional<data::NodeFragment>>>(
      [state = std::move(state), deadline, limit,
       fragments = std::move(fragments), changed = std::move(changed)]() mutable
          -> absl::StatusOr<std::vector<std::optional<data::NodeFragment>>> {
        while (true) {
          absl::Status wait = WaitForChange(
              changed, deadline,
              absl::StrCat("Expected seq was not available before the "
                           "deadline"));
          if (!wait.ok()) {
            if (!fragments.empty()) {
              return fragments;
            }
            return wait;
          }
          std::optional<absl::Status> collected =
              state->CollectNext(fragments, limit, &changed);
          if (collected.has_value()) {
            if (!collected->ok()) {
              return *collected;
            }
            return fragments;
          }
        }
      });
}

a11::Future<std::uint32_t> LocalChunkStore::Put(data::NodeFragment fragment) {
  return internal::PutOneViaPutMany(
      [this](std::vector<data::NodeFragment> batch) {
        return PutMany(std::move(batch));
      },
      std::move(fragment), "LocalChunkStore");
}

a11::Future<std::vector<std::uint32_t>> LocalChunkStore::PutMany(
    std::vector<data::NodeFragment> fragments) {
  std::shared_ptr<State> state = state_;
  return CompleteInline<std::vector<std::uint32_t>>(
      [state = std::move(state), fragments = std::move(fragments)]() mutable
          -> absl::StatusOr<std::vector<std::uint32_t>> {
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
        std::vector<State::ReadCompletion> read_completions;
        std::shared_ptr<thread::PermanentEvent> notify;
        {
          thread::MutexLock lock(&state->mu);
          if (state->status.has_value()) {
            return absl::FailedPreconditionError(absl::StrCat(
                "Chunk store ", state->node_id, " is closed for writes"));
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
            std::uint64_t candidate = state->total_chunks_put;
            for (size_t index = 0; index < fragments.size(); ++index) {
              while (candidate <= std::numeric_limits<std::uint32_t>::max() &&
                     state->FindPayloadLocked(
                         static_cast<std::uint32_t>(candidate)) != nullptr) {
                ++candidate;
              }
              if (candidate > std::numeric_limits<std::uint32_t>::max()) {
                return absl::ResourceExhaustedError(
                    "Maximum implicit sequence number exceeded");
              }
              assigned.push_back(static_cast<std::uint32_t>(candidate++));
            }
          }
          for (std::uint32_t seq : assigned) {
            if (seq < state->forgotten_before) {
              return absl::FailedPreconditionError(
                  "Cannot rewrite an exclusively consumed fragment");
            }
            if (state->FindPayloadLocked(seq) != nullptr) {
              return absl::AlreadyExistsError(
                  absl::StrCat("A fragment with seq ", seq, " already exists"));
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
          if (batch_final.has_value() && state->final_seq.has_value() &&
              batch_final != state->final_seq) {
            return absl::FailedPreconditionError(
                "The chunk store already has a different final sequence");
          }
          const std::optional<std::uint32_t> pending_final =
              batch_final.has_value() ? batch_final : state->final_seq;
          if (pending_final.has_value()) {
            for (std::uint32_t seq : assigned) {
              if (seq > *pending_final) {
                return absl::InvalidArgumentError(
                    "A fragment sequence exceeds the final sequence");
              }
            }
            const bool has_later = state->highest_seq.has_value() &&
                                   *state->highest_seq > *pending_final;
            if (has_later) {
              return absl::InvalidArgumentError(
                  "An existing fragment exceeds the proposed final sequence");
            }
          }

          // Stage values and reserve both destinations before publishing.
          absl::flat_hash_map<std::uint32_t,
                              std::variant<data::Chunk, data::NodeRef>>
              chunk_nodes;
          for (size_t index = 0; index < fragments.size(); ++index) {
            chunk_nodes.emplace(assigned[index],
                                std::move(fragments[index].data));
          }
          state->chunks.reserve(state->chunks.size() + chunk_nodes.size());
          state->chunks.merge(chunk_nodes);
          for (const auto seq : assigned) {
            state->AppendArrivalLocked(seq);
          }
          state->final_seq = pending_final;
          notify = state->changed.lock();
          state->changed.reset();
          state->CollectReadsLocked(&read_completions);
        }
        State::CompleteReads(std::move(read_completions));
        if (notify != nullptr) {
          notify->Notify();
        }
        return assigned;
      });
}

a11::Future<data::NodeFragment> LocalChunkStore::ForgetData(std::uint32_t seq) {
  std::shared_ptr<State> state = state_;
  return CompleteInline<data::NodeFragment>(
      [state = std::move(state), seq]() -> absl::StatusOr<data::NodeFragment> {
        thread::MutexLock lock(&state->mu);
        if (seq != state->forgotten_before) {
          return absl::FailedPreconditionError(
              "Exclusive consumption requires sequential fragments from zero");
        }
        const auto found = state->chunks.find(seq);
        if (found == state->chunks.end()) {
          return absl::NotFoundError("Fragment to consume does not exist");
        }
        auto payload = std::move(found->second);
        state->chunks.erase(found);
        ++state->forgotten_before;
        return data::NodeFragment{.id = state->node_id,
                                  .data = std::move(payload),
                                  .seq = seq,
                                  .continued = !state->final_seq.has_value() ||
                                               seq < *state->final_seq};
      });
}

a11::Future<data::NodeFragment> LocalChunkStore::ClearData(std::uint32_t seq) {
  std::shared_ptr<State> state = state_;
  return CompleteInline<data::NodeFragment>(
      [state = std::move(state), seq]() -> absl::StatusOr<data::NodeFragment> {
        thread::MutexLock lock(&state->mu);
        const auto found = state->chunks.find(seq);
        if (found == state->chunks.end()) {
          if (const auto* cleared = state->FindPayloadLocked(seq);
              cleared != nullptr) {
            return data::NodeFragment{
                .id = state->node_id,
                .data = *cleared,
                .seq = seq,
                .continued =
                    !state->final_seq.has_value() || seq < *state->final_seq};
          }
          return absl::NotFoundError(
              absl::StrCat("No fragment with seq ", seq, " exists"));
        }
        data::Chunk* chunk = std::get_if<data::Chunk>(&found->second);
        if (chunk == nullptr) {
          return absl::UnimplementedError(
              "Clearing a reference fragment is unsupported");
        }
        data::Chunk original = std::move(*chunk);
        state->RememberClearedLocked(seq, original.metadata);
        state->chunks.erase(found);
        return data::NodeFragment{
            .id = state->node_id,
            .data = std::move(original),
            .seq = seq,
            .continued =
                !state->final_seq.has_value() || seq < *state->final_seq,
        };
      });
}

a11::Future<std::uint32_t> LocalChunkStore::GetSeqForArrivalOrder(
    std::uint64_t arrival_order) {
  std::shared_ptr<State> state = state_;
  return CompleteInline<std::uint32_t>(
      [state = std::move(state),
       arrival_order]() -> absl::StatusOr<std::uint32_t> {
        thread::MutexLock lock(&state->mu);
        const auto seq = state->SequenceForArrivalLocked(arrival_order);
        if (!seq.has_value()) {
          return absl::NotFoundError(
              absl::StrCat("No fragment has arrival order ", arrival_order));
        }
        return *seq;
      });
}

a11::Future<std::optional<std::uint32_t>> LocalChunkStore::GetFinalSeq() {
  std::shared_ptr<State> state = state_;
  return CompleteInline<std::optional<std::uint32_t>>(
      [state =
           std::move(state)]() -> absl::StatusOr<std::optional<std::uint32_t>> {
        thread::MutexLock lock(&state->mu);
        return state->final_seq;
      });
}

a11::Future<absl::Status> LocalChunkStore::CloseWritesWithStatus(
    absl::Status status, bool return_status_if_already_closed) {
  std::shared_ptr<State> state = state_;
  return CompleteInline<absl::Status>(
      [state = std::move(state), status = std::move(status),
       return_status_if_already_closed]() mutable
          -> absl::StatusOr<absl::Status> {
        absl::Status published;
        std::vector<State::ReadCompletion> read_completions;
        std::shared_ptr<thread::PermanentEvent> notify;
        {
          thread::MutexLock lock(&state->mu);
          if (state->status.has_value()) {
            if (return_status_if_already_closed) {
              return absl::StatusOr<absl::Status>(std::in_place,
                                                  *state->status);
            }
            absl::StatusOr<absl::Status> result;
            result.AssignStatus(absl::FailedPreconditionError(
                "Chunk store is already closed for writes"));
            return result;
          }
          state->status = std::move(status);
          published = *state->status;
          notify = state->changed.lock();
          state->changed.reset();
          state->CollectReadsLocked(&read_completions);
        }
        State::CompleteReads(std::move(read_completions));
        if (notify != nullptr) {
          notify->Notify();
        }
        return absl::StatusOr<absl::Status>(std::in_place,
                                            std::move(published));
      });
}

a11::Future<std::optional<absl::Status>> LocalChunkStore::GetWriteStatus() {
  thread::MutexLock lock(&state_->mu);
  return a11::CompletedFuture<std::optional<absl::Status>>(state_->status);
}

a11::Future<size_t> LocalChunkStore::Size() {
  std::shared_ptr<State> state = state_;
  return CompleteInline<size_t>(
      [state = std::move(state)]() -> absl::StatusOr<size_t> {
        thread::MutexLock lock(&state->mu);
        return static_cast<size_t>(state->total_chunks_put);
      });
}

absl::StatusOr<std::string> LocalChunkStore::GetId() const {
  return state_->node_id;
}

}  // namespace a11::stores
