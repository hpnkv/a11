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
#include "a11/stores/local_chunk_store.h"
#include "thread/boost_primitives.h"
#include "thread/internal/spinlock.h"

namespace a11::nodes {
namespace {

const stores::ChunkStoreReaderOptions& DefaultReaderOptions() {
  static const absl::NoDestructor<stores::ChunkStoreReaderOptions> kDefault;
  return *kDefault;
}

const stores::ChunkStoreWriterOptions& DefaultWriterOptions() {
  static const absl::NoDestructor<stores::ChunkStoreWriterOptions> kDefault;
  return *kDefault;
}

bool IsDefaultReaderOptions(const stores::ChunkStoreReaderOptions& options) {
  const stores::ChunkStoreReaderOptions& defaults = DefaultReaderOptions();
  return options.num_chunks_to_buffer == defaults.num_chunks_to_buffer &&
         options.max_chunks_to_read == defaults.max_chunks_to_read &&
         options.offset == defaults.offset &&
         options.max_ref_depth == defaults.max_ref_depth &&
         options.max_ref_breadth == defaults.max_ref_breadth &&
         options.ordered == defaults.ordered &&
         options.pop_chunks == defaults.pop_chunks &&
         options.preserve_popped_metadata ==
             defaults.preserve_popped_metadata &&
         options.sticky_mimetype == defaults.sticky_mimetype &&
         options.follow_node_refs == defaults.follow_node_refs;
}

bool IsDefaultWriterOptions(const stores::ChunkStoreWriterOptions& options) {
  const stores::ChunkStoreWriterOptions& defaults = DefaultWriterOptions();
  return options.num_chunks_to_buffer == defaults.num_chunks_to_buffer &&
         options.max_chunks_to_write_at_once ==
             defaults.max_chunks_to_write_at_once &&
         options.offset == defaults.offset &&
         options.sticky_mimetype == defaults.sticky_mimetype;
}

bool IsGlobalRegistry(
    const std::shared_ptr<data::SerializationRegistry>& registry) {
  return registry == nullptr ||
         registry.get() == &data::GlobalSerializationRegistry();
}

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

struct AsyncNode::DirectWriteWaitState {
  thread::Mutex mu;
  thread::CondVar cv;
  bool drained ABSL_GUARDED_BY(mu) = false;
};

struct AsyncNode::SlowState {
  stores::ChunkStoreReaderOptions reader_options{};
  stores::ChunkStoreWriterOptions writer_options{};
  std::shared_ptr<stores::ChunkStoreReader> reader;
  std::shared_ptr<stores::LogicalChunkStoreReader> logical_reader;
  std::shared_ptr<stores::ChunkStoreWriter> writer;
  std::shared_ptr<data::SerializationRegistry> serialization_registry;
  std::shared_ptr<DirectWriteWaitState> direct_write_wait;
  std::string logical_mimetype;
  std::string node_map_key;
  std::uint64_t reader_generation = 0;
  std::uint32_t writer_escalating = 0;
};

AsyncNode::AsyncNode(std::shared_ptr<stores::ChunkStore> store,
                     std::shared_ptr<data::SerializationRegistry> registry,
                     stores::ChunkStoreReaderOptions reader_options,
                     stores::ChunkStoreWriterOptions writer_options,
                     bool store_is_local, std::string map_key)
    : store_(std::move(store)), store_is_local_(store_is_local) {
  const bool need_slow = !IsDefaultReaderOptions(reader_options) ||
                         !IsDefaultWriterOptions(writer_options) ||
                         !IsGlobalRegistry(registry) || !map_key.empty();
  if (need_slow) {
    auto state = std::make_unique<SlowState>();
    state->reader_options = reader_options;
    state->writer_options = writer_options;
    if (!IsGlobalRegistry(registry)) {
      state->serialization_registry = std::move(registry);
    }
    state->node_map_key = std::move(map_key);
    thread::internal::SpinLockGuard lock(&mu_);
    slow_ = std::move(state);
  }
}

AsyncNode::~AsyncNode() = default;

AsyncNode::SlowState* absl_nonnull AsyncNode::EnsureSlowLocked() {
  if (slow_ == nullptr) {
    slow_ = std::make_unique<SlowState>();
  }
  return slow_.get();
}

const stores::ChunkStoreReaderOptions& AsyncNode::ReaderOptionsLocked() const {
  return slow_ != nullptr ? slow_->reader_options : DefaultReaderOptions();
}

const stores::ChunkStoreWriterOptions& AsyncNode::WriterOptionsLocked() const {
  return slow_ != nullptr ? slow_->writer_options : DefaultWriterOptions();
}

absl::Status AsyncNode::Initialize() {
  if (store_ == nullptr) {
    return absl::InvalidArgumentError("store must not be null");
  }
  thread::internal::SpinLockGuard lock(&mu_);
  if (slow_ != nullptr) {
    ABSL_RETURN_IF_ERROR(slow_->reader_options.Validate());
    ABSL_RETURN_IF_ERROR(slow_->writer_options.Validate());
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

absl::StatusOr<std::shared_ptr<AsyncNode>> AsyncNode::CreateSharedLocal(
    std::shared_ptr<stores::LocalChunkStore> store) {
  if (store == nullptr) {
    return absl::InvalidArgumentError("store must not be null");
  }

  struct MakeSharedEnabler final : AsyncNode {
    explicit MakeSharedEnabler(std::shared_ptr<stores::ChunkStore> backing)
        : AsyncNode(std::move(backing), nullptr, {}, {},
                    /*store_is_local=*/true) {}
  };

  return std::make_shared<MakeSharedEnabler>(std::move(store));
}

absl::StatusOr<std::shared_ptr<AsyncNode>> AsyncNode::CreateSharedWithMapKey(
    std::shared_ptr<stores::ChunkStore> store, std::string map_key) {
  if (store == nullptr) {
    return absl::InvalidArgumentError("store must not be null");
  }

  struct MakeSharedEnabler final : AsyncNode {
    MakeSharedEnabler(std::shared_ptr<stores::ChunkStore> backing,
                      std::string key)
        : AsyncNode(std::move(backing), nullptr, {}, {},
                    /*store_is_local=*/false, std::move(key)) {}
  };

  return std::make_shared<MakeSharedEnabler>(std::move(store),
                                             std::move(map_key));
}

std::string_view AsyncNode::NodeMapKey() const {
  if (store_is_local_) {
    return static_cast<const stores::LocalChunkStore*>(store_.get())->id_view();
  }
  thread::internal::SpinLockGuard lock(&mu_);
  return slow_ != nullptr ? std::string_view(slow_->node_map_key)
                          : std::string_view();
}

absl::StatusOr<std::string> AsyncNode::GetId() const {
  return store_->GetId();
}

void AsyncNode::SetOwner(const std::shared_ptr<NodeMap>& owner) {
  thread::internal::SpinLockGuard lock(&mu_);
  owner_ = owner;
}

std::shared_ptr<NodeMap> AsyncNode::Owner() const {
  thread::internal::SpinLockGuard lock(&mu_);
  return owner_.lock();
}

absl::StatusOr<data::NodeRef> AsyncNode::Ref(
    std::uint32_t offset, std::optional<std::uint64_t> length,
    std::shared_ptr<NodeMap> destination, ReferenceStoragePolicy policy) const {
  ABSL_ASSIGN_OR_RETURN(auto id, GetId());
  std::shared_ptr<NodeMap> source;
  {
    thread::internal::SpinLockGuard lock(&mu_);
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

void AsyncNode::SetRetentionPolicy(stores::RetentionPolicy policy) {
  store_->SetRetentionPolicy(policy);
}

stores::RetentionPolicy AsyncNode::GetRetentionPolicy() const {
  return store_->GetRetentionPolicy();
}

std::shared_ptr<data::SerializationRegistry> AsyncNode::serialization_registry()
    const {
  thread::internal::SpinLockGuard lock(&mu_);
  if (slow_ != nullptr && slow_->serialization_registry != nullptr) {
    return slow_->serialization_registry;
  }
  return GlobalRegistryPointer();
}

absl::Status AsyncNode::SetSerializationRegistry(
    std::shared_ptr<data::SerializationRegistry> registry) {
  if (registry == nullptr) {
    return absl::InvalidArgumentError("registry must not be null");
  }
  std::shared_ptr<data::SerializationRegistry> previous;
  {
    thread::internal::SpinLockGuard lock(&mu_);
    if (IsGlobalRegistry(registry)) {
      if (slow_ != nullptr) {
        previous = std::move(slow_->serialization_registry);
      }
    } else {
      SlowState* slow = EnsureSlowLocked();
      previous = std::move(slow->serialization_registry);
      slow->serialization_registry = std::move(registry);
    }
  }
  return absl::OkStatus();
}

absl::StatusOr<std::shared_ptr<stores::ChunkStoreReader>> AsyncNode::reader() {
  while (true) {
    stores::ChunkStoreReaderOptions options;
    std::uint64_t generation = 0;
    {
      thread::internal::SpinLockGuard lock(&mu_);
      if (slow_ != nullptr && slow_->reader != nullptr) {
        return slow_->reader;
      }
      options = ReaderOptionsLocked();
      generation = slow_ != nullptr ? slow_->reader_generation : 0;
    }
    absl::StatusOr<std::shared_ptr<stores::ChunkStoreReader>> created =
        stores::ChunkStoreReader::Create(store_, options);
    if (!created.ok()) {
      return created.status();
    }
    std::shared_ptr<stores::ChunkStoreReader> discarded;
    {
      thread::internal::SpinLockGuard lock(&mu_);
      SlowState* slow = EnsureSlowLocked();
      if (slow->reader != nullptr) {
        discarded = std::move(*created);
        return slow->reader;
      }
      if (slow->reader_generation == generation) {
        slow->reader = std::move(*created);
        return slow->reader;
      }
      discarded = std::move(*created);
    }
    discarded.reset();
  }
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

struct AsyncNode::DirectChunkWait {
  explicit DirectChunkWait(absl::Duration wait_timeout)
      : timeout(wait_timeout) {}

  [[nodiscard]] bool TryClaim() {
    return !claimed.exchange(true, std::memory_order_acq_rel);
  }

  std::atomic<bool> claimed{false};
  absl::Duration timeout;
  a11::Promise<std::optional<data::Chunk>> promise;
  std::shared_ptr<void> read_handle;
  thread::Timer timeout_timer;
};

absl::StatusOr<std::shared_ptr<stores::LogicalChunkStoreReader>>
AsyncNode::logical_reader() {
  EscalatePendingDirectRead();
  while (true) {
    stores::ChunkStoreReaderOptions options;
    stores::LogicalReaderResumeState resume;
    std::weak_ptr<NodeMap> owner;
    bool escalated_from_zero = false;
    std::uint64_t generation = 0;
    {
      thread::internal::SpinLockGuard lock(&mu_);
      if (slow_ != nullptr && slow_->logical_reader != nullptr) {
        return slow_->logical_reader;
      }
      const stores::ChunkStoreReaderOptions& base_options =
          ReaderOptionsLocked();
      ABSL_RETURN_IF_ERROR(base_options.Validate());
      options = base_options;
      if (HasFlagLocked(kLogicalStarted)) {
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
        if (slow_ != nullptr) {
          resume.mimetype = slow_->logical_mimetype;
        }
        resume.root_final = HasFlagLocked(kLogicalSawFinal);
        escalated_from_zero = logical_position_ > 0 && base_options.ordered &&
                              base_options.offset == 0 &&
                              !base_options.pop_chunks;
      }
      owner = owner_;
      generation = slow_ != nullptr ? slow_->reader_generation : 0;
    }

    auto created = stores::LogicalChunkStoreReader::CreateWithResumeState(
        store_, options, std::make_shared<NodeMapReferenceResolver>(owner),
        std::move(resume));
    if (!created.ok()) {
      return created.status();
    }

    std::shared_ptr<stores::LogicalChunkStoreReader> discarded;
    {
      thread::internal::SpinLockGuard lock(&mu_);
      SlowState* slow = EnsureSlowLocked();
      if (slow->logical_reader != nullptr) {
        discarded = std::move(*created);
        return slow->logical_reader;
      }
      if (slow->reader_generation == generation) {
        if (escalated_from_zero) {
          flags_ |= kLogicalEscalatedFromZero;
        }
        slow->logical_reader = std::move(*created);
        return slow->logical_reader;
      }
      discarded = std::move(*created);
    }
    discarded.reset();
  }
}

bool AsyncNode::FlushPendingWriterForSyncRead() {
  if (!store_->SupportsSyncFastPath()) {
    return false;
  }
  std::shared_ptr<stores::ChunkStoreWriter> writer;
  {
    thread::internal::SpinLockGuard lock(&mu_);
    if (slow_ != nullptr) {
      writer = slow_->writer;
    }
  }
  if (writer == nullptr || writer->queue_size() == 0) {
    return false;
  }
  writer->Flush();
  return true;
}

bool AsyncNode::ShouldConsumeEscalatedLogical() const {
  if (store_->GetRetentionPolicy() != stores::RetentionPolicy::kConsumeOnce) {
    return false;
  }
  thread::internal::SpinLockGuard lock(&mu_);
  return HasFlagLocked(kLogicalEscalatedFromZero);
}

std::optional<absl::StatusOr<std::optional<data::NodeFragment>>>
AsyncNode::TryNextLogicalFragmentSync(
    std::optional<std::uint32_t>* absl_nullable deferred_consume_seq) {
  bool flushed_writer = false;
  bool should_consume_once = false;
  std::optional<std::uint32_t> consumed_seq;
  std::optional<absl::StatusOr<std::optional<data::NodeFragment>>> result;
  while (true) {
    std::shared_ptr<stores::ChunkStoreWriter> pending_writer;
    {
      thread::internal::SpinLockGuard lock(&mu_);
      if (slow_ != nullptr && slow_->logical_reader != nullptr) {
        break;
      }
      if (!logical_status_.ok()) {
        result =
            absl::StatusOr<std::optional<data::NodeFragment>>(logical_status_);
        break;
      }
      if (HasFlagLocked(kDirectReadPending)) {
        return std::nullopt;
      }
      if (HasFlagLocked(kLogicalEnded)) {
        result =
            absl::StatusOr<std::optional<data::NodeFragment>>(std::nullopt);
        break;
      }
      const stores::ChunkStoreReaderOptions& reader_options =
          ReaderOptionsLocked();
      if (!store_->SupportsSyncFastPath() || !reader_options.ordered ||
          reader_options.pop_chunks) {
        break;
      }
      should_consume_once =
          reader_options.offset == 0 &&
          store_->GetRetentionPolicy() == stores::RetentionPolicy::kConsumeOnce;
      if (!HasFlagLocked(kLogicalStarted)) {
        logical_position_ = reader_options.offset;
        flags_ |= kLogicalStarted;
      }
      if (reader_options.max_chunks_to_read == 0) {
        flags_ |= kLogicalEnded;
        result =
            absl::StatusOr<std::optional<data::NodeFragment>>(std::nullopt);
        break;
      }

      while (true) {
        if (logical_position_ > std::numeric_limits<std::uint32_t>::max()) {
          logical_status_ = absl::OutOfRangeError(
              "ChunkStoreReader position exceeds the sequence range");
          result = absl::StatusOr<std::optional<data::NodeFragment>>(
              logical_status_);
          break;
        }
        std::optional<absl::StatusOr<data::NodeFragment>> fetched =
            store_->TryGetSync(static_cast<std::uint32_t>(logical_position_));
        if (!fetched.has_value()) {
          if (!flushed_writer && slow_ != nullptr && slow_->writer != nullptr) {
            pending_writer = slow_->writer;
          }
          break;
        }
        if (!fetched->ok()) {
          if (absl::IsNotFound(fetched->status())) {
            flags_ |= kLogicalEnded;
            result =
                absl::StatusOr<std::optional<data::NodeFragment>>(std::nullopt);
            break;
          }
          logical_status_ = fetched->status();
          result = absl::StatusOr<std::optional<data::NodeFragment>>(
              logical_status_);
          break;
        }
        data::NodeFragment& fragment = **fetched;
        if (!fragment.seq.has_value()) {
          logical_status_ = absl::DataLossError(
              "ChunkStore returned a fragment without a sequence number");
          result = absl::StatusOr<std::optional<data::NodeFragment>>(
              logical_status_);
          break;
        }
        if (std::holds_alternative<data::NodeRef>(fragment.data)) {
          break;
        }
        ++logical_position_;
        if (should_consume_once) {
          consumed_seq = *fragment.seq;
        }
        if (!fragment.continued) {
          flags_ |= kLogicalSawFinal;
        }
        auto& chunk = std::get<data::Chunk>(fragment.data);
        if (chunk.IsNull()) {
          if (!fragment.continued) {
            flags_ |= kLogicalEnded;
            result =
                absl::StatusOr<std::optional<data::NodeFragment>>(std::nullopt);
            break;
          }
          continue;
        }
        if (reader_options.sticky_mimetype) {
          if (chunk.metadata.has_value() && !chunk.metadata->mimetype.empty()) {
            EnsureSlowLocked()->logical_mimetype = chunk.metadata->mimetype;
          } else if (slow_ != nullptr && !slow_->logical_mimetype.empty()) {
            if (!chunk.metadata.has_value()) {
              chunk.metadata.emplace();
            }
            chunk.metadata->mimetype = slow_->logical_mimetype;
          }
        }
        ++logical_emitted_;
        if (!fragment.continued ||
            (reader_options.max_chunks_to_read.has_value() &&
             logical_emitted_ >= *reader_options.max_chunks_to_read)) {
          flags_ |= kLogicalEnded;
        }
        result = absl::StatusOr<std::optional<data::NodeFragment>>(
            std::move(fragment));
        break;
      }
    }
    if (pending_writer != nullptr) {
      flushed_writer = true;
      if (pending_writer->queue_size() > 0) {
        pending_writer->Flush();
        continue;
      }
    }
    break;
  }
  if (consumed_seq.has_value()) {
    if (deferred_consume_seq != nullptr) {
      *deferred_consume_seq = *consumed_seq;
    } else {
      store_->ConsumeThrough(*consumed_seq);
    }
  }
  return result;
}

std::optional<absl::StatusOr<std::vector<std::optional<data::NodeFragment>>>>
AsyncNode::TryNextLogicalFragmentsSync(size_t limit) {
  using Batch = std::vector<std::optional<data::NodeFragment>>;
  if (!store_->SupportsSyncFastPath()) {
    return std::nullopt;
  }
  Batch result;
  std::optional<std::uint32_t> consumed_seq;
  for (size_t index = 0; index < limit; ++index) {
    std::optional<absl::StatusOr<std::optional<data::NodeFragment>>> ready =
        TryNextLogicalFragmentSync(&consumed_seq);
    if (!ready.has_value()) {
      break;
    }
    if (!ready->ok()) {
      if (!result.empty()) {
        break;
      }
      if (consumed_seq.has_value()) {
        store_->ConsumeThrough(*consumed_seq);
      }
      return absl::StatusOr<Batch>(ready->status());
    }
    if (result.empty()) {
      result.reserve(std::min(limit, size_t{64}));
    }
    result.push_back(std::move(**ready));
    if (!result.back().has_value()) {
      break;
    }
  }
  if (consumed_seq.has_value()) {
    store_->ConsumeThrough(*consumed_seq);
  }
  if (result.empty()) {
    return std::nullopt;
  }
  return absl::StatusOr<Batch>(std::move(result));
}

std::optional<absl::StatusOr<std::vector<std::optional<data::Chunk>>>>
AsyncNode::TryNextChunksSync(size_t limit) {
  using Batch = std::vector<std::optional<data::Chunk>>;
  if (limit == 0) {
    return std::nullopt;
  }
  auto ready = TryNextLogicalFragmentsSync(limit);
  if (!ready.has_value()) {
    return std::nullopt;
  }
  if (!ready->ok()) {
    return absl::StatusOr<Batch>(ready->status());
  }
  Batch out;
  out.reserve((**ready).size());
  for (std::optional<data::NodeFragment>& item : **ready) {
    if (!item.has_value()) {
      out.push_back(std::nullopt);
      break;
    }
    data::Chunk value;
    if (std::holds_alternative<data::Chunk>(item->data)) {
      value = std::get<data::Chunk>(std::move(item->data));
    } else {
      absl::StatusOr<const data::Chunk*> ptr = item->GetChunk();
      if (!ptr.ok()) {
        return absl::StatusOr<Batch>(ptr.status());
      }
      value = **ptr;
    }
    const absl::Status materialized = value.Materialize();
    if (!materialized.ok()) {
      return absl::StatusOr<Batch>(materialized);
    }
    out.push_back(std::move(value));
  }
  return absl::StatusOr<Batch>(std::move(out));
}

absl::StatusOr<std::shared_ptr<stores::ChunkStoreReader>> AsyncNode::OpenReader(
    stores::ChunkStoreReaderOptions options) const {
  ABSL_RETURN_IF_ERROR(options.Validate());
  std::weak_ptr<NodeMap> owner;
  {
    thread::internal::SpinLockGuard lock(&mu_);
    owner = owner_;
  }
  return stores::ChunkStoreReader::Create(
      store_, options, std::make_shared<NodeMapReferenceResolver>(owner));
}

bool AsyncNode::CanUseDirectWriteLocked() const {
  if (!store_->SupportsSyncFastPath()) {
    return false;
  }
  if (slow_ == nullptr) {
    return true;
  }
  return slow_->writer == nullptr && slow_->writer_escalating == 0 &&
         !slow_->writer_options.sticky_mimetype &&
         slow_->writer_options.offset == 0 &&
         !slow_->writer_options.num_chunks_to_buffer.has_value();
}

std::shared_ptr<AsyncNode::DirectWriteWaitState>
AsyncNode::ReleaseDirectWriteInFlightLocked() {
  --direct_writes_in_flight_;
  if (direct_writes_in_flight_ == 0 && slow_ != nullptr &&
      slow_->direct_write_wait != nullptr) {
    return std::move(slow_->direct_write_wait);
  }
  return nullptr;
}

void AsyncNode::NotifyDirectWriteWaiters(
    std::shared_ptr<DirectWriteWaitState> wait_state) {
  if (wait_state == nullptr) {
    return;
  }
  {
    thread::MutexLock lock(&wait_state->mu);
    wait_state->drained = true;
  }
  wait_state->cv.SignalAll();
}

absl::StatusOr<std::uint32_t> AsyncNode::RunDirectPutSync(
    data::Chunk* absl_nonnull chunk, std::optional<std::uint32_t> seq,
    bool final, bool release_in_flight, bool already_validated) {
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
        already_validated ? store_->TryPutSyncValidated(&fragment)
                          : store_->TryPutSync(&fragment);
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

  std::shared_ptr<DirectWriteWaitState> wait_to_notify;
  std::shared_ptr<stores::ChunkStoreWriter> writer_for_abort_check;
  {
    thread::internal::SpinLockGuard lock(&mu_);
    if (release_in_flight) {
      wait_to_notify = ReleaseDirectWriteInFlightLocked();
    }
    if (HasFlagLocked(kHasDirectWriterAbortStatus)) {
      SetDirectWriterStatusLocked(direct_writer_abort_status_);
      result = direct_writer_abort_status_;
    } else if (!result.ok()) {
      if (absl::IsFailedPrecondition(result.status()) && slow_ != nullptr &&
          slow_->writer != nullptr) {
        writer_for_abort_check = slow_->writer;
      } else {
        SetDirectWriterStatusLocked(result.status());
      }
    }
  }
  NotifyDirectWriteWaiters(std::move(wait_to_notify));
  if (writer_for_abort_check != nullptr) {
    if (const std::optional<absl::Status> writer_abort =
            writer_for_abort_check->GetAbortStatus();
        writer_abort.has_value()) {
      result = *writer_abort;
    } else if (writer_for_abort_check->WasCancelled()) {
      result = absl::AbortedError("ChunkStoreWriter was cancelled");
    }
    thread::internal::SpinLockGuard lock(&mu_);
    if (!HasFlagLocked(kHasDirectWriterStatus)) {
      SetDirectWriterStatusLocked(result.status());
    }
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
  std::shared_ptr<DirectWriteWaitState> wait_to_notify;
  {
    thread::internal::SpinLockGuard lock(&mu_);
    if (!HasFlagLocked(kHasDirectWriterStatus)) {
      SetDirectWriterStatusLocked(operation_status);
    }
    wait_to_notify = ReleaseDirectWriteInFlightLocked();
  }
  NotifyDirectWriteWaiters(std::move(wait_to_notify));
  return operation_status;
}

absl::StatusOr<std::shared_ptr<stores::ChunkStoreWriter>> AsyncNode::writer() {
  bool escalating = false;
  while (true) {
    stores::ChunkStoreWriterOptions options;
    bool has_status = false;
    absl::Status direct_status;
    std::optional<absl::Status> abort_status;
    bool closed = false;
    bool cancelled = false;
    std::shared_ptr<DirectWriteWaitState> wait_state;
    {
      thread::internal::SpinLockGuard lock(&mu_);
      if (slow_ != nullptr && slow_->writer != nullptr) {
        if (escalating) {
          --slow_->writer_escalating;
        }
        return slow_->writer;
      }
      SlowState* slow = EnsureSlowLocked();
      if (!escalating) {
        ++slow->writer_escalating;
        escalating = true;
      }
      if (direct_writes_in_flight_ > 0) {
        if (slow->direct_write_wait == nullptr) {
          slow->direct_write_wait = std::make_shared<DirectWriteWaitState>();
        }
        wait_state = slow->direct_write_wait;
      } else {
        options = WriterOptionsLocked();
        has_status = HasFlagLocked(kHasDirectWriterStatus);
        if (has_status) {
          direct_status = direct_writer_status_;
        }
        if (HasFlagLocked(kHasDirectWriterAbortStatus)) {
          abort_status = direct_writer_abort_status_;
        }
        closed = HasFlagLocked(kDirectWriterClosed);
        cancelled = HasFlagLocked(kDirectWriterCancelled);
      }
    }

    if (wait_state != nullptr) {
      thread::MutexLock lock(&wait_state->mu);
      while (!wait_state->drained) {
        wait_state->cv.Wait(&wait_state->mu);
      }
      continue;
    }

    absl::StatusOr<std::shared_ptr<stores::ChunkStoreWriter>> created =
        has_status ? stores::ChunkStoreWriter::CreateSettled(
                         store_, options, direct_status, abort_status, closed,
                         cancelled)
                   : stores::ChunkStoreWriter::Create(store_, options);
    if (!created.ok()) {
      thread::internal::SpinLockGuard lock(&mu_);
      --slow_->writer_escalating;
      return created.status();
    }

    std::shared_ptr<stores::ChunkStoreWriter> discarded;
    std::shared_ptr<stores::ChunkStoreWriter> installed;
    {
      thread::internal::SpinLockGuard lock(&mu_);
      SlowState* slow = EnsureSlowLocked();
      if (slow->writer != nullptr) {
        --slow->writer_escalating;
        discarded = std::move(*created);
        installed = slow->writer;
      } else {
        const bool state_unchanged =
            direct_writes_in_flight_ == 0 &&
            has_status == HasFlagLocked(kHasDirectWriterStatus) &&
            closed == HasFlagLocked(kDirectWriterClosed) &&
            cancelled == HasFlagLocked(kDirectWriterCancelled) &&
            abort_status.has_value() ==
                HasFlagLocked(kHasDirectWriterAbortStatus);
        if (state_unchanged) {
          slow->writer = std::move(*created);
          --slow->writer_escalating;
          return slow->writer;
        }
        discarded = std::move(*created);
      }
    }
    discarded.reset();
    if (installed != nullptr) {
      return installed;
    }
  }
}

stores::ChunkStoreReaderOptions AsyncNode::GetReaderOptions() const {
  thread::internal::SpinLockGuard lock(&mu_);
  return ReaderOptionsLocked();
}

absl::Status AsyncNode::SetReaderOptions(
    stores::ChunkStoreReaderOptions options) {
  ABSL_RETURN_IF_ERROR(options.Validate());
  thread::internal::SpinLockGuard lock(&mu_);
  if (slow_ != nullptr && slow_->reader != nullptr) {
    return absl::FailedPreconditionError(
        "Reader options cannot change after reader creation");
  }
  if ((slow_ != nullptr && slow_->logical_reader != nullptr) ||
      HasFlagLocked(kLogicalStarted)) {
    return absl::FailedPreconditionError(
        "Reader options cannot change after reader creation");
  }
  if (slow_ != nullptr || !IsDefaultReaderOptions(options)) {
    EnsureSlowLocked()->reader_options = options;
  }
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
    thread::internal::SpinLockGuard lock(&mu_);
    if (slow_ != nullptr) {
      reader = std::move(slow_->reader);
      logical = std::move(slow_->logical_reader);
      slow_->logical_mimetype.clear();
      ++slow_->reader_generation;
    }
    flags_ &= ~(kLogicalStarted | kLogicalEnded | kLogicalSawFinal |
                kLogicalEscalatedFromZero);
    logical_position_ = 0;
    logical_emitted_ = 0;
    logical_status_ = absl::OkStatus();
    if (options.has_value() &&
        (slow_ != nullptr || !IsDefaultReaderOptions(*options))) {
      EnsureSlowLocked()->reader_options = *options;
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
  thread::internal::SpinLockGuard lock(&mu_);
  return WriterOptionsLocked();
}

absl::Status AsyncNode::SetWriterOptions(
    stores::ChunkStoreWriterOptions options) {
  ABSL_RETURN_IF_ERROR(options.Validate());
  thread::internal::SpinLockGuard lock(&mu_);
  if ((slow_ != nullptr && slow_->writer != nullptr) ||
      HasFlagLocked(kDirectWriterStarted)) {
    return absl::FailedPreconditionError(
        "Writer options cannot change after writer creation");
  }
  if (slow_ != nullptr || !IsDefaultWriterOptions(options)) {
    EnsureSlowLocked()->writer_options = options;
  }
  return absl::OkStatus();
}

absl::Status AsyncNode::GetReaderStatus() const {
  std::shared_ptr<stores::ChunkStoreReader> reader;
  std::shared_ptr<stores::LogicalChunkStoreReader> logical;
  absl::Status logical_status;
  {
    thread::internal::SpinLockGuard lock(&mu_);
    if (slow_ != nullptr) {
      reader = slow_->reader;
      logical = slow_->logical_reader;
    }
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
  absl::Status direct_status = absl::OkStatus();
  {
    thread::internal::SpinLockGuard lock(&mu_);
    if (slow_ != nullptr) {
      writer = slow_->writer;
    }
    if (HasFlagLocked(kHasDirectWriterStatus)) {
      direct_status = direct_writer_status_;
    }
  }
  if (writer == nullptr) {
    return direct_status;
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
    thread::internal::SpinLockGuard lock(&mu_);
    if (slow_ != nullptr) {
      writer = slow_->writer;
    }
    if (HasFlagLocked(kHasDirectWriterAbortStatus)) {
      direct_abort = direct_writer_abort_status_;
    }
  }
  return writer != nullptr ? writer->GetAbortStatus() : direct_abort;
}

bool AsyncNode::WasWriterCancelled() const {
  std::shared_ptr<stores::ChunkStoreWriter> writer;
  bool direct_cancelled = false;
  {
    thread::internal::SpinLockGuard lock(&mu_);
    if (slow_ != nullptr) {
      writer = slow_->writer;
    }
    direct_cancelled = HasFlagLocked(kDirectWriterCancelled);
  }
  return writer != nullptr ? writer->WasCancelled() : direct_cancelled;
}

a11::Future<bool> AsyncNode::IsWritable() {
  // The writer is snapshotted *here*, on the caller's thread, rather than
  // inside the continuation.
  std::shared_ptr<stores::ChunkStoreWriter> writer;
  bool direct_writable = true;
  {
    thread::internal::SpinLockGuard lock(&mu_);
    if (slow_ != nullptr) {
      writer = slow_->writer;
    }
    direct_writable = !HasFlagLocked(kHasDirectWriterStatus) &&
                      !HasFlagLocked(kDirectWriterClosed);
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
    thread::internal::SpinLockGuard lock(&mu_);
    if (CanUseDirectWriteLocked() && direct_writes_in_flight_ == 0) {
      if (HasFlagLocked(kHasDirectWriterStatus)) {
        already_stopped = direct_writer_status_.ok()
                              ? absl::FailedPreconditionError(
                                    "ChunkStoreWriter has already stopped")
                              : direct_writer_status_;
      } else if (HasFlagLocked(kDirectWriterClosed)) {
        already_stopped =
            HasFlagLocked(kHasDirectWriterAbortStatus)
                ? direct_writer_abort_status_
                : absl::FailedPreconditionError("ChunkStoreWriter is closing");
      } else {
        flags_ |= kDirectWriterStarted;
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

a11::Future<std::uint32_t> AsyncNode::PutFragmentValidated(
    data::NodeFragment fragment) {
  auto* chunk = std::get_if<data::Chunk>(&fragment.data);
  if (chunk == nullptr) {
    return PutReference(std::get<data::NodeRef>(std::move(fragment.data)),
                        fragment.seq, !fragment.continued);
  }
  const std::optional<std::uint32_t> seq = fragment.seq;
  const bool final = !fragment.continued;
  bool use_direct = false;
  std::optional<absl::Status> already_stopped;
  {
    thread::internal::SpinLockGuard lock(&mu_);
    if (CanUseDirectWriteLocked() && direct_writes_in_flight_ == 0) {
      if (HasFlagLocked(kHasDirectWriterStatus)) {
        already_stopped = direct_writer_status_.ok()
                              ? absl::FailedPreconditionError(
                                    "ChunkStoreWriter has already stopped")
                              : direct_writer_status_;
      } else if (HasFlagLocked(kDirectWriterClosed)) {
        already_stopped =
            HasFlagLocked(kHasDirectWriterAbortStatus)
                ? direct_writer_abort_status_
                : absl::FailedPreconditionError("ChunkStoreWriter is closing");
      } else {
        flags_ |= kDirectWriterStarted;
        ++direct_writes_in_flight_;
        use_direct = true;
      }
    }
  }
  if (already_stopped.has_value()) {
    return a11::FailedFuture<std::uint32_t>(std::move(*already_stopped));
  }
  if (use_direct) {
    return a11::CompletedFuture<std::uint32_t>(
        RunDirectPutSync(chunk, seq, final, /*release_in_flight=*/true,
                         /*already_validated=*/true));
  }
  absl::StatusOr<std::shared_ptr<stores::ChunkStoreWriter>> output = writer();
  if (!output.ok()) {
    return a11::FailedFuture<std::uint32_t>(output.status());
  }
  return (*output)->PutChunk(std::move(*chunk), seq, final);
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
    thread::internal::SpinLockGuard lock(&mu_);
    if (CanUseDirectWriteLocked() && direct_writes_in_flight_ == 0) {
      if (HasFlagLocked(kHasDirectWriterStatus)) {
        already_stopped = direct_writer_status_.ok()
                              ? absl::FailedPreconditionError(
                                    "ChunkStoreWriter has already stopped")
                              : direct_writer_status_;
        already_closed = HasFlagLocked(kDirectWriterClosed);
        already_cancelled = HasFlagLocked(kDirectWriterCancelled);
        if (HasFlagLocked(kHasDirectWriterAbortStatus)) {
          abort_status = direct_writer_abort_status_;
        }
        closed_status = direct_writer_status_;
      } else if (HasFlagLocked(kDirectWriterClosed)) {
        already_stopped =
            HasFlagLocked(kHasDirectWriterAbortStatus)
                ? direct_writer_abort_status_
                : absl::FailedPreconditionError("ChunkStoreWriter is closing");
        already_closed = true;
        already_cancelled = HasFlagLocked(kDirectWriterCancelled);
        if (HasFlagLocked(kHasDirectWriterAbortStatus)) {
          abort_status = direct_writer_abort_status_;
        }
      } else {
        flags_ |= kDirectWriterStarted;
        ++direct_writes_in_flight_;
        if (options.close) {
          flags_ |= kDirectWriterClosed;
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
            thread::internal::SpinLockGuard lock(&mu_);
            cancelled = HasFlagLocked(kDirectWriterCancelled);
            if (HasFlagLocked(kHasDirectWriterAbortStatus)) {
              aborted = direct_writer_abort_status_;
            }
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
      std::shared_ptr<DirectWriteWaitState> wait_to_notify;
      {
        thread::internal::SpinLockGuard lock(&mu_);
        if (!HasFlagLocked(kDirectWriterCancelled) &&
            !HasFlagLocked(kHasDirectWriterAbortStatus)) {
          flags_ &= ~kDirectWriterClosed;
        }
        wait_to_notify = ReleaseDirectWriteInFlightLocked();
      }
      NotifyDirectWriteWaiters(std::move(wait_to_notify));
      close_status = put_result.status();
    } else {
      close_status = RunDirectCloseSync();
    }
    if (!options.wait) {
      bool cancelled = false;
      std::optional<absl::Status> aborted;
      {
        thread::internal::SpinLockGuard lock(&mu_);
        cancelled = HasFlagLocked(kDirectWriterCancelled);
        if (HasFlagLocked(kHasDirectWriterAbortStatus)) {
          aborted = direct_writer_abort_status_;
        }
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
  FlushPendingWriterForSyncRead();
  absl::StatusOr<std::shared_ptr<stores::ChunkStoreReader>> input = reader();
  if (!input.ok()) {
    return a11::FailedFuture<Batch>(input.status());
  }
  return (*input)->NextMany(limit, timeout);
}

a11::Future<std::optional<data::NodeFragment>> AsyncNode::NextFragmentRaw(
    absl::Duration timeout) {
  FlushPendingWriterForSyncRead();
  absl::StatusOr<std::shared_ptr<stores::ChunkStoreReader>> input = reader();
  if (!input.ok()) {
    return a11::FailedFuture<std::optional<data::NodeFragment>>(input.status());
  }
  return (*input)->Next(timeout);
}

a11::Future<std::optional<data::NodeFragment>>
AsyncNode::NextLogicalFragmentSlow(absl::Duration timeout) {
  auto input = logical_reader();
  if (!input.ok()) {
    return a11::FailedFuture<std::optional<data::NodeFragment>>(input.status());
  }
  a11::Future<std::optional<data::NodeFragment>> next = (*input)->Next(timeout);
  if (!ShouldConsumeEscalatedLogical()) {
    return next;
  }
  const std::string root_id = store_->GetId().value_or("");
  if (root_id.empty()) {
    return next;
  }
  std::shared_ptr<stores::ChunkStore> store = store_;
  return a11::Then(
      next,
      [store = std::move(store), root_id](
          const absl::StatusOr<std::optional<data::NodeFragment>>& fragment)
          -> absl::StatusOr<std::optional<data::NodeFragment>> {
        if (fragment.ok() && fragment->has_value() &&
            (*fragment)->seq.has_value() && (*fragment)->id == root_id) {
          store->ConsumeThrough(*(*fragment)->seq);
        }
        return fragment;
      });
}

a11::Future<std::vector<std::optional<data::NodeFragment>>>
AsyncNode::NextLogicalFragmentsSlow(size_t limit, absl::Duration timeout) {
  using Batch = std::vector<std::optional<data::NodeFragment>>;
  auto input = logical_reader();
  if (!input.ok()) {
    return a11::FailedFuture<Batch>(input.status());
  }
  a11::Future<Batch> next = (*input)->NextMany(limit, timeout);
  if (!ShouldConsumeEscalatedLogical()) {
    return next;
  }
  const std::string root_id = store_->GetId().value_or("");
  if (root_id.empty()) {
    return next;
  }
  std::shared_ptr<stores::ChunkStore> store = store_;
  return a11::Then(
      next,
      [store = std::move(store),
       root_id](const absl::StatusOr<Batch>& batch) -> absl::StatusOr<Batch> {
        if (batch.ok()) {
          std::optional<std::uint32_t> max_seq;
          for (const std::optional<data::NodeFragment>& item : *batch) {
            if (item.has_value() && item->seq.has_value() &&
                item->id == root_id) {
              max_seq = max_seq.has_value() ? std::max(*max_seq, *item->seq)
                                            : *item->seq;
            }
          }
          if (max_seq.has_value()) {
            store->ConsumeThrough(*max_seq);
          }
        }
        return batch;
      });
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
  return NextLogicalFragmentSlow(timeout);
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
  if (std::optional<absl::StatusOr<Batch>> ready =
          TryNextLogicalFragmentsSync(limit);
      ready.has_value()) {
    return a11::CompletedFuture<Batch>(std::move(*ready));
  }
  return NextLogicalFragmentsSlow(limit, timeout);
}

bool AsyncNode::LogicalSawFinal() const {
  std::shared_ptr<stores::LogicalChunkStoreReader> logical;
  bool saw_final = false;
  {
    thread::internal::SpinLockGuard lock(&mu_);
    if (slow_ != nullptr) {
      logical = slow_->logical_reader;
    }
    saw_final = HasFlagLocked(kLogicalSawFinal);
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

void AsyncNode::EscalatePendingDirectRead() {
  std::shared_ptr<DirectChunkWait> op;
  std::shared_ptr<void> read_handle;
  thread::Timer timer;
  {
    thread::internal::SpinLockGuard lock(&mu_);
    if (!HasFlagLocked(kDirectReadPending) || direct_read_wait_ == nullptr) {
      return;
    }
    op = std::move(direct_read_wait_);
    flags_ &= ~kDirectReadPending;
    read_handle = std::move(op->read_handle);
    timer = std::move(op->timeout_timer);
  }
  timer.Cancel();
  if (!op->TryClaim()) {
    return;
  }
  if (read_handle != nullptr) {
    store_->CancelDirectRead(read_handle);
  }
  auto slow_future = NextLogicalFragmentSlow(op->timeout);
  slow_future.OnReady(
      [op = std::move(op)](
          const absl::StatusOr<std::optional<data::NodeFragment>>& fragment) {
        if (!fragment.ok()) {
          op->promise.SetStatus(fragment.status()).IgnoreError();
          return;
        }
        if (!fragment->has_value()) {
          op->promise.SetValue(std::nullopt).IgnoreError();
          return;
        }
        absl::StatusOr<const data::Chunk*> chunk = (*fragment)->GetChunk();
        if (!chunk.ok()) {
          op->promise.SetStatus(chunk.status()).IgnoreError();
          return;
        }
        data::Chunk value = **chunk;
        if (const absl::Status s = value.Materialize(); !s.ok()) {
          op->promise.SetStatus(s).IgnoreError();
          return;
        }
        op->promise.SetValue(std::optional<data::Chunk>(std::move(value)))
            .IgnoreError();
      });
}

std::optional<a11::Future<std::optional<data::Chunk>>>
AsyncNode::TryNextChunkDirectAsync(absl::Duration timeout) {
  if (!store_->SupportsDirectRead()) {
    return std::nullopt;
  }
  auto op = std::make_shared<DirectChunkWait>(timeout);
  {
    thread::internal::SpinLockGuard lock(&mu_);
    if (slow_ != nullptr || !logical_status_.ok() ||
        HasFlagLocked(kLogicalEnded) || HasFlagLocked(kDirectReadPending) ||
        logical_position_ != 0) {
      return std::nullopt;
    }
    flags_ |= kLogicalStarted | kDirectReadPending;
    direct_read_wait_ = op;
  }

  a11::Future<std::optional<data::Chunk>> future = op->promise.future();
  std::weak_ptr<AsyncNode> weak_self = weak_from_this();
  std::weak_ptr<DirectChunkWait> weak_op = op;
  op->promise
      .SetCancellationCallback([weak_self, weak_op] {
        const std::shared_ptr<DirectChunkWait> pending = weak_op.lock();
        if (pending == nullptr || !pending->TryClaim()) {
          return;
        }
        std::shared_ptr<void> read_handle;
        thread::Timer timer;
        const std::shared_ptr<AsyncNode> self = weak_self.lock();
        if (self != nullptr) {
          thread::internal::SpinLockGuard lock(&self->mu_);
          if (self->direct_read_wait_ == pending) {
            self->direct_read_wait_.reset();
            self->flags_ &= ~kDirectReadPending;
          }
          read_handle = std::move(pending->read_handle);
          timer = std::move(pending->timeout_timer);
        }
        timer.Cancel();
        if (self != nullptr && read_handle != nullptr) {
          self->store_->CancelDirectRead(read_handle);
        }
        pending->promise
            .SetStatus(
                absl::CancelledError("ChunkStoreReader Next was cancelled"))
            .IgnoreError();
      })
      .IgnoreError();

  std::shared_ptr<void> handle = store_->ReadDirect(
      /*ordered=*/true, /*position=*/0,
      [self = shared_from_this(), op,
       timeout](absl::StatusOr<data::NodeFragment> fetched) mutable {
        if (!op->TryClaim()) {
          return;
        }
        thread::Timer timer;
        absl::Status cancelled_status;
        bool need_escalate = false;
        std::optional<std::uint32_t> consume_seq;
        std::optional<data::Chunk> ready_chunk;
        bool ready_eof = false;
        absl::Status ready_error;
        {
          thread::internal::SpinLockGuard lock(&self->mu_);
          if (self->direct_read_wait_ == op) {
            self->direct_read_wait_.reset();
            self->flags_ &= ~kDirectReadPending;
          }
          op->read_handle.reset();
          timer = std::move(op->timeout_timer);
          if (!self->logical_status_.ok()) {
            cancelled_status = self->logical_status_;
          } else if (!fetched.ok()) {
            if (absl::IsNotFound(fetched.status())) {
              self->flags_ |= kLogicalEnded;
              ready_eof = true;
            } else {
              self->logical_status_ = fetched.status();
              ready_error = fetched.status();
            }
          } else if (!fetched->seq.has_value()) {
            self->logical_status_ = absl::DataLossError(
                "ChunkStore returned a fragment without a sequence number");
            ready_error = self->logical_status_;
          } else if (auto* chunk = std::get_if<data::Chunk>(&fetched->data);
                     chunk != nullptr &&
                     (!chunk->IsNull() || !fetched->continued)) {
            self->logical_position_ = 1;
            if (self->store_->GetRetentionPolicy() ==
                stores::RetentionPolicy::kConsumeOnce) {
              consume_seq = *fetched->seq;
            }
            if (!fetched->continued) {
              self->flags_ |= kLogicalSawFinal | kLogicalEnded;
            }
            if (chunk->IsNull()) {
              self->flags_ |= kLogicalEnded;
              ready_eof = true;
            } else {
              if (fetched->continued && chunk->metadata.has_value() &&
                  !chunk->metadata->mimetype.empty()) {
                self->EnsureSlowLocked()->logical_mimetype =
                    chunk->metadata->mimetype;
              }
              self->logical_emitted_ = 1;
              ready_chunk.emplace(std::move(*chunk));
            }
          } else {
            need_escalate = true;
          }
        }
        timer.Cancel();
        if (consume_seq.has_value()) {
          self->store_->ConsumeThrough(*consume_seq);
        }
        if (!cancelled_status.ok()) {
          op->promise.SetStatus(std::move(cancelled_status)).IgnoreError();
          return;
        }
        if (!ready_error.ok()) {
          op->promise.SetStatus(std::move(ready_error)).IgnoreError();
          return;
        }
        if (ready_eof) {
          op->promise.SetValue(std::nullopt).IgnoreError();
          return;
        }
        if (ready_chunk.has_value()) {
          if (const absl::Status s = ready_chunk->Materialize(); !s.ok()) {
            op->promise.SetStatus(s).IgnoreError();
            return;
          }
          op->promise.SetValue(std::move(ready_chunk)).IgnoreError();
          return;
        }
        if (need_escalate) {
          auto slow_future = self->NextLogicalFragmentSlow(timeout);
          slow_future.OnReady(
              [op = std::move(op)](
                  const absl::StatusOr<std::optional<data::NodeFragment>>&
                      fragment) {
                if (!fragment.ok()) {
                  op->promise.SetStatus(fragment.status()).IgnoreError();
                  return;
                }
                if (!fragment->has_value()) {
                  op->promise.SetValue(std::nullopt).IgnoreError();
                  return;
                }
                absl::StatusOr<const data::Chunk*> chunk =
                    (*fragment)->GetChunk();
                if (!chunk.ok()) {
                  op->promise.SetStatus(chunk.status()).IgnoreError();
                  return;
                }
                data::Chunk value = **chunk;
                if (const absl::Status s = value.Materialize(); !s.ok()) {
                  op->promise.SetStatus(s).IgnoreError();
                  return;
                }
                op->promise
                    .SetValue(std::optional<data::Chunk>(std::move(value)))
                    .IgnoreError();
              });
        }
      });

  if (handle != nullptr) {
    bool cancel_now = false;
    {
      thread::internal::SpinLockGuard lock(&mu_);
      if (!op->claimed.load(std::memory_order_acquire) &&
          direct_read_wait_ == op && logical_status_.ok()) {
        op->read_handle = handle;
      } else {
        cancel_now = true;
      }
    }
    if (cancel_now) {
      store_->CancelDirectRead(handle);
    } else if (!op->claimed.load(std::memory_order_acquire) &&
               timeout != absl::InfiniteDuration()) {
      thread::Timer timer =
          thread::ScheduleAfter(timeout, [weak_self, weak_op] {
            const std::shared_ptr<DirectChunkWait> pending = weak_op.lock();
            if (pending == nullptr || !pending->TryClaim()) {
              return;
            }
            std::shared_ptr<void> read_handle;
            const std::shared_ptr<AsyncNode> self = weak_self.lock();
            if (self != nullptr) {
              thread::internal::SpinLockGuard lock(&self->mu_);
              if (self->direct_read_wait_ == pending) {
                self->direct_read_wait_.reset();
                self->flags_ &= ~kDirectReadPending;
              }
              read_handle = std::move(pending->read_handle);
            }
            if (self != nullptr && read_handle != nullptr) {
              self->store_->CancelDirectRead(read_handle);
            }
            pending->promise
                .SetStatus(absl::DeadlineExceededError(
                    "ChunkStoreReader Next timed out before a fragment was "
                    "available"))
                .IgnoreError();
          });
      {
        thread::internal::SpinLockGuard lock(&mu_);
        if (!op->claimed.load(std::memory_order_acquire) &&
            direct_read_wait_ == op) {
          op->timeout_timer = std::move(timer);
        }
      }
    }
  }
  return future;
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
  if (std::optional<a11::Future<std::optional<data::Chunk>>> direct =
          TryNextChunkDirectAsync(timeout);
      direct.has_value()) {
    return *std::move(direct);
  }
  // `Then`, not `Submit`: this only reshapes what NextFragment produces, and a
  // fiber whose whole life is "await one future, unwrap it" is a fiber spent
  // on nothing.
  return a11::Then(
      NextLogicalFragmentSlow(timeout),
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
    thread::internal::SpinLockGuard lock(&mu_);
    if (slow_ != nullptr) {
      writer = slow_->writer;
    }
  }
  return writer != nullptr ? writer->WaitForBufferToDrain() : a11::ReadyTask();
}

a11::Task AsyncNode::Close() {
  bool use_direct = false;
  std::optional<a11::Task> immediate;
  {
    thread::internal::SpinLockGuard lock(&mu_);
    if (CanUseDirectWriteLocked() && direct_writes_in_flight_ == 0) {
      if (HasFlagLocked(kDirectWriterClosed)) {
        if (HasFlagLocked(kDirectWriterCancelled) ||
            HasFlagLocked(kHasDirectWriterAbortStatus)) {
          immediate = a11::FailedTask(absl::FailedPreconditionError(
              "ChunkStoreWriter is already being aborted"));
        } else {
          const absl::Status status = HasFlagLocked(kHasDirectWriterStatus)
                                          ? direct_writer_status_
                                          : absl::OkStatus();
          immediate = status.ok() ? a11::ReadyTask() : a11::FailedTask(status);
        }
      } else if (HasFlagLocked(kHasDirectWriterStatus)) {
        immediate =
            a11::FailedTask(direct_writer_status_.ok()
                                ? absl::FailedPreconditionError(
                                      "ChunkStoreWriter has already stopped")
                                : direct_writer_status_);
      } else {
        flags_ |= kDirectWriterStarted | kDirectWriterClosed;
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
  std::shared_ptr<DirectChunkWait> direct_op;
  std::shared_ptr<void> direct_handle;
  thread::Timer direct_timer;
  {
    thread::internal::SpinLockGuard lock(&mu_);
    if (slow_ != nullptr) {
      reader = slow_->reader;
      logical = slow_->logical_reader;
    }
    if (HasFlagLocked(kDirectReadPending) && direct_read_wait_ != nullptr) {
      direct_op = std::move(direct_read_wait_);
      flags_ &= ~kDirectReadPending;
      direct_handle = std::move(direct_op->read_handle);
      direct_timer = std::move(direct_op->timeout_timer);
    }
    if (HasFlagLocked(kLogicalStarted) && logical == nullptr &&
        logical_status_.ok() && !HasFlagLocked(kLogicalEnded)) {
      logical_status_ = absl::CancelledError("Logical reader cancelled");
    }
  }
  direct_timer.Cancel();
  if (direct_op != nullptr && direct_op->TryClaim()) {
    if (direct_handle != nullptr) {
      store_->CancelDirectRead(direct_handle);
    }
    direct_op->promise
        .SetStatus(absl::CancelledError("Logical reader cancelled"))
        .IgnoreError();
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
    thread::internal::SpinLockGuard lock(&mu_);
    if (slow_ != nullptr) {
      writer = slow_->writer;
    }
    if (writer == nullptr && HasFlagLocked(kDirectWriterStarted) &&
        !HasFlagLocked(kHasDirectWriterStatus) &&
        !HasFlagLocked(kDirectWriterClosed)) {
      flags_ |= kDirectWriterCancelled | kDirectWriterClosed;
      SetDirectWriterAbortStatusLocked(
          absl::AbortedError("ChunkStoreWriter was cancelled"));
      SetDirectWriterStatusLocked(direct_writer_abort_status_);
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
