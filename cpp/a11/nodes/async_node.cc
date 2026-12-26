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

#include "a11/nodes/async_node.h"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include <absl/base/no_destructor.h>
#include <absl/log/log.h>
#include <absl/status/status.h>
#include <absl/status/status_macros.h>
#include <absl/status/statusor.h>
#include <absl/time/clock.h>
#include <absl/time/time.h>

#include "a11/concurrency/executor.h"
#include "a11/concurrency/future.h"
#include "a11/data/serialization.h"
#include "a11/data/types.h"
#include "a11/nodes/node_map.h"
#include "a11/stores/chunk_store.h"
#include "a11/stores/chunk_store_reader.h"
#include "a11/stores/chunk_store_writer.h"
#include "thread/boost_primitives.h"

namespace a11::nodes {
namespace {

// Performs one stackless observation cycle on `store`:
// - Ok(true): a new fragment arrived while the store is still open; check again
// - Ok(false): logical completion reached (or store closed cleanly)
// - Error: store failed/aborted or the step was cancelled
a11::Future<bool> ObserveCompletionStep(
    const std::shared_ptr<stores::ChunkStore>& store) {
  return a11::ThenAsync(
      store->GetWriteStatus(),
      [store](const absl::StatusOr<std::optional<absl::Status>>& status)
          -> a11::Future<bool> {
        if (!status.ok()) {
          return a11::FailedFuture<bool>(status.status());
        }
        if (status->has_value()) {
          return (*status)->ok() ? a11::ReadyFuture<bool>(false)
                                 : a11::FailedFuture<bool>(**status);
        }
        return a11::ThenAsync(
            store->Size(),
            [store](const absl::StatusOr<size_t>& size) -> a11::Future<bool> {
              if (!size.ok()) {
                return a11::FailedFuture<bool>(size.status());
              }
              return a11::ThenAsync(
                  store->GetFinalSeq(),
                  [store, count = *size](
                      const absl::StatusOr<std::optional<std::uint32_t>>& final)
                      -> a11::Future<bool> {
                    if (!final.ok()) {
                      return a11::FailedFuture<bool>(final.status());
                    }
                    if (final->has_value() &&
                        count >= static_cast<std::uint64_t>(**final) + 1) {
                      return a11::ReadyFuture<bool>(false);
                    }
                    return a11::ThenAsync(
                        store->GetByArrivalOrder(count),
                        [store](
                            const absl::StatusOr<data::NodeFragment>& arrived)
                            -> a11::Future<bool> {
                          if (arrived.ok()) {
                            return a11::ReadyFuture<bool>(true);
                          }
                          return a11::Then(
                              store->GetWriteStatus(),
                              [reason = arrived.status()](
                                  const absl::StatusOr<
                                      std::optional<absl::Status>>&
                                      write_status) -> absl::StatusOr<bool> {
                                const absl::Status terminal =
                                    write_status.ok() &&
                                            write_status->has_value()
                                        ? **write_status
                                        : reason;
                                if (terminal.ok()) {
                                  return false;
                                }
                                return terminal;
                              });
                        });
                  });
            });
      });
}

// Drives repeated ObserveCompletionStep() cycles in O(1) memory and stack
// depth (avoiding unbounded recursive ThenAsync chains across long streams).
struct CompletionLoop final : std::enable_shared_from_this<CompletionLoop> {
  explicit CompletionLoop(std::shared_ptr<stores::ChunkStore> backing_store)
      : store(std::move(backing_store)) {}

  std::shared_ptr<stores::ChunkStore> store;
  a11::SharedPromise<a11::Unit> promise;
  thread::Mutex mu;
  bool cancelled ABSL_GUARDED_BY(mu) = false;
  a11::Future<bool> pending ABSL_GUARDED_BY(mu);

  void Cancel() {
    a11::Future<bool> to_cancel;
    {
      thread::MutexLock lock(&mu);
      if (cancelled) {
        return;
      }
      cancelled = true;
      to_cancel = std::move(pending);
    }
    if (to_cancel.valid()) {
      to_cancel.Cancel().IgnoreError();
    }
    a11::ResolveTask(
        &promise, absl::CancelledError("Node completion observation cancelled"))
        .IgnoreError();
  }

  void Drive(a11::Future<bool> step) {
    while (true) {
      if (step.IsReady()) {
        const absl::StatusOr<bool> result = step.Await();
        if (!result.ok()) {
          a11::ResolveTask(&promise, result.status()).IgnoreError();
          return;
        }
        if (!*result) {
          a11::ResolveTask(&promise, absl::OkStatus()).IgnoreError();
          return;
        }
        {
          thread::MutexLock lock(&mu);
          if (cancelled) {
            return;
          }
        }
        step = ObserveCompletionStep(store);
        continue;
      }

      bool already_cancelled = false;
      {
        thread::MutexLock lock(&mu);
        already_cancelled = cancelled;
        if (!already_cancelled) {
          pending = step;
        }
      }
      if (already_cancelled) {
        step.Cancel().IgnoreError();
        return;
      }

      step.OnReady(
          [self = shared_from_this()](const absl::StatusOr<bool>& result) {
            {
              thread::MutexLock lock(&self->mu);
              if (self->cancelled) {
                return;
              }
              self->pending = {};
            }
            if (!result.ok()) {
              a11::ResolveTask(&self->promise, result.status()).IgnoreError();
              return;
            }
            if (!*result) {
              a11::ResolveTask(&self->promise, absl::OkStatus()).IgnoreError();
              return;
            }
            self->Drive(ObserveCompletionStep(self->store));
          });
      return;
    }
  }
};

std::shared_ptr<data::SerializationRegistry> GlobalRegistryPointer() {
  static const absl::NoDestructor<std::shared_ptr<data::SerializationRegistry>>
      registry(std::shared_ptr<data::SerializationRegistry>(
          &data::GlobalSerializationRegistry(),
          [](data::SerializationRegistry*) {}));
  return *registry;
}

/// The terminator Finalize() writes when the producer has no last value.
data::Chunk NullChunk() {
  return data::Chunk{
      .metadata = data::ChunkMetadata{.mimetype = "application/octet-stream"}};
}

void MaybeLogWriteFailure(const absl::Status& status, std::string_view what,
                          const stores::ChunkStore& store, bool was_cancelled,
                          const std::optional<absl::Status>& aborted) {
  if (status.ok() || absl::IsCancelled(status)) {
    return;
  }
  // A competing close after intentional cancellation is not a new failure.
  if (absl::IsFailedPrecondition(status) || absl::IsAborted(status)) {
    if (was_cancelled || (aborted && absl::IsCancelled(*aborted))) {
      return;
    }
  }
  LOG(WARNING) << "AsyncNode " << store.GetId().value_or("<unknown>") << " "
               << what << " failed: " << status;
}

void MaybeLogWriteFailure(const absl::Status& status, std::string_view what,
                          const stores::ChunkStore& store,
                          const stores::ChunkStoreWriter& writer) {
  MaybeLogWriteFailure(status, what, store, writer.WasCancelled(),
                       writer.GetAbortStatus());
}

// A producer that does not wait is not a producer that does not care. Nobody
// holds the awaitable, so a rejected write or a store that refuses to close
// would otherwise be visible only to whoever thinks to read GetWriterStatus().
template <typename T>
void LogIfFailed(const a11::Future<T>& pending, std::string_view what,
                 const std::shared_ptr<stores::ChunkStore>& store,
                 std::shared_ptr<stores::ChunkStoreWriter> writer) {
  if (pending.IsReady()) {
    const absl::Status status = pending.Await().status();
    if (!status.ok()) {
      MaybeLogWriteFailure(status, what, *store, *writer);
    }
    return;
  }
  pending.OnReady([what, store, writer = std::move(writer)](
                      const absl::StatusOr<T>& result) {
    if (!result.ok()) {
      MaybeLogWriteFailure(result.status(), what, *store, *writer);
    }
  });
}

}  // namespace

absl::Status AsyncNode::Initialize() {
  if (store_ == nullptr) {
    return absl::InvalidArgumentError("store must not be null");
  }
  thread::MutexLock lock(&mu_);
  ABSL_RETURN_IF_ERROR(reader_options_.Validate());
  ABSL_RETURN_IF_ERROR(writer_options_.Validate());
  if (serialization_registry_ == nullptr) {
    serialization_registry_ = GlobalRegistryPointer();
  }
  return absl::OkStatus();
}

absl::StatusOr<std::shared_ptr<AsyncNode>> AsyncNode::CreateShared(
    std::shared_ptr<stores::ChunkStore> store,
    std::shared_ptr<data::SerializationRegistry> serialization_registry,
    stores::ChunkStoreReaderOptions reader_options,
    stores::ChunkStoreWriterOptions writer_options) {
  if (store == nullptr) {
    return absl::InvalidArgumentError("store must not be null");
  }
  ABSL_RETURN_IF_ERROR(reader_options.Validate());
  ABSL_RETURN_IF_ERROR(writer_options.Validate());
  if (serialization_registry == nullptr) {
    serialization_registry = GlobalRegistryPointer();
  }

  struct MakeSharedEnabler final : AsyncNode {
    MakeSharedEnabler(std::shared_ptr<stores::ChunkStore> backing_store,
                      std::shared_ptr<data::SerializationRegistry> registry,
                      stores::ChunkStoreReaderOptions read_opts,
                      stores::ChunkStoreWriterOptions write_opts)
        : AsyncNode(std::move(backing_store), std::move(registry), read_opts,
                    write_opts) {}
  };

  return std::make_shared<MakeSharedEnabler>(std::move(store),
                                             std::move(serialization_registry),
                                             reader_options, writer_options);
}

absl::StatusOr<std::string> AsyncNode::GetId() const {
  return store_->GetId();
}

void AsyncNode::SetOwner(const std::shared_ptr<NodeMap>& owner) {
  thread::MutexLock lock(&mu_);
  owner_ = owner;
}

std::shared_ptr<NodeMap> AsyncNode::Owner() const {
  thread::MutexLock lock(&mu_);
  return owner_.lock();
}

absl::StatusOr<data::NodeRef> AsyncNode::Ref(
    std::uint32_t offset, std::optional<std::uint64_t> length,
    std::shared_ptr<NodeMap> destination, ReferenceStoragePolicy policy) const {
  ABSL_ASSIGN_OR_RETURN(auto id, GetId());
  std::shared_ptr<NodeMap> source;
  {
    thread::MutexLock lock(&mu_);
    source = owner_.lock();
  }
  bool same = destination == nullptr;
  if (destination != nullptr) {
    ABSL_ASSIGN_OR_RETURN(auto found, destination->GetIfExists(id));
    same = found.get() == this;
  }
  if (policy == ReferenceStoragePolicy::kOmit && !same) {
    return absl::FailedPreconditionError(
        "Destination cannot resolve the unqualified source node");
  }
  std::optional<data::StorageIdentity> storage;
  if (policy == ReferenceStoragePolicy::kInclude ||
      (policy == ReferenceStoragePolicy::kAuto && !same)) {
    if (source == nullptr || !source->Storage().has_value()) {
      return absl::FailedPreconditionError(
          "Source has no portable storage identity");
    }
    storage = data::StorageIdentity{
        .id = source->Storage()->id, .credentials = {}, .services = {}};
  }
  data::NodeRef result{.id = std::move(id),
                       .offset = offset,
                       .length = length,
                       .storage = std::move(storage)};
  ABSL_RETURN_IF_ERROR(result.Validate());
  return result;
}

std::shared_ptr<stores::ChunkStore> AsyncNode::GetChunkStore() const {
  return store_;
}

std::shared_ptr<data::SerializationRegistry> AsyncNode::serialization_registry()
    const {
  thread::MutexLock lock(&mu_);
  return serialization_registry_;
}

absl::Status AsyncNode::SetSerializationRegistry(
    std::shared_ptr<data::SerializationRegistry> registry) {
  if (registry == nullptr) {
    return absl::InvalidArgumentError("registry must not be null");
  }
  thread::MutexLock lock(&mu_);
  serialization_registry_ = std::move(registry);
  return absl::OkStatus();
}

absl::StatusOr<std::shared_ptr<stores::ChunkStoreReader>> AsyncNode::reader() {
  thread::MutexLock lock(&mu_);
  if (reader_ == nullptr) {
    absl::StatusOr<std::shared_ptr<stores::ChunkStoreReader>> created =
        stores::ChunkStoreReader::Create(store_, reader_options_);
    if (!created.ok()) {
      return created.status();
    }
    reader_ = std::move(*created);
  }
  return reader_;
}

namespace {
class NodeMapReferenceResolver final : public stores::ReferenceResolver {
 public:
  explicit NodeMapReferenceResolver(std::weak_ptr<NodeMap> context)
      : context_(std::move(context)) {}

  absl::StatusOr<stores::ResolvedReference> Resolve(
      const data::NodeRef& reference) override {
    const auto context = context_.lock();
    if (context == nullptr) {
      return absl::NotFoundError("Reference source has no node map");
    }
    ABSL_ASSIGN_OR_RETURN(auto target, context->ResolveForRead(reference));
    auto next_context = target->Owner();
    if (next_context == nullptr) {
      next_context = context;
    }
    return stores::ResolvedReference{
        .store = target->GetChunkStore(),
        .resolver = std::make_shared<NodeMapReferenceResolver>(
            std::move(next_context))};
  }

 private:
  std::weak_ptr<NodeMap> context_;
};
}  // namespace

absl::StatusOr<std::shared_ptr<stores::LogicalChunkStoreReader>>
AsyncNode::logical_reader() {
  thread::MutexLock lock(&mu_);
  if (logical_reader_ == nullptr) {
    ABSL_RETURN_IF_ERROR(reader_options_.Validate());
    stores::ChunkStoreReaderOptions options = reader_options_;
    stores::LogicalReaderResumeState resume;
    if (logical_started_) {
      if (!logical_status_.ok()) {
        return logical_status_;
      }
      if (logical_position_ > std::numeric_limits<std::uint32_t>::max()) {
        logical_status_ = absl::OutOfRangeError(
            "ChunkStoreReader position exceeds the sequence range");
        return logical_status_;
      }
      options.offset = static_cast<std::uint32_t>(logical_position_);
      if (options.max_chunks_to_read.has_value()) {
        *options.max_chunks_to_read =
            logical_emitted_ >= *options.max_chunks_to_read
                ? 0
                : *options.max_chunks_to_read - logical_emitted_;
      }
      resume.mimetype = logical_mimetype_;
      resume.root_final = logical_saw_final_;
    }
    auto created = stores::LogicalChunkStoreReader::CreateWithResumeState(
        store_, options, std::make_shared<NodeMapReferenceResolver>(owner_),
        std::move(resume));
    if (!created.ok()) {
      return created.status();
    }
    logical_reader_ = std::move(*created);
  }
  return logical_reader_;
}

std::optional<absl::StatusOr<std::optional<data::NodeFragment>>>
AsyncNode::TryNextLogicalFragmentSync() {
  thread::MutexLock lock(&mu_);
  if (logical_reader_ != nullptr) {
    return std::nullopt;
  }
  if (!logical_status_.ok()) {
    return absl::StatusOr<std::optional<data::NodeFragment>>(logical_status_);
  }
  if (logical_ended_) {
    return absl::StatusOr<std::optional<data::NodeFragment>>(std::nullopt);
  }
  if (!store_->SupportsSyncFastPath() || !reader_options_.ordered ||
      reader_options_.pop_chunks) {
    return std::nullopt;
  }
  if (!logical_started_) {
    logical_position_ = reader_options_.offset;
    logical_started_ = true;
  }
  if (reader_options_.max_chunks_to_read == 0) {
    logical_ended_ = true;
    return absl::StatusOr<std::optional<data::NodeFragment>>(std::nullopt);
  }

  while (true) {
    if (logical_position_ > std::numeric_limits<std::uint32_t>::max()) {
      logical_status_ = absl::OutOfRangeError(
          "ChunkStoreReader position exceeds the sequence range");
      return absl::StatusOr<std::optional<data::NodeFragment>>(logical_status_);
    }
    std::optional<absl::StatusOr<data::NodeFragment>> fetched =
        store_->TryGetSync(static_cast<std::uint32_t>(logical_position_));
    if (!fetched.has_value()) {
      return std::nullopt;
    }
    if (!fetched->ok()) {
      if (absl::IsNotFound(fetched->status())) {
        logical_ended_ = true;
        return absl::StatusOr<std::optional<data::NodeFragment>>(std::nullopt);
      }
      logical_status_ = fetched->status();
      return absl::StatusOr<std::optional<data::NodeFragment>>(logical_status_);
    }
    data::NodeFragment& fragment = **fetched;
    if (!fragment.seq.has_value()) {
      logical_status_ = absl::DataLossError(
          "ChunkStore returned a fragment without a sequence number");
      return absl::StatusOr<std::optional<data::NodeFragment>>(logical_status_);
    }
    if (std::holds_alternative<data::NodeRef>(fragment.data)) {
      return std::nullopt;
    }
    ++logical_position_;
    if (!fragment.continued) {
      logical_saw_final_ = true;
    }
    auto& chunk = std::get<data::Chunk>(fragment.data);
    if (chunk.IsNull()) {
      if (!fragment.continued) {
        logical_ended_ = true;
        return absl::StatusOr<std::optional<data::NodeFragment>>(std::nullopt);
      }
      continue;
    }
    if (reader_options_.sticky_mimetype) {
      if (chunk.metadata.has_value() && !chunk.metadata->mimetype.empty()) {
        logical_mimetype_ = chunk.metadata->mimetype;
      } else if (!logical_mimetype_.empty()) {
        if (!chunk.metadata.has_value()) {
          chunk.metadata.emplace();
        }
        chunk.metadata->mimetype = logical_mimetype_;
      }
    }
    ++logical_emitted_;
    if (!fragment.continued ||
        (reader_options_.max_chunks_to_read.has_value() &&
         logical_emitted_ >= *reader_options_.max_chunks_to_read)) {
      logical_ended_ = true;
    }
    return absl::StatusOr<std::optional<data::NodeFragment>>(
        std::move(fragment));
  }
}

absl::StatusOr<std::shared_ptr<stores::ChunkStoreReader>> AsyncNode::OpenReader(
    stores::ChunkStoreReaderOptions options) const {
  ABSL_RETURN_IF_ERROR(options.Validate());
  std::weak_ptr<NodeMap> owner;
  {
    thread::MutexLock lock(&mu_);
    owner = owner_;
  }
  return stores::ChunkStoreReader::Create(
      store_, options, std::make_shared<NodeMapReferenceResolver>(owner));
}

bool AsyncNode::CanUseDirectWriteLocked() const {
  return writer_ == nullptr && store_->SupportsSyncFastPath() &&
         !writer_options_.sticky_mimetype && writer_options_.offset == 0 &&
         !writer_options_.num_chunks_to_buffer.has_value();
}

absl::StatusOr<std::uint32_t> AsyncNode::RunDirectPutSync(
    data::Chunk* absl_nonnull chunk, std::optional<std::uint32_t> seq,
    bool final, bool release_in_flight) {
  absl::StatusOr<std::uint32_t> result = std::uint32_t{0};
  if (!store_->HoldsObjects() && chunk->HasObject()) {
    const absl::Status materialized = chunk->Materialize();
    if (!materialized.ok()) {
      result = materialized;
    }
  }
  if (result.ok()) {
    data::NodeFragment fragment{
        .id = {},
        .data = std::move(*chunk),
        .seq = seq,
        .continued = !final,
    };
    std::optional<absl::StatusOr<std::uint32_t>> sync =
        store_->TryPutSync(&fragment);
    if (!sync.has_value()) {
      result =
          absl::InternalError("Sync chunk store did not complete TryPutSync");
    } else if (sync->ok() && seq.has_value() && **sync != *seq) {
      result =
          absl::DataLossError("ChunkStore changed an explicit sequence number");
    } else {
      result = std::move(*sync);
    }
  }

  thread::MutexLock lock(&mu_);
  if (release_in_flight) {
    --direct_writes_in_flight_;
  }
  if (direct_writer_abort_status_.has_value()) {
    direct_writer_status_ = *direct_writer_abort_status_;
    return *direct_writer_abort_status_;
  }
  if (!result.ok()) {
    direct_writer_status_ = result.status();
  }
  return result;
}

absl::Status AsyncNode::RunDirectCloseSync() {
  std::optional<absl::StatusOr<absl::Status>> result =
      store_->TryCloseWritesWithStatusSync(absl::OkStatus(), false);
  absl::Status operation_status =
      result.has_value()
          ? result->status()
          : absl::InternalError(
                "Sync chunk store did not complete TryCloseWritesWithStatus");
  if (result.has_value() && result->ok() && !(*result)->ok()) {
    operation_status = absl::DataLossError(
        "ChunkStore closed with a different status than requested");
  }
  {
    thread::MutexLock lock(&mu_);
    if (!direct_writer_status_.has_value()) {
      direct_writer_status_ = operation_status;
    }
    --direct_writes_in_flight_;
  }
  return operation_status;
}

absl::StatusOr<std::shared_ptr<stores::ChunkStoreWriter>> AsyncNode::writer() {
  thread::MutexLock lock(&mu_);
  if (writer_ == nullptr) {
    absl::StatusOr<std::shared_ptr<stores::ChunkStoreWriter>> created =
        direct_writer_status_.has_value()
            ? stores::ChunkStoreWriter::CreateSettled(
                  store_, writer_options_, *direct_writer_status_,
                  direct_writer_abort_status_, direct_writer_closed_,
                  direct_writer_cancelled_)
            : stores::ChunkStoreWriter::Create(store_, writer_options_);
    if (!created.ok()) {
      return created.status();
    }
    writer_ = std::move(*created);
  }
  return writer_;
}

stores::ChunkStoreReaderOptions AsyncNode::GetReaderOptions() const {
  thread::MutexLock lock(&mu_);
  return reader_options_;
}

absl::Status AsyncNode::SetReaderOptions(
    stores::ChunkStoreReaderOptions options) {
  ABSL_RETURN_IF_ERROR(options.Validate());
  thread::MutexLock lock(&mu_);
  if (reader_ != nullptr) {
    return absl::FailedPreconditionError(
        "Reader options cannot change after reader creation");
  }
  if (logical_reader_ != nullptr || logical_started_) {
    return absl::FailedPreconditionError(
        "Reader options cannot change after reader creation");
  }
  reader_options_ = options;
  return absl::OkStatus();
}

absl::Status AsyncNode::ResetReader(
    std::optional<stores::ChunkStoreReaderOptions> options) {
  if (options.has_value()) {
    ABSL_RETURN_IF_ERROR(options->Validate());
  }
  std::shared_ptr<stores::ChunkStoreReader> reader;
  std::shared_ptr<stores::LogicalChunkStoreReader> logical;
  {
    thread::MutexLock lock(&mu_);
    reader = std::move(reader_);
    logical = std::move(logical_reader_);
    logical_started_ = false;
    logical_ended_ = false;
    logical_saw_final_ = false;
    logical_position_ = 0;
    logical_emitted_ = 0;
    logical_mimetype_.clear();
    logical_status_ = absl::OkStatus();
    if (options.has_value()) {
      reader_options_ = *options;
    }
  }
  if (reader != nullptr) {
    reader->Cancel();
  }
  if (logical != nullptr) {
    logical->Cancel();
  }
  return absl::OkStatus();
}

stores::ChunkStoreWriterOptions AsyncNode::GetWriterOptions() const {
  thread::MutexLock lock(&mu_);
  return writer_options_;
}

absl::Status AsyncNode::SetWriterOptions(
    stores::ChunkStoreWriterOptions options) {
  ABSL_RETURN_IF_ERROR(options.Validate());
  thread::MutexLock lock(&mu_);
  if (writer_ != nullptr || direct_writer_started_) {
    return absl::FailedPreconditionError(
        "Writer options cannot change after writer creation");
  }
  writer_options_ = options;
  return absl::OkStatus();
}

absl::Status AsyncNode::GetReaderStatus() const {
  std::shared_ptr<stores::ChunkStoreReader> reader;
  std::shared_ptr<stores::LogicalChunkStoreReader> logical;
  absl::Status logical_status;
  {
    thread::MutexLock lock(&mu_);
    reader = reader_;
    logical = logical_reader_;
    logical_status = logical_status_;
  }
  if (logical != nullptr && !logical->GetStatus().ok()) {
    return logical->GetStatus();
  }
  if (!logical_status.ok()) {
    return logical_status;
  }
  return reader != nullptr ? reader->GetStatus() : absl::OkStatus();
}

absl::Status AsyncNode::GetWriterStatus() const {
  std::shared_ptr<stores::ChunkStoreWriter> writer;
  std::optional<absl::Status> direct_status;
  {
    thread::MutexLock lock(&mu_);
    writer = writer_;
    direct_status = direct_writer_status_;
  }
  if (writer == nullptr) {
    return direct_status.value_or(absl::OkStatus());
  }
  const std::optional<absl::Status> status = writer->GetStatus();
  return status.value_or(absl::OkStatus());
}

a11::Task AsyncNode::ObserveCompletion() {
  while (true) {
    a11::Future<bool> step = ObserveCompletionStep(store_);
    if (!step.IsReady()) {
      auto loop = std::make_shared<CompletionLoop>(store_);
      a11::Task task = loop->promise.future();
      std::weak_ptr<CompletionLoop> weak = loop;
      loop->promise
          .SetCancellationCallback([weak = std::move(weak)] {
            if (const std::shared_ptr<CompletionLoop> active = weak.lock();
                active != nullptr) {
              active->Cancel();
            }
          })
          .IgnoreError();
      loop->Drive(std::move(step));
      return task;
    }
    const absl::StatusOr<bool> settled = step.Await();
    if (!settled.ok()) {
      return a11::FailedTask(settled.status());
    }
    if (!*settled) {
      return a11::ReadyTask();
    }
  }
}

std::optional<absl::Status> AsyncNode::GetWriterAbortStatus() const {
  std::shared_ptr<stores::ChunkStoreWriter> writer;
  std::optional<absl::Status> direct_abort;
  {
    thread::MutexLock lock(&mu_);
    writer = writer_;
    direct_abort = direct_writer_abort_status_;
  }
  return writer != nullptr ? writer->GetAbortStatus() : direct_abort;
}

bool AsyncNode::WasWriterCancelled() const {
  std::shared_ptr<stores::ChunkStoreWriter> writer;
  bool direct_cancelled = false;
  {
    thread::MutexLock lock(&mu_);
    writer = writer_;
    direct_cancelled = direct_writer_cancelled_;
  }
  return writer != nullptr ? writer->WasCancelled() : direct_cancelled;
}

a11::Future<bool> AsyncNode::IsWritable() {
  // The writer is snapshotted *here*, on the caller's thread, rather than
  // inside the continuation.
  std::shared_ptr<stores::ChunkStoreWriter> writer;
  bool direct_writable = true;
  {
    thread::MutexLock lock(&mu_);
    writer = writer_;
    direct_writable =
        !direct_writer_status_.has_value() && !direct_writer_closed_;
  }
  if (std::optional<absl::StatusOr<std::optional<std::uint32_t>>> final_seq =
          store_->TryGetFinalSeqSync();
      final_seq.has_value()) {
    if (!final_seq->ok()) {
      return a11::FailedFuture<bool>(final_seq->status());
    }
    if ((*final_seq)->has_value()) {
      return a11::ReadyFuture<bool>(false);
    }
    return a11::ReadyFuture<bool>(writer != nullptr ? writer->IsWritable()
                                                    : direct_writable);
  }
  return a11::Then(
      store_->GetFinalSeq(),
      [writer = std::move(writer), direct_writable](
          const absl::StatusOr<std::optional<std::uint32_t>>& final)
          -> absl::StatusOr<bool> {
        if (!final.ok()) {
          return final.status();
        }
        if (final->has_value()) {
          return false;
        }
        return writer != nullptr ? writer->IsWritable() : direct_writable;
      });
}

a11::Future<std::uint32_t> AsyncNode::PutChunk(data::Chunk chunk,
                                               std::optional<std::uint32_t> seq,
                                               bool final) {
  bool use_direct = false;
  std::optional<absl::Status> already_stopped;
  {
    thread::MutexLock lock(&mu_);
    if (CanUseDirectWriteLocked() && direct_writes_in_flight_ == 0) {
      if (direct_writer_status_.has_value()) {
        already_stopped = direct_writer_status_->ok()
                              ? absl::FailedPreconditionError(
                                    "ChunkStoreWriter has already stopped")
                              : *direct_writer_status_;
      } else if (direct_writer_closed_) {
        already_stopped = direct_writer_abort_status_.value_or(
            absl::FailedPreconditionError("ChunkStoreWriter is closing"));
      } else {
        direct_writer_started_ = true;
        ++direct_writes_in_flight_;
        use_direct = true;
      }
    }
  }
  if (already_stopped.has_value()) {
    return a11::FailedFuture<std::uint32_t>(*std::move(already_stopped));
  }
  if (use_direct) {
    return a11::CompletedFuture<std::uint32_t>(
        RunDirectPutSync(&chunk, seq, final, /*release_in_flight=*/true));
  }
  absl::StatusOr<std::shared_ptr<stores::ChunkStoreWriter>> output = writer();
  if (!output.ok()) {
    return a11::FailedFuture<std::uint32_t>(output.status());
  }
  return (*output)->PutChunk(std::move(chunk), seq, final);
}

a11::Future<std::uint32_t> AsyncNode::PutFragment(data::NodeFragment fragment) {
  absl::StatusOr<data::Chunk*> chunk = fragment.GetChunk();
  if (!chunk.ok()) {
    return PutReference(std::get<data::NodeRef>(std::move(fragment.data)),
                        fragment.seq, !fragment.continued);
  }
  return PutChunk(std::move(**chunk), fragment.seq, !fragment.continued);
}

a11::Future<std::uint32_t> AsyncNode::PutReference(
    data::NodeRef reference, std::optional<std::uint32_t> seq, bool final) {
  absl::StatusOr<std::shared_ptr<stores::ChunkStoreWriter>> output = writer();
  if (!output.ok()) {
    return a11::FailedFuture<std::uint32_t>(output.status());
  }
  return (*output)->PutReference(std::move(reference), seq, final);
}

a11::Task AsyncNode::Finalize(FinalizeOptions options) {
  return Finalize(NullChunk(), options);
}

a11::Task AsyncNode::Finalize(data::Chunk chunk, FinalizeOptions options) {
  bool use_direct = false;
  std::optional<absl::Status> already_stopped;
  bool already_closed = false;
  bool already_cancelled = false;
  std::optional<absl::Status> abort_status;
  std::optional<absl::Status> closed_status;
  {
    thread::MutexLock lock(&mu_);
    if (CanUseDirectWriteLocked() && direct_writes_in_flight_ == 0) {
      if (direct_writer_status_.has_value()) {
        already_stopped = direct_writer_status_->ok()
                              ? absl::FailedPreconditionError(
                                    "ChunkStoreWriter has already stopped")
                              : *direct_writer_status_;
        already_closed = direct_writer_closed_;
        already_cancelled = direct_writer_cancelled_;
        abort_status = direct_writer_abort_status_;
        closed_status = direct_writer_status_;
      } else if (direct_writer_closed_) {
        already_stopped = direct_writer_abort_status_.value_or(
            absl::FailedPreconditionError("ChunkStoreWriter is closing"));
        already_closed = true;
        already_cancelled = direct_writer_cancelled_;
        abort_status = direct_writer_abort_status_;
      } else {
        direct_writer_started_ = true;
        ++direct_writes_in_flight_;
        if (options.close) {
          direct_writer_closed_ = true;
        }
        use_direct = true;
      }
    }
  }
  if (already_stopped.has_value()) {
    absl::Status close_status = absl::OkStatus();
    if (options.close) {
      if (already_closed && !already_cancelled && !abort_status.has_value()) {
        close_status = closed_status.value_or(absl::OkStatus());
      } else if (already_cancelled || abort_status.has_value()) {
        close_status = absl::FailedPreconditionError(
            "ChunkStoreWriter is already being aborted");
      } else {
        close_status = *already_stopped;
      }
    }
    if (!options.wait) {
      MaybeLogWriteFailure(*already_stopped, "final write", *store_,
                           already_cancelled, abort_status);
      if (options.close && !close_status.ok()) {
        MaybeLogWriteFailure(close_status, "close", *store_, already_cancelled,
                             abort_status);
      }
      return a11::ReadyTask();
    }
    if (options.close) {
      return close_status.ok() ? a11::ReadyTask()
                               : a11::FailedTask(std::move(close_status));
    }
    return a11::FailedTask(*std::move(already_stopped));
  }
  if (use_direct) {
    absl::StatusOr<std::uint32_t> put_result =
        RunDirectPutSync(&chunk, options.seq, /*final=*/true,
                         /*release_in_flight=*/!options.close);
    if (!options.close) {
      if (!options.wait) {
        if (!put_result.ok()) {
          bool cancelled = false;
          std::optional<absl::Status> aborted;
          {
            thread::MutexLock lock(&mu_);
            cancelled = direct_writer_cancelled_;
            aborted = direct_writer_abort_status_;
          }
          MaybeLogWriteFailure(put_result.status(), "final write", *store_,
                               cancelled, aborted);
        }
        return a11::ReadyTask();
      }
      return put_result.ok() ? a11::ReadyTask()
                             : a11::FailedTask(put_result.status());
    }
    absl::Status close_status;
    if (!put_result.ok()) {
      {
        thread::MutexLock lock(&mu_);
        if (!direct_writer_cancelled_ &&
            !direct_writer_abort_status_.has_value()) {
          direct_writer_closed_ = false;
        }
        --direct_writes_in_flight_;
      }
      close_status = put_result.status();
    } else {
      close_status = RunDirectCloseSync();
    }
    if (!options.wait) {
      bool cancelled = false;
      std::optional<absl::Status> aborted;
      {
        thread::MutexLock lock(&mu_);
        cancelled = direct_writer_cancelled_;
        aborted = direct_writer_abort_status_;
      }
      if (!put_result.ok()) {
        MaybeLogWriteFailure(put_result.status(), "final write", *store_,
                             cancelled, aborted);
      }
      if (!close_status.ok()) {
        MaybeLogWriteFailure(close_status, "close", *store_, cancelled,
                             aborted);
      }
      return a11::ReadyTask();
    }
    return close_status.ok() ? a11::ReadyTask()
                             : a11::FailedTask(std::move(close_status));
  }

  absl::StatusOr<std::shared_ptr<stores::ChunkStoreWriter>> output = writer();
  if (!output.ok()) {
    return a11::FailedTask(output.status());
  }

  if (std::optional<absl::StatusOr<std::uint32_t>> sync =
          (*output)->TryPutChunkSync(&chunk, options.seq, /*final=*/true);
      sync.has_value()) {
    a11::Task closed =
        options.close ? (*output)->DrainAndClose() : a11::ReadyTask();
    if (!options.wait) {
      if (!sync->ok()) {
        MaybeLogWriteFailure(sync->status(), "final write", *store_, **output);
      }
      if (options.close) {
        LogIfFailed(closed, "close", store_, *output);
      }
      return a11::ReadyTask();
    }
    if (options.close) {
      return closed;
    }
    return sync->ok() ? a11::ReadyTask() : a11::FailedTask(sync->status());
  }

  // The final chunk is enqueued before closure is asked for, and that order is
  // the whole of the synchronisation: the writer's state machine only starts
  // its close once nothing is outstanding, and admits whatever its bounded.
  stores::ChunkStoreWrite write =
      (*output)->EnqueueChunk(std::move(chunk), options.seq, /*final=*/true,
                              /*ensure_started=*/false);
  (*output)->Flush();
  a11::Task closed =
      options.close ? (*output)->DrainAndClose() : a11::ReadyTask();

  if (!options.wait) {
    LogIfFailed(write.confirmation, "final write", store_, *output);
    if (options.close) {
      LogIfFailed(closed, "close", store_, *output);
    }
    return a11::ReadyTask();
  }

  if (options.close) {
    // A close cannot complete before the final chunk is confirmed, and fails
    // if that write fails, so it is the only awaitable this needs.
    return closed;
  }
  return a11::Then(write.confirmation,
                   [](const absl::StatusOr<std::uint32_t>& stored)
                       -> absl::StatusOr<a11::Unit> {
                     if (!stored.ok()) {
                       return stored.status();
                     }
                     return a11::Unit{};
                   });
}

a11::Task AsyncNode::Finalize(data::NodeRef reference,
                              FinalizeOptions options) {
  absl::StatusOr<std::shared_ptr<stores::ChunkStoreWriter>> output = writer();
  if (!output.ok()) {
    return a11::FailedTask(output.status());
  }
  if (std::optional<absl::StatusOr<std::uint32_t>> sync =
          (*output)->TryPutReferenceSync(&reference, options.seq,
                                         /*final=*/true);
      sync.has_value()) {
    a11::Task closed =
        options.close ? (*output)->DrainAndClose() : a11::ReadyTask();
    if (!options.wait) {
      if (!sync->ok()) {
        MaybeLogWriteFailure(sync->status(), "final reference write", *store_,
                             **output);
      }
      if (options.close) {
        LogIfFailed(closed, "close", store_, *output);
      }
      return a11::ReadyTask();
    }
    if (options.close) {
      return closed;
    }
    return sync->ok() ? a11::ReadyTask() : a11::FailedTask(sync->status());
  }
  stores::ChunkStoreWrite write = (*output)->EnqueueReference(
      std::move(reference), options.seq, /*final=*/true,
      /*ensure_started=*/false);
  (*output)->Flush();
  a11::Task closed =
      options.close ? (*output)->DrainAndClose() : a11::ReadyTask();
  if (!options.wait) {
    LogIfFailed(write.confirmation, "final reference write", store_, *output);
    if (options.close) {
      LogIfFailed(closed, "close", store_, *output);
    }
    return a11::ReadyTask();
  }
  if (options.close) {
    return closed;
  }
  return a11::Then(write.confirmation,
                   [](const absl::StatusOr<std::uint32_t>& stored)
                       -> absl::StatusOr<a11::Unit> {
                     if (!stored.ok()) {
                       return stored.status();
                     }
                     return a11::Unit{};
                   });
}

a11::Future<std::vector<std::optional<data::NodeFragment>>>
AsyncNode::NextFragments(size_t limit, absl::Duration timeout) {
  using Batch = std::vector<std::optional<data::NodeFragment>>;
  absl::StatusOr<std::shared_ptr<stores::ChunkStoreReader>> input = reader();
  if (!input.ok()) {
    return a11::FailedFuture<Batch>(input.status());
  }
  return (*input)->NextMany(limit, timeout);
}

a11::Future<std::optional<data::NodeFragment>> AsyncNode::NextFragmentRaw(
    absl::Duration timeout) {
  absl::StatusOr<std::shared_ptr<stores::ChunkStoreReader>> input = reader();
  if (!input.ok()) {
    return a11::FailedFuture<std::optional<data::NodeFragment>>(input.status());
  }
  return (*input)->Next(timeout);
}

a11::Future<std::optional<data::NodeFragment>> AsyncNode::NextLogicalFragment(
    absl::Duration timeout) {
  if (timeout < absl::ZeroDuration() && timeout != absl::InfiniteDuration()) {
    return a11::FailedFuture<std::optional<data::NodeFragment>>(
        absl::InvalidArgumentError("timeout must be non-negative or infinite"));
  }
  if (std::optional<absl::StatusOr<std::optional<data::NodeFragment>>> ready =
          TryNextLogicalFragmentSync();
      ready.has_value()) {
    return a11::CompletedFuture<std::optional<data::NodeFragment>>(
        std::move(*ready));
  }
  auto input = logical_reader();
  if (!input.ok()) {
    return a11::FailedFuture<std::optional<data::NodeFragment>>(input.status());
  }
  return (*input)->Next(timeout);
}

a11::Future<std::vector<std::optional<data::NodeFragment>>>
AsyncNode::NextLogicalFragments(size_t limit, absl::Duration timeout) {
  using Batch = std::vector<std::optional<data::NodeFragment>>;
  if (limit == 0) {
    return a11::FailedFuture<Batch>(
        absl::InvalidArgumentError("Logical read limit must be positive"));
  }
  if (timeout < absl::ZeroDuration() && timeout != absl::InfiniteDuration()) {
    return a11::FailedFuture<Batch>(
        absl::InvalidArgumentError("timeout must be non-negative or infinite"));
  }
  if (store_->SupportsSyncFastPath()) {
    Batch result;
    for (size_t index = 0; index < limit; ++index) {
      std::optional<absl::StatusOr<std::optional<data::NodeFragment>>> ready =
          TryNextLogicalFragmentSync();
      if (!ready.has_value()) {
        break;
      }
      if (!ready->ok()) {
        if (!result.empty()) {
          break;
        }
        return a11::FailedFuture<Batch>(ready->status());
      }
      if (result.empty()) {
        result.reserve(std::min(limit, size_t{32}));
      }
      result.push_back(std::move(**ready));
      if (!result.back().has_value()) {
        break;
      }
    }
    if (!result.empty()) {
      return a11::CompletedFuture<Batch>(std::move(result));
    }
  }
  auto input = logical_reader();
  if (!input.ok()) {
    return a11::FailedFuture<Batch>(input.status());
  }
  return (*input)->NextMany(limit, timeout);
}

bool AsyncNode::LogicalSawFinal() const {
  std::shared_ptr<stores::LogicalChunkStoreReader> logical;
  bool saw_final = false;
  {
    thread::MutexLock lock(&mu_);
    logical = logical_reader_;
    saw_final = logical_saw_final_;
  }
  return saw_final || (logical != nullptr && logical->SawFinal());
}

a11::Future<std::optional<data::NodeFragment>> AsyncNode::NextFragment(
    absl::Duration timeout) {
  // Materialised here, which is what keeps the local fast path invisible to
  // every existing caller: a fragment leaving this node has its bytes, exactly
  // as it did before a chunk could carry a value instead.
  return a11::Then(
      NextFragmentRaw(timeout),
      [](const absl::StatusOr<std::optional<data::NodeFragment>>& fragment)
          -> absl::StatusOr<std::optional<data::NodeFragment>> {
        if (!fragment.ok() || !fragment->has_value()) {
          return fragment;
        }
        std::optional<data::NodeFragment> materialised = *fragment;
        absl::StatusOr<data::Chunk*> chunk = materialised->GetChunk();
        if (!chunk.ok()) {
          return materialised;  // a NodeRef, which has no bytes to produce
        }
        ABSL_RETURN_IF_ERROR((*chunk)->Materialize());
        return materialised;
      });
}

a11::Future<std::optional<data::Chunk>> AsyncNode::NextChunk(
    absl::Duration timeout) {
  if (timeout < absl::ZeroDuration() && timeout != absl::InfiniteDuration()) {
    return a11::FailedFuture<std::optional<data::Chunk>>(
        absl::InvalidArgumentError("timeout must be non-negative or infinite"));
  }
  if (std::optional<absl::StatusOr<std::optional<data::NodeFragment>>> ready =
          TryNextLogicalFragmentSync();
      ready.has_value()) {
    if (!ready->ok()) {
      return a11::FailedFuture<std::optional<data::Chunk>>(ready->status());
    }
    if (!(*ready)->has_value()) {
      return a11::CompletedFuture<std::optional<data::Chunk>>(std::nullopt);
    }
    data::Chunk value = std::get<data::Chunk>(std::move((**ready)->data));
    const absl::Status materialized = value.Materialize();
    if (!materialized.ok()) {
      return a11::FailedFuture<std::optional<data::Chunk>>(materialized);
    }
    return a11::CompletedFuture<std::optional<data::Chunk>>(std::move(value));
  }
  // `Then`, not `Submit`: this only reshapes what NextFragment produces, and a
  // fiber whose whole life is "await one future, unwrap it" is a fiber spent
  // on nothing.
  return a11::Then(
      NextLogicalFragment(timeout),
      [](const absl::StatusOr<std::optional<data::NodeFragment>>& fragment)
          -> absl::StatusOr<std::optional<data::Chunk>> {
        if (!fragment.ok()) {
          return fragment.status();
        }
        if (!fragment->has_value()) {
          return std::nullopt;
        }
        absl::StatusOr<const data::Chunk*> chunk = (*fragment)->GetChunk();
        if (!chunk.ok()) {
          return chunk.status();
        }
        data::Chunk value = **chunk;
        ABSL_RETURN_IF_ERROR(value.Materialize());
        return std::optional<data::Chunk>(std::move(value));
      });
}

a11::Task AsyncNode::WaitForBufferToDrain() {
  std::shared_ptr<stores::ChunkStoreWriter> writer;
  {
    thread::MutexLock lock(&mu_);
    writer = writer_;
  }
  return writer != nullptr ? writer->WaitForBufferToDrain() : a11::ReadyTask();
}

a11::Task AsyncNode::Close() {
  bool use_direct = false;
  std::optional<a11::Task> immediate;
  {
    thread::MutexLock lock(&mu_);
    if (CanUseDirectWriteLocked() && direct_writes_in_flight_ == 0) {
      if (direct_writer_closed_) {
        if (direct_writer_cancelled_ ||
            direct_writer_abort_status_.has_value()) {
          immediate = a11::FailedTask(absl::FailedPreconditionError(
              "ChunkStoreWriter is already being aborted"));
        } else {
          const absl::Status status =
              direct_writer_status_.value_or(absl::OkStatus());
          immediate = status.ok() ? a11::ReadyTask() : a11::FailedTask(status);
        }
      } else if (direct_writer_status_.has_value()) {
        immediate =
            a11::FailedTask(direct_writer_status_->ok()
                                ? absl::FailedPreconditionError(
                                      "ChunkStoreWriter has already stopped")
                                : *direct_writer_status_);
      } else {
        direct_writer_started_ = true;
        direct_writer_closed_ = true;
        ++direct_writes_in_flight_;
        use_direct = true;
      }
    }
  }
  if (immediate.has_value()) {
    return *std::move(immediate);
  }
  if (use_direct) {
    const absl::Status status = RunDirectCloseSync();
    return status.ok() ? a11::ReadyTask() : a11::FailedTask(status);
  }
  absl::StatusOr<std::shared_ptr<stores::ChunkStoreWriter>> output = writer();
  return output.ok() ? (*output)->DrainAndClose()
                     : a11::FailedTask(output.status());
}

a11::Task AsyncNode::AbortWithStatus(absl::Status status) {
  absl::StatusOr<std::shared_ptr<stores::ChunkStoreWriter>> output = writer();
  return output.ok() ? (*output)->AbortWithStatus(std::move(status))
                     : a11::FailedTask(output.status());
}

absl::Status AsyncNode::AttachStream(std::shared_ptr<net::WireStream> stream) {
  return AttachStream(std::move(stream), {});
}

absl::Status AsyncNode::AttachStream(
    std::shared_ptr<net::WireStream> stream,
    stores::ChunkStoreWriter::ReferenceRewriter rewrite) {
  absl::StatusOr<std::shared_ptr<stores::ChunkStoreWriter>> value = writer();
  if (!value.ok()) {
    return value.status();
  }
  return (*value)->AttachStream(std::move(stream), std::move(rewrite));
}

absl::Status AsyncNode::DetachStream(
    const std::shared_ptr<net::WireStream>& stream) {
  absl::StatusOr<std::shared_ptr<stores::ChunkStoreWriter>> value = writer();
  if (!value.ok()) {
    return value.status();
  }
  return (*value)->DetachStream(stream);
}

void AsyncNode::CancelReader() {
  std::shared_ptr<stores::ChunkStoreReader> reader;
  std::shared_ptr<stores::LogicalChunkStoreReader> logical;
  {
    thread::MutexLock lock(&mu_);
    reader = reader_;
    logical = logical_reader_;
    if (logical_started_ && logical_reader_ == nullptr &&
        logical_status_.ok() && !logical_ended_) {
      logical_status_ = absl::CancelledError("Logical reader cancelled");
    }
  }
  if (reader != nullptr) {
    reader->Cancel();
  }
  if (logical != nullptr) {
    logical->Cancel();
  }
}

void AsyncNode::CancelWriter() {
  std::shared_ptr<stores::ChunkStoreWriter> writer;
  {
    thread::MutexLock lock(&mu_);
    writer = writer_;
    if (writer == nullptr && direct_writer_started_ &&
        !direct_writer_status_.has_value() && !direct_writer_closed_) {
      direct_writer_cancelled_ = true;
      direct_writer_closed_ = true;
      direct_writer_abort_status_ =
          absl::AbortedError("ChunkStoreWriter was cancelled");
      direct_writer_status_ = *direct_writer_abort_status_;
    }
  }
  if (writer != nullptr) {
    writer->Cancel();
  }
}

void AsyncNode::Cancel() {
  CancelReader();
  CancelWriter();
}

}  // namespace a11::nodes
