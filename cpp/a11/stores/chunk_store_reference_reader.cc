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

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <absl/container/inlined_vector.h>
#include <absl/status/status.h>
#include <absl/status/status_builder.h>
#include <absl/status/status_macros.h>
#include <absl/status/statusor.h>
#include <absl/time/clock.h>
#include <absl/time/time.h>

#include "a11/concurrency/executor.h"
#include "a11/data/types.h"
#include "a11/stores/chunk_store_reader.h"
#include "thread/boost_primitives.h"

namespace a11::stores {

struct ChunkStoreReader::LogicalState final : public LogicalChunkStoreReader {
  using NextResult = std::optional<data::NodeFragment>;
  using ReadyResult = std::optional<absl::StatusOr<NextResult>>;

  struct ChunkStep {
    bool skipped;
    NextResult result;
  };

  struct Frame {
    std::shared_ptr<ChunkStore> store;
    std::shared_ptr<ChunkStoreReader> reader;
    std::shared_ptr<ReferenceResolver> resolver;
    std::optional<std::uint64_t> remaining;
    std::string target_id;
  };

  thread::Mutex mu;
  // Inline and concurrent reads must not pass an outstanding simple read.
  thread::Mutex issue_mu;
  size_t issued ABSL_GUARDED_BY(issue_mu) = 0;
  a11::Task simple_barrier ABSL_GUARDED_BY(issue_mu);
  thread::Mutex readers_mu;
  absl::InlinedVector<Frame, 1> frames ABSL_GUARDED_BY(mu);
  absl::InlinedVector<std::shared_ptr<ChunkStoreReader>, 1> active
      ABSL_GUARDED_BY(readers_mu);
  std::atomic<bool> cancelled = false;
  ChunkStoreReaderOptions options;
  absl::Status status ABSL_GUARDED_BY(mu) = absl::OkStatus();
  bool ended ABSL_GUARDED_BY(mu) = false;
  bool root_final ABSL_GUARDED_BY(mu) = false;
  std::string mimetype ABSL_GUARDED_BY(mu);
  std::uint64_t emitted ABSL_GUARDED_BY(mu) = 0;
  ReadyResult prefetched ABSL_GUARDED_BY(mu);

  LogicalState(std::shared_ptr<ChunkStore> root,
               std::shared_ptr<ChunkStoreReader> reader,
               std::shared_ptr<ReferenceResolver> resolver,
               ChunkStoreReaderOptions selected,
               LogicalReaderResumeState resume_state = {})
      : options(selected),
        root_final(resume_state.root_final),
        mimetype(std::move(resume_state.mimetype)) {
    frames.push_back(Frame{
        .store = std::move(root),
        .reader = std::move(reader),
        .resolver = std::move(resolver),
        .remaining = std::nullopt,
        .target_id = {},
    });
    active.push_back(frames.front().reader);
  }

  ~LogicalState() { CancelImpl(); }

  std::shared_ptr<LogicalState> SharedSelf() {
    return std::static_pointer_cast<LogicalState>(shared_from_this());
  }

  std::weak_ptr<LogicalState> WeakSelf() {
    return std::static_pointer_cast<LogicalState>(shared_from_this());
  }

  void CancelImpl() {
    cancelled.store(true, std::memory_order_release);
    absl::InlinedVector<std::shared_ptr<ChunkStoreReader>, 1> readers;
    {
      thread::MutexLock lock(&readers_mu);
      readers = active;
    }
    for (const auto& reader : readers) {
      reader->Cancel();
    }
    thread::MutexLock lock(&mu);
    if (status.ok() && !ended) {
      status = absl::CancelledError("Logical reader cancelled");
    }
  }

  absl::Status StatusImpl() {
    thread::MutexLock lock(&mu);
    if (!status.ok() || frames.empty()) {
      return status;
    }
    return frames.front().reader->GetStatus();
  }

  bool SawFinalImpl() {
    thread::MutexLock lock(&mu);
    return root_final;
  }

  ChunkStep AcceptChunk(data::NodeFragment fragment)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu) {
    auto& chunk = std::get<data::Chunk>(fragment.data);
    if (chunk.IsNull()) {
      if (!fragment.continued && frames.size() == 1) {
        ended = true;
        return {.skipped = false, .result = std::nullopt};
      }
      return {.skipped = true, .result = std::nullopt};
    }
    if (options.sticky_mimetype) {
      if (chunk.metadata.has_value() && !chunk.metadata->mimetype.empty()) {
        mimetype = chunk.metadata->mimetype;
      } else if (!mimetype.empty()) {
        if (!chunk.metadata.has_value()) {
          chunk.metadata = data::ChunkMetadata{};
        }
        chunk.metadata->mimetype = mimetype;
      }
    }
    ++emitted;
    if (options.max_chunks_to_read.has_value() &&
        emitted >= *options.max_chunks_to_read) {
      ended = true;
    }
    return {.skipped = false, .result = std::move(fragment)};
  }

  ReadyResult TryNextReady() {
    thread::MutexLock lock(&mu);
    if (!status.ok()) {
      return absl::StatusOr<NextResult>(status);
    }
    if (ended) {
      return absl::StatusOr<NextResult>(NextResult{});
    }
    if (options.max_chunks_to_read == 0) {
      ended = true;
      return absl::StatusOr<NextResult>(NextResult{});
    }
    if (cancelled.load(std::memory_order_acquire)) {
      return absl::StatusOr<NextResult>(
          absl::CancelledError("Logical reader cancelled"));
    }
    if (frames.size() != 1) {
      return std::nullopt;
    }
    while (auto fragment = frames.front().reader->TryTakeSimpleBuffered()) {
      if (!fragment->continued) {
        root_final = true;
      }
      ChunkStep accepted = AcceptChunk(std::move(*fragment));
      if (!accepted.skipped) {
        return absl::StatusOr<NextResult>(std::move(accepted.result));
      }
    }
    return std::nullopt;
  }

  ReadyResult ApplySingleRootResult(
      absl::StatusOr<NextResult> next,
      std::shared_ptr<ChunkStoreReader>* absl_nonnull retired)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(mu) {
    if (cancelled.load(std::memory_order_acquire)) {
      return absl::StatusOr<NextResult>(
          absl::CancelledError("Logical reader cancelled"));
    }
    if (!status.ok()) {
      return absl::StatusOr<NextResult>(status);
    }
    if (!next.ok()) {
      if (!absl::IsDeadlineExceeded(next.status())) {
        status = next.status();
      }
      return absl::StatusOr<NextResult>(next.status());
    }
    if (!next->has_value()) {
      if (!frames.empty()) {
        *retired = frames.front().reader;
        frames.clear();
      }
      {
        thread::MutexLock readers_lock(&readers_mu);
        active.clear();
      }
      ended = true;
      return absl::StatusOr<NextResult>(NextResult{});
    }
    const auto* chunk = std::get_if<data::Chunk>(&(**next).data);
    if (chunk != nullptr && (!chunk->IsNull() || !(**next).continued)) {
      data::NodeFragment fragment = std::move(**next);
      if (!fragment.continued) {
        root_final = true;
      }
      return absl::StatusOr<NextResult>(
          AcceptChunk(std::move(fragment)).result);
    }
    prefetched = std::move(next);
    return std::nullopt;
  }

  std::optional<a11::Future<NextResult>> TryNextWithoutFiber(
      absl::Duration timeout) {
    std::shared_ptr<ChunkStoreReader> reader;
    {
      thread::MutexLock lock(&mu);
      if (frames.size() != 1 || prefetched.has_value()) {
        return std::nullopt;
      }
      reader = frames.front().reader;
    }

    if (std::optional<absl::StatusOr<NextResult>> sync = reader->TryNextSync();
        sync.has_value()) {
      ReadyResult accepted;
      std::shared_ptr<ChunkStoreReader> retired;
      {
        thread::MutexLock lock(&mu);
        accepted = ApplySingleRootResult(std::move(*sync), &retired);
      }
      if (retired != nullptr) {
        retired->Cancel();
      }
      if (accepted.has_value()) {
        return a11::CompletedFuture<NextResult>(*std::move(accepted));
      }
      // A NodeRef or non-final null chunk was parked in `prefetched`; let
      // Next() dispatch to the fiber traversal.
      return std::nullopt;
    }

    a11::Promise<NextResult> completion;
    a11::Future<NextResult> result = completion.future();
    completion
        .SetCancellationCallback([weak = WeakSelf()] {
          if (auto self = weak.lock()) {
            self->CancelImpl();
          }
        })
        .IgnoreError();
    const absl::Time deadline = timeout == absl::InfiniteDuration()
                                    ? absl::InfiniteFuture()
                                    : absl::Now() + timeout;
    reader->Next(timeout).OnReady(
        [self = SharedSelf(), completion = std::move(completion),
         deadline](const absl::StatusOr<NextResult>& next) mutable {
          ReadyResult accepted;
          std::shared_ptr<ChunkStoreReader> retired;
          {
            thread::MutexLock lock(&self->mu);
            accepted = self->ApplySingleRootResult(next, &retired);
          }
          if (retired != nullptr) {
            retired->Cancel();
          }
          if (accepted.has_value()) {
            completion.SetResult(*std::move(accepted)).IgnoreError();
            return;
          }
          auto followed = a11::Submit<NextResult>([self, deadline] {
            const absl::Duration remaining =
                deadline == absl::InfiniteFuture()
                    ? absl::InfiniteDuration()
                    : std::max(absl::ZeroDuration(), deadline - absl::Now());
            return self->NextBlocking(remaining);
          });
          followed.OnReady(
              [completion = std::move(completion)](
                  const absl::StatusOr<NextResult>& value) mutable {
                completion.SetResult(value).IgnoreError();
              });
        });
    return result;
  }

  absl::StatusOr<std::optional<data::NodeFragment>> NextBlocking(
      absl::Duration timeout) {
    thread::MutexLock lock(&mu);
    if (!status.ok()) {
      return status;
    }
    if (ended) {
      return std::nullopt;
    }
    if (options.max_chunks_to_read == 0) {
      ended = true;
      return std::nullopt;
    }
    const absl::Time deadline = timeout == absl::InfiniteDuration()
                                    ? absl::InfiniteFuture()
                                    : absl::Now() + timeout;
    size_t steps = 0;
    while (!frames.empty()) {
      if (cancelled.load(std::memory_order_acquire)) {
        return absl::CancelledError("Logical reader cancelled");
      }
      if (++steps % 128 == 0) {
        if (deadline != absl::InfiniteFuture() && absl::Now() >= deadline) {
          return absl::DeadlineExceededError("Reference read timed out");
        }
        thread::SleepFor(absl::Microseconds(1));
      }
      Frame& frame = frames.back();
      if (frame.remaining == 0) {
        frame.reader->Cancel();
        {
          thread::MutexLock readers_lock(&readers_mu);
          active.pop_back();
        }
        frames.pop_back();
        continue;
      }
      const absl::Duration remaining_time =
          deadline == absl::InfiniteFuture()
              ? absl::InfiniteDuration()
              : std::max(absl::ZeroDuration(), deadline - absl::Now());
      auto next = prefetched.has_value()
                      ? *std::exchange(prefetched, std::nullopt)
                      : frame.reader->Next(remaining_time).Await();
      if (cancelled.load(std::memory_order_acquire)) {
        return absl::CancelledError("Logical reader cancelled");
      }
      if (!next.ok()) {
        if (absl::IsDeadlineExceeded(next.status())) {
          return next.status();
        }
        status = frame.target_id.empty()
                     ? next.status()
                     : absl::StatusBuilder(next.status()).SetPrepend()
                           << "Reference target '" << frame.target_id << "': ";
        return status;
      }
      if (!next->has_value()) {
        if (frame.remaining.has_value()) {
          status = absl::DataLossError(
              "Referenced node ended before its fragment window");
          return status;
        }
        frame.reader->Cancel();
        {
          thread::MutexLock readers_lock(&readers_mu);
          active.pop_back();
        }
        frames.pop_back();
        continue;
      }
      if (frame.remaining.has_value()) {
        --*frame.remaining;
      }
      auto fragment = std::move(**next);
      if (frames.size() == 1 && !fragment.continued) {
        root_final = true;
      }
      if (auto* reference = std::get_if<data::NodeRef>(&fragment.data)) {
        if (!options.follow_node_refs) {
          status = absl::UnimplementedError("Reference following is disabled");
          return status;
        }
        if (reference->length == 0) {
          continue;
        }
        if (frames.size() > options.max_ref_depth) {
          status = absl::ResourceExhaustedError("Reference depth exceeded");
          return status;
        }
        if (frame.resolver == nullptr) {
          status = absl::NotFoundError("No resolver for referenced node");
          return status;
        }
        auto target = frame.resolver->Resolve(*reference);
        if (!target.ok()) {
          status = target.status();
          return status;
        }
        for (const auto& ancestor : frames) {
          if (ancestor.store == target->store) {
            status = absl::FailedPreconditionError("Reference cycle detected");
            return status;
          }
        }
        auto child_options = options;
        child_options.offset = reference->offset;
        child_options.max_chunks_to_read.reset();
        child_options.sticky_mimetype = false;
        child_options.num_chunks_to_buffer = 0;
        auto child = ChunkStoreReader::CreateInternal(
            target->store, child_options, nullptr, /*start_immediately=*/false);
        if (!child.ok()) {
          status = child.status();
          return status;
        }
        frames.push_back(Frame{target->store, *child, target->resolver,
                               reference->length, reference->id});
        {
          thread::MutexLock readers_lock(&readers_mu);
          active.push_back(*child);
        }
        continue;
      }
      ChunkStep accepted = AcceptChunk(std::move(fragment));
      if (!accepted.skipped) {
        return std::move(accepted.result);
      }
    }
    ended = true;
    return std::nullopt;
  }
};

struct ChunkStoreReader::LogicalHolder {
  thread::Mutex mu;
  std::shared_ptr<LogicalChunkStoreReader> state ABSL_GUARDED_BY(mu);
};

ChunkStoreReader::LogicalState* absl_nonnull LogicalChunkStoreReader::state() {
  return static_cast<ChunkStoreReader::LogicalState*>(this);
}

const ChunkStoreReader::LogicalState* absl_nonnull
LogicalChunkStoreReader::state() const {
  return static_cast<const ChunkStoreReader::LogicalState*>(this);
}

absl::StatusOr<std::shared_ptr<LogicalChunkStoreReader>>
LogicalChunkStoreReader::Create(std::shared_ptr<ChunkStore> store,
                                ChunkStoreReaderOptions options,
                                std::shared_ptr<ReferenceResolver> resolver) {
  return CreateWithResumeState(std::move(store), options, std::move(resolver),
                               {});
}

absl::StatusOr<std::shared_ptr<LogicalChunkStoreReader>>
LogicalChunkStoreReader::CreateWithResumeState(
    std::shared_ptr<ChunkStore> store, ChunkStoreReaderOptions options,
    std::shared_ptr<ReferenceResolver> resolver,
    LogicalReaderResumeState resume_state) {
  ABSL_RETURN_IF_ERROR(options.Validate());
  auto raw_options = options;
  raw_options.max_chunks_to_read.reset();
  raw_options.sticky_mimetype = false;
  auto raw = ChunkStoreReader::CreateInternal(store, raw_options, nullptr,
                                              /*start_immediately=*/false);
  if (!raw.ok()) {
    return raw.status();
  }
  return std::make_shared<ChunkStoreReader::LogicalState>(
      std::move(store), std::move(*raw), std::move(resolver), options,
      std::move(resume_state));
}

void LogicalChunkStoreReader::Cancel() {
  state()->CancelImpl();
}

absl::Status LogicalChunkStoreReader::GetStatus() const {
  return const_cast<ChunkStoreReader::LogicalState*>(state())->StatusImpl();
}

bool LogicalChunkStoreReader::SawFinal() const {
  return const_cast<ChunkStoreReader::LogicalState*>(state())->SawFinalImpl();
}

ChunkStoreReader::~ChunkStoreReader() {
  delete logical_holder_.load(std::memory_order_relaxed);
}

ChunkStoreReader::LogicalHolder* absl_nonnull
ChunkStoreReader::GetLogicalHolder() {
  auto holder = logical_holder_.load(std::memory_order_acquire);
  if (holder != nullptr) {
    return holder;
  }
  auto* created = new LogicalHolder();
  if (logical_holder_.compare_exchange_strong(holder, created,
                                              std::memory_order_release,
                                              std::memory_order_acquire)) {
    return created;
  }
  delete created;
  return holder;
}

absl::StatusOr<std::shared_ptr<LogicalChunkStoreReader>>
ChunkStoreReader::GetLogical() {
  auto holder = GetLogicalHolder();
  thread::MutexLock lock(&holder->mu);
  if (holder->state == nullptr) {
    auto created =
        LogicalChunkStoreReader::Create(store(), options(), resolver_);
    if (!created.ok()) {
      return created.status();
    }
    holder->state = std::move(*created);
  }
  return holder->state;
}

void ChunkStoreReader::CancelLogical() {
  auto holder = logical_holder_.load(std::memory_order_acquire);
  if (holder == nullptr) {
    return;
  }
  std::shared_ptr<LogicalChunkStoreReader> state;
  {
    thread::MutexLock lock(&holder->mu);
    state = holder->state;
  }
  if (state != nullptr) {
    state->Cancel();
  }
}

absl::Status ChunkStoreReader::GetLogicalStatus() const {
  auto holder = logical_holder_.load(std::memory_order_acquire);
  if (holder == nullptr) {
    return absl::OkStatus();
  }
  std::shared_ptr<LogicalChunkStoreReader> state;
  {
    thread::MutexLock lock(&holder->mu);
    state = holder->state;
  }
  return state == nullptr ? absl::OkStatus() : state->GetStatus();
}

bool ChunkStoreReader::LogicalSawFinal() const {
  auto holder = logical_holder_.load(std::memory_order_acquire);
  if (holder == nullptr) {
    return false;
  }
  std::shared_ptr<LogicalChunkStoreReader> state;
  {
    thread::MutexLock lock(&holder->mu);
    state = holder->state;
  }
  return state != nullptr && state->SawFinal();
}

a11::Future<std::optional<data::NodeFragment>> ChunkStoreReader::NextLogical(
    absl::Duration timeout) {
  if (timeout < absl::ZeroDuration() && timeout != absl::InfiniteDuration()) {
    return a11::FailedFuture<std::optional<data::NodeFragment>>(
        absl::InvalidArgumentError("timeout must be non-negative or infinite"));
  }
  auto state = GetLogical();
  if (!state.ok()) {
    return a11::FailedFuture<std::optional<data::NodeFragment>>(state.status());
  }
  return (*state)->Next(timeout);
}

a11::Future<std::optional<data::NodeFragment>> LogicalChunkStoreReader::Next(
    absl::Duration timeout) {
  if (timeout < absl::ZeroDuration() && timeout != absl::InfiniteDuration()) {
    return a11::FailedFuture<std::optional<data::NodeFragment>>(
        absl::InvalidArgumentError("timeout must be non-negative or infinite"));
  }
  ChunkStoreReader::LogicalState* self = state();
  a11::Future<ChunkStoreReader::LogicalState::NextResult> pending;
  {
    thread::MutexLock lock(&self->issue_mu);
    if (self->issued == 0) {
      ChunkStoreReader::LogicalState::ReadyResult ready = self->TryNextReady();
      if (ready.has_value()) {
        return a11::CompletedFuture<ChunkStoreReader::LogicalState::NextResult>(
            *std::move(ready));
      }
    }
    if (self->issued++ == 0) {
      if (auto simple = self->TryNextWithoutFiber(timeout)) {
        pending = std::move(*simple);
        if (pending.IsReady()) {
          --self->issued;
          return pending;
        }
        self->simple_barrier =
            a11::Then(pending, [](const auto&) -> absl::StatusOr<a11::Unit> {
              return a11::Unit{};
            });
      }
    }
    if (!pending.valid()) {
      std::shared_ptr<ChunkStoreReader::LogicalState> shared =
          self->SharedSelf();
      pending = a11::Submit<ChunkStoreReader::LogicalState::NextResult>(
          [shared = std::move(shared), timeout,
           barrier = self->simple_barrier]()
              -> absl::StatusOr<ChunkStoreReader::LogicalState::NextResult> {
            if (barrier.valid()) {
              ABSL_RETURN_IF_ERROR(barrier.Await().status());
            }
            return shared->NextBlocking(timeout);
          });
    }
  }
  std::shared_ptr<ChunkStoreReader::LogicalState> shared = self->SharedSelf();
  pending.OnReady([shared = std::move(shared)](const auto&) {
    thread::MutexLock lock(&shared->issue_mu);
    if (--shared->issued == 0) {
      shared->simple_barrier = {};
    }
  });
  return pending;
}

a11::Future<std::vector<std::optional<data::NodeFragment>>>
ChunkStoreReader::NextLogicalMany(size_t limit, absl::Duration timeout) {
  using Batch = std::vector<std::optional<data::NodeFragment>>;
  if (limit == 0) {
    return a11::FailedFuture<Batch>(
        absl::InvalidArgumentError("Logical read limit must be positive"));
  }
  if (timeout < absl::ZeroDuration() && timeout != absl::InfiniteDuration()) {
    return a11::FailedFuture<Batch>(
        absl::InvalidArgumentError("timeout must be non-negative or infinite"));
  }
  auto state = GetLogical();
  if (!state.ok()) {
    return a11::FailedFuture<Batch>(state.status());
  }
  return (*state)->NextMany(limit, timeout);
}

a11::Future<std::vector<std::optional<data::NodeFragment>>>
LogicalChunkStoreReader::NextMany(size_t limit, absl::Duration timeout) {
  using Batch = std::vector<std::optional<data::NodeFragment>>;
  if (limit == 0) {
    return a11::FailedFuture<Batch>(
        absl::InvalidArgumentError("Logical read limit must be positive"));
  }
  if (timeout < absl::ZeroDuration() && timeout != absl::InfiniteDuration()) {
    return a11::FailedFuture<Batch>(
        absl::InvalidArgumentError("timeout must be non-negative or infinite"));
  }
  ChunkStoreReader::LogicalState* self = state();
  a11::Future<Batch> pending;
  {
    thread::MutexLock lock(&self->issue_mu);
    if (self->issued == 0) {
      Batch result;
      for (size_t index = 0; index < limit; ++index) {
        auto next = self->TryNextReady();
        if (!next.has_value()) {
          break;
        }
        if (!next->ok()) {
          return a11::FailedFuture<Batch>(next->status());
        }
        if (result.empty()) {
          result.reserve(std::min(limit, size_t{32}));
        }
        result.push_back(std::move(**next));
        if (!result.back().has_value()) {
          break;
        }
      }
      if (!result.empty()) {
        return a11::CompletedFuture<Batch>(std::move(result));
      }
    }
    ++self->issued;
    std::shared_ptr<ChunkStoreReader::LogicalState> shared = self->SharedSelf();
    pending = a11::Submit<Batch>(
        [shared = std::move(shared), limit, timeout,
         barrier = self->simple_barrier]() -> absl::StatusOr<Batch> {
          if (barrier.valid()) {
            ABSL_RETURN_IF_ERROR(barrier.Await().status());
          }
          Batch result;
          result.reserve(std::min(limit, size_t{32}));
          for (size_t index = 0; index < limit; ++index) {
            auto next = shared->NextBlocking(index == 0 ? timeout
                                                        : absl::ZeroDuration());
            if (!next.ok()) {
              if (!result.empty() && absl::IsDeadlineExceeded(next.status())) {
                break;
              }
              return next.status();
            }
            result.push_back(std::move(*next));
            if (!result.back().has_value()) {
              break;
            }
          }
          return result;
        });
  }
  std::shared_ptr<ChunkStoreReader::LogicalState> shared = self->SharedSelf();
  pending.OnReady([shared = std::move(shared)](const auto&) {
    thread::MutexLock lock(&shared->issue_mu);
    if (--shared->issued == 0) {
      shared->simple_barrier = {};
    }
  });
  return pending;
}

}  // namespace a11::stores
