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
 * @brief MessagePack helpers behind A11's native wire value serializers.
 */

#ifndef A11_DATA_MSGPACK_H_
#define A11_DATA_MSGPACK_H_

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <utility>

#include <absl/base/nullability.h>
#include <absl/functional/function_ref.h>
#include <absl/status/status.h>
#include <absl/status/statusor.h>
#include <nlohmann/json.hpp>

#include "a11/factory.h"

namespace a11::data {

/**
 * @brief Incrementally encode the fields of one A11 wire record.
 *
 * A11 records are sequences of MessagePack objects, not one enclosing array;
 * the matching MsgpackReader therefore also rejects trailing fields.
 */
class MsgpackWriter final : public a11::Factory<MsgpackWriter> {
  friend class a11::Factory<MsgpackWriter>;

 private:
  /// Encode into a buffer of this writer's own.
  MsgpackWriter() : bytes_(&owned_) {}

  /**
   * @brief Encode into a caller-supplied buffer, appending to what is there.
   *
   * @p target must outlive the writer. Nested records can use this constructor
   * to append to a parent or reused scratch buffer; see PackRecord().
   */
  explicit MsgpackWriter(std::string* absl_nonnull target) : bytes_(target) {}

 public:
  // Copying or moving would invalidate bytes_ when it points to owned_.
  MsgpackWriter(const MsgpackWriter&) = delete;
  MsgpackWriter& operator=(const MsgpackWriter&) = delete;

  /// Append a JSON-compatible field to the encoded record.
  absl::Status Pack(const nlohmann::json& value);

  // Typed field writers encode directly into the buffer and match Pack()'s
  // MessagePack representation. MsgpackWriterEncodingTest pins equivalence.

  /// Append a MessagePack nil.
  void PackNil();
  /// Append a MessagePack boolean.
  void PackBool(bool value);
  /// Append an unsigned integer in the narrowest MessagePack form that fits.
  void PackUint(std::uint64_t value);
  /// Append a signed integer in the narrowest MessagePack form that fits.
  void PackInt(std::int64_t value);
  /// Append a string field; reject lengths MessagePack cannot encode.
  absl::Status PackString(std::string_view value);
  /// Append a binary field; reject lengths MessagePack cannot encode.
  absl::Status PackBinary(std::string_view value);
  /// Append an array header for @p length fields; reject larger counts.
  absl::Status PackArrayHeader(size_t length);
  /// Append a map header for @p length pairs; reject larger counts.
  absl::Status PackMapHeader(size_t length);

  /**
   * @brief
   *   Append a nested record as one binary field, encoded by @p encode.
   *
   * @p encode receives a writer over a pooled scratch buffer. The encoded
   * record is appended as one MessagePack binary field.
   */
  absl::Status PackRecord(
      absl::FunctionRef<absl::Status(MsgpackWriter* absl_nonnull)> encode);

  /// View the encoded bytes without transferring ownership.
  [[nodiscard]] const std::string& bytes() const { return *bytes_; }

  /**
   * @brief Transfer the encoded bytes out of this writer.
   *
   * Only meaningful for a writer that owns its buffer; moving out of a borrowed
   * one would empty the caller's buffer.
   */
  [[nodiscard]] std::string TakeBytes() { return std::move(*bytes_); }

 private:
  /// Reserve @p extra bytes beyond what is already written.
  bool Reserve(size_t extra);

  std::string owned_;
  std::string* absl_nonnull bytes_;
};

/// Sequentially decode the fields of one A11 MessagePack wire record.
class MsgpackReader {
 public:
  /// Read from @p bytes, which must remain alive while this reader is used.
  explicit MsgpackReader(std::string_view bytes) : bytes_(bytes) {}

  /// Decode the next field and advance the byte cursor.
  absl::StatusOr<nlohmann::json> Read();

  /**
   * @brief
   *   Read the next field as a MessagePack string without copying its payload.
   *
   * The returned view points into the buffer this reader was constructed over,
   * which must outlive it.
   */
  absl::StatusOr<std::string_view> ReadStringView();

  /// Read the next field as a non-negative MessagePack integer.
  absl::StatusOr<std::uint64_t> ReadUint();

  /// Read the next field as a signed 64-bit MessagePack integer.
  absl::StatusOr<std::int64_t> ReadInt();

  /// Read the next field as a MessagePack boolean.
  absl::StatusOr<bool> ReadBool();

  /// Consume a MessagePack nil if present at the cursor; return whether one was
  /// read.
  bool TryReadNil();

  /**
   * @brief
   *   Read the next field as MessagePack binary without copying its payload.
   *
   * The returned view points into the buffer this reader was constructed over,
   * which must outlive it.
   */
  absl::StatusOr<std::string_view> ReadBinaryView();

  /**
   * @brief
   *   Read the next field as a MessagePack array header, returning its length.
   *
   * Lets a caller iterate a list of binary records with ReadBinaryView()
   * instead of materialising the whole array as JSON first.
   */
  absl::StatusOr<size_t> ReadArrayLength();

  /// Read the next field as a MessagePack map header, returning its pair count.
  absl::StatusOr<size_t> ReadMapLength();
  /// Return an error if unread trailing bytes remain in the record.
  absl::Status EnsureFullyConsumed() const;

  /// Current byte offset, useful when diagnosing malformed peer data.
  [[nodiscard]] size_t position() const { return position_; }

 private:
  std::string_view bytes_;
  size_t position_ = 0;
};

/// Encode a structured Abseil status for action and transport status fields.
absl::StatusOr<std::string> PackStatus(const absl::Status& status);
/// Decode a structured status without losing A11 status details.
absl::StatusOr<absl::Status> UnpackStatus(std::string_view bytes);

/// Wrap arbitrary bytes as a MessagePack binary JSON value.
nlohmann::json Binary(std::string_view bytes);
/// Read a binary JSON value, naming @p field_name in any validation error.
absl::StatusOr<std::string> GetBinary(const nlohmann::json& value,
                                      std::string_view field_name);

}  // namespace a11::data

#endif  // A11_DATA_MSGPACK_H_
