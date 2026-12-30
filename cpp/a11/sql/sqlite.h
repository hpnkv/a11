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

#ifndef A11_SQL_SQLITE_H_
#define A11_SQL_SQLITE_H_

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <list>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <absl/base/nullability.h>
#include <absl/container/flat_hash_map.h>
#include <absl/status/status.h>
#include <absl/status/status_macros.h>
#include <absl/status/statusor.h>
#include <absl/time/time.h>

#include "a11/factory.h"
#include "a11/sql/database.h"
#include "a11/sql/identifier.h"
#include "a11/sql/query.h"
#include "a11/sql/relational.h"
#include "a11/sql/value.h"

struct sqlite3;
struct sqlite3_stmt;
struct sqlite3_blob;

namespace a11::sql {

enum class SqliteSynchronous : uint8_t {
  kOff = 0,
  kNormal = 1,
  kFull = 2,
};

enum class SqliteCheckpointMode : uint8_t {
  kPassive = 0,
  kFull = 1,
  kRestart = 2,
  kTruncate = 3,
};

struct SqliteCheckpointResult {
  int log_frames = 0;
  int checkpointed_frames = 0;
};

struct SqliteOptions {
  // File path, ":memory:", or SQLite URI (when uri = true).
  std::string path = ":memory:";
  bool read_only = false;
  bool create_if_missing = true;
  bool uri = false;
  bool wal_mode = true;
  SqliteSynchronous synchronous = SqliteSynchronous::kNormal;
  // Enforced on every opened connection by default so FK constraints match
  // PostgreSQL semantics.
  bool foreign_keys = true;
  bool temp_store_memory = false;
  bool auto_vacuum_incremental = false;
  int64_t page_size = 0;   // 0 = default
  int64_t cache_size = 0;  // 0 = default; negative = KiB
  absl::Duration busy_retry_budget = absl::Seconds(10);
  size_t statement_cache_capacity = 128;
  int max_sql_length = 1024 * 1024;
  int max_blob_length = 64 * 1024 * 1024;
  std::string vfs_name{};
  ExecutionPolicy policy = ExecutionPolicy::kCompileTimeOnly;
  std::shared_ptr<const ApprovedCatalogue> catalogue{};
  bool allow_explicit_raw_sql = false;
};

struct SqliteChangeHooks {
  // Called on COMMIT; returning non-OK aborts the commit.
  std::function<absl::Status()> on_commit{};
  // Called on ROLLBACK.
  std::function<void()> on_rollback{};
  // Called on row insert/update/delete: (op: 18=insert, 23=update, 9=delete,
  // table_name, rowid).
  std::function<void(int, std::string_view, int64_t)> on_update{};
};

class SqliteConnection;

// Checked SQLite incremental blob I/O handle (sqlite3_blob) pinned to a live
// SqliteConnection. Cannot outlive its owning connection; automatically closes
// on destruction or connection teardown.
class SqliteBlob final {
 public:
  SqliteBlob() = default;
  ~SqliteBlob();

  SqliteBlob(const SqliteBlob&) = delete;
  SqliteBlob& operator=(const SqliteBlob&) = delete;
  SqliteBlob(SqliteBlob&& other) noexcept;
  SqliteBlob& operator=(SqliteBlob&& other) noexcept;

  [[nodiscard]] bool is_open() const noexcept;
  [[nodiscard]] int64_t size() const noexcept;

  absl::Status Read(int64_t offset, std::span<std::byte> dst);
  absl::StatusOr<std::string> ReadBytes(int64_t offset, size_t length);
  absl::Status Write(int64_t offset, std::span<const std::byte> src);
  absl::Status WriteBytes(int64_t offset, std::string_view src);
  absl::Status Reopen(int64_t rowid);
  absl::Status Close();

 private:
  friend class SqliteExtension;
  SqliteBlob(std::weak_ptr<std::atomic<bool>> conn_alive,
             sqlite3_blob* absl_nonnull blob, int64_t size);

  std::weak_ptr<std::atomic<bool>> conn_alive_{};
  sqlite3_blob* absl_nullable blob_ = nullptr;
  int64_t size_ = 0;
};

// SQLite-specific relational expression extension for FTS5 MATCH queries.
// Registered through the open `Expr::Extension` hook so core `Expr::Node`
// stays free of backend-specific variant alternatives.
inline std::shared_ptr<const Expr> SqliteFts5MatchExpr(
    std::string table_name, std::string match_query) {
  return Expr::Extension(
      "sqlite.fts5_match", {BackendFeature::kSqliteFts5},
      [table = std::move(table_name),
       query = std::move(match_query)](ExprEmitContext& ctx) -> absl::Status {
        using namespace a11::sql::literals;
        ABSL_RETURN_IF_ERROR(ctx.EmitSql("("_sql));
        ABSL_RETURN_IF_ERROR(ctx.EmitIdentifier(table));
        ABSL_RETURN_IF_ERROR(ctx.EmitSql(" MATCH "_sql));
        ABSL_RETURN_IF_ERROR(ctx.EmitValue(SqlValue::Text(query)));
        return ctx.EmitSql(")"_sql);
      },
      Dialect::kSqlite);
}

// Typed SQLite-only extension view over an active SqliteConnection (valid both
// inside and outside an active SqliteTransaction). Never exposes raw sqlite3*
// handles or arbitrary string execution.
class SqliteExtension final {
 public:
  SqliteExtension(const SqliteExtension&) = delete;
  SqliteExtension& operator=(const SqliteExtension&) = delete;

  // Incremental BLOB I/O on main.<table_name>.<column_name> at <rowid>.
  absl::StatusOr<SqliteBlob> OpenBlob(std::string_view table_name,
                                      std::string_view column_name,
                                      int64_t rowid, bool read_write = false,
                                      std::string_view db_name = "main");

  // Typed PRAGMA controls (closed, validated pragma names + typed values).
  absl::Status SetUserVersion(int64_t version);
  absl::StatusOr<int64_t> QueryUserVersion();
  absl::StatusOr<int64_t> QueryDataVersion();
  absl::Status SetCacheSize(int64_t cache_size);
  absl::Status SetSynchronous(SqliteSynchronous mode);
  absl::StatusOr<std::string> QueryJournalMode();
  absl::StatusOr<SqliteCheckpointResult> WalCheckpoint(
      SqliteCheckpointMode mode = SqliteCheckpointMode::kTruncate);
  absl::Status IncrementalVacuum(int64_t pages = 64);
  absl::StatusOr<std::vector<std::string>> QuickCheck(int64_t max_errors = 1);

  // Typed FTS5 virtual table creation.
  absl::Status CreateFts5Table(std::string_view table_name,
                               std::span<const std::string_view> columns,
                               bool if_not_exists = true);

  // Registers commit/rollback/update hooks for storage engines like
  // SqliteChunkStore.
  absl::Status SetChangeHooks(SqliteChangeHooks hooks);
  void ClearChangeHooks();

  // Interrupts any currently executing SQLite statement on this connection.
  void Interrupt();

  // Resets all cached statements on this connection to release WAL snapshots.
  void ResetAllCachedStatements();

  // Returns the last inserted rowid on this connection.
  [[nodiscard]] int64_t LastInsertRowId() const;

 private:
  friend class SqliteConnection;
  friend class SqliteTransaction;
  explicit SqliteExtension(SqliteConnection* absl_nonnull conn);

  SqliteConnection* absl_nonnull conn_;
};

// Pinned RAII SQLite transaction supporting Commit, Rollback, Savepoints, and
// direct access to SqliteExtension on the same connection.
class SqliteTransaction final : public Transaction {
 public:
  ~SqliteTransaction() override;

  SqliteTransaction(const SqliteTransaction&) = delete;
  SqliteTransaction& operator=(const SqliteTransaction&) = delete;

  [[nodiscard]] Dialect GetDialect() const override { return Dialect::kSqlite; }
  [[nodiscard]] BackendCapabilities Capabilities() const override;
  [[nodiscard]] ExecutionPolicy Policy() const override;

  using Executor::Execute;
  using Executor::Query;
  using Executor::QueryRows;

  absl::StatusOr<ResultSet> Query(const class Query& query,
                                  const QueryOptions& options = {}) override;
  absl::StatusOr<int64_t> Execute(const class Query& query,
                                  const QueryOptions& options = {}) override;
  absl::Status QueryRows(const class Query& query, RowCallback on_row,
                         const QueryOptions& options = {}) override;
  absl::StatusOr<std::unique_ptr<PreparedStatement>> Prepare(
      const class Query& template_query) override;
  absl::StatusOr<ResultSet> QueryRaw(const ExplicitRawSql& raw,
                                     const QueryOptions& options = {}) override;
  absl::StatusOr<int64_t> ExecuteRaw(const ExplicitRawSql& raw,
                                     const QueryOptions& options = {}) override;

  absl::Status Commit() override;
  absl::Status Rollback() override;
  absl::Status Savepoint(std::string_view name) override;
  absl::Status ReleaseSavepoint(std::string_view name) override;
  absl::Status RollbackToSavepoint(std::string_view name) override;
  [[nodiscard]] bool active() const override { return active_; }

  // Access SQLite-exclusive extensions inside this active transaction.
  [[nodiscard]] SqliteExtension Extension();

 private:
  friend class SqliteConnection;
  explicit SqliteTransaction(SqliteConnection* absl_nonnull conn);

  SqliteConnection* absl_nullable conn_ = nullptr;
  bool active_ = false;
};

// Concrete single-connection SQLite database owner implementing a11::sql
// Database & Executor. Uses A11's vendored hidden-symbol SQLite 3.50.4.
// Thread-affinity: one caller at a time (pin to a worker thread or guard
// externally); usable synchronously with zero A11 scheduler/runtime overhead.
class SqliteConnection final : public Database {
 public:
  using Factory = a11::Factory<SqliteConnection>;

  ~SqliteConnection() override;

  SqliteConnection(const SqliteConnection&) = delete;
  SqliteConnection& operator=(const SqliteConnection&) = delete;

  [[nodiscard]] Dialect GetDialect() const override { return Dialect::kSqlite; }
  [[nodiscard]] BackendCapabilities Capabilities() const override {
    return capabilities_;
  }
  [[nodiscard]] ExecutionPolicy Policy() const override {
    return options_.policy;
  }

  using Executor::Execute;
  using Executor::Query;
  using Executor::QueryRows;

  absl::StatusOr<ResultSet> Query(const class Query& query,
                                  const QueryOptions& options = {}) override;
  absl::StatusOr<int64_t> Execute(const class Query& query,
                                  const QueryOptions& options = {}) override;
  absl::Status QueryRows(const class Query& query, RowCallback on_row,
                         const QueryOptions& options = {}) override;
  absl::StatusOr<std::unique_ptr<PreparedStatement>> Prepare(
      const class Query& template_query) override;
  absl::StatusOr<ResultSet> QueryRaw(const ExplicitRawSql& raw,
                                     const QueryOptions& options = {}) override;
  absl::StatusOr<int64_t> ExecuteRaw(const ExplicitRawSql& raw,
                                     const QueryOptions& options = {}) override;

  absl::StatusOr<std::unique_ptr<Transaction>> Begin(
      TxOptions options = {}) override;
  absl::StatusOr<std::unique_ptr<SqliteTransaction>> BeginSqlite(
      TxOptions options = {});

  absl::Status Ping() override;
  void Close() override;

  [[nodiscard]] bool is_open() const noexcept { return db_ != nullptr; }
  [[nodiscard]] bool in_transaction() const noexcept;
  [[nodiscard]] SqliteExtension Extension();

 private:
  friend class a11::Factory<SqliteConnection>;
  friend class SqliteTransaction;
  friend class SqliteExtension;
  friend class SqlitePreparedStmtImpl;

  explicit SqliteConnection(SqliteOptions options);
  absl::Status Initialize();

  struct CacheKeyView {
    std::string_view sql;
    ExecutionPolicy policy = ExecutionPolicy::kCompileTimeOnly;
    Provenance provenance = Provenance::kCompileTime;
  };

  struct CacheKey {
    std::string sql;
    ExecutionPolicy policy = ExecutionPolicy::kCompileTimeOnly;
    Provenance provenance = Provenance::kCompileTime;

    bool operator==(const CacheKey& other) const noexcept {
      return policy == other.policy && provenance == other.provenance &&
             sql == other.sql;
    }

    template <typename H>
    friend H AbslHashValue(H h, const CacheKey& k) {
      return H::combine(std::move(h), std::string_view(k.sql), k.policy,
                        k.provenance);
    }
  };

  struct CacheKeyHash {
    using is_transparent = void;
    size_t operator()(const CacheKey& k) const noexcept {
      return absl::HashOf(std::string_view(k.sql), k.policy, k.provenance);
    }
    size_t operator()(const CacheKeyView& k) const noexcept {
      return absl::HashOf(k.sql, k.policy, k.provenance);
    }
  };

  struct CacheKeyEq {
    using is_transparent = void;
    bool operator()(const CacheKey& a, const CacheKey& b) const noexcept {
      return a.policy == b.policy && a.provenance == b.provenance &&
             a.sql == b.sql;
    }
    bool operator()(const CacheKey& a, const CacheKeyView& b) const noexcept {
      return a.policy == b.policy && a.provenance == b.provenance &&
             a.sql == b.sql;
    }
    bool operator()(const CacheKeyView& a, const CacheKey& b) const noexcept {
      return a.policy == b.policy && a.provenance == b.provenance &&
             a.sql == b.sql;
    }
  };

  struct CachedStmt {
    CacheKey key;
    sqlite3_stmt* absl_nullable stmt = nullptr;
    int param_count = 0;
    std::shared_ptr<const std::vector<std::string>> columns{};
  };

  struct PreparedHandle {
    sqlite3_stmt* absl_nonnull stmt;
    int param_count = 0;
    std::shared_ptr<const std::vector<std::string>> columns{};
    bool owned = false;
  };

  absl::StatusOr<PreparedHandle> PrepareCached(std::string_view sql,
                                               ExecutionPolicy policy,
                                               Provenance provenance);
  absl::Status ExecuteControlSql(std::string_view sql);
  absl::Status ExecuteCachedControlStmt(
      sqlite3_stmt* absl_nullable* absl_nonnull slot, std::string_view sql);
  absl::Status RunPreparedQueryPtrs(
      sqlite3_stmt* absl_nonnull stmt, int expected_params,
      const std::shared_ptr<const std::vector<std::string>>& cached_cols,
      std::span<const SqlValue* const> params, RowCallback on_row,
      const QueryOptions& options, int64_t* absl_nullable affected_out);
  absl::Status RunPreparedMaterializePtrs(
      sqlite3_stmt* absl_nonnull stmt, int expected_params,
      const std::shared_ptr<const std::vector<std::string>>& cached_cols,
      std::span<const SqlValue* const> params, const QueryOptions& options,
      ResultSet* absl_nonnull out);
  absl::Status CheckOpen() const;
  absl::Status MapSqliteError(int rc, std::string_view context) const;
  void EvictStatementCache();
  void ResetAllCachedStatements();

  static int CommitHookTrampoline(void* absl_nullable arg);
  static void RollbackHookTrampoline(void* absl_nullable arg);
  static void UpdateHookTrampoline(void* absl_nullable arg, int op,
                                   const char* absl_nullable db_name,
                                   const char* absl_nullable table_name,
                                   int64_t rowid);

  SqliteOptions options_;
  BackendCapabilities capabilities_ = BackendCapabilities::DefaultSqlite();
  sqlite3* absl_nullable db_ = nullptr;
  std::shared_ptr<std::atomic<bool>> alive_ =
      std::make_shared<std::atomic<bool>>(false);
  bool active_tx_ = false;
  bool busy_executing_ = false;

  // Reusable per-connection scratch buffers (single-owner affinity) to avoid
  // heap allocations on hot ad-hoc Query/Execute paths.
  std::string render_buf_{};
  absl::InlinedVector<const SqlValue*, 16> param_ptrs_buf_{};

  // Pre-prepared transaction control statements.
  sqlite3_stmt* absl_nullable begin_deferred_stmt_ = nullptr;
  sqlite3_stmt* absl_nullable begin_immediate_stmt_ = nullptr;
  sqlite3_stmt* absl_nullable begin_exclusive_stmt_ = nullptr;
  sqlite3_stmt* absl_nullable commit_stmt_ = nullptr;
  sqlite3_stmt* absl_nullable rollback_stmt_ = nullptr;

  std::list<CachedStmt> stmt_lru_{};
  absl::flat_hash_map<CacheKey, std::list<CachedStmt>::iterator, CacheKeyHash,
                      CacheKeyEq>
      stmt_map_{};
  SqliteChangeHooks hooks_{};
};

}  // namespace a11::sql

#endif  // A11_SQL_SQLITE_H_
