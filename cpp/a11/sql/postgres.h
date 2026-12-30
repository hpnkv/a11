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

#ifndef A11_SQL_POSTGRES_H_
#define A11_SQL_POSTGRES_H_

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <list>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <absl/base/nullability.h>
#include <absl/base/thread_annotations.h>
#include <absl/container/flat_hash_map.h>
#include <absl/status/status.h>
#include <absl/status/status_macros.h>
#include <absl/status/statusor.h>

#include "a11/concurrency/future.h"
#include "a11/factory.h"
#include "a11/sql/bind.h"
#include "a11/sql/database.h"
#include "a11/sql/identifier.h"
#include "a11/sql/query.h"
#include "a11/sql/read.h"
#include "a11/sql/relational.h"
#include "a11/sql/trusted_sql.h"
#include "a11/sql/value.h"
#include "thread/boost_primitives.h"

struct ssl_ctx_st;
struct ssl_st;

namespace a11::sql {

// Maps a raw PGWire v3 ErrorResponse ('E') payload to an absl::Status with
// SQLSTATE (`kSqlStatePayloadKey`) and structured `SqlErrorCategory` attached.
absl::Status MapPgErrorPayload(std::string_view payload);

// Concrete PostgreSQL backend-specific text array carrier (`text[]`, OID 1009).
// Bind with `EncodeFor<PostgresTag>(arr)` and read back via `row.Get<PgTextArray>(col)`.
struct PgTextArray {
  std::vector<std::string> elements{};

  PgTextArray() = default;
  explicit PgTextArray(std::vector<std::string> elems)
      : elements(std::move(elems)) {}

  [[nodiscard]] bool operator==(const PgTextArray& other) const noexcept {
    return elements == other.elements;
  }
};

template <>
struct BackendEncoder<PostgresTag, PgTextArray> {
  static absl::Status Encode(BackendParamWriter& writer,
                             const PgTextArray& arr);
};

template <>
struct Reader<PgTextArray> {
  static absl::StatusOr<PgTextArray> Read(ReadContext& ctx);
};

// PostgreSQL-specific relational expression extensions lowered through the
// open `Expr::Extension` hook (keeping core `Expr::Node` dialect-neutral).
inline std::shared_ptr<const Expr> PgFtsMatchExpr(
    std::string ts_config, std::vector<std::shared_ptr<const Expr>> columns,
    std::string query_text) {
  return Expr::Extension(
      "pg.fts_match", {BackendFeature::kPgFullTextSearch},
      [cfg = std::move(ts_config), cols = std::move(columns),
       qtext = std::move(query_text)](ExprEmitContext& ctx) -> absl::Status {
        using namespace a11::sql::literals;
        if (cols.empty()) {
          return absl::InvalidArgumentError(
              "PgFtsMatchExpr requires at least one column");
        }
        ABSL_RETURN_IF_ERROR(ctx.EmitSql("(to_tsvector("_sql));
        ABSL_RETURN_IF_ERROR(ctx.EmitValue(SqlValue::Text(cfg)));
        ABSL_RETURN_IF_ERROR(ctx.EmitSql(", "_sql));
        for (size_t i = 0; i < cols.size(); ++i) {
          if (i > 0) {
            ABSL_RETURN_IF_ERROR(ctx.EmitSql(" || ' ' || "_sql));
          }
          ABSL_RETURN_IF_ERROR(ctx.EmitExpr(cols[i]));
        }
        ABSL_RETURN_IF_ERROR(ctx.EmitSql(") @@ to_tsquery("_sql));
        ABSL_RETURN_IF_ERROR(ctx.EmitValue(SqlValue::Text(cfg)));
        ABSL_RETURN_IF_ERROR(ctx.EmitSql(", "_sql));
        ABSL_RETURN_IF_ERROR(ctx.EmitValue(SqlValue::Text(qtext)));
        return ctx.EmitSql("))"_sql);
      },
      Dialect::kPostgres);
}

inline std::shared_ptr<const Expr> PgJsonbContainsExpr(
    std::shared_ptr<const Expr> lhs, std::string json_text) {
  return Expr::Extension(
      "pg.jsonb_contains", {BackendFeature::kPgJsonbOperators},
      [left = std::move(lhs),
       json = std::move(json_text)](ExprEmitContext& ctx) -> absl::Status {
        using namespace a11::sql::literals;
        ABSL_RETURN_IF_ERROR(ctx.EmitSql("("_sql));
        ABSL_RETURN_IF_ERROR(ctx.EmitExpr(left));
        ABSL_RETURN_IF_ERROR(ctx.EmitSql(" @> "_sql));
        ABSL_RETURN_IF_ERROR(ctx.EmitValue(SqlValue::Json(json)));
        return ctx.EmitSql("::jsonb)"_sql);
      },
      Dialect::kPostgres);
}

enum class PgCopyFormat : uint8_t {
  // Selects CSV when the payload contains commas without tabs, else text/TSV.
  kAuto = 0,
  // PostgreSQL default text/TSV format (tab-delimited).
  kText = 1,
  // PostgreSQL CSV format (comma-delimited).
  kCsv = 2,
};

struct PostgresOptions {
  std::string host = "127.0.0.1";
  uint16_t port = 5432;
  std::string user = "postgres";
  std::string password{};
  std::string database = "postgres";
  std::string schema{};
  std::string application_name = "a11-sql";
  // "", "disable", "prefer", "require", "verify-ca", "verify-full"
  std::string ssl_mode{};
  int connect_timeout_ms = 10000;
  int io_timeout_ms = 10000;
  size_t pool_size = 6;
  size_t max_pipeline_depth = 16;
  // Number of independent libuv event-loop shards:
  // - 0: auto-scale to min(pool_size, hardware_concurrency) dedicated shards.
  // - >1: min(pool_size, io_loops) independent dedicated event-loop shards
  //       (automatically runs dedicated per-shard loops regardless of
  //       `use_shared_uv_loop`).
  // - 1: single loop honoring `use_shared_uv_loop`.
  size_t io_loops = 1;
  bool use_shared_uv_loop = true;
  size_t statement_cache_capacity = 256;
  ExecutionPolicy policy = ExecutionPolicy::kCompileTimeOnly;
  std::shared_ptr<const ApprovedCatalogue> catalogue{};
  bool allow_explicit_raw_sql = false;
};

class PostgresConnection;
class PostgresPool;
class PostgresTransaction;

// Typed PostgreSQL-only extension view over a live PostgresPool, active
// PostgresTransaction, or open PostgresConnection. Non-copyable and
// non-movable so it cannot escape its owning pool/transaction lifetime.
class PostgresExtension final {
 public:
  PostgresExtension(const PostgresExtension&) = delete;
  PostgresExtension& operator=(const PostgresExtension&) = delete;
  PostgresExtension(PostgresExtension&&) = delete;
  PostgresExtension& operator=(PostgresExtension&&) = delete;

  // Session-level advisory locks.
  absl::Status AdvisoryLock(int64_t key, const QueryOptions& options = {});
  absl::StatusOr<bool> TryAdvisoryLock(int64_t key,
                                       const QueryOptions& options = {});
  absl::StatusOr<bool> AdvisoryUnlock(int64_t key,
                                      const QueryOptions& options = {});

  // Transaction-scoped advisory locks (requires an active PostgresTransaction).
  absl::Status AdvisoryXactLock(int64_t key, const QueryOptions& options = {});
  absl::StatusOr<bool> TryAdvisoryXactLock(int64_t key,
                                           const QueryOptions& options = {});

  // Bulk load via PGWire v3 `COPY <table> [(columns...)] FROM STDIN`
  // (`'G'` / `'d'` / `'c'`). Validates table and column identifiers via
  // `Identifier::Create` and returns the number of rows copied.
  absl::StatusOr<int64_t> CopyFromStdin(
      std::string_view table_name, std::span<const std::string_view> columns,
      std::string_view csv_or_tsv_payload,
      PgCopyFormat format = PgCopyFormat::kAuto,
      const QueryOptions& options = {});

 private:
  friend class PostgresPool;
  friend class PostgresTransaction;
  friend class PostgresConnection;

  explicit PostgresExtension(PostgresPool* absl_nonnull pool) : pool_(pool) {}
  explicit PostgresExtension(PostgresTransaction* absl_nonnull tx) : tx_(tx) {}
  explicit PostgresExtension(PostgresConnection* absl_nonnull conn)
      : conn_(conn) {}

  PostgresPool* absl_nullable pool_ = nullptr;
  PostgresTransaction* absl_nullable tx_ = nullptr;
  PostgresConnection* absl_nullable conn_ = nullptr;
};

// Standalone synchronous PostgreSQL Wire Protocol v3 connection supporting TLS,
// SCRAM-SHA-256, MD5, cleartext auth, Extended Query Protocol with bounded LRU
// prepared statement cache, out-of-band CancelRequest, and COPY FROM STDIN.
class PostgresConnection final {
 public:
  using Factory = a11::Factory<PostgresConnection>;

  explicit PostgresConnection(PostgresOptions options);
  ~PostgresConnection();

  PostgresConnection(const PostgresConnection&) = delete;
  PostgresConnection& operator=(const PostgresConnection&) = delete;

  absl::Status Connect();
  void Close();
  [[nodiscard]] bool IsOpen() const noexcept { return fd_ >= 0; }
  [[nodiscard]] Dialect GetDialect() const noexcept {
    return Dialect::kPostgres;
  }
  [[nodiscard]] BackendCapabilities Capabilities() const {
    return capabilities_;
  }
  [[nodiscard]] ExecutionPolicy Policy() const noexcept {
    return options_.policy;
  }
  [[nodiscard]] int32_t backend_pid() const noexcept { return backend_pid_; }

  absl::StatusOr<ResultSet> Query(const class Query& query,
                                  const QueryOptions& options = {});
  absl::StatusOr<ResultSet> Query(TrustedSql sql,
                                  const QueryOptions& options = {}) {
    return Query(a11::sql::Query(sql), options);
  }
  absl::StatusOr<int64_t> Execute(const class Query& query,
                                  const QueryOptions& options = {});
  absl::StatusOr<int64_t> Execute(TrustedSql sql,
                                  const QueryOptions& options = {}) {
    return Execute(a11::sql::Query(sql), options);
  }
  absl::Status QueryRows(const class Query& query, RowCallback on_row,
                         const QueryOptions& options = {});
  absl::Status QueryRows(TrustedSql sql, RowCallback on_row,
                         const QueryOptions& options = {}) {
    return QueryRows(a11::sql::Query(sql), std::move(on_row), options);
  }
  absl::StatusOr<ResultSet> QueryRaw(const ExplicitRawSql& raw,
                                     const QueryOptions& options = {});
  absl::StatusOr<int64_t> ExecuteRaw(const ExplicitRawSql& raw,
                                     const QueryOptions& options = {});

  // Sends an out-of-band PGWire CancelRequest (80877102) for this backend.
  absl::Status CancelRunningQuery() const;

  [[nodiscard]] PostgresExtension Extension() {
    return PostgresExtension(this);
  }

 private:
  friend class PostgresExtension;

  struct BackendMessageView {
    char type = 0;
    std::string_view payload{};
  };

  struct StmtCacheKey {
    std::string sql{};
    std::vector<uint32_t> param_oids{};

    bool operator==(const StmtCacheKey& other) const noexcept {
      return sql == other.sql && param_oids == other.param_oids;
    }

    template <typename H>
    friend H AbslHashValue(H h, const StmtCacheKey& k) {
      return H::combine(std::move(h), k.sql, k.param_oids);
    }
  };

  struct CachedStmtEntry {
    StmtCacheKey key{};
    std::string name{};
    std::shared_ptr<const std::vector<std::string>> columns{};
    std::vector<uint16_t> result_formats{};
    bool has_binary_result = false;
  };

  struct EncodedParam {
    uint32_t type_oid = 0;
    int16_t wire_format = 0;
    bool is_null = false;
    std::string payload{};
    std::shared_ptr<const std::string> shared_payload{};

    [[nodiscard]] std::string_view payload_view() const noexcept {
      if (shared_payload != nullptr) {
        return *shared_payload;
      }
      return payload;
    }
  };

  absl::Status NegotiateTls();
  absl::Status Authenticate();
  absl::Status HandleScramSha256();
  absl::Status WriteAll(std::string_view data,
                        const QueryOptions* absl_nullable opts,
                        bool* absl_nullable cancel_sent);
  absl::Status FillBuffer(const QueryOptions* absl_nullable opts,
                          bool* absl_nullable cancel_sent);
  absl::Status EnsureBuffered(size_t n, const QueryOptions* absl_nullable opts,
                              bool* absl_nullable cancel_sent);
  absl::StatusOr<BackendMessageView> ReadMessageView(
      const QueryOptions* absl_nullable opts, bool* absl_nullable cancel_sent);
  absl::Status RunExtended(const std::string& sql,
                           const std::vector<EncodedParam>& params,
                           RowCallback on_row,
                           ResultSet* absl_nullable result_out,
                           int64_t* absl_nullable affected_out,
                           const QueryOptions& options);
  absl::Status RunSimple(const std::string& sql,
                         ResultSet* absl_nullable result_out,
                         int64_t* absl_nullable affected_out,
                         const QueryOptions& options);
  absl::StatusOr<int64_t> RunCopyIn(const std::string& copy_sql,
                                    std::string_view payload,
                                    const QueryOptions& options);

  PostgresOptions options_;
  BackendCapabilities capabilities_ = BackendCapabilities::DefaultPostgres();
  int fd_ = -1;
  int32_t backend_pid_ = 0;
  int32_t backend_secret_ = 0;
  ssl_ctx_st* absl_nullable ssl_ctx_ = nullptr;
  ssl_st* absl_nullable ssl_ = nullptr;
  std::string write_buf_{};
  std::string read_buf_{};
  size_t read_pos_ = 0;
  std::list<CachedStmtEntry> stmt_lru_{};
  absl::flat_hash_map<StmtCacheKey, std::list<CachedStmtEntry>::iterator>
      stmt_map_{};
  uint64_t next_stmt_id_ = 1;
};

// Pinned RAII PostgreSQL transaction holding one exclusively leased connection
// inside PostgresPool's async libuv engine. Automatically rolls back and
// releases the connection on destruction if still active.
class PostgresTransaction final : public Transaction {
 public:
  ~PostgresTransaction() override;

  PostgresTransaction(const PostgresTransaction&) = delete;
  PostgresTransaction& operator=(const PostgresTransaction&) = delete;

  [[nodiscard]] Dialect GetDialect() const override {
    return Dialect::kPostgres;
  }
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

  // Access PostgreSQL-exclusive extensions pinned to this active transaction.
  [[nodiscard]] PostgresExtension Extension() {
    return PostgresExtension(this);
  }

 private:
  friend class PostgresPool;
  friend class PostgresExtension;
  friend class PostgresPreparedStmtImpl;

  PostgresTransaction(PostgresPool* absl_nonnull pool, size_t shard_idx,
                      uint64_t conn_id);

  absl::Status ExecuteControlSql(std::string sql,
                                 const QueryOptions& options = {});
  absl::StatusOr<int64_t> RunCopyIn(std::string copy_sql,
                                    std::string_view payload,
                                    const QueryOptions& options);
  void ReleaseConnection();

  PostgresPool* absl_nullable pool_ = nullptr;
  size_t shard_idx_ = 0;
  uint64_t conn_id_ = 0;
  bool active_ = false;
  bool healthy_ = true;
  std::shared_ptr<std::atomic<bool>> alive_ =
      std::make_shared<std::atomic<bool>>(true);
};

// Fiber-safe, event-driven, pipelined PostgreSQL connection pool built on
// native PGWire v3 over libuv (shared a11::uv::UvExecutor or dedicated
// io_loops shards). Implements a11::sql::Database & Executor.
class PostgresPool final : public Database {
 public:
  using Factory = a11::Factory<PostgresPool>;

  explicit PostgresPool(PostgresOptions options);
  ~PostgresPool() override;

  PostgresPool(const PostgresPool&) = delete;
  PostgresPool& operator=(const PostgresPool&) = delete;

  [[nodiscard]] Dialect GetDialect() const override {
    return Dialect::kPostgres;
  }
  [[nodiscard]] BackendCapabilities Capabilities() const override;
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
  absl::StatusOr<std::unique_ptr<PostgresTransaction>> BeginPostgres(
      TxOptions options = {});

  absl::Status Ping() override;
  void Close() override;

  // Non-blocking async Future APIs for parallel fan-out.
  a11::Future<ResultSet> QueryAsync(const class Query& query,
                                    const QueryOptions& options = {});
  a11::Future<ResultSet> QueryAsync(TrustedSql sql,
                                    const QueryOptions& options = {}) {
    return QueryAsync(a11::sql::Query(sql), options);
  }
  a11::Future<int64_t> ExecuteAsync(const class Query& query,
                                    const QueryOptions& options = {});
  a11::Future<int64_t> ExecuteAsync(TrustedSql sql,
                                    const QueryOptions& options = {}) {
    return ExecuteAsync(a11::sql::Query(sql), options);
  }
  a11::Future<a11::Unit> QueryRowsAsync(const class Query& query,
                                        RowCallback on_row,
                                        const QueryOptions& options = {});
  a11::Future<a11::Unit> QueryRowsAsync(TrustedSql sql, RowCallback on_row,
                                        const QueryOptions& options = {}) {
    return QueryRowsAsync(a11::sql::Query(sql), std::move(on_row), options);
  }
  a11::Future<a11::Unit> PingAsync();

  // Asynchronously warms up to `count` connections across shards so initial
  // traffic bursts do not pay TLS + SCRAM-SHA-256 handshake latency.
  void Prewarm(size_t count = 4);

  [[nodiscard]] size_t shard_count() const noexcept { return shards_.size(); }
  [[nodiscard]] size_t pool_size() const noexcept { return options_.pool_size; }

  [[nodiscard]] PostgresExtension Extension() {
    return PostgresExtension(this);
  }

 private:
  friend class PostgresTransaction;
  friend class PostgresExtension;
  friend class PostgresPreparedStmtImpl;

  struct SharedCapabilities;
  struct WireParam;
  struct Engine;

  size_t PickShard();
  absl::StatusOr<ResultSet> QueryRenderedOnConn(
      size_t shard_idx, uint64_t conn_id, std::string sql,
      std::vector<WireParam> params, bool use_simple_query,
      const QueryOptions& options);
  absl::Status QueryRowsRenderedOnConn(size_t shard_idx, uint64_t conn_id,
                                       std::string sql,
                                       std::vector<WireParam> params,
                                       RowCallback on_row,
                                       const QueryOptions& options);
  absl::StatusOr<int64_t> CopyInOnConn(size_t shard_idx, uint64_t conn_id,
                                       std::string copy_sql,
                                       std::string_view payload,
                                       const QueryOptions& options);
  void ReleaseTxConn(size_t shard_idx, uint64_t conn_id, bool healthy);

  PostgresOptions options_;
  std::shared_ptr<SharedCapabilities> shared_caps_;
  std::shared_ptr<std::atomic<bool>> alive_ =
      std::make_shared<std::atomic<bool>>(true);
  std::vector<std::shared_ptr<Engine>> shards_;
  size_t pool_salt_ = 0;
};

}  // namespace a11::sql

#endif  // A11_SQL_POSTGRES_H_
