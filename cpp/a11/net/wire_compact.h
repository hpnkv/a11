/*
 * Copyright 2026 The A11 Authors
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

/**
 * @file
 * @brief Session-scoped compact binary wire codec for a11::data::WireMessage.
 *
 * Plain MessagePack WireMessage frames repeat full action UUID prefixes
 * (`"<uuid>#request"`, `"<uuid>#reply"`, `"<uuid>#__status__"`,
 * `"<uuid>#__dispatch_status__"`) and full MIME strings on every fragment.
 * Over ordered transports (TCP, WebSocket), CompactWireEncoder and
 * CompactWireDecoder maintain lockstep bounded ring dictionaries (256 entries
 * each for `#`-prefixes and general strings, plus a static well-known
 * dictionary) to shrink repeated RPC envelopes by ~65-75% while preserving
 * bit-exact WireMessage round-trip fidelity.
 */

#ifndef A11_NET_WIRE_COMPACT_H_
#define A11_NET_WIRE_COMPACT_H_

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

#include <absl/base/nullability.h>
#include <absl/container/flat_hash_map.h>
#include <absl/status/status.h>
#include <absl/status/statusor.h>

#include "a11/data/types.h"

namespace a11::net {

/// Leading version byte identifying a compact WireMessage v1 frame.
inline constexpr std::uint8_t kCompactWireVersion = 0xC1;

/// Fixed per-direction ring dictionary capacity (1-byte indices).
inline constexpr size_t kCompactDictionaryCapacity = 256;

/// Maximum byte length of a string eligible for dynamic interning.
inline constexpr size_t kMaxCompactInternedLength = 192;

/**
 * @brief Stateful encoder for one outbound direction of an ordered stream.
 *
 * Thread-compatible: callers must serialize Encode/EncodeInto calls in the
 * exact order encoded frames are written to the transport so the peer's
 * CompactWireDecoder stays in lockstep.
 */
class CompactWireEncoder {
 public:
  CompactWireEncoder() = default;

  /// Encodes @p message into a freshly allocated compact wire frame.
  absl::StatusOr<std::string> Encode(const data::WireMessage& message);

  /// Appends the compact wire encoding of @p message to @p output.
  /// Leaves encoder dictionary state unchanged if message validation fails.
  absl::Status EncodeInto(const data::WireMessage& message,
                          std::string* absl_nonnull output);

  /// Same as EncodeInto(), for callers that have already validated @p message.
  absl::Status EncodeIntoValidated(const data::WireMessage& message,
                                   std::string* absl_nonnull output);

  /// Resets both dynamic dictionaries to their initial empty state.
  void Reset();

 private:
  class RingTable {
   public:
    [[nodiscard]] std::optional<std::uint8_t> Lookup(
        std::string_view value) const;
    std::uint8_t Insert(std::string_view value);
    void Reset();

   private:
    std::array<std::string, kCompactDictionaryCapacity> entries_{};
    absl::flat_hash_map<std::string, std::uint8_t> index_;
    std::uint8_t next_slot_ = 0;
    std::uint16_t count_ = 0;
  };

  void WriteInternedString(std::string_view value,
                           std::string* absl_nonnull output);
  void WritePrefix(std::string_view value, std::string* absl_nonnull output);
  void WriteStandaloneNodeId(std::string_view id,
                             std::string* absl_nonnull output);
  void WriteByteMap(const data::ByteMap& map, std::string* absl_nonnull output);
  void WriteChunk(const data::Chunk& chunk, std::string* absl_nonnull output);
  void WriteNodeRef(const data::NodeRef& ref, std::string* absl_nonnull output);
  void WriteStorageCredentials(const data::StorageCredentials& creds,
                               std::string* absl_nonnull output);
  void WriteStorageIdentity(const data::StorageIdentity& storage,
                            std::string* absl_nonnull output);
  void WriteNodeFragment(const data::NodeFragment& fragment,
                         std::string* absl_nonnull output);
  void WriteActionMessage(const data::ActionMessage& action,
                          std::string* absl_nonnull output);

  RingTable prefix_table_;
  RingTable string_table_;
};

/**
 * @brief Stateful decoder for one inbound direction of an ordered stream.
 *
 * Thread-compatible: callers must invoke Decode() in the exact order frames
 * were produced by the peer's CompactWireEncoder.
 */
class CompactWireDecoder {
 public:
  CompactWireDecoder() = default;

  /// Decodes and validates a single compact wire frame.
  absl::StatusOr<data::WireMessage> Decode(std::string_view bytes);

  /// Resets both dynamic dictionaries to their initial empty state.
  void Reset();

 private:
  class RingTable {
   public:
    absl::StatusOr<std::string_view> Get(std::uint8_t slot) const;
    void Insert(std::string_view value);
    void Reset();

   private:
    std::array<std::string, kCompactDictionaryCapacity> entries_{};
    std::uint8_t next_slot_ = 0;
    std::uint16_t count_ = 0;
  };

  absl::StatusOr<std::string> ReadInternedString(std::string_view bytes,
                                                 size_t* absl_nonnull pos);
  absl::StatusOr<std::string> ReadPrefix(std::string_view bytes,
                                         size_t* absl_nonnull pos);
  absl::StatusOr<std::string> ReadStandaloneNodeId(std::string_view bytes,
                                                   size_t* absl_nonnull pos);
  absl::StatusOr<data::ByteMap> ReadByteMap(std::string_view bytes,
                                            size_t* absl_nonnull pos);
  absl::StatusOr<data::Chunk> ReadChunk(std::string_view bytes,
                                        size_t* absl_nonnull pos);
  absl::StatusOr<data::NodeRef> ReadNodeRef(std::string_view bytes,
                                            size_t* absl_nonnull pos);
  absl::StatusOr<data::StorageCredentials> ReadStorageCredentials(
      std::string_view bytes, size_t* absl_nonnull pos);
  absl::StatusOr<data::StorageIdentity> ReadStorageIdentity(
      std::string_view bytes, size_t* absl_nonnull pos);
  absl::StatusOr<data::NodeFragment> ReadNodeFragment(std::string_view bytes,
                                                      size_t* absl_nonnull pos);
  absl::StatusOr<data::ActionMessage> ReadActionMessage(
      std::string_view bytes, size_t* absl_nonnull pos);

  RingTable prefix_table_;
  RingTable string_table_;
};

/**
 * @brief Bidirectional convenience pair of CompactWireEncoder and
 * CompactWireDecoder.
 *
 * Encoder and decoder hold disjoint state, so one outbound writer and one
 * inbound reader may operate concurrently on the same codec instance.
 */
class CompactWireCodec {
 public:
  CompactWireCodec() = default;

  absl::StatusOr<std::string> Encode(const data::WireMessage& message) {
    return encoder_.Encode(message);
  }

  absl::Status EncodeInto(const data::WireMessage& message,
                          std::string* absl_nonnull output) {
    return encoder_.EncodeInto(message, output);
  }

  absl::StatusOr<data::WireMessage> Decode(std::string_view bytes) {
    return decoder_.Decode(bytes);
  }

  CompactWireEncoder& encoder() { return encoder_; }

  CompactWireDecoder& decoder() { return decoder_; }

  void Reset() {
    encoder_.Reset();
    decoder_.Reset();
  }

 private:
  CompactWireEncoder encoder_;
  CompactWireDecoder decoder_;
};

}  // namespace a11::net

#endif  // A11_NET_WIRE_COMPACT_H_
