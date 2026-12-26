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
#include <atomic>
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

namespace a11::nodes {

NodeMap::NodeMap(ChunkStoreFactory factory,
                 std::optional<data::StorageIdentity> storage)
    // A custom factory may cross a language boundary, so it is guarded once
    // here rather than at every call. Leave factory_ empty when using the
    // default LocalChunkStore path to avoid nested std::function allocations.
    : factory_(factory ? internal::GuardFactory(std::move(factory))
                       : ChunkStoreFactory{}),
      storage_(std::move(storage)) {}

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
  {
    thread::MutexLock lock(&mu_);
    const auto found = nodes_.find(node_id);
    if (found != nodes_.end()) {
      return found->second.node;
    }
    if (!retained_refs_.empty()) {
      const auto retained = retained_refs_.find(node_id);
      if (retained != retained_refs_.end()) {
        return retained->second;
      }
    }
  }

  // A factory may cross a language boundary. Never invoke it while holding
  // the map mutex: Python callbacks in particular may re-enter this NodeMap.
  // The factory was guarded when this NodeMap adopted it; see the constructor.
  std::unique_ptr<std::string> owned_key;
  std::string_view key_view;
  std::shared_ptr<stores::ChunkStore> store;
  if (factory_) {
    absl::StatusOr<std::shared_ptr<stores::ChunkStore>> created =
        factory_(node_id);
    if (!created.ok()) {
      return created.status();
    }
    if (*created == nullptr) {
      return absl::InternalError("chunk-store factory returned null");
    }
    store = std::move(*created);
    owned_key = std::make_unique<std::string>(std::move(node_id));
    key_view = *owned_key;
  } else {
    // Move node_id once into LocalChunkStore and borrow its immutable view as
    // the map key (kept alive by the entry's shared_ptr<AsyncNode>).
    std::shared_ptr<stores::LocalChunkStore> local =
        stores::LocalChunkStore::CreateSharedValidated(std::move(node_id));
    key_view = local->id_view();
    store = std::move(local);
  }
  ABSL_ASSIGN_OR_RETURN(std::shared_ptr<AsyncNode> node,
                        AsyncNode::CreateShared(std::move(store)));
  node->SetOwner(shared_from_this());
  {
    thread::MutexLock lock(&mu_);
    const auto iterator =
        nodes_
            .emplace(key_view, NodeEntry{.owned_key = std::move(owned_key),
                                         .node = std::move(node)})
            .first;
    // Two callers may race through the factory. The first published node is
    // authoritative; the unused store remains privately owned and is safely
    // destroyed after this call.
    return iterator->second.node;
  }
}

absl::StatusOr<std::shared_ptr<AsyncNode>> NodeMap::GetIfExists(
    std::string_view node_id) const {
  ABSL_RETURN_IF_ERROR(data::ValidateName(node_id));
  thread::MutexLock lock(&mu_);
  const auto found = nodes_.find(node_id);
  if (found != nodes_.end()) {
    return found->second.node;
  }
  if (retained_refs_.empty()) {
    return std::shared_ptr<AsyncNode>();
  }
  const auto retained = retained_refs_.find(node_id);
  return retained == retained_refs_.end() ? std::shared_ptr<AsyncNode>()
                                          : retained->second;
}

void NodeMap::SetAllowLazyReadResolution(bool allowed) {
  thread::MutexLock lock(&mu_);
  allow_lazy_read_resolution_ = allowed;
}

bool NodeMap::AllowsLazyReadResolution() const {
  thread::MutexLock lock(&mu_);
  return allow_lazy_read_resolution_;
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
      thread::MutexLock lock(&mu_);
      const auto retained = retained_refs_.find(reference.id);
      if (retained != retained_refs_.end()) {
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
      thread::MutexLock lock(&map->mu_);
      const auto retained = map->retained_refs_.find(reference.id);
      if (retained != map->retained_refs_.end()) {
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
    thread::MutexLock lock(&mu_);
    const auto [found, inserted] = retained_refs_.emplace(reference.id, node);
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
  ABSL_ASSIGN_OR_RETURN(std::string id, node->GetId());
  auto owned_key = std::make_unique<std::string>(std::move(id));
  const std::string_view key_view = *owned_key;
  thread::MutexLock lock(&mu_);
  const auto retained = retained_refs_.find(key_view);
  if (retained != retained_refs_.end() && retained->second != node) {
    return absl::AlreadyExistsError("A different node has this referenced id");
  }
  const auto [found, inserted] = nodes_.emplace(
      key_view, NodeEntry{.owned_key = std::move(owned_key), .node = node});
  if (!inserted && found->second.node != node) {
    return absl::AlreadyExistsError("A different node has this id");
  }
  return absl::OkStatus();
}

absl::StatusOr<std::shared_ptr<AsyncNode>> NodeMap::Discard(
    std::string_view node_id, const std::shared_ptr<AsyncNode>& expected) {
  ABSL_RETURN_IF_ERROR(data::ValidateName(node_id));
  thread::MutexLock lock(&mu_);
  const auto found = nodes_.find(node_id);
  if (found == nodes_.end() ||
      (expected != nullptr && found->second.node != expected)) {
    return std::shared_ptr<AsyncNode>();
  }
  std::shared_ptr<AsyncNode> result = std::move(found->second.node);
  std::unique_ptr<std::string> keep_key = std::move(found->second.owned_key);
  nodes_.erase(found);
  (void)keep_key;
  return result;
}

bool NodeMap::Contains(std::string_view node_id) const {
  thread::MutexLock lock(&mu_);
  return nodes_.find(node_id) != nodes_.end();
}

a11::Task NodeMap::Retire(std::string_view node_id, absl::Time deadline) {
  auto found = GetIfExists(node_id);
  if (!found.ok()) {
    return a11::FailedFuture<a11::Unit>(found.status());
  }
  if (*found == nullptr) {
    return a11::ReadyTask();
  }
  if (std::optional<std::optional<absl::Status>> write_status =
          (*found)->GetChunkStore()->TryGetWriteStatusSync();
      write_status.has_value() && write_status->has_value()) {
    const auto removed = Discard(node_id, *found);
    if (!removed.ok()) {
      return a11::FailedFuture<a11::Unit>(removed.status());
    }
    return a11::ReadyTask();
  }
  // Sequence identities are uint32_t, so this arrival rank cannot exist.
  // Its non-consuming read settles only at write closure or the deadline.
  auto closed = (*found)->GetChunkStore()->GetByArrivalOrder(
      std::numeric_limits<std::uint64_t>::max(), deadline);
  auto cancelled = std::make_shared<std::atomic_bool>(false);
  a11::Promise<a11::Unit> promise;
  auto retired = promise.future();
  promise
      .SetCancellationCallback([closed, cancelled]() mutable {
        cancelled->store(true, std::memory_order_release);
        (void)closed.Cancel();
      })
      .IgnoreError();
  closed.OnReady([owner = weak_from_this(), expected = std::weak_ptr(*found),
                  id = std::string(node_id), cancelled,
                  promise = std::move(promise)](
                     const absl::StatusOr<data::NodeFragment>& result) mutable {
    if (cancelled->load(std::memory_order_acquire)) {
      promise.SetStatus(result.status()).IgnoreError();
      return;
    }
    if (result.ok()) {
      promise
          .SetStatus(absl::InternalError(
              "A chunk store exceeded the sequence identity space"))
          .IgnoreError();
      return;
    }
    auto node = expected.lock();
    if (node == nullptr) {
      promise.SetValue(a11::Unit{}).IgnoreError();
      return;
    }
    node->GetChunkStore()->GetWriteStatus().OnReady(
        [owner, expected, id = std::move(id), cancelled,
         observed = result.status(), promise = std::move(promise)](
            const absl::StatusOr<std::optional<absl::Status>>&
                terminal) mutable {
          if (cancelled->load(std::memory_order_acquire)) {
            promise.SetStatus(absl::CancelledError("Node retirement cancelled"))
                .IgnoreError();
            return;
          }
          if (!terminal.ok() || !terminal->has_value()) {
            promise.SetStatus(terminal.ok() ? observed : terminal.status())
                .IgnoreError();
            return;
          }
          auto map = owner.lock();
          auto current = expected.lock();
          if (map != nullptr && current != nullptr) {
            const auto removed = map->Discard(id, current);
            if (!removed.ok()) {
              promise.SetStatus(removed.status()).IgnoreError();
              return;
            }
          }
          promise.SetValue(a11::Unit{}).IgnoreError();
        });
  });
  return retired;
}

size_t NodeMap::Size() const {
  thread::MutexLock lock(&mu_);
  return nodes_.size();
}

std::vector<std::string> NodeMap::Ids() const {
  std::vector<std::string> ids;
  {
    thread::MutexLock lock(&mu_);
    ids.reserve(nodes_.size());
    for (const auto& [id, entry] : nodes_) {
      (void)entry;
      ids.emplace_back(id);
    }
  }
  std::sort(ids.begin(), ids.end());
  return ids;
}

}  // namespace a11::nodes
