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

#include "wasm_chunk_store.h"

#include <cstring>
#include <limits>
#include <utility>

#include <absl/status/status_macros.h>

namespace a11::wasm {
namespace {

inline bool ReadU32(const std::uint8_t* data, size_t size, size_t* pos,
                    std::uint32_t* out) {
  if (*pos + 4 > size) return false;
  std::memcpy(out, data + *pos, 4);
  *pos += 4;
  return true;
}

}  // namespace

absl::StatusOr<std::shared_ptr<WasmChunkStore>> WasmChunkStore::CreateShared(
    std::string node_id) {
  ABSL_RETURN_IF_ERROR(data::ValidateName(node_id));
  return std::make_shared<WasmChunkStore>(std::move(node_id));
}

WasmChunkStore::WasmChunkStore(std::string node_id)
    : node_id_(std::move(node_id)) {}

std::uint32_t WasmChunkStore::InternMimeLocked(std::string_view mime) {
  for (size_t i = 0; i < mimes_.size(); ++i) {
    if (mimes_[i] == mime) return static_cast<std::uint32_t>(i);
  }
  mimes_.emplace_back(mime);
  return static_cast<std::uint32_t>(mimes_.size() - 1);
}

std::shared_ptr<stores::LocalChunkStore> WasmChunkStore::EnsureFallback() {
  thread::internal::SpinLockGuard lock(&mu_);
  if (fallback_ != nullptr) return fallback_;
  auto local = stores::LocalChunkStore::CreateSharedValidated(node_id_);
  if (!entries_.empty()) {
    std::vector<data::NodeFragment> frags;
    frags.reserve(entries_.size());
    for (size_t i = 0; i < entries_.size(); ++i) {
      const Entry& e = entries_[i];
      data::Chunk chunk;
      chunk.metadata = data::ChunkMetadata{};
      chunk.metadata->mimetype = mimes_[e.mime_idx];
      if (e.len > 0) {
        chunk.data.assign(blob_.data() + e.offset, e.len);
      }
      data::NodeFragment frag;
      frag.id = node_id_;
      frag.data = std::move(chunk);
      frag.seq = static_cast<std::uint32_t>(i);
      frag.continued = e.continued;
      frags.push_back(std::move(frag));
    }
    (void)local->TryPutManySync(&frags);
    if (next_cursor_ > 0) {
      (void)local->Next(absl::InfiniteFuture(), next_cursor_);
    }
    entries_.clear();
    entries_.shrink_to_fit();
    mimes_.clear();
    mimes_.shrink_to_fit();
    blob_.clear();
    blob_.shrink_to_fit();
  }
  fallback_ = std::move(local);
  return fallback_;
}

std::optional<absl::Status> WasmChunkStore::TryPutManyPacked(
    const std::uint8_t* data, size_t size, std::uint32_t count,
    std::string* out_seqs) {
  thread::internal::SpinLockGuard lock(&mu_);
  if (fallback_ != nullptr || has_final_) return std::nullopt;
  if (count == 0) {
    out_seqs->resize(4);
    const std::uint32_t zero = 0;
    std::memcpy(out_seqs->data(), &zero, 4);
    return absl::OkStatus();
  }
  const std::uint64_t base_seq = entries_.size();
  if (base_seq + count > std::numeric_limits<std::uint32_t>::max()) {
    return std::nullopt;
  }

  // Pass 1: validate simple-chunk sequential layout and sum payload bytes.
  size_t pos = 0;
  bool any_explicit = false;
  bool all_explicit = true;
  size_t total_payload = 0;
  for (std::uint32_t i = 0; i < count; ++i) {
    if (pos >= size) return std::nullopt;
    const std::uint8_t flags = data[pos++];
    if ((flags & 4u) != 0 || (flags & 8u) == 0) return std::nullopt;
    const bool continued = (flags & 1u) != 0;
    if (!continued && i + 1 < count) return std::nullopt;
    const bool has_seq = (flags & 2u) != 0;
    any_explicit = any_explicit || has_seq;
    all_explicit = all_explicit && has_seq;
    if (has_seq) {
      std::uint32_t seq = 0;
      if (!ReadU32(data, size, &pos, &seq)) return std::nullopt;
      if (seq != static_cast<std::uint32_t>(base_seq + i)) return std::nullopt;
    }
    if ((flags & 16u) == 0) {
      std::uint32_t mlen = 0;
      if (!ReadU32(data, size, &pos, &mlen) || pos + mlen > size) {
        return std::nullopt;
      }
      pos += mlen;
    } else if (i == 0) {
      return std::nullopt;
    }
    if ((flags & 32u) != 0) {
      std::uint32_t dlen = 0;
      if (!ReadU32(data, size, &pos, &dlen) || pos + dlen > size) {
        return std::nullopt;
      }
      total_payload += dlen;
      pos += dlen;
    }
  }
  if (any_explicit != all_explicit) return std::nullopt;
  if (blob_.size() + total_payload > std::numeric_limits<std::uint32_t>::max()) {
    return std::nullopt;
  }

  // Pass 2: append payloads straight into contiguous blob_ with exponential
  // growth so repeated batches avoid O(n^2) reallocations.
  const size_t need_blob = blob_.size() + total_payload;
  if (blob_.capacity() < need_blob) {
    const size_t doubled = blob_.capacity() * 2;
    blob_.reserve(doubled > need_blob ? doubled : need_blob);
  }
  const size_t need_entries = entries_.size() + count;
  if (entries_.capacity() < need_entries) {
    const size_t doubled = entries_.capacity() * 2;
    entries_.reserve(doubled > need_entries ? doubled : need_entries);
  }
  pos = 0;
  std::uint32_t last_mime_idx = 0;
  for (std::uint32_t i = 0; i < count; ++i) {
    const std::uint8_t flags = data[pos++];
    const bool continued = (flags & 1u) != 0;
    if ((flags & 2u) != 0) pos += 4;
    if ((flags & 16u) == 0) {
      std::uint32_t mlen = 0;
      std::memcpy(&mlen, data + pos, 4);
      pos += 4;
      last_mime_idx = InternMimeLocked(
          std::string_view(reinterpret_cast<const char*>(data + pos), mlen));
      pos += mlen;
    }
    std::uint32_t dlen = 0;
    const auto offset = static_cast<std::uint32_t>(blob_.size());
    if ((flags & 32u) != 0) {
      std::memcpy(&dlen, data + pos, 4);
      pos += 4;
      blob_.append(reinterpret_cast<const char*>(data + pos), dlen);
      pos += dlen;
    }
    entries_.push_back(Entry{offset, dlen, last_mime_idx, continued});
    if (!continued) {
      has_final_ = true;
      final_seq_ = static_cast<std::uint32_t>(base_seq + i);
    }
  }

  out_seqs->resize(4 + static_cast<size_t>(count) * 4);
  char* dst = out_seqs->data();
  std::memcpy(dst, &count, 4);
  dst += 4;
  for (std::uint32_t i = 0; i < count; ++i) {
    const auto seq = static_cast<std::uint32_t>(base_seq + i);
    std::memcpy(dst, &seq, 4);
    dst += 4;
  }
  return absl::OkStatus();
}

std::optional<absl::Status> WasmChunkStore::TryNextPacked(
    size_t limit, std::string* out_batch) {
  thread::internal::SpinLockGuard lock(&mu_);
  if (fallback_ != nullptr) return std::nullopt;
  if (limit == 0) {
    return absl::InvalidArgumentError("limit must be positive");
  }
  if (has_final_ && next_cursor_ > final_seq_) {
    out_batch->resize(5);
    const std::uint32_t one = 1;
    std::memcpy(out_batch->data(), &one, 4);
    (*out_batch)[4] = 0;
    return absl::OkStatus();
  }
  const size_t avail =
      entries_.size() > next_cursor_ ? entries_.size() - next_cursor_ : 0;
  const bool reaches_eof =
      has_final_ && next_cursor_ + avail > final_seq_;
  if (avail < limit && !reaches_eof) {
    return std::nullopt;
  }
  const size_t take = avail < limit ? avail : limit;
  const bool emit_eof = reaches_eof && take < limit;
  const size_t total_items = take + (emit_eof ? 1 : 0);

  // Compute exact wire size once so out_batch resizes once with zero appends.
  size_t total_bytes = 4 + (emit_eof ? 1 : 0);
  std::uint32_t last_mime_idx = std::numeric_limits<std::uint32_t>::max();
  for (size_t i = 0; i < take; ++i) {
    const Entry& e = entries_[next_cursor_ + i];
    total_bytes += 1 + 4;  // tag + seq
    if (i == 0) total_bytes += 4 + node_id_.size();
    if (e.mime_idx != last_mime_idx) {
      total_bytes += 4 + mimes_[e.mime_idx].size();
      last_mime_idx = e.mime_idx;
    }
    if (e.len > 0) total_bytes += 4 + e.len;
  }

  out_batch->resize(total_bytes);
  char* dst = out_batch->data();
  const auto item_count = static_cast<std::uint32_t>(total_items);
  std::memcpy(dst, &item_count, 4);
  dst += 4;
  last_mime_idx = std::numeric_limits<std::uint32_t>::max();
  for (size_t i = 0; i < take; ++i) {
    const std::uint32_t seq = static_cast<std::uint32_t>(next_cursor_ + i);
    const Entry& e = entries_[next_cursor_ + i];
    const bool same_id = i > 0;
    const bool same_mime = e.mime_idx == last_mime_idx;
    const bool has_data = e.len > 0;
    std::uint8_t tag = 2u | 8u;  // simple chunk + has seq
    if (e.continued) tag |= 4u;
    if (same_id) tag |= 16u;
    if (same_mime) tag |= 32u;
    if (has_data) tag |= 64u;
    *dst++ = static_cast<char>(tag);
    if (!same_id) {
      const auto sl = static_cast<std::uint32_t>(node_id_.size());
      std::memcpy(dst, &sl, 4);
      dst += 4;
      std::memcpy(dst, node_id_.data(), sl);
      dst += sl;
    }
    std::memcpy(dst, &seq, 4);
    dst += 4;
    if (!same_mime) {
      const std::string& mime = mimes_[e.mime_idx];
      const auto ml = static_cast<std::uint32_t>(mime.size());
      std::memcpy(dst, &ml, 4);
      dst += 4;
      if (ml > 0) {
        std::memcpy(dst, mime.data(), ml);
        dst += ml;
      }
      last_mime_idx = e.mime_idx;
    }
    if (has_data) {
      std::memcpy(dst, &e.len, 4);
      dst += 4;
      std::memcpy(dst, blob_.data() + e.offset, e.len);
      dst += e.len;
    }
  }
  if (emit_eof) {
    *dst++ = 0;
  }
  next_cursor_ += take;
  return absl::OkStatus();
}

std::shared_ptr<void> WasmChunkStore::ReadDirect(
    bool ordered, std::uint64_t position,
    absl::AnyInvocable<void(absl::StatusOr<data::NodeFragment>) &&> callback) {
  return EnsureFallback()->ReadDirect(ordered, position, std::move(callback));
}

void WasmChunkStore::CancelDirectRead(const std::shared_ptr<void>& handle) {
  EnsureFallback()->CancelDirectRead(handle);
}

void WasmChunkStore::SetRetentionPolicy(stores::RetentionPolicy policy) {
  EnsureFallback()->SetRetentionPolicy(policy);
}

stores::RetentionPolicy WasmChunkStore::GetRetentionPolicy() const {
  thread::internal::SpinLockGuard lock(&mu_);
  return fallback_ != nullptr ? fallback_->GetRetentionPolicy()
                              : stores::RetentionPolicy::kReplayable;
}

void WasmChunkStore::ConsumeThrough(std::uint32_t seq) {
  EnsureFallback()->ConsumeThrough(seq);
}

std::optional<absl::StatusOr<data::NodeFragment>> WasmChunkStore::TryGetSync(
    std::uint32_t seq) {
  return EnsureFallback()->TryGetSync(seq);
}

std::optional<absl::StatusOr<data::NodeFragment>>
WasmChunkStore::TryGetByArrivalOrderSync(std::uint64_t arrival_order) {
  return EnsureFallback()->TryGetByArrivalOrderSync(arrival_order);
}

std::optional<absl::StatusOr<std::uint32_t>> WasmChunkStore::TryPutSync(
    data::NodeFragment* absl_nonnull fragment) {
  return EnsureFallback()->TryPutSync(fragment);
}

std::optional<absl::StatusOr<std::uint32_t>>
WasmChunkStore::TryPutSyncValidated(data::NodeFragment* absl_nonnull fragment) {
  return EnsureFallback()->TryPutSyncValidated(fragment);
}

std::optional<absl::StatusOr<std::vector<std::uint32_t>>>
WasmChunkStore::TryPutManySync(
    std::vector<data::NodeFragment>* absl_nonnull fragments) {
  return EnsureFallback()->TryPutManySync(fragments);
}

std::optional<absl::StatusOr<absl::Status>>
WasmChunkStore::TryCloseWritesWithStatusSync(
    const absl::Status& status, bool return_status_if_already_closed) {
  return EnsureFallback()->TryCloseWritesWithStatusSync(
      status, return_status_if_already_closed);
}

std::optional<absl::StatusOr<std::optional<std::uint32_t>>>
WasmChunkStore::TryGetFinalSeqSync() {
  std::shared_ptr<stores::LocalChunkStore> local;
  {
    thread::internal::SpinLockGuard lock(&mu_);
    if (fallback_ == nullptr) {
      return has_final_ ? std::optional<std::uint32_t>(final_seq_)
                        : std::nullopt;
    }
    local = fallback_;
  }
  return local->TryGetFinalSeqSync();
}

std::optional<std::optional<absl::Status>>
WasmChunkStore::TryGetWriteStatusSync() const {
  std::shared_ptr<stores::LocalChunkStore> local;
  {
    thread::internal::SpinLockGuard lock(&mu_);
    if (fallback_ == nullptr) {
      return std::optional<absl::Status>(std::nullopt);
    }
    local = fallback_;
  }
  return local->TryGetWriteStatusSync();
}

a11::Future<data::NodeFragment> WasmChunkStore::Get(std::uint32_t seq,
                                                    absl::Time deadline) {
  return EnsureFallback()->Get(seq, deadline);
}

a11::Future<data::NodeFragment> WasmChunkStore::GetByArrivalOrder(
    std::uint64_t arrival_order, absl::Time deadline) {
  return EnsureFallback()->GetByArrivalOrder(arrival_order, deadline);
}

a11::Future<std::vector<std::optional<data::NodeFragment>>>
WasmChunkStore::Next(absl::Time deadline, size_t limit) {
  return EnsureFallback()->Next(deadline, limit);
}

a11::Future<std::uint32_t> WasmChunkStore::Put(data::NodeFragment fragment) {
  return EnsureFallback()->Put(std::move(fragment));
}

a11::Future<std::vector<std::uint32_t>> WasmChunkStore::PutMany(
    std::vector<data::NodeFragment> fragments) {
  return EnsureFallback()->PutMany(std::move(fragments));
}

a11::Future<data::NodeFragment> WasmChunkStore::ClearData(std::uint32_t seq) {
  return EnsureFallback()->ClearData(seq);
}

a11::Future<data::NodeFragment> WasmChunkStore::ForgetData(std::uint32_t seq) {
  return EnsureFallback()->ForgetData(seq);
}

a11::Future<std::uint32_t> WasmChunkStore::GetSeqForArrivalOrder(
    std::uint64_t arrival_order) {
  return EnsureFallback()->GetSeqForArrivalOrder(arrival_order);
}

a11::Future<std::optional<std::uint32_t>> WasmChunkStore::GetFinalSeq() {
  {
    thread::internal::SpinLockGuard lock(&mu_);
    if (fallback_ == nullptr) {
      return a11::CompletedFuture<std::optional<std::uint32_t>>(
          has_final_ ? std::optional<std::uint32_t>(final_seq_) : std::nullopt);
    }
  }
  return EnsureFallback()->GetFinalSeq();
}

a11::Future<std::optional<absl::Status>> WasmChunkStore::GetWriteStatus() {
  {
    thread::internal::SpinLockGuard lock(&mu_);
    if (fallback_ == nullptr) {
      return a11::CompletedFuture<std::optional<absl::Status>>(std::nullopt);
    }
  }
  return EnsureFallback()->GetWriteStatus();
}

a11::Future<absl::Status> WasmChunkStore::CloseWritesWithStatus(
    absl::Status status, bool return_status_if_already_closed) {
  return EnsureFallback()->CloseWritesWithStatus(
      std::move(status), return_status_if_already_closed);
}

a11::Future<size_t> WasmChunkStore::Size() {
  {
    thread::internal::SpinLockGuard lock(&mu_);
    if (fallback_ == nullptr) {
      return a11::CompletedFuture<size_t>(entries_.size());
    }
  }
  return EnsureFallback()->Size();
}

absl::StatusOr<std::string> WasmChunkStore::GetId() const {
  return node_id_;
}

}  // namespace a11::wasm
