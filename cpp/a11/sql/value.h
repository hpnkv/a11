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

#ifndef A11_SQL_VALUE_H_
#define A11_SQL_VALUE_H_

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include <absl/status/status.h>
#include <absl/strings/cord.h>
#include <absl/strings/numbers.h>

namespace a11::sql {

enum class Dialect : uint8_t {
  kSqlite = 0,
  kPostgres = 1,
};

[[nodiscard]] constexpr std::string_view DialectName(Dialect dialect) noexcept {
  switch (dialect) {
    case Dialect::kSqlite:
      return "sqlite";
    case Dialect::kPostgres:
      return "postgres";
  }
  return "unknown";
}

// Logical type vocabulary shared by portable relational operations, schema
// descriptions, and driver codecs.
enum class LogicalType : uint8_t {
  kNull = 0,
  kBool = 1,
  kInt64 = 2,
  kDouble = 3,
  kText = 4,
  kBlob = 5,
  kUuid = 6,
  kTimestampMicros = 7,
  kJson = 8,
};

// Distinguishes native engine support, a tested equivalent implementation,
// and unsupported semantics.
enum class SupportLevel : uint8_t {
  kUnsupported = 0,
  kEquivalent = 1,
  kNative = 2,
};

enum class BackendFeature : uint16_t {
  kReturning = 1,
  kOnConflictUpsert = 2,
  kSavepoints = 3,
  kForeignKeys = 4,
  kNullsOrdering = 5,
  kIsDistinctFrom = 6,
  kCaseInsensitiveLike = 7,
  kRowLockForUpdate = 8,
  kRowLockSkipLocked = 9,
  kPgFullTextSearch = 10,
  kPgJsonbOperators = 11,
  kPgArrays = 12,
  kPgCopy = 13,
  kPgAdvisoryLocks = 14,
  kSqliteIncrementalBlobIo = 15,
  kSqliteFts5 = 16,
  kSqlitePragmas = 17,
  kSqliteChangeHooks = 18,
  kPreparedStatements = 19,
  kOutOfBandCancel = 20,
};

[[nodiscard]] constexpr std::string_view BackendFeatureName(
    BackendFeature feature) noexcept {
  switch (feature) {
    case BackendFeature::kReturning:
      return "returning";
    case BackendFeature::kOnConflictUpsert:
      return "on_conflict_upsert";
    case BackendFeature::kSavepoints:
      return "savepoints";
    case BackendFeature::kForeignKeys:
      return "foreign_keys";
    case BackendFeature::kNullsOrdering:
      return "nulls_ordering";
    case BackendFeature::kIsDistinctFrom:
      return "is_distinct_from";
    case BackendFeature::kCaseInsensitiveLike:
      return "case_insensitive_like";
    case BackendFeature::kRowLockForUpdate:
      return "row_lock_for_update";
    case BackendFeature::kRowLockSkipLocked:
      return "row_lock_skip_locked";
    case BackendFeature::kPgFullTextSearch:
      return "pg_full_text_search";
    case BackendFeature::kPgJsonbOperators:
      return "pg_jsonb_operators";
    case BackendFeature::kPgArrays:
      return "pg_arrays";
    case BackendFeature::kPgCopy:
      return "pg_copy";
    case BackendFeature::kPgAdvisoryLocks:
      return "pg_advisory_locks";
    case BackendFeature::kSqliteIncrementalBlobIo:
      return "sqlite_incremental_blob_io";
    case BackendFeature::kSqliteFts5:
      return "sqlite_fts5";
    case BackendFeature::kSqlitePragmas:
      return "sqlite_pragmas";
    case BackendFeature::kSqliteChangeHooks:
      return "sqlite_change_hooks";
    case BackendFeature::kPreparedStatements:
      return "prepared_statements";
    case BackendFeature::kOutOfBandCancel:
      return "out_of_band_cancel";
  }
  return "unknown";
}

struct BackendCapabilities {
  Dialect dialect = Dialect::kSqlite;
  std::string engine_version{};
  int64_t version_number = 0;
  size_t max_parameters = 32766;
  bool foreign_keys_enforced = true;
  bool read_only = false;

  SupportLevel returning = SupportLevel::kNative;
  SupportLevel on_conflict_upsert = SupportLevel::kNative;
  SupportLevel savepoints = SupportLevel::kNative;
  SupportLevel foreign_keys = SupportLevel::kNative;
  SupportLevel nulls_ordering = SupportLevel::kNative;
  SupportLevel is_distinct_from = SupportLevel::kNative;
  SupportLevel case_insensitive_like = SupportLevel::kNative;
  SupportLevel row_lock_for_update = SupportLevel::kUnsupported;
  SupportLevel row_lock_skip_locked = SupportLevel::kUnsupported;
  SupportLevel pg_full_text_search = SupportLevel::kUnsupported;
  SupportLevel pg_jsonb_operators = SupportLevel::kUnsupported;
  SupportLevel pg_arrays = SupportLevel::kUnsupported;
  SupportLevel pg_copy = SupportLevel::kUnsupported;
  SupportLevel pg_advisory_locks = SupportLevel::kUnsupported;
  SupportLevel sqlite_incremental_blob_io = SupportLevel::kUnsupported;
  SupportLevel sqlite_fts5 = SupportLevel::kUnsupported;
  SupportLevel sqlite_pragmas = SupportLevel::kUnsupported;
  SupportLevel sqlite_change_hooks = SupportLevel::kUnsupported;
  SupportLevel prepared_statements = SupportLevel::kNative;
  SupportLevel out_of_band_cancel = SupportLevel::kUnsupported;

  [[nodiscard]] SupportLevel SupportFor(BackendFeature feature) const noexcept {
    switch (feature) {
      case BackendFeature::kReturning:
        return returning;
      case BackendFeature::kOnConflictUpsert:
        return on_conflict_upsert;
      case BackendFeature::kSavepoints:
        return savepoints;
      case BackendFeature::kForeignKeys:
        return foreign_keys;
      case BackendFeature::kNullsOrdering:
        return nulls_ordering;
      case BackendFeature::kIsDistinctFrom:
        return is_distinct_from;
      case BackendFeature::kCaseInsensitiveLike:
        return case_insensitive_like;
      case BackendFeature::kRowLockForUpdate:
        return row_lock_for_update;
      case BackendFeature::kRowLockSkipLocked:
        return row_lock_skip_locked;
      case BackendFeature::kPgFullTextSearch:
        return pg_full_text_search;
      case BackendFeature::kPgJsonbOperators:
        return pg_jsonb_operators;
      case BackendFeature::kPgArrays:
        return pg_arrays;
      case BackendFeature::kPgCopy:
        return pg_copy;
      case BackendFeature::kPgAdvisoryLocks:
        return pg_advisory_locks;
      case BackendFeature::kSqliteIncrementalBlobIo:
        return sqlite_incremental_blob_io;
      case BackendFeature::kSqliteFts5:
        return sqlite_fts5;
      case BackendFeature::kSqlitePragmas:
        return sqlite_pragmas;
      case BackendFeature::kSqliteChangeHooks:
        return sqlite_change_hooks;
      case BackendFeature::kPreparedStatements:
        return prepared_statements;
      case BackendFeature::kOutOfBandCancel:
        return out_of_band_cancel;
    }
    return SupportLevel::kUnsupported;
  }

  [[nodiscard]] bool Supports(BackendFeature feature) const noexcept {
    return SupportFor(feature) != SupportLevel::kUnsupported;
  }

  static BackendCapabilities DefaultSqlite() {
    BackendCapabilities c;
    c.dialect = Dialect::kSqlite;
    c.engine_version = "3.50.4";
    c.version_number = 3050004;
    c.max_parameters = 32766;
    c.foreign_keys_enforced = true;
    c.returning = SupportLevel::kNative;
    c.on_conflict_upsert = SupportLevel::kNative;
    c.savepoints = SupportLevel::kNative;
    c.foreign_keys = SupportLevel::kNative;
    c.nulls_ordering = SupportLevel::kNative;
    c.is_distinct_from = SupportLevel::kNative;
    c.case_insensitive_like = SupportLevel::kEquivalent;
    c.sqlite_incremental_blob_io = SupportLevel::kNative;
    c.sqlite_fts5 = SupportLevel::kNative;
    c.sqlite_pragmas = SupportLevel::kNative;
    c.sqlite_change_hooks = SupportLevel::kNative;
    c.prepared_statements = SupportLevel::kNative;
    c.out_of_band_cancel = SupportLevel::kNative;
    return c;
  }

  static BackendCapabilities DefaultPostgres() {
    BackendCapabilities c;
    c.dialect = Dialect::kPostgres;
    c.engine_version = "16.0";
    c.version_number = 160000;
    c.max_parameters = 65535;
    c.foreign_keys_enforced = true;
    c.returning = SupportLevel::kNative;
    c.on_conflict_upsert = SupportLevel::kNative;
    c.savepoints = SupportLevel::kNative;
    c.foreign_keys = SupportLevel::kNative;
    c.nulls_ordering = SupportLevel::kNative;
    c.is_distinct_from = SupportLevel::kNative;
    c.case_insensitive_like = SupportLevel::kNative;
    c.row_lock_for_update = SupportLevel::kNative;
    c.row_lock_skip_locked = SupportLevel::kNative;
    c.pg_full_text_search = SupportLevel::kNative;
    c.pg_jsonb_operators = SupportLevel::kNative;
    c.pg_arrays = SupportLevel::kNative;
    c.pg_copy = SupportLevel::kNative;
    c.pg_advisory_locks = SupportLevel::kNative;
    c.prepared_statements = SupportLevel::kNative;
    c.out_of_band_cancel = SupportLevel::kNative;
    return c;
  }
};

// Structured SQL error metadata payloads attached to absl::Status.
inline constexpr std::string_view kSqlStatePayloadKey = "sqlstate";
inline constexpr std::string_view kSqliteExtendedCodePayloadKey =
    "sqlite_extended_code";
inline constexpr std::string_view kSqlErrorCategoryPayloadKey =
    "a11.sql.error_category";
inline constexpr std::string_view kSqlUnsupportedFeaturePayloadKey =
    "a11.sql.unsupported_feature";

enum class SqlErrorCategory : uint8_t {
  kNone = 0,
  kUniqueViolation = 1,
  kForeignKeyViolation = 2,
  kCheckViolation = 3,
  kNotNullViolation = 4,
  kSerializationFailure = 5,
  kBusyOrLocked = 6,
  kUnsupportedFeature = 7,
  kProvenanceRejected = 8,
  kConnectionLost = 9,
  kCancelled = 10,
  kInvalidData = 11,
};

[[nodiscard]] constexpr std::string_view SqlErrorCategoryName(
    SqlErrorCategory cat) noexcept {
  switch (cat) {
    case SqlErrorCategory::kNone:
      return "none";
    case SqlErrorCategory::kUniqueViolation:
      return "unique_violation";
    case SqlErrorCategory::kForeignKeyViolation:
      return "foreign_key_violation";
    case SqlErrorCategory::kCheckViolation:
      return "check_violation";
    case SqlErrorCategory::kNotNullViolation:
      return "not_null_violation";
    case SqlErrorCategory::kSerializationFailure:
      return "serialization_failure";
    case SqlErrorCategory::kBusyOrLocked:
      return "busy_or_locked";
    case SqlErrorCategory::kUnsupportedFeature:
      return "unsupported_feature";
    case SqlErrorCategory::kProvenanceRejected:
      return "provenance_rejected";
    case SqlErrorCategory::kConnectionLost:
      return "connection_lost";
    case SqlErrorCategory::kCancelled:
      return "cancelled";
    case SqlErrorCategory::kInvalidData:
      return "invalid_data";
  }
  return "none";
}

inline void AttachSqlErrorCategory(absl::Status* absl_nonnull status,
                                   SqlErrorCategory category) {
  status->SetPayload(kSqlErrorCategoryPayloadKey,
                     absl::Cord(SqlErrorCategoryName(category)));
}

[[nodiscard]] inline std::optional<std::string> GetSqlState(
    const absl::Status& status) {
  auto payload = status.GetPayload(kSqlStatePayloadKey);
  if (!payload.has_value()) {
    return std::nullopt;
  }
  return std::string(*payload);
}

[[nodiscard]] inline std::optional<int> GetSqliteExtendedCode(
    const absl::Status& status) {
  auto payload = status.GetPayload(kSqliteExtendedCodePayloadKey);
  if (!payload.has_value()) {
    return std::nullopt;
  }
  int code = 0;
  if (!absl::SimpleAtoi(std::string(*payload), &code)) {
    return std::nullopt;
  }
  return code;
}

[[nodiscard]] inline std::optional<std::string> GetSqlErrorCategory(
    const absl::Status& status) {
  auto payload = status.GetPayload(kSqlErrorCategoryPayloadKey);
  if (!payload.has_value()) {
    return std::nullopt;
  }
  return std::string(*payload);
}

[[nodiscard]] inline absl::Status UnsupportedFeatureError(
    BackendFeature feature, Dialect dialect, std::string_view operation = {}) {
  std::string msg = "Unsupported SQL feature '";
  msg.append(BackendFeatureName(feature));
  msg.append("' on dialect '");
  msg.append(DialectName(dialect));
  msg.push_back('\'');
  if (!operation.empty()) {
    msg.append(" for operation '");
    msg.append(operation);
    msg.push_back('\'');
  }
  absl::Status status = absl::UnimplementedError(msg);
  AttachSqlErrorCategory(&status, SqlErrorCategory::kUnsupportedFeature);
  status.SetPayload(kSqlUnsupportedFeaturePayloadKey,
                    absl::Cord(BackendFeatureName(feature)));
  return status;
}

// Explicit binary payload distinguishing Blob from UTF-8 Text.
struct BlobData {
  std::string bytes{};
  // Optional shared immutable owner for zero-copy large payloads.
  std::shared_ptr<const std::string> shared{};

  [[nodiscard]] std::string_view view() const noexcept {
    if (shared != nullptr) {
      return *shared;
    }
    return bytes;
  }
  [[nodiscard]] size_t size() const noexcept { return view().size(); }
  [[nodiscard]] bool empty() const noexcept { return view().empty(); }

  [[nodiscard]] bool operator==(const BlobData& other) const noexcept {
    return view() == other.view();
  }
};

// Explicit UUID logical scalar (validated canonical 36-char hyphenated text).
struct UuidData {
  std::string canonical{};

  [[nodiscard]] bool operator==(const UuidData& other) const noexcept {
    return canonical == other.canonical;
  }
};

// Explicit UTC timestamp in signed microseconds since Unix epoch (1970-01-01).
struct TimestampMicrosData {
  int64_t micros = 0;

  [[nodiscard]] bool operator==(
      const TimestampMicrosData& other) const noexcept {
    return micros == other.micros;
  }
};

// Explicit validated JSON text logical scalar.
struct JsonData {
  std::string text{};

  [[nodiscard]] bool operator==(const JsonData& other) const noexcept {
    return text == other.text;
  }
};

// Explicit backend-encoded parameter produced by BackendEncoder<BackendTag, T>.
// Carries target dialect, optional backend type OID (e.g. Postgres OID), wire
// format (0=text, 1=binary), and owned payload bytes.
struct BackendEncodedParam {
  Dialect target_dialect = Dialect::kPostgres;
  uint32_t type_oid = 0;
  int16_t wire_format = 0;  // 0 = text, 1 = binary
  bool is_null = false;
  std::string payload{};
  // Optional explicit cast hint for dialects like PostgreSQL (e.g. "text[]"),
  // strictly validated by the driver to safe type tokens.
  std::string type_name{};

  [[nodiscard]] bool operator==(const BackendEncodedParam& other) const noexcept {
    return target_dialect == other.target_dialect &&
           type_oid == other.type_oid && wire_format == other.wire_format &&
           is_null == other.is_null && payload == other.payload &&
           type_name == other.type_name;
  }
};

// Closed set of logical storage primitives produced by the open Binder/ADL
// extension point. Drivers translate each primitive to their native binding API.
// BackendEncodedParam is boxed behind shared_ptr so sizeof(SqlValue) stays
// compact (32 bytes) instead of inflating every scalar with two strings.
struct SqlValue {
  using Variant = std::variant<std::monostate, bool, int64_t, double,
                               std::string, BlobData, UuidData,
                               TimestampMicrosData, JsonData,
                               std::shared_ptr<const BackendEncodedParam>>;

  Variant data{};

  SqlValue() = default;

  static SqlValue Null() { return SqlValue{}; }
  static SqlValue Bool(bool v) {
    SqlValue out;
    out.data.emplace<bool>(v);
    return out;
  }
  static SqlValue Int64(int64_t v) {
    SqlValue out;
    out.data.emplace<int64_t>(v);
    return out;
  }
  static SqlValue Double(double v) {
    SqlValue out;
    out.data.emplace<double>(v);
    return out;
  }
  static SqlValue Text(std::string v) {
    SqlValue out;
    out.data.emplace<std::string>(std::move(v));
    return out;
  }
  static SqlValue Blob(std::string bytes) {
    SqlValue out;
    out.data.emplace<BlobData>(BlobData{.bytes = std::move(bytes)});
    return out;
  }
  static SqlValue SharedBlob(std::shared_ptr<const std::string> shared) {
    SqlValue out;
    out.data.emplace<BlobData>(BlobData{.shared = std::move(shared)});
    return out;
  }
  static SqlValue Uuid(std::string canonical) {
    SqlValue out;
    out.data.emplace<UuidData>(UuidData{.canonical = std::move(canonical)});
    return out;
  }
  static SqlValue TimestampMicros(int64_t micros) {
    SqlValue out;
    out.data.emplace<TimestampMicrosData>(TimestampMicrosData{.micros = micros});
    return out;
  }
  static SqlValue Json(std::string json_text) {
    SqlValue out;
    out.data.emplace<JsonData>(JsonData{.text = std::move(json_text)});
    return out;
  }
  static SqlValue BackendEncoded(BackendEncodedParam param) {
    SqlValue out;
    out.data.emplace<std::shared_ptr<const BackendEncodedParam>>(
        std::make_shared<const BackendEncodedParam>(std::move(param)));
    return out;
  }

  [[nodiscard]] const BackendEncodedParam* absl_nullable
  AsBackendEncoded() const noexcept {
    if (const auto* ptr =
            std::get_if<std::shared_ptr<const BackendEncodedParam>>(&data)) {
      return ptr->get();
    }
    return nullptr;
  }

  [[nodiscard]] bool is_null() const noexcept {
    if (std::holds_alternative<std::monostate>(data)) {
      return true;
    }
    if (const auto* be = AsBackendEncoded()) {
      return be->is_null;
    }
    return false;
  }

  [[nodiscard]] LogicalType logical_type() const noexcept {
    if (std::holds_alternative<std::monostate>(data)) {
      return LogicalType::kNull;
    }
    if (std::holds_alternative<bool>(data)) {
      return LogicalType::kBool;
    }
    if (std::holds_alternative<int64_t>(data)) {
      return LogicalType::kInt64;
    }
    if (std::holds_alternative<double>(data)) {
      return LogicalType::kDouble;
    }
    if (std::holds_alternative<std::string>(data)) {
      return LogicalType::kText;
    }
    if (std::holds_alternative<BlobData>(data)) {
      return LogicalType::kBlob;
    }
    if (std::holds_alternative<UuidData>(data)) {
      return LogicalType::kUuid;
    }
    if (std::holds_alternative<TimestampMicrosData>(data)) {
      return LogicalType::kTimestampMicros;
    }
    if (std::holds_alternative<JsonData>(data)) {
      return LogicalType::kJson;
    }
    return LogicalType::kBlob;
  }

  [[nodiscard]] bool operator==(const SqlValue& other) const noexcept {
    if (data.index() != other.data.index()) {
      return false;
    }
    if (const auto* a = AsBackendEncoded()) {
      const auto* b = other.AsBackendEncoded();
      return (a == b) || (a != nullptr && b != nullptr && *a == *b);
    }
    return data == other.data;
  }
};

}  // namespace a11::sql

#endif  // A11_SQL_VALUE_H_
