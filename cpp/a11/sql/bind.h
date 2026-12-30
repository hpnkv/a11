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

#ifndef A11_SQL_BIND_H_
#define A11_SQL_BIND_H_

#include <cmath>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

#include <absl/base/nullability.h>
#include <absl/status/status.h>
#include <absl/status/statusor.h>
#include <absl/time/time.h>

#include "a11/sql/identifier.h"
#include "a11/sql/trusted_sql.h"
#include "a11/sql/value.h"

namespace a11::sql {

class BindContext;
class Query;

// Open trait extension point for external / third-party types or partial
// specializations. Users specialize `a11::sql::Binder<T>` with:
//   static absl::Status Bind(a11::sql::BindContext& ctx, const T& value);
template <typename T, typename Enable = void>
struct Binder {
  static constexpr bool kIsPrimaryTemplate = true;
};

// Backend-specific encoder extension point. Allows a caller to encode a type
// for a specific backend tag (e.g. PostgresTag, SqliteTag) with wire format &
// OID metadata without exposing the SQL builder or connection.
struct SqliteTag {
  static constexpr Dialect kDialect = Dialect::kSqlite;
};
struct PostgresTag {
  static constexpr Dialect kDialect = Dialect::kPostgres;
};

class BackendParamWriter final {
 public:
  explicit BackendParamWriter(Dialect dialect) : dialect_(dialect) {}
  BackendParamWriter(const BackendParamWriter&) = delete;
  BackendParamWriter& operator=(const BackendParamWriter&) = delete;

  absl::Status WriteNull(uint32_t type_oid = 0,
                         std::string_view type_name = {}) {
    if (!status_.ok()) {
      return status_;
    }
    if (written_) {
      return Latch(absl::FailedPreconditionError(
          "BackendParamWriter already wrote a parameter value"));
    }
    out_.target_dialect = dialect_;
    out_.type_oid = type_oid;
    out_.wire_format = 0;
    out_.is_null = true;
    out_.payload.clear();
    out_.type_name = std::string(type_name);
    written_ = true;
    return absl::OkStatus();
  }

  absl::Status WriteText(std::string_view text, uint32_t type_oid = 0,
                         std::string_view type_name = {}) {
    if (!status_.ok()) {
      return status_;
    }
    if (written_) {
      return Latch(absl::FailedPreconditionError(
          "BackendParamWriter already wrote a parameter value"));
    }
    if (dialect_ == Dialect::kPostgres &&
        text.find('\0') != std::string_view::npos) {
      return Latch(absl::InvalidArgumentError(
          "PostgreSQL text parameter must not contain embedded NUL bytes"));
    }
    out_.target_dialect = dialect_;
    out_.type_oid = type_oid;
    out_.wire_format = 0;
    out_.is_null = false;
    out_.payload.assign(text.data(), text.size());
    out_.type_name = std::string(type_name);
    written_ = true;
    return absl::OkStatus();
  }

  absl::Status WriteBinary(std::span<const std::byte> bytes,
                           uint32_t type_oid = 0,
                           std::string_view type_name = {}) {
    if (!status_.ok()) {
      return status_;
    }
    if (written_) {
      return Latch(absl::FailedPreconditionError(
          "BackendParamWriter already wrote a parameter value"));
    }
    out_.target_dialect = dialect_;
    out_.type_oid = type_oid;
    out_.wire_format = 1;
    out_.is_null = false;
    out_.payload.assign(reinterpret_cast<const char*>(bytes.data()),
                        bytes.size());
    out_.type_name = std::string(type_name);
    written_ = true;
    return absl::OkStatus();
  }

  [[nodiscard]] bool written() const noexcept { return written_; }
  [[nodiscard]] const absl::Status& status() const noexcept { return status_; }
  [[nodiscard]] BackendEncodedParam Take() && { return std::move(out_); }

 private:
  absl::Status Latch(absl::Status err) {
    if (status_.ok()) {
      status_ = std::move(err);
    }
    return status_;
  }

  Dialect dialect_;
  bool written_ = false;
  absl::Status status_{};
  BackendEncodedParam out_{};
};

template <typename BackendTag, typename T, typename Enable = void>
struct BackendEncoder {
  static constexpr bool kIsPrimaryTemplate = true;
};

// Explicit representation wrappers.
struct BlobView {
  std::span<const std::byte> bytes{};

  constexpr BlobView() = default;
  constexpr explicit BlobView(std::span<const std::byte> b) : bytes(b) {}
  explicit BlobView(std::string_view s)
      : bytes(reinterpret_cast<const std::byte*>(s.data()), s.size()) {}
};

struct OwnedBlob {
  std::string bytes{};

  OwnedBlob() = default;
  explicit OwnedBlob(std::string b) : bytes(std::move(b)) {}
  static OwnedBlob FromView(std::string_view b) {
    return OwnedBlob(std::string(b));
  }
};

// Shared immutable large binary buffer (retains shared_ptr through execution
// without copying payload bytes).
struct SharedBlob {
  std::shared_ptr<const std::string> owner{};

  SharedBlob() = default;
  explicit SharedBlob(std::shared_ptr<const std::string> p)
      : owner(std::move(p)) {}
};

// Explicit representation adapters for absl::Time: Unix microseconds (INT64) vs
// ISO-8601 UTC text (TEXT/TIMESTAMPTZ).
struct UnixMicros {
  absl::Time value = absl::UnixEpoch();
  constexpr explicit UnixMicros(absl::Time t) noexcept : value(t) {}
};

struct Iso8601Utc {
  absl::Time value = absl::UnixEpoch();
  constexpr explicit Iso8601Utc(absl::Time t) noexcept : value(t) {}
};

struct UuidText {
  std::string_view value{};
  constexpr explicit UuidText(std::string_view v) noexcept : value(v) {}
};

struct JsonText {
  std::string_view value{};
  constexpr explicit JsonText(std::string_view v) noexcept : value(v) {}
};

// Explicit backend-typed wrapper that routes T through BackendEncoder<Tag, T>.
template <typename BackendTag, typename T>
struct AsBackendParam {
  const T& value;
};

template <typename BackendTag, typename T>
[[nodiscard]] constexpr AsBackendParam<BackendTag, T> EncodeFor(
    const T& value) noexcept {
  return AsBackendParam<BackendTag, T>{value};
}

namespace bind_detail {

// Syntax & structural types are strictly forbidden as scalar data values.
template <typename T>
struct IsSyntaxType : std::false_type {};

template <>
struct IsSyntaxType<TrustedSql> : std::true_type {};
template <>
struct IsSyntaxType<Identifier> : std::true_type {};
template <>
struct IsSyntaxType<QualifiedIdentifier> : std::true_type {};
template <>
struct IsSyntaxType<Query> : std::true_type {};
template <size_t N>
struct IsSyntaxType<FixedString<N>> : std::true_type {};

template <typename T>
inline constexpr bool kIsSyntaxType =
    IsSyntaxType<std::remove_cvref_t<T>>::value;

// Strict built-in scalar detection (no implicit conversions allowed!).
template <typename T>
struct IsIntrinsicScalar : std::false_type {};

template <>
struct IsIntrinsicScalar<std::nullptr_t> : std::true_type {};
template <>
struct IsIntrinsicScalar<std::nullopt_t> : std::true_type {};
template <>
struct IsIntrinsicScalar<bool> : std::true_type {};
template <>
struct IsIntrinsicScalar<signed char> : std::true_type {};
template <>
struct IsIntrinsicScalar<short> : std::true_type {};
template <>
struct IsIntrinsicScalar<int> : std::true_type {};
template <>
struct IsIntrinsicScalar<long> : std::true_type {};
template <>
struct IsIntrinsicScalar<long long> : std::true_type {};
template <>
struct IsIntrinsicScalar<unsigned char> : std::true_type {};
template <>
struct IsIntrinsicScalar<unsigned short> : std::true_type {};
template <>
struct IsIntrinsicScalar<unsigned int> : std::true_type {};
template <>
struct IsIntrinsicScalar<unsigned long> : std::true_type {};
template <>
struct IsIntrinsicScalar<unsigned long long> : std::true_type {};
template <>
struct IsIntrinsicScalar<float> : std::true_type {};
template <>
struct IsIntrinsicScalar<double> : std::true_type {};
template <>
struct IsIntrinsicScalar<std::string> : std::true_type {};
template <>
struct IsIntrinsicScalar<std::string_view> : std::true_type {};
template <>
struct IsIntrinsicScalar<BlobView> : std::true_type {};
template <>
struct IsIntrinsicScalar<OwnedBlob> : std::true_type {};
template <>
struct IsIntrinsicScalar<SharedBlob> : std::true_type {};
template <>
struct IsIntrinsicScalar<std::span<const std::byte>> : std::true_type {};
template <>
struct IsIntrinsicScalar<UnixMicros> : std::true_type {};
template <>
struct IsIntrinsicScalar<Iso8601Utc> : std::true_type {};
template <>
struct IsIntrinsicScalar<UuidText> : std::true_type {};
template <>
struct IsIntrinsicScalar<JsonText> : std::true_type {};
template <>
struct IsIntrinsicScalar<SqlValue> : std::true_type {};
template <typename BackendTag, typename T>
struct IsIntrinsicScalar<AsBackendParam<BackendTag, T>> : std::true_type {};

// Exact string literal / const char[N] detection (rejects raw const char* so
// pointers cannot silently bind without explicit string_view or length).
template <typename T>
struct IsCharArray : std::false_type {};
template <size_t N>
struct IsCharArray<char[N]> : std::true_type {};

template <typename T>
struct IsOptional : std::false_type {};
template <typename U>
struct IsOptional<std::optional<U>> : std::true_type {};

// Isolated unqualified ADL lookup namespace: contains NO declarations of
// A11SqlBind so lookup searches only T's associated namespaces and
// a11::sql::BindContext's namespace without colliding with public dispatch.
namespace adl_hook {

template <typename T>
concept HasAdlBind = requires(BindContext& ctx, const T& value) {
  { A11SqlBind(ctx, value) } -> std::same_as<absl::Status>;
};

template <typename T>
absl::Status InvokeAdlBind(BindContext& ctx, const T& value) {
  return A11SqlBind(ctx, value);
}

}  // namespace adl_hook

template <typename T>
concept HasTraitBinder =
    !requires { Binder<T>::kIsPrimaryTemplate; } &&
    requires(BindContext& ctx, const T& value) {
      { Binder<T>::Bind(ctx, value) } -> std::same_as<absl::Status>;
    };

template <typename BackendTag, typename T>
concept HasBackendEncoder =
    !requires { BackendEncoder<BackendTag, T>::kIsPrimaryTemplate; } &&
    requires(BackendParamWriter& writer, const T& value) {
      {
        BackendEncoder<BackendTag, T>::Encode(writer, value)
      } -> std::same_as<absl::Status>;
    };

template <typename T>
struct IsBindableImpl {
  using Decayed = std::remove_cvref_t<T>;
  static constexpr bool kRawIsCharArray =
      IsCharArray<std::remove_cv_t<std::remove_reference_t<T>>>::value;

  static constexpr bool Compute() noexcept {
    if constexpr (kIsSyntaxType<Decayed>) {
      return false;
    } else if constexpr (kRawIsCharArray) {
      return true;
    } else if constexpr (IsIntrinsicScalar<Decayed>::value) {
      return true;
    } else if constexpr (IsOptional<Decayed>::value) {
      return IsBindableImpl<typename Decayed::value_type>::value;
    } else {
      constexpr bool has_adl = adl_hook::HasAdlBind<Decayed>;
      constexpr bool has_trait = HasTraitBinder<Decayed>;
      // Reject ambiguous dual customization (both ADL hook and Binder trait).
      static_assert(
          !(has_adl && has_trait),
          "Ambiguous SQL binding: type defines both A11SqlBind ADL hook and "
          "a11::sql::Binder<T> specialization. Define only one.");
      return has_adl || has_trait;
    }
  }

  static constexpr bool value = Compute();
};

// Validates canonical RFC 4122 UUID text (8-4-4-4-12 hex digits).
inline absl::Status ValidateUuidText(std::string_view text) {
  if (text.size() != 36) {
    return absl::InvalidArgumentError(
        "Invalid UUID text: expected 36-character canonical hyphenated UUID");
  }
  for (size_t i = 0; i < 36; ++i) {
    const char c = text[i];
    if (i == 8 || i == 13 || i == 18 || i == 23) {
      if (c != '-') {
        return absl::InvalidArgumentError("Invalid UUID hyphen placement");
      }
    } else {
      const bool hex = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') ||
                       (c >= 'A' && c <= 'F');
      if (!hex) {
        return absl::InvalidArgumentError("Invalid UUID hex character");
      }
    }
  }
  return absl::OkStatus();
}

// Formats absl::Time as RFC 3339 / ISO-8601 UTC with microsecond precision
// (e.g. "2026-12-30T15:43:40.123456Z").
inline std::string FormatIso8601UtcMicros(absl::Time t) {
  return absl::FormatTime("%Y-%m-%dT%H:%M:%E6SZ", t, absl::UTCTimeZone());
}

}  // namespace bind_detail

// Honest concept reflecting exact scalar binding eligibility.
template <typename T>
concept Bindable = bind_detail::IsBindableImpl<T>::value;

// Scoped, non-copyable scalar binding destination.
//
// Invariants:
// - Exposes NO query builder, raw SQL, placeholder control, slot index,
//   connection, or execution API.
// - Enforces exactly ONE terminal write per outer scalar binding (including
//   recursive delegation).
// - Latches the first error even if a custom binder ignores it and returns OK.
// - Guards against unbounded recursive binder delegation (kMaxDepth = 32).
class BindContext final {
 public:
  static constexpr int kMaxDepth = 32;

  BindContext() = default;
  BindContext(const BindContext&) = delete;
  BindContext& operator=(const BindContext&) = delete;
  BindContext(BindContext&&) = delete;
  BindContext& operator=(BindContext&&) = delete;

  absl::Status BindNull() {
    if (auto err = CheckWritable(); !err.ok()) {
      return err;
    }
    value_ = SqlValue::Null();
    written_ = true;
    return absl::OkStatus();
  }

  absl::Status BindBool(bool v) {
    if (auto err = CheckWritable(); !err.ok()) {
      return err;
    }
    value_ = SqlValue::Bool(v);
    written_ = true;
    return absl::OkStatus();
  }

  absl::Status BindInt64(int64_t v) {
    if (auto err = CheckWritable(); !err.ok()) {
      return err;
    }
    value_ = SqlValue::Int64(v);
    written_ = true;
    return absl::OkStatus();
  }

  absl::Status BindDouble(double v) {
    if (auto err = CheckWritable(); !err.ok()) {
      return err;
    }
    if (std::isnan(v) || std::isinf(v)) {
      return LatchError(absl::InvalidArgumentError(
          "SQL floating-point parameter must be finite (NaN/Inf rejected)"));
    }
    value_ = SqlValue::Double(v);
    written_ = true;
    return absl::OkStatus();
  }

  absl::Status BindText(std::string_view text) {
    if (auto err = CheckWritable(); !err.ok()) {
      return err;
    }
    value_ = SqlValue::Text(std::string(text));
    written_ = true;
    return absl::OkStatus();
  }

  absl::Status BindBlob(std::span<const std::byte> bytes) {
    if (auto err = CheckWritable(); !err.ok()) {
      return err;
    }
    std::string copy;
    if (!bytes.empty()) {
      copy.assign(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    }
    value_ = SqlValue::Blob(std::move(copy));
    written_ = true;
    return absl::OkStatus();
  }

  absl::Status BindBlob(std::string_view bytes) {
    if (auto err = CheckWritable(); !err.ok()) {
      return err;
    }
    value_ = SqlValue::Blob(std::string(bytes));
    written_ = true;
    return absl::OkStatus();
  }

  absl::Status BindSharedBlob(std::shared_ptr<const std::string> owner) {
    if (auto err = CheckWritable(); !err.ok()) {
      return err;
    }
    if (owner == nullptr) {
      return LatchError(absl::InvalidArgumentError(
          "SharedBlob owner pointer must not be null (use BindNull for NULL)"));
    }
    value_ = SqlValue::SharedBlob(std::move(owner));
    written_ = true;
    return absl::OkStatus();
  }

  absl::Status BindUuid(std::string_view uuid_text) {
    if (auto err = CheckWritable(); !err.ok()) {
      return err;
    }
    if (auto v = bind_detail::ValidateUuidText(uuid_text); !v.ok()) {
      return LatchError(std::move(v));
    }
    std::string canonical(uuid_text);
    for (char& c : canonical) {
      if (c >= 'A' && c <= 'F') {
        c = static_cast<char>(c - 'A' + 'a');
      }
    }
    value_ = SqlValue::Uuid(std::move(canonical));
    written_ = true;
    return absl::OkStatus();
  }

  absl::Status BindTimestampMicros(int64_t micros) {
    if (auto err = CheckWritable(); !err.ok()) {
      return err;
    }
    value_ = SqlValue::TimestampMicros(micros);
    written_ = true;
    return absl::OkStatus();
  }

  absl::Status BindJson(std::string_view json_text) {
    if (auto err = CheckWritable(); !err.ok()) {
      return err;
    }
    if (json_text.empty()) {
      return LatchError(
          absl::InvalidArgumentError("SQL JSON parameter must not be empty"));
    }
    value_ = SqlValue::Json(std::string(json_text));
    written_ = true;
    return absl::OkStatus();
  }

  absl::Status BindValue(SqlValue value) {
    if (auto err = CheckWritable(); !err.ok()) {
      return err;
    }
    value_ = std::move(value);
    written_ = true;
    return absl::OkStatus();
  }

  // Recursive binding entry point constrained by Bindable<T>.
  template <typename T>
  requires Bindable<T>
  absl::Status Bind(const T& value) {
    if (!latched_error_.ok()) {
      return latched_error_;
    }
    if (depth_ >= kMaxDepth) {
      return LatchError(absl::ResourceExhaustedError(
          "SQL scalar binder exceeded maximum recursion depth"));
    }
    ++depth_;
    absl::Status st = DispatchBind(value);
    --depth_;
    if (!st.ok()) {
      return LatchError(std::move(st));
    }
    return absl::OkStatus();
  }

  // Character array literal overload (preserves exact length N-1 without
  // decaying to raw const char*, and rejects embedded NULs unless using Blob).
  template <size_t N>
  absl::Status Bind(const char (&literal)[N]) {
    if (N == 0 || literal[N - 1] != '\0') {
      return LatchError(absl::InvalidArgumentError(
          "SQL char array literal must be NUL-terminated"));
    }
    return BindText(std::string_view(literal, N - 1));
  }

  // Finalizes one outer scalar binding, enforcing exactly one write and no
  // latched errors.
  absl::StatusOr<SqlValue> Finalize(const absl::Status& hook_status) {
    if (!latched_error_.ok()) {
      return latched_error_;
    }
    if (!hook_status.ok()) {
      latched_error_ = hook_status;
      return latched_error_;
    }
    if (!written_) {
      latched_error_ = absl::InternalError(
          "SQL scalar binder returned OK without writing a value");
      return latched_error_;
    }
    return std::move(value_);
  }

 private:
  absl::Status CheckWritable() {
    if (!latched_error_.ok()) {
      return latched_error_;
    }
    if (written_) {
      return LatchError(absl::FailedPreconditionError(
          "SQL scalar binder attempted to write more than one value"));
    }
    return absl::OkStatus();
  }

  absl::Status LatchError(absl::Status err) {
    if (latched_error_.ok()) {
      latched_error_ = std::move(err);
    }
    return latched_error_;
  }

  template <typename T>
  absl::Status DispatchBind(const T& value) {
    using Decayed = std::remove_cvref_t<T>;
    if constexpr (std::same_as<Decayed, std::nullptr_t> ||
                  std::same_as<Decayed, std::nullopt_t>) {
      return BindNull();
    } else if constexpr (std::same_as<Decayed, bool>) {
      return BindBool(value);
    } else if constexpr (std::signed_integral<Decayed>) {
      return BindInt64(static_cast<int64_t>(value));
    } else if constexpr (std::unsigned_integral<Decayed>) {
      if (value > static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
        return LatchError(absl::OutOfRangeError(
            "Unsigned integer exceeds signed 64-bit SQL integer range"));
      }
      return BindInt64(static_cast<int64_t>(value));
    } else if constexpr (std::same_as<Decayed, float> ||
                         std::same_as<Decayed, double>) {
      return BindDouble(static_cast<double>(value));
    } else if constexpr (std::same_as<Decayed, std::string> ||
                         std::same_as<Decayed, std::string_view>) {
      return BindText(value);
    } else if constexpr (std::same_as<Decayed, BlobView>) {
      return BindBlob(value.bytes);
    } else if constexpr (std::same_as<Decayed, OwnedBlob>) {
      return BindBlob(std::string_view(value.bytes));
    } else if constexpr (std::same_as<Decayed, SharedBlob>) {
      return BindSharedBlob(value.owner);
    } else if constexpr (std::same_as<Decayed, std::span<const std::byte>>) {
      return BindBlob(value);
    } else if constexpr (std::same_as<Decayed, UnixMicros>) {
      return BindTimestampMicros(absl::ToUnixMicros(value.value));
    } else if constexpr (std::same_as<Decayed, Iso8601Utc>) {
      return BindText(bind_detail::FormatIso8601UtcMicros(value.value));
    } else if constexpr (std::same_as<Decayed, UuidText>) {
      return BindUuid(value.value);
    } else if constexpr (std::same_as<Decayed, JsonText>) {
      return BindJson(value.value);
    } else if constexpr (std::same_as<Decayed, SqlValue>) {
      return BindValue(value);
    } else if constexpr (bind_detail::IsOptional<Decayed>::value) {
      // Nested empty optionals collapse cleanly to a single SQL NULL.
      if (!value.has_value()) {
        return BindNull();
      }
      return Bind(*value);
    } else if constexpr (bind_detail::HasTraitBinder<Decayed>) {
      return Binder<Decayed>::Bind(*this, value);
    } else if constexpr (bind_detail::adl_hook::HasAdlBind<Decayed>) {
      return bind_detail::adl_hook::InvokeAdlBind(*this, value);
    } else {
      static_assert(std::same_as<Decayed, void>, "Unsupported SQL bind type");
      return absl::InvalidArgumentError("Unsupported SQL bind type");
    }
  }

  // Overload for AsBackendParam<BackendTag, U>.
  template <typename BackendTag, typename U>
  absl::Status DispatchBind(const AsBackendParam<BackendTag, U>& wrapped) {
    static_assert(
        bind_detail::HasBackendEncoder<BackendTag, std::remove_cvref_t<U>>,
        "No a11::sql::BackendEncoder<BackendTag, T> specialization found");
    if (auto err = CheckWritable(); !err.ok()) {
      return err;
    }
    BackendParamWriter writer(BackendTag::kDialect);
    absl::Status st =
        BackendEncoder<BackendTag, std::remove_cvref_t<U>>::Encode(
            writer, wrapped.value);
    if (!st.ok()) {
      return LatchError(std::move(st));
    }
    if (!writer.status().ok()) {
      return LatchError(writer.status());
    }
    if (!writer.written()) {
      return LatchError(absl::InternalError(
          "BackendEncoder returned OK without writing a parameter"));
    }
    value_ = SqlValue::BackendEncoded(std::move(writer).Take());
    written_ = true;
    return absl::OkStatus();
  }

  SqlValue value_{};
  bool written_ = false;
  int depth_ = 0;
  absl::Status latched_error_{};
};

// Synchronously encodes one Bindable value into an owned SqlValue.
template <typename T>
requires Bindable<T>
[[nodiscard]] absl::StatusOr<SqlValue> BindToValue(const T& value) {
  BindContext ctx;
  absl::Status st = ctx.Bind(value);
  return ctx.Finalize(st);
}

template <size_t N>
[[nodiscard]] absl::StatusOr<SqlValue> BindToValue(const char (&literal)[N]) {
  BindContext ctx;
  absl::Status st = ctx.Bind(literal);
  return ctx.Finalize(st);
}

}  // namespace a11::sql

#endif  // A11_SQL_BIND_H_
