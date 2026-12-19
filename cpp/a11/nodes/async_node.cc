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
#include <atomic>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <absl/base/no_destructor.h>
#include <absl/log/log.h>
#include <absl/status/status.h>
#include <absl/status/status_macros.h>
#include <absl/status/statusor.h>
#include <absl/time/clock.h>
#include <absl/time/time.h>

#include "a11/concurrency/callback_scheduler.h"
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

a11::internal::CallbackScheduler& CompletionScheduler() {
  static auto* scheduler = new a11::internal::CallbackScheduler();
  return *scheduler;
}

struct CompletionWatch : std::enable_shared_from_this<CompletionWatch> {
  std::shared_ptr<stores::ChunkStore> store;
  a11::Promise<a11::Unit> result;
  thread::Mutex mu;
  bool finished ABSL_GUARDED_BY(mu) = false;
  std::function<void()> cancel_pending ABSL_GUARDED_BY(mu);

  void Finish(absl::Status status) {
    std::function<void()> cancel;
    {
      thread::MutexLock lock(&mu);
      if (finished) {
        return;
      }
      finished = true;
      cancel = std::move(cancel_pending);
    }
    if (cancel) {
      cancel();
    }
    if (status.ok()) {
      result.SetValue(a11::Unit{}).IgnoreError();
    } else {
      result.SetStatus(std::move(status)).IgnoreError();
    }
  }

  template <typename T, typename F>
  void Observe(a11::Future<T> future, F continuation) {
    bool stopped;
    {
      thread::MutexLock lock(&mu);
      stopped = finished;
      if (!stopped) {
        cancel_pending = [future] {
          future.Cancel().IgnoreError();
        };
      }
    }
    if (stopped) {
      future.Cancel().IgnoreError();
      return;
    }
    const std::weak_ptr<CompletionWatch> weak = weak_from_this();
    future.OnReady([weak,
                    continuation](const absl::StatusOr<T>& value) mutable {
      auto state = weak.lock();
      if (state == nullptr) {
        return;
      }
      CompletionScheduler().Schedule([state, continuation, value]() mutable {
        {
          thread::MutexLock lock(&state->mu);
          if (state->finished) {
            return;
          }
          state->cancel_pending = {};
        }
        continuation(*state, value);
      });
    });
  }

  void Check() {
    Observe(store->GetWriteStatus(),
            [](CompletionWatch& state,
               const absl::StatusOr<std::optional<absl::Status>>& status) {
              if (!status.ok()) {
                state.Finish(status.status());
              } else if (status->has_value()) {
                state.Finish(**status);
              } else {
                state.CheckFragments();
              }
            });
  }

  void CheckFragments() {
    Observe(store->Size(), [](CompletionWatch& state,
                              const absl::StatusOr<size_t>& size) {
      if (!size.ok()) {
        state.Finish(size.status());
        return;
      }
      state.Observe(
          state.store->GetFinalSeq(),
          [count = *size](
              CompletionWatch& state,
              const absl::StatusOr<std::optional<uint32_t>>& final) {
            if (!final.ok()) {
              state.Finish(final.status());
              return;
            }
            if (final->has_value() &&
                count >= static_cast<uint64_t>(**final) + 1) {
              state.Finish(absl::OkStatus());
              return;
            }
            state.Observe(
                state.store->GetByArrivalOrder(count),
                [](CompletionWatch& state,
                   const absl::StatusOr<data::NodeFragment>& arrived) {
                  if (!arrived.ok()) {
                    state.Observe(
                        state.store->GetWriteStatus(),
                        [reason = arrived.status()](
                            CompletionWatch& state,
                            const absl::StatusOr<std::optional<absl::Status>>&
                                status) {
                          state.Finish(status.ok() && status->has_value()
                                           ? **status
                                           : reason);
                        });
                  } else {
                    state.Check();
                  }
                });
          });
    });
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

// A producer that does not wait is not a producer that does not care. Nobody
// holds the awaitable, so a rejected write or a store that refuses to close
// would otherwise be visible only to whoever thinks to read GetWriterStatus().
template <typename T>
void LogIfFailed(const a11::Future<T>& pending, std::string_view what,
                 std::string id,
                 std::shared_ptr<stores::ChunkStoreWriter> writer) {
  pending.OnReady([what, id = std::move(id), writer = std::move(writer)](
                      const absl::StatusOr<T>& result) {
    if (result.ok() || absl::IsCancelled(result.status())) {
      return;
    }
    const auto aborted = writer->GetAbortStatus();
    // A competing close after intentional cancellation is not a new failure.
    if (absl::IsFailedPrecondition(result.status()) ||
        absl::IsAborted(result.status())) {
      if (writer->WasCancelled() || (aborted && absl::IsCancelled(*aborted))) {
        return;
      }
    }
    LOG(WARNING) << "AsyncNode " << id << " " << what
                 << " failed: " << result.status();
  });
}

}  // namespace

absl::StatusOr<std::shared_ptr<AsyncNode>> AsyncNode::Create(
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
    MakeSharedEnabler(
        std::shared_ptr<stores::ChunkStore> store,
        std::shared_ptr<data::SerializationRegistry> serialization_registry,
        stores::ChunkStoreReaderOptions reader_options,
        stores::ChunkStoreWriterOptions writer_options)
        : AsyncNode(std::move(store), std::move(serialization_registry),
                    reader_options, writer_options) {}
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
    auto created = stores::LogicalChunkStoreReader::Create(
        store_, reader_options_,
        std::make_shared<NodeMapReferenceResolver>(owner_));
    if (!created.ok()) {
      return created.status();
    }
    logical_reader_ = std::move(*created);
  }
  return logical_reader_;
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

absl::StatusOr<std::shared_ptr<stores::ChunkStoreWriter>> AsyncNode::writer() {
  thread::MutexLock lock(&mu_);
  if (writer_ == nullptr) {
    absl::StatusOr<std::shared_ptr<stores::ChunkStoreWriter>> created =
        stores::ChunkStoreWriter::Create(store_, writer_options_);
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
  if (logical_reader_ != nullptr) {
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
  if (writer_ != nullptr) {
    return absl::FailedPreconditionError(
        "Writer options cannot change after writer creation");
  }
  writer_options_ = options;
  return absl::OkStatus();
}

absl::Status AsyncNode::GetReaderStatus() const {
  std::shared_ptr<stores::ChunkStoreReader> reader;
  std::shared_ptr<stores::LogicalChunkStoreReader> logical;
  {
    thread::MutexLock lock(&mu_);
    reader = reader_;
    logical = logical_reader_;
  }
  if (logical != nullptr && !logical->GetStatus().ok()) {
    return logical->GetStatus();
  }
  return reader != nullptr ? reader->GetStatus() : absl::OkStatus();
}

absl::Status AsyncNode::GetWriterStatus() const {
  std::shared_ptr<stores::ChunkStoreWriter> writer;
  {
    thread::MutexLock lock(&mu_);
    writer = writer_;
  }
  if (writer == nullptr) {
    return absl::OkStatus();
  }
  const std::optional<absl::Status> status = writer->GetStatus();
  return status.value_or(absl::OkStatus());
}

a11::Task AsyncNode::ObserveCompletion() {
  auto watch = std::make_shared<CompletionWatch>();
  watch->store = store_;
  auto future = watch->result.future();
  watch->result
      .SetCancellationCallback([watch] {
        watch->Finish(
            absl::CancelledError("Node completion observation cancelled"));
      })
      .IgnoreError();
  CompletionScheduler().Schedule([watch] { watch->Check(); });
  return future;
}

std::optional<absl::Status> AsyncNode::GetWriterAbortStatus() const {
  std::shared_ptr<stores::ChunkStoreWriter> writer;
  {
    thread::MutexLock lock(&mu_);
    writer = writer_;
  }
  return writer != nullptr ? writer->GetAbortStatus() : std::nullopt;
}

bool AsyncNode::WasWriterCancelled() const {
  std::shared_ptr<stores::ChunkStoreWriter> writer;
  {
    thread::MutexLock lock(&mu_);
    writer = writer_;
  }
  return writer != nullptr && writer->WasCancelled();
}

a11::Future<bool> AsyncNode::IsWritable() {
  // The writer is snapshotted *here*, on the caller's thread, rather than
  // inside the continuation.
  std::shared_ptr<stores::ChunkStoreWriter> writer;
  {
    thread::MutexLock lock(&mu_);
    writer = writer_;
  }
  return a11::Then(
      store_->GetFinalSeq(),
      [writer = std::move(writer)](
          const absl::StatusOr<std::optional<std::uint32_t>>& final)
          -> absl::StatusOr<bool> {
        if (!final.ok()) {
          return final.status();
        }
        if (final->has_value()) {
          return false;
        }
        return writer == nullptr || writer->IsWritable();
      });
}

a11::Future<std::uint32_t> AsyncNode::PutChunk(data::Chunk chunk,
                                               std::optional<std::uint32_t> seq,
                                               bool final) {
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
  absl::StatusOr<std::shared_ptr<stores::ChunkStoreWriter>> output = writer();
  if (!output.ok()) {
    return a11::FailedTask(output.status());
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
    LogIfFailed(write.confirmation, "final write",
                GetId().value_or("<unknown>"), *output);
    if (options.close) {
      LogIfFailed(closed, "close", GetId().value_or("<unknown>"), *output);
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
  stores::ChunkStoreWrite write = (*output)->EnqueueReference(
      std::move(reference), options.seq, /*final=*/true,
      /*ensure_started=*/false);
  (*output)->Flush();
  a11::Task closed =
      options.close ? (*output)->DrainAndClose() : a11::ReadyTask();
  if (!options.wait) {
    LogIfFailed(write.confirmation, "final reference write",
                GetId().value_or("<unknown>"), *output);
    if (options.close) {
      LogIfFailed(closed, "close", GetId().value_or("<unknown>"), *output);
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
  auto input = logical_reader();
  if (!input.ok()) {
    return a11::FailedFuture<std::optional<data::NodeFragment>>(input.status());
  }
  return (*input)->Next(timeout);
}

a11::Future<std::vector<std::optional<data::NodeFragment>>>
AsyncNode::NextLogicalFragments(size_t limit, absl::Duration timeout) {
  using Batch = std::vector<std::optional<data::NodeFragment>>;
  auto input = logical_reader();
  if (!input.ok()) {
    return a11::FailedFuture<Batch>(input.status());
  }
  return (*input)->NextMany(limit, timeout);
}

bool AsyncNode::LogicalSawFinal() const {
  std::shared_ptr<stores::LogicalChunkStoreReader> logical;
  {
    thread::MutexLock lock(&mu_);
    logical = logical_reader_;
  }
  return logical != nullptr && logical->SawFinal();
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
