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

#include "a11/nodes/node_map.h"

#include <algorithm>
#include <limits>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <absl/status/status.h>
#include <absl/status/status_macros.h>
#include <absl/status/statusor.h>

#include "a11/data/types.h"
#include "a11/nodes/async_node.h"
#include "a11/nodes/internal/exception_guarded_factory.h"
#include "a11/stores/chunk_store.h"
#include "a11/stores/local_chunk_store.h"
#include "thread/boost_primitives.h"
#include "thread/internal/spinlock.h"

namespace a11::nodes {

size_t NodeMap::NodeIdHash::operator()(
    const std::shared_ptr<AsyncNode>& node) const {
  return absl::HashOf(node->NodeMapKey());
}

bool NodeMap::NodeIdEq::operator()(
    const std::shared_ptr<AsyncNode>& lhs,
    const std::shared_ptr<AsyncNode>& rhs) const {
  return lhs->NodeMapKey() == rhs->NodeMapKey();
}

bool NodeMap::NodeIdEq::operator()(const std::shared_ptr<AsyncNode>& lhs,
                                   std::string_view rhs) const {
  return lhs->NodeMapKey() == rhs;
}

bool NodeMap::NodeIdEq::operator()(
    std::string_view lhs, const std::shared_ptr<AsyncNode>& rhs) const {
  return lhs == rhs->NodeMapKey();
}

NodeMap::NodeMap(ChunkStoreFactory factory,
                 std::optional<data::StorageIdentity> storage)
    // A custom factory may cross a language boundary, so it is guarded once
    // here rather than at every call. Leave factory_ empty when using the
    // default LocalChunkStore path to avoid nested std::function allocations.
    : factory_(factory ? internal::GuardFactory(std::move(factory))
                       : ChunkStoreFactory{}),
      storage_(std::move(storage)) {}

NodeMap::~NodeMap() = default;

absl::Status NodeMap::Initialize() {
  if (storage_.has_value()) {
    ABSL_RETURN_IF_ERROR(storage_->Validate());
  }
  return absl::OkStatus();
}

absl::StatusOr<std::shared_ptr<NodeMap>> NodeMap::CreateShared(
    ChunkStoreFactory factory, std::optional<data::StorageIdentity> storage) {
  if (storage.has_value()) {
    ABSL_RETURN_IF_ERROR(storage->Validate());
  }

  struct MakeSharedEnabler final : NodeMap {
    MakeSharedEnabler(ChunkStoreFactory store_factory,
                      std::optional<data::StorageIdentity> storage_identity)
        : NodeMap(std::move(store_factory), std::move(storage_identity)) {}
  };

  return std::make_shared<MakeSharedEnabler>(std::move(factory),
                                             std::move(storage));
}

// NOLINTNEXTLINE(performance-unnecessary-value-param)
absl::StatusOr<std::shared_ptr<AsyncNode>> NodeMap::Get(std::string node_id) {
  ABSL_RETURN_IF_ERROR(data::ValidateName(node_id));
  return GetValidated(std::move(node_id));
}

// NOLINTNEXTLINE(performance-unnecessary-value-param)
absl::StatusOr<std::shared_ptr<AsyncNode>> NodeMap::GetValidated(
    std::string node_id) {
  Shard* const shard = ShardFor(node_id);
  {
    thread::internal::SpinLockGuard lock(&shard->mu);
    const auto found = shard->nodes.find(node_id);
    if (found != shard->nodes.end()) {
      return *found;
    }
    if (!shard->retained_refs.empty()) {
      const auto retained = shard->retained_refs.find(node_id);
      if (retained != shard->retained_refs.end()) {
        return retained->second;
      }
    }
  }

  // A factory may cross a language boundary. Never invoke it while holding
  // any shard lock: Python callbacks in particular may re-enter this NodeMap.
  // The factory was guarded when this NodeMap adopted it; see the constructor.
  std::shared_ptr<AsyncNode> node;
  if (factory_) {
    absl::StatusOr<std::shared_ptr<stores::ChunkStore>> created =
        factory_(node_id);
    if (!created.ok()) {
      return created.status();
    }
    if (*created == nullptr) {
      return absl::InternalError("chunk-store factory returned null");
    }
    ABSL_ASSIGN_OR_RETURN(node, AsyncNode::CreateSharedWithMapKey(
                                    std::move(*created), std::move(node_id)));
  } else {
    // Move node_id once into LocalChunkStore; AsyncNode::NodeMapKey() borrows
    // its immutable id_view() directly with zero secondary key allocation.
    std::shared_ptr<stores::LocalChunkStore> local =
        stores::LocalChunkStore::CreateSharedValidated(std::move(node_id));
    ABSL_ASSIGN_OR_RETURN(node, AsyncNode::CreateSharedLocal(std::move(local)));
  }
  node->SetOwner(shared_from_this());
  std::shared_ptr<AsyncNode> winner;
  {
    thread::internal::SpinLockGuard lock(&shard->mu);
    // Keep `node` alive on the stack until after unlocking so a losing race
    // destroys its private node outside the spinlock.
    const auto iterator = shard->nodes.emplace(node).first;
    winner = *iterator;
  }
  return winner;
}

absl::StatusOr<std::shared_ptr<AsyncNode>> NodeMap::GetIfExists(
    std::string_view node_id) const {
  ABSL_RETURN_IF_ERROR(data::ValidateName(node_id));
  return GetIfExistsValidated(node_id);
}

absl::StatusOr<std::shared_ptr<AsyncNode>> NodeMap::GetIfExistsValidated(
    std::string_view node_id) const {
  const Shard* const shard = ShardFor(node_id);
  thread::internal::SpinLockGuard lock(&shard->mu);
  const auto found = shard->nodes.find(node_id);
  if (found != shard->nodes.end()) {
    return *found;
  }
  if (shard->retained_refs.empty()) {
    return std::shared_ptr<AsyncNode>();
  }
  const auto retained = shard->retained_refs.find(node_id);
  return retained == shard->retained_refs.end() ? std::shared_ptr<AsyncNode>()
                                                : retained->second;
}

void NodeMap::SetAllowLazyReadResolution(bool allowed) {
  allow_lazy_read_resolution_.store(allowed, std::memory_order_release);
}

bool NodeMap::AllowsLazyReadResolution() const {
  return allow_lazy_read_resolution_.load(std::memory_order_acquire);
}

// NOLINTNEXTLINE(performance-unnecessary-value-param)
absl::Status NodeMap::RegisterStorage(std::string storage_id,
                                      std::shared_ptr<NodeMap> storage) {
  ABSL_RETURN_IF_ERROR(data::ValidateName(storage_id));
  if (storage == nullptr || storage.get() == this) {
    return absl::InvalidArgumentError(
        "Storage namespace requires another node map");
  }
  thread::MutexLock lock(&mu_);
  const auto [found, inserted] =
      storages_.emplace(std::move(storage_id), storage);
  if (!inserted && found->second != storage) {
    return absl::AlreadyExistsError("Storage identity is already configured");
  }
  return absl::OkStatus();
}

absl::Status NodeMap::SetStorageResolver(
    StorageResolver resolver, std::vector<std::string> accessible_ids) {
  if (!resolver) {
    return absl::InvalidArgumentError("Storage resolver must be callable");
  }
  for (const auto& id : accessible_ids) {
    ABSL_RETURN_IF_ERROR(data::ValidateName(id));
  }
  auto guarded = internal::GuardStorageResolver(std::move(resolver));
  thread::MutexLock lock(&mu_);
  storage_resolver_ = std::move(guarded);
  accessible_ids_ = std::move(accessible_ids);
  return absl::OkStatus();
}

std::vector<std::string> NodeMap::StorageIds() const {
  thread::MutexLock lock(&mu_);
  std::vector<std::string> result = accessible_ids_;
  if (storage_.has_value()) {
    result.push_back(storage_->id);
  }
  for (const auto& [id, unused] : storages_) {
    result.push_back(id);
  }
  std::sort(result.begin(), result.end());
  result.erase(std::unique(result.begin(), result.end()), result.end());
  return result;
}

absl::StatusOr<std::shared_ptr<AsyncNode>> NodeMap::Resolve(
    const data::NodeRef& reference) {
  ABSL_RETURN_IF_ERROR(reference.Validate());
  if (reference.offset != 0 || reference.length.has_value()) {
    return absl::UnimplementedError(
        "Resolving a NodeRef window requires a fragment-window reader");
  }
  if (!reference.storage.has_value() ||
      (storage_.has_value() && reference.storage->id == storage_->id)) {
    {
      Shard* const shard = ShardFor(reference.id);
      thread::internal::SpinLockGuard lock(&shard->mu);
      const auto retained = shard->retained_refs.find(reference.id);
      if (retained != shard->retained_refs.end()) {
        return retained->second;
      }
    }
    return Get(reference.id);
  }
  std::shared_ptr<NodeMap> storage;
  std::shared_ptr<AsyncNode> mirrored;
  StorageResolver resolver;
  {
    thread::MutexLock lock(&mu_);
    const auto found = storages_.find(reference.storage->id);
    if (found != storages_.end()) {
      storage = found->second;
    }
    resolver = storage_resolver_;
    const auto group = imported_.find(reference.storage->id);
    if (group != imported_.end()) {
      const auto node = group->second.find(reference.id);
      if (node != group->second.end()) {
        mirrored = node->second;
      }
    }
  }
  if (storage != nullptr) {
    return storage->Get(reference.id);
  }
  if (resolver) {
    auto resolved = resolver(*reference.storage);
    if (resolved.ok()) {
      if (*resolved == nullptr) {
        return absl::InternalError("Storage resolver returned null");
      }
      return (*resolved)->Get(reference.id);
    }
    if (!absl::IsNotFound(resolved.status())) {
      return resolved.status();
    }
  }
  if (mirrored != nullptr) {
    return mirrored;
  }
  return absl::NotFoundError("Storage identity is not configured on this host");
}

absl::StatusOr<std::shared_ptr<AsyncNode>> NodeMap::ResolveForRead(
    const data::NodeRef& reference) {
  ABSL_RETURN_IF_ERROR(reference.Validate());
  const auto existing =
      [&](NodeMap* map) -> absl::StatusOr<std::shared_ptr<AsyncNode>> {
    {
      Shard* const shard = map->ShardFor(reference.id);
      thread::internal::SpinLockGuard lock(&shard->mu);
      const auto retained = shard->retained_refs.find(reference.id);
      if (retained != shard->retained_refs.end()) {
        return retained->second;
      }
    }
    if (map->AllowsLazyReadResolution()) {
      return map->Get(reference.id);
    }
    ABSL_ASSIGN_OR_RETURN(auto target, map->GetIfExists(reference.id));
    if (target == nullptr) {
      return absl::NotFoundError("Referenced node is absent from this map");
    }
    return target;
  };
  if (!reference.storage.has_value() ||
      (storage_.has_value() && reference.storage->id == storage_->id)) {
    return existing(this);
  }
  std::shared_ptr<NodeMap> storage;
  std::shared_ptr<AsyncNode> imported;
  StorageResolver resolver;
  {
    thread::MutexLock lock(&mu_);
    const auto found = storages_.find(reference.storage->id);
    if (found != storages_.end()) {
      storage = found->second;
    }
    const auto group = imported_.find(reference.storage->id);
    if (group != imported_.end()) {
      const auto found_node = group->second.find(reference.id);
      if (found_node != group->second.end()) {
        imported = found_node->second;
      }
    }
    resolver = storage_resolver_;
  }
  if (storage != nullptr) {
    return existing(storage.get());
  }
  if (resolver) {
    auto resolved = resolver(*reference.storage);
    if (resolved.ok()) {
      if (*resolved == nullptr) {
        return absl::InternalError("Storage resolver returned null");
      }
      return existing(resolved->get());
    }
    if (!absl::IsNotFound(resolved.status())) {
      return resolved.status();
    }
  }
  if (imported != nullptr) {
    return imported;
  }
  return absl::NotFoundError("Storage identity is not configured on this host");
}

absl::StatusOr<std::shared_ptr<AsyncNode>> NodeMap::ImportReference(
    const data::NodeRef& reference, const std::shared_ptr<NodeMap>& source) {
  if (source == nullptr) {
    return absl::InvalidArgumentError("Source node map must not be null");
  }
  ABSL_RETURN_IF_ERROR(reference.Validate());
  if (reference.storage.has_value()) {
    auto direct = Resolve(reference);
    if (direct.ok()) {
      return direct;
    }
    if (!absl::IsNotFound(direct.status())) {
      return direct.status();
    }
    auto original = source->Resolve(reference);
    if (!original.ok() && !absl::IsNotFound(original.status())) {
      return original.status();
    }
    if (!original.ok()) {
      original = source->Get(reference.id);
    }
    ABSL_RETURN_IF_ERROR(original.status());
    thread::MutexLock lock(&mu_);
    const auto [found, inserted] =
        imported_[reference.storage->id].emplace(reference.id, *original);
    if (!inserted && found->second != *original) {
      return absl::AlreadyExistsError(
          "A different node has this storage-qualified id");
    }
    return found->second;
  }
  ABSL_ASSIGN_OR_RETURN(auto node, source->Resolve(reference));
  ABSL_RETURN_IF_ERROR(Insert(node));
  {
    Shard* const shard = ShardFor(reference.id);
    thread::internal::SpinLockGuard lock(&shard->mu);
    const auto [found, inserted] =
        shard->retained_refs.emplace(reference.id, node);
    if (!inserted && found->second != node) {
      return absl::AlreadyExistsError(
          "A different node has this referenced id");
    }
  }
  return node;
}

absl::Status NodeMap::Insert(const std::shared_ptr<AsyncNode>& node) {
  if (node == nullptr) {
    return absl::InvalidArgumentError("node must not be null");
  }
  const std::string_view key_view = node->NodeMapKey();
  if (key_view.empty()) {
    return absl::InternalError("AsyncNode has no NodeMap key");
  }
  Shard* const shard = ShardFor(key_view);
  thread::internal::SpinLockGuard lock(&shard->mu);
  const auto retained = shard->retained_refs.find(key_view);
  if (retained != shard->retained_refs.end() && retained->second != node) {
    return absl::AlreadyExistsError("A different node has this referenced id");
  }
  const auto [found, inserted] = shard->nodes.emplace(node);
  if (!inserted && *found != node) {
    return absl::AlreadyExistsError("A different node has this id");
  }
  return absl::OkStatus();
}

absl::StatusOr<std::shared_ptr<AsyncNode>> NodeMap::Discard(
    std::string_view node_id, const std::shared_ptr<AsyncNode>& expected) {
  ABSL_RETURN_IF_ERROR(data::ValidateName(node_id));
  return DiscardValidated(node_id, expected);
}

absl::StatusOr<std::shared_ptr<AsyncNode>> NodeMap::DiscardValidated(
    std::string_view node_id, const std::shared_ptr<AsyncNode>& expected) {
  Shard* const shard = ShardFor(node_id);
  std::shared_ptr<AsyncNode> result;
  {
    thread::internal::SpinLockGuard lock(&shard->mu);
    const auto found = shard->nodes.find(node_id);
    if (found == shard->nodes.end() ||
        (expected != nullptr && *found != expected)) {
      return std::shared_ptr<AsyncNode>();
    }
    // Retain a strong reference on the stack before erasing so the node is
    // never destroyed while holding the shard spinlock.
    result = *found;
    shard->nodes.erase(found);
  }
  return result;
}

bool NodeMap::Contains(std::string_view node_id) const {
  const Shard* const shard = ShardFor(node_id);
  thread::internal::SpinLockGuard lock(&shard->mu);
  return shard->nodes.find(node_id) != shard->nodes.end();
}

a11::Task NodeMap::Retire(std::string_view node_id, absl::Time deadline) {
  if (absl::Status valid = data::ValidateName(node_id); !valid.ok()) {
    return a11::FailedTask(std::move(valid));
  }
  return RetireValidated(node_id, deadline);
}

a11::Task NodeMap::RetireValidated(std::string_view node_id,
                                   absl::Time deadline, bool cancel_reader) {
  Shard* const shard = ShardFor(node_id);
  std::shared_ptr<AsyncNode> node;
  bool erased = false;
  {
    thread::internal::SpinLockGuard lock(&shard->mu);
    const auto found = shard->nodes.find(node_id);
    if (found == shard->nodes.end()) {
      return a11::ReadyTask();
    }
    node = *found;
    if (std::optional<std::optional<absl::Status>> write_status =
            node->GetChunkStore()->TryGetWriteStatusSync();
        write_status.has_value() && write_status->has_value()) {
      shard->nodes.erase(found);
      erased = true;
    }
  }
  if (cancel_reader) {
    node->CancelReader();
  }
  if (erased) {
    return a11::ReadyTask();
  }
  // Sequence identities are uint32_t, so this arrival rank cannot exist.
  // Its non-consuming read settles only at write closure or the deadline.
  a11::Future<data::NodeFragment> closed =
      node->GetChunkStore()->GetByArrivalOrder(
          std::numeric_limits<std::uint64_t>::max(), deadline);
  return a11::ThenAsync(
      closed,
      [owner = weak_from_this(), expected = std::weak_ptr(node),
       id = std::string(node_id)](
          const absl::StatusOr<data::NodeFragment>& result) -> a11::Task {
        if (result.ok()) {
          return a11::FailedTask(absl::InternalError(
              "A chunk store exceeded the sequence identity space"));
        }
        const std::shared_ptr<AsyncNode> node = expected.lock();
        if (node == nullptr) {
          return a11::ReadyTask();
        }
        return a11::Then(
            node->GetChunkStore()->GetWriteStatus(),
            [owner, expected, id = std::move(id), observed = result.status()](
                const absl::StatusOr<std::optional<absl::Status>>& terminal)
                -> absl::StatusOr<a11::Unit> {
              if (!terminal.ok() || !terminal->has_value()) {
                return terminal.ok() ? observed : terminal.status();
              }
              const std::shared_ptr<NodeMap> map = owner.lock();
              const std::shared_ptr<AsyncNode> current = expected.lock();
              if (map != nullptr && current != nullptr) {
                ABSL_RETURN_IF_ERROR(map->Discard(id, current).status());
              }
              return a11::Unit{};
            });
      });
}

size_t NodeMap::Size() const {
  size_t total = 0;
  for (const Shard& shard : shards_) {
    thread::internal::SpinLockGuard lock(&shard.mu);
    total += shard.nodes.size();
  }
  return total;
}

std::vector<std::string> NodeMap::Ids() const {
  std::vector<std::string> ids;
  for (const Shard& shard : shards_) {
    thread::internal::SpinLockGuard lock(&shard.mu);
    for (const std::shared_ptr<AsyncNode>& node : shard.nodes) {
      ids.emplace_back(node->NodeMapKey());
    }
  }
  std::sort(ids.begin(), ids.end());
  return ids;
}

}  // namespace a11::nodes
