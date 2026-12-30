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
 * @brief Owned, binary-safe values returned by the asynchronous Redis client.
 */

#ifndef A11_REDIS_REPLY_H_
#define A11_REDIS_REPLY_H_

#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include <absl/base/nullability.h>
#include <absl/status/status.h>
#include <absl/status/statusor.h>

namespace a11::redis {

/** The RESP value kind held by a Reply. */
enum class ReplyType : std::uint8_t {
  kNull,
  kString,
  kInteger,
  kDouble,
  kBoolean,
  kArray,
  kMap,
  kSet,
  /**
   * Nested RESP error frame preserved inside aggregate replies (such as EXEC
   * results). Top-level Redis errors are still translated to absl::Status.
   */
  kError,
};

/**
 * An owning C++ representation of a RESP2/RESP3 value.
 *
 * Hiredis replies are valid only for the duration of its callback. Reply
 * recursively owns every byte and child value, so it is safe to carry through
 * an A11 Future or retain after the libuv callback returns. Top-level Redis
 * error frames are translated to `absl::Status`, while nested errors inside
 * aggregate replies (such as transaction `EXEC` outputs) are preserved as
 * `ReplyType::kError` at their exact element position.
 * Map elements are stored as alternating key/value entries.
 */
class Reply {
 public:
  Reply() = default;

  static Reply Null();
  static Reply String(std::string value);
  static Reply Integer(std::int64_t value);
  static Reply Double(double value);
  static Reply Boolean(bool value);
  static Reply Array(std::vector<Reply> values);
  static Reply Map(std::vector<Reply> alternating_keys_and_values);
  static Reply Set(std::vector<Reply> values);
  static Reply Error(std::string message);

  [[nodiscard]] ReplyType type() const noexcept { return type_; }
  [[nodiscard]] bool is_null() const noexcept {
    return type_ == ReplyType::kNull;
  }
  [[nodiscard]] bool is_error() const noexcept {
    return type_ == ReplyType::kError;
  }

  /**
   * Borrow the binary-safe string bytes without making another payload copy.
   */
  absl::StatusOr<std::string_view> AsStringView() const;
  absl::StatusOr<std::string> AsString() const;
  absl::StatusOr<std::int64_t> AsInteger() const;
  absl::StatusOr<double> AsDouble() const;
  absl::StatusOr<bool> AsBoolean() const;
  absl::StatusOr<const std::vector<Reply>* absl_nonnull> AsElements() const;
  absl::StatusOr<std::string_view> AsError() const;
  /** Convert a nested kError reply into its corresponding mapped absl::Status. */
  [[nodiscard]] absl::Status ErrorAsStatus() const;

  [[nodiscard]] std::string DebugString() const;

  friend bool operator==(const Reply&, const Reply&) = default;

  template <typename Sink>
  friend void AbslStringify(Sink& sink, const Reply& value) {
    sink.Append(value.DebugString());
  }

 private:
  using Storage = std::variant<std::monostate, std::string, std::int64_t,
                               double, bool, std::vector<Reply>>;

  explicit Reply(ReplyType type) : type_(type) {}
  Reply(ReplyType type, Storage storage)
      : type_(type), storage_(std::move(storage)) {}

  ReplyType type_ = ReplyType::kNull;
  Storage storage_{};
};

/** Translate a raw Redis error line (e.g. "WRONGPASS ...", "NOSCRIPT ...") to absl::Status. */
absl::Status MapRedisErrorStatus(std::string message);

}  // namespace a11::redis

#endif  // A11_REDIS_REPLY_H_
