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

#ifndef A11_WASM_BIN_CODEC_H_
#define A11_WASM_BIN_CODEC_H_

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include <absl/status/status.h>
#include <absl/status/status_macros.h>
#include <absl/status/statusor.h>
#include <absl/time/time.h>

#include "a11/data/types.h"

namespace a11::wasm::bin {

class Reader {
 public:
  Reader(const std::uint8_t* data, size_t size) : data_(data), size_(size) {}

  [[nodiscard]] size_t Remaining() const { return size_ - pos_; }

  absl::Status ReadU8(std::uint8_t* out) {
    if (pos_ + 1 > size_) {
      return absl::InvalidArgumentError("Truncated binary payload");
    }
    *out = data_[pos_++];
    return absl::OkStatus();
  }

  absl::Status ReadU32(std::uint32_t* out) {
    if (pos_ + 4 > size_) {
      return absl::InvalidArgumentError("Truncated binary payload");
    }
    std::uint32_t value = 0;
    std::memcpy(&value, data_ + pos_, sizeof(value));
    pos_ += 4;
    *out = value;
    return absl::OkStatus();
  }

  absl::Status ReadI32(std::int32_t* out) {
    std::uint32_t raw = 0;
    ABSL_RETURN_IF_ERROR(ReadU32(&raw));
    *out = static_cast<std::int32_t>(raw);
    return absl::OkStatus();
  }

  absl::Status ReadF64(double* out) {
    if (pos_ + 8 > size_) {
      return absl::InvalidArgumentError("Truncated binary payload");
    }
    double value = 0;
    std::memcpy(&value, data_ + pos_, sizeof(value));
    pos_ += 8;
    *out = value;
    return absl::OkStatus();
  }

  absl::Status ReadBytesView(std::string_view* out) {
    std::uint32_t len = 0;
    ABSL_RETURN_IF_ERROR(ReadU32(&len));
    if (len > size_ - pos_) {
      return absl::InvalidArgumentError("Truncated binary slice");
    }
    *out = std::string_view(reinterpret_cast<const char*>(data_ + pos_), len);
    pos_ += len;
    return absl::OkStatus();
  }

  absl::Status ReadString(std::string* out) {
    std::string_view view;
    ABSL_RETURN_IF_ERROR(ReadBytesView(&view));
    out->assign(view.data(), view.size());
    return absl::OkStatus();
  }

 private:
  const std::uint8_t* data_;
  size_t size_;
  size_t pos_ = 0;
};

class Writer {
 public:
  explicit Writer(std::string* out) : out_(out) {}

  void WriteU8(std::uint8_t value) {
    out_->push_back(static_cast<char>(value));
  }

  void WriteU32(std::uint32_t value) {
    const size_t offset = out_->size();
    out_->resize(offset + 4);
    std::memcpy(out_->data() + offset, &value, 4);
  }

  void WriteI32(std::int32_t value) {
    WriteU32(static_cast<std::uint32_t>(value));
  }

  void WriteF64(double value) {
    const size_t offset = out_->size();
    out_->resize(offset + 8);
    std::memcpy(out_->data() + offset, &value, 8);
  }

  void WriteBytes(std::string_view value) {
    WriteU32(static_cast<std::uint32_t>(value.size()));
    if (!value.empty()) {
      out_->append(value.data(), value.size());
    }
  }

 private:
  std::string* out_;
};

inline absl::Status ReadByteMap(Reader* r, a11::data::ByteMap* out) {
  std::uint32_t count = 0;
  ABSL_RETURN_IF_ERROR(r->ReadU32(&count));
  if (count == 0) return absl::OkStatus();
  out->reserve(count);
  for (std::uint32_t i = 0; i < count; ++i) {
    std::string key;
    std::string val;
    ABSL_RETURN_IF_ERROR(r->ReadString(&key));
    ABSL_RETURN_IF_ERROR(r->ReadString(&val));
    out->insert_or_assign(std::move(key), std::move(val));
  }
  return absl::OkStatus();
}

inline void WriteByteMap(Writer* w, const a11::data::ByteMap& values) {
  w->WriteU32(static_cast<std::uint32_t>(values.size()));
  for (const auto& [key, val] : values) {
    w->WriteBytes(key);
    w->WriteBytes(val);
  }
}

inline absl::StatusOr<a11::data::ChunkMetadata> ReadChunkMetadata(Reader* r) {
  std::uint8_t flags = 0;
  ABSL_RETURN_IF_ERROR(r->ReadU8(&flags));
  a11::data::ChunkMetadata meta;
  ABSL_RETURN_IF_ERROR(r->ReadString(&meta.mimetype));
  if ((flags & 1u) != 0) {
    double ms = 0;
    ABSL_RETURN_IF_ERROR(r->ReadF64(&ms));
    if (!std::isfinite(ms)) {
      return absl::InvalidArgumentError("Invalid ChunkMetadata.timestamp");
    }
    meta.timestamp = absl::FromUnixMillis(static_cast<std::int64_t>(ms));
  }
  if ((flags & 2u) != 0) {
    ABSL_RETURN_IF_ERROR(ReadByteMap(r, &meta.attributes));
  }
  return meta;
}

inline void WriteChunkMetadata(Writer* w,
                               const a11::data::ChunkMetadata& meta) {
  std::uint8_t flags = 0;
  if (meta.timestamp.has_value()) flags |= 1u;
  if (!meta.attributes.empty()) flags |= 2u;
  w->WriteU8(flags);
  w->WriteBytes(meta.mimetype);
  if (meta.timestamp.has_value()) {
    w->WriteF64(static_cast<double>(absl::ToUnixMillis(*meta.timestamp)));
  }
  if (!meta.attributes.empty()) {
    WriteByteMap(w, meta.attributes);
  }
}

inline absl::StatusOr<a11::data::Chunk> ReadChunk(Reader* r) {
  std::uint8_t flags = 0;
  ABSL_RETURN_IF_ERROR(r->ReadU8(&flags));
  a11::data::Chunk chunk;
  if ((flags & 1u) != 0) {
    ABSL_ASSIGN_OR_RETURN(auto meta, ReadChunkMetadata(r));
    chunk.metadata = std::move(meta);
  }
  if ((flags & 2u) != 0) {
    ABSL_RETURN_IF_ERROR(r->ReadString(&chunk.ref));
  }
  if ((flags & 4u) != 0) {
    ABSL_RETURN_IF_ERROR(r->ReadString(&chunk.data));
  }
  return chunk;
}

inline void WriteChunk(Writer* w, const a11::data::Chunk& chunk) {
  std::uint8_t flags = 0;
  if (chunk.metadata.has_value()) flags |= 1u;
  if (!chunk.ref.empty()) flags |= 2u;
  if (!chunk.data.empty()) flags |= 4u;
  w->WriteU8(flags);
  if (chunk.metadata.has_value()) {
    WriteChunkMetadata(w, *chunk.metadata);
  }
  if (!chunk.ref.empty()) {
    w->WriteBytes(chunk.ref);
  }
  if (!chunk.data.empty()) {
    w->WriteBytes(chunk.data);
  }
}

inline absl::StatusOr<a11::data::StorageCredentials> ReadStorageCredentials(
    Reader* r) {
  a11::data::StorageCredentials creds;
  ABSL_RETURN_IF_ERROR(r->ReadString(&creds.scheme));
  std::uint32_t count = 0;
  ABSL_RETURN_IF_ERROR(r->ReadU32(&count));
  creds.fields.reserve(count);
  for (std::uint32_t i = 0; i < count; ++i) {
    std::string k;
    std::string v;
    ABSL_RETURN_IF_ERROR(r->ReadString(&k));
    ABSL_RETURN_IF_ERROR(r->ReadString(&v));
    creds.fields.insert_or_assign(std::move(k), std::move(v));
  }
  return creds;
}

inline void WriteStorageCredentials(
    Writer* w, const a11::data::StorageCredentials& creds) {
  w->WriteBytes(creds.scheme);
  w->WriteU32(static_cast<std::uint32_t>(creds.fields.size()));
  for (const auto& [k, v] : creds.fields) {
    w->WriteBytes(k);
    w->WriteBytes(v);
  }
}

inline absl::StatusOr<a11::data::StorageIdentity> ReadStorageIdentity(
    Reader* r) {
  std::uint8_t flags = 0;
  ABSL_RETURN_IF_ERROR(r->ReadU8(&flags));
  a11::data::StorageIdentity storage;
  ABSL_RETURN_IF_ERROR(r->ReadString(&storage.id));
  if ((flags & 1u) != 0) {
    ABSL_ASSIGN_OR_RETURN(storage.credentials, ReadStorageCredentials(r));
  }
  if ((flags & 2u) != 0) {
    std::uint32_t count = 0;
    ABSL_RETURN_IF_ERROR(r->ReadU32(&count));
    storage.services.reserve(count);
    for (std::uint32_t i = 0; i < count; ++i) {
      std::uint8_t sflags = 0;
      ABSL_RETURN_IF_ERROR(r->ReadU8(&sflags));
      a11::data::StorageService svc;
      ABSL_RETURN_IF_ERROR(r->ReadString(&svc.role));
      ABSL_RETURN_IF_ERROR(r->ReadString(&svc.endpoint));
      if ((sflags & 1u) != 0) {
        ABSL_ASSIGN_OR_RETURN(svc.credentials, ReadStorageCredentials(r));
      }
      storage.services.push_back(std::move(svc));
    }
  }
  return storage;
}

inline void WriteStorageIdentity(Writer* w,
                                 const a11::data::StorageIdentity& storage) {
  std::uint8_t flags = 0;
  if (storage.credentials.has_value()) flags |= 1u;
  if (!storage.services.empty()) flags |= 2u;
  w->WriteU8(flags);
  w->WriteBytes(storage.id);
  if (storage.credentials.has_value()) {
    WriteStorageCredentials(w, *storage.credentials);
  }
  if (!storage.services.empty()) {
    w->WriteU32(static_cast<std::uint32_t>(storage.services.size()));
    for (const auto& svc : storage.services) {
      std::uint8_t sflags = svc.credentials.has_value() ? 1u : 0u;
      w->WriteU8(sflags);
      w->WriteBytes(svc.role);
      w->WriteBytes(svc.endpoint);
      if (svc.credentials.has_value()) {
        WriteStorageCredentials(w, *svc.credentials);
      }
    }
  }
}

inline absl::StatusOr<a11::data::NodeRef> ReadNodeRef(Reader* r) {
  std::uint8_t flags = 0;
  ABSL_RETURN_IF_ERROR(r->ReadU8(&flags));
  a11::data::NodeRef ref;
  ABSL_RETURN_IF_ERROR(r->ReadString(&ref.id));
  ABSL_RETURN_IF_ERROR(r->ReadU32(&ref.offset));
  if ((flags & 1u) != 0) {
    double length = 0;
    ABSL_RETURN_IF_ERROR(r->ReadF64(&length));
    if (!std::isfinite(length) || length < 0 ||
        length > static_cast<double>(std::numeric_limits<std::uint32_t>::max()) +
                     1.0) {
      return absl::OutOfRangeError("NodeRef.length exceeds uint32 range");
    }
    ref.length = static_cast<std::uint64_t>(length);
  }
  if ((flags & 2u) != 0) {
    ABSL_ASSIGN_OR_RETURN(auto storage, ReadStorageIdentity(r));
    ref.storage = std::move(storage);
  }
  return ref;
}

inline void WriteNodeRef(Writer* w, const a11::data::NodeRef& ref) {
  std::uint8_t flags = 0;
  if (ref.length.has_value()) flags |= 1u;
  if (ref.storage.has_value()) flags |= 2u;
  w->WriteU8(flags);
  w->WriteBytes(ref.id);
  w->WriteU32(ref.offset);
  if (ref.length.has_value()) {
    w->WriteF64(static_cast<double>(*ref.length));
  }
  if (ref.storage.has_value()) {
    WriteStorageIdentity(w, *ref.storage);
  }
}

inline absl::StatusOr<a11::data::NodeFragment> ReadNodeFragment(Reader* r) {
  std::uint8_t flags = 0;
  ABSL_RETURN_IF_ERROR(r->ReadU8(&flags));
  a11::data::NodeFragment fragment;
  ABSL_RETURN_IF_ERROR(r->ReadString(&fragment.id));
  fragment.continued = (flags & 4u) != 0;
  if ((flags & 2u) != 0) {
    std::uint32_t seq = 0;
    ABSL_RETURN_IF_ERROR(r->ReadU32(&seq));
    fragment.seq = seq;
  }
  if ((flags & 1u) != 0) {
    ABSL_ASSIGN_OR_RETURN(auto ref, ReadNodeRef(r));
    fragment.data = std::move(ref);
  } else {
    ABSL_ASSIGN_OR_RETURN(auto chunk, ReadChunk(r));
    fragment.data = std::move(chunk);
  }
  return fragment;
}

inline void WriteNodeFragment(Writer* w,
                              const a11::data::NodeFragment& fragment) {
  const bool is_ref = std::holds_alternative<a11::data::NodeRef>(fragment.data);
  std::uint8_t flags = 0;
  if (is_ref) flags |= 1u;
  if (fragment.seq.has_value()) flags |= 2u;
  if (fragment.continued) flags |= 4u;
  w->WriteU8(flags);
  w->WriteBytes(fragment.id);
  if (fragment.seq.has_value()) {
    w->WriteU32(*fragment.seq);
  }
  if (is_ref) {
    WriteNodeRef(w, std::get<a11::data::NodeRef>(fragment.data));
  } else {
    WriteChunk(w, std::get<a11::data::Chunk>(fragment.data));
  }
}

inline absl::StatusOr<a11::data::Port> ReadPort(Reader* r) {
  a11::data::Port port;
  ABSL_RETURN_IF_ERROR(r->ReadString(&port.name));
  ABSL_RETURN_IF_ERROR(r->ReadString(&port.id));
  return port;
}

inline void WritePort(Writer* w, const a11::data::Port& port) {
  w->WriteBytes(port.name);
  w->WriteBytes(port.id);
}

inline absl::StatusOr<a11::data::ActionMessage> ReadActionMessage(Reader* r) {
  std::uint8_t flags = 0;
  ABSL_RETURN_IF_ERROR(r->ReadU8(&flags));
  a11::data::ActionMessage action;
  ABSL_RETURN_IF_ERROR(r->ReadString(&action.id));
  ABSL_RETURN_IF_ERROR(r->ReadString(&action.name));
  std::uint32_t in_count = 0;
  ABSL_RETURN_IF_ERROR(r->ReadU32(&in_count));
  action.inputs.reserve(in_count);
  for (std::uint32_t i = 0; i < in_count; ++i) {
    ABSL_ASSIGN_OR_RETURN(auto port, ReadPort(r));
    action.inputs.push_back(std::move(port));
  }
  std::uint32_t out_count = 0;
  ABSL_RETURN_IF_ERROR(r->ReadU32(&out_count));
  action.outputs.reserve(out_count);
  for (std::uint32_t i = 0; i < out_count; ++i) {
    ABSL_ASSIGN_OR_RETURN(auto port, ReadPort(r));
    action.outputs.push_back(std::move(port));
  }
  if ((flags & 1u) != 0) {
    ABSL_RETURN_IF_ERROR(ReadByteMap(r, &action.headers));
  }
  return action;
}

inline void WriteActionMessage(Writer* w,
                               const a11::data::ActionMessage& action) {
  const std::uint8_t flags = action.headers.empty() ? 0u : 1u;
  w->WriteU8(flags);
  w->WriteBytes(action.id);
  w->WriteBytes(action.name);
  w->WriteU32(static_cast<std::uint32_t>(action.inputs.size()));
  for (const auto& port : action.inputs) {
    WritePort(w, port);
  }
  w->WriteU32(static_cast<std::uint32_t>(action.outputs.size()));
  for (const auto& port : action.outputs) {
    WritePort(w, port);
  }
  if (!action.headers.empty()) {
    WriteByteMap(w, action.headers);
  }
}

inline absl::StatusOr<a11::data::WireMessage> ReadWireMessage(Reader* r) {
  std::uint8_t flags = 0;
  ABSL_RETURN_IF_ERROR(r->ReadU8(&flags));
  a11::data::WireMessage msg;
  std::uint32_t frag_count = 0;
  ABSL_RETURN_IF_ERROR(r->ReadU32(&frag_count));
  msg.node_fragments.reserve(frag_count);
  for (std::uint32_t i = 0; i < frag_count; ++i) {
    ABSL_ASSIGN_OR_RETURN(auto frag, ReadNodeFragment(r));
    msg.node_fragments.push_back(std::move(frag));
  }
  std::uint32_t action_count = 0;
  ABSL_RETURN_IF_ERROR(r->ReadU32(&action_count));
  msg.actions.reserve(action_count);
  for (std::uint32_t i = 0; i < action_count; ++i) {
    ABSL_ASSIGN_OR_RETURN(auto action, ReadActionMessage(r));
    msg.actions.push_back(std::move(action));
  }
  if ((flags & 1u) != 0) {
    ABSL_RETURN_IF_ERROR(ReadByteMap(r, &msg.headers));
  }
  return msg;
}

inline void WriteWireMessage(Writer* w, const a11::data::WireMessage& msg) {
  const std::uint8_t flags = msg.headers.empty() ? 0u : 1u;
  w->WriteU8(flags);
  w->WriteU32(static_cast<std::uint32_t>(msg.node_fragments.size()));
  for (const auto& frag : msg.node_fragments) {
    WriteNodeFragment(w, frag);
  }
  w->WriteU32(static_cast<std::uint32_t>(msg.actions.size()));
  for (const auto& action : msg.actions) {
    WriteActionMessage(w, action);
  }
  if (!msg.headers.empty()) {
    WriteByteMap(w, msg.headers);
  }
}

}  // namespace a11::wasm::bin

#endif  // A11_WASM_BIN_CODEC_H_
