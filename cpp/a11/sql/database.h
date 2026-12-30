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

#ifndef A11_SQL_DATABASE_H_
#define A11_SQL_DATABASE_H_

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <absl/base/nullability.h>
#include <absl/container/inlined_vector.h>
#include <absl/status/status.h>
#include <absl/status/statusor.h>
#include <absl/time/time.h>

#include "a11/sql/query.h"
#include "a11/sql/read.h"
#include "a11/sql/relational.h"
#include "a11/sql/trusted_sql.h"
#include "a11/sql/value.h"

namespace a11::sql {

// Owned cell storage inside a materialized Row (safe to read after driver
// advances, resets, reuses, or destroys its statement).
struct OwnedCell {
  ReadContext::CellKind kind = ReadContext::CellKind::kNull;
  bool bool_val = false;
  union {
    int64_t int_val = 0;
    double double_val;
  };
  std::string bytes{};

  [[nodiscard]] ReadContext::Cell AsCell() const noexcept {
    ReadContext::Cell c;
    c.kind = kind;
    switch (kind) {
      case ReadContext::CellKind::kBool:
        c.bool_val = bool_val;
        break;
      case ReadContext::CellKind::kInt64:
        c.int_val = int_val;
        break;
      case ReadContext::CellKind::kDouble:
        c.double_val = double_val;
        break;
      case ReadContext::CellKind::kText:
      case ReadContext::CellKind::kBlob:
      case ReadContext::CellKind::kPgTextWire:
        c.bytes = bytes;
        break;
      case ReadContext::CellKind::kNull:
        break;
    }
    return c;
  }
};

// Lifetime-limited borrowed row view passed to streaming RowCallbacks.
// Valid ONLY for the duration of the callback invocation.
class RowView final {
 public:
  RowView(std::span<const std::string> columns,
          std::span<const ReadContext::Cell> cells) noexcept
      : columns_(columns), cells_(cells) {}

  [[nodiscard]] size_t size() const noexcept { return cells_.size(); }
  [[nodiscard]] bool empty() const noexcept { return cells_.empty(); }
  [[nodiscard]] std::span<const std::string> columns() const noexcept {
    return columns_;
  }
  [[nodiscard]] bool IsNull(size_t index) const noexcept {
    return index >= cells_.size() ||
           cells_[index].kind == ReadContext::CellKind::kNull;
  }

  template <typename T>
  requires Readable<T>
  absl::StatusOr<T> Get(size_t index) const {
    if (index >= cells_.size()) {
      return absl::OutOfRangeError("SQL row column index out of bounds");
    }
    const std::string_view name =
        index < columns_.size() ? std::string_view(columns_[index])
                                : std::string_view{};
    ReadContext ctx(index, name, cells_[index]);
    return ctx.Read<T>();
  }

  template <typename T>
  requires Readable<T>
  absl::StatusOr<T> Get(std::string_view column_name) const {
    std::optional<size_t> match;
    for (size_t i = 0; i < columns_.size(); ++i) {
      if (columns_[i] == column_name) {
        if (match.has_value()) {
          return absl::InvalidArgumentError(
              "Ambiguous duplicate SQL column name");
        }
        match = i;
      }
    }
    if (!match.has_value()) {
      return absl::NotFoundError("SQL column name not found in result row");
    }
    return Get<T>(*match);
  }

  [[nodiscard]] std::optional<std::string_view> RawTextView(
      size_t index) const noexcept {
    if (index >= cells_.size() ||
        cells_[index].kind == ReadContext::CellKind::kNull) {
      return std::nullopt;
    }
    return cells_[index].bytes;
  }

 private:
  std::span<const std::string> columns_;
  std::span<const ReadContext::Cell> cells_;
};

// Materialized, owned row safe to retain after statement advancement or close.
class Row final {
 public:
  using CellList = absl::InlinedVector<OwnedCell, 4>;

  Row() = default;
  explicit Row(std::shared_ptr<const std::vector<std::string>> columns)
      : columns_(std::move(columns)) {}
  Row(std::shared_ptr<const std::vector<std::string>> columns, CellList cells)
      : columns_(std::move(columns)), cells_(std::move(cells)) {}
  template <typename Vec>
  requires std::same_as<std::remove_cvref_t<Vec>, std::vector<OwnedCell>>
  Row(std::shared_ptr<const std::vector<std::string>> columns, Vec&& cells)
      : columns_(std::move(columns)) {
    cells_.reserve(cells.size());
    for (auto& c : cells) {
      cells_.push_back(std::move(c));
    }
  }

  [[nodiscard]] size_t size() const noexcept { return cells_.size(); }
  [[nodiscard]] bool empty() const noexcept { return cells_.empty(); }
  [[nodiscard]] bool IsNull(size_t index) const noexcept {
    return index >= cells_.size() ||
           cells_[index].kind == ReadContext::CellKind::kNull;
  }

  template <typename T>
  requires Readable<T>
  absl::StatusOr<T> Get(size_t index) const {
    if (index >= cells_.size()) {
      return absl::OutOfRangeError("SQL row column index out of bounds");
    }
    const std::string_view name =
        (columns_ != nullptr && index < columns_->size())
            ? std::string_view((*columns_)[index])
            : std::string_view{};
    ReadContext ctx(index, name, cells_[index].AsCell());
    return ctx.Read<T>();
  }

  template <typename T>
  requires Readable<T>
  absl::StatusOr<T> Get(std::string_view column_name) const {
    if (columns_ == nullptr) {
      return absl::NotFoundError("SQL result has no column metadata");
    }
    std::optional<size_t> match;
    for (size_t i = 0; i < columns_->size(); ++i) {
      if ((*columns_)[i] == column_name) {
        if (match.has_value()) {
          return absl::InvalidArgumentError(
              "Ambiguous duplicate SQL column name");
        }
        match = i;
      }
    }
    if (!match.has_value()) {
      return absl::NotFoundError("SQL column name not found in result row");
    }
    return Get<T>(*match);
  }

  [[nodiscard]] const CellList& cells() const noexcept { return cells_; }
  [[nodiscard]] CellList& mutable_cells() noexcept { return cells_; }

 private:
  std::shared_ptr<const std::vector<std::string>> columns_{};
  CellList cells_{};
};

// Sentinel status returned from a RowCallback to stop streaming cleanly early.
absl::Status StopStreaming();
[[nodiscard]] bool IsStopStreaming(const absl::Status& status) noexcept;

using RowCallback = std::function<absl::Status(const RowView&)>;

struct ResultSet {
  std::shared_ptr<const std::vector<std::string>> columns{};
  std::vector<Row> rows{};
  int64_t affected_rows = 0;

  [[nodiscard]] size_t size() const noexcept { return rows.size(); }
  [[nodiscard]] bool empty() const noexcept { return rows.empty(); }
  [[nodiscard]] const Row& operator[](size_t i) const { return rows[i]; }
};

struct TxOptions {
  enum class Isolation : uint8_t {
    kReadCommitted = 0,
    kRepeatableRead = 1,
    kSerializable = 2,
  };
  // SQLite-specific lock acquisition mode (ignored on PostgreSQL).
  enum class SqliteMode : uint8_t {
    kDeferred = 0,
    kImmediate = 1,
    kExclusive = 2,
  };
  Isolation isolation = Isolation::kReadCommitted;
  bool read_only = false;
  SqliteMode sqlite_mode = SqliteMode::kImmediate;
};

struct QueryOptions {
  std::optional<absl::Duration> timeout{};
  size_t max_rows = 0;   // 0 = unlimited
  size_t max_bytes = 0;  // 0 = unlimited
  std::shared_ptr<std::atomic<bool>> cancel_flag{};
};

// Reusable prepared statement pinned to a connection or transaction.
// Rebinds parameters on every execution and enforces single-owner access.
class PreparedStatement {
 public:
  virtual ~PreparedStatement() = default;

  virtual absl::StatusOr<ResultSet> Query(
      std::span<const SqlValue> params, const QueryOptions& options = {}) = 0;
  virtual absl::StatusOr<int64_t> Execute(
      std::span<const SqlValue> params, const QueryOptions& options = {}) = 0;
  virtual absl::Status QueryRows(std::span<const SqlValue> params,
                                 RowCallback on_row,
                                 const QueryOptions& options = {}) = 0;
};

// Common trusted SQL execution interface implemented by SQLite connections,
// PostgreSQL pools/connections, and pinned transactions.
//
// Invariants:
// - Ordinary entry points accept ONLY TrustedSql, Query, or portable
//   relational specs (never raw std::string / std::string_view / const char*).
// - Intentional raw SQL execution is isolated behind ExecuteRaw/QueryRaw taking
//   ExplicitRawSql.
class Executor {
 public:
  virtual ~Executor() = default;

  [[nodiscard]] virtual Dialect GetDialect() const = 0;
  [[nodiscard]] virtual BackendCapabilities Capabilities() const = 0;
  [[nodiscard]] virtual ExecutionPolicy Policy() const {
    return ExecutionPolicy::kCompileTimeOnly;
  }

  // Trusted Query execution.
  virtual absl::StatusOr<ResultSet> Query(
      const class Query& query, const QueryOptions& options = {}) = 0;
  virtual absl::StatusOr<int64_t> Execute(
      const class Query& query, const QueryOptions& options = {}) = 0;
  virtual absl::Status QueryRows(const class Query& query, RowCallback on_row,
                                 const QueryOptions& options = {}) = 0;

  // TrustedSql convenience overloads (parameterless compile-time queries).
  absl::StatusOr<ResultSet> Query(TrustedSql sql,
                                  const QueryOptions& options = {}) {
    return Query(a11::sql::Query(sql), options);
  }
  absl::StatusOr<int64_t> Execute(TrustedSql sql,
                                  const QueryOptions& options = {}) {
    return Execute(a11::sql::Query(sql), options);
  }
  absl::Status QueryRows(TrustedSql sql, RowCallback on_row,
                         const QueryOptions& options = {}) {
    return QueryRows(a11::sql::Query(sql), std::move(on_row), options);
  }

  // Explicit single-row / optional-row helpers with consistent missing/multiple
  // row semantics across all engines.
  absl::StatusOr<Row> QueryOne(const class Query& query,
                               const QueryOptions& options = {});
  absl::StatusOr<std::optional<Row>> QueryOptional(
      const class Query& query, const QueryOptions& options = {});

  // Typed preparation API for repeated executions with rebinding.
  virtual absl::StatusOr<std::unique_ptr<PreparedStatement>> Prepare(
      const class Query& template_query);

  // Portable relational operation entry points.
  absl::StatusOr<ResultSet> Select(const SelectSpec& spec,
                                   const QueryOptions& options = {});
  absl::StatusOr<ResultSet> Insert(const InsertSpec& spec,
                                   const QueryOptions& options = {});
  absl::StatusOr<ResultSet> Update(const UpdateSpec& spec,
                                   const QueryOptions& options = {});
  absl::StatusOr<ResultSet> Delete(const DeleteSpec& spec,
                                   const QueryOptions& options = {});
  absl::Status ApplyMigration(const MigrationOp& op,
                              const QueryOptions& options = {});

  // Narrowly visible raw SQL escape hatch (disabled by default unless
  // explicitly enabled on the connection for SQL console / script tooling).
  virtual absl::StatusOr<ResultSet> QueryRaw(
      const ExplicitRawSql& raw, const QueryOptions& options = {});
  virtual absl::StatusOr<int64_t> ExecuteRaw(
      const ExplicitRawSql& raw, const QueryOptions& options = {});
};

// Pinned RAII transaction supporting Commit, Rollback, and named Savepoints.
// Automatically rolls back on destruction if still active.
class Transaction : public Executor {
 public:
  ~Transaction() override = default;

  virtual absl::Status Commit() = 0;
  virtual absl::Status Rollback() = 0;
  virtual absl::Status Savepoint(std::string_view name) = 0;
  virtual absl::Status ReleaseSavepoint(std::string_view name) = 0;
  virtual absl::Status RollbackToSavepoint(std::string_view name) = 0;
  [[nodiscard]] virtual bool active() const = 0;
};

// Top-level database handle / pool supporting transactions and health checks.
class Database : public Executor {
 public:
  ~Database() override = default;

  virtual absl::StatusOr<std::unique_ptr<Transaction>> Begin(
      TxOptions options = {}) = 0;
  virtual absl::Status Ping() = 0;
  virtual void Close() = 0;
};

}  // namespace a11::sql

#endif  // A11_SQL_DATABASE_H_
