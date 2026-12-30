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

#include "a11/sql/sqlite.h"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <absl/cleanup/cleanup.h>
#include <absl/status/status.h>
#include <absl/status/status_macros.h>
#include <absl/strings/cord.h>
#include <absl/strings/str_cat.h>
#include <absl/time/clock.h>
#include <sqlite3.h>

namespace a11::sql {
namespace {

// Ensures sqlite3_initialize() is invoked once process-wide (required when
// compiled with SQLITE_OMIT_AUTOINIT).
absl::Status EnsureSqliteInitialized() {
  static const int kInitRc = sqlite3_initialize();
  if (kInitRc != SQLITE_OK) {
    return absl::InternalError(
        absl::StrCat("sqlite3_initialize failed: ", sqlite3_errstr(kInitRc)));
  }
  return absl::OkStatus();
}

// Verifies the remainder of a prepared SQLite statement contains only
// whitespace or SQL comments (single-statement enforcement).
bool IsTailEmptyOrComment(const char* absl_nullable tail) {
  if (tail == nullptr) {
    return true;
  }
  const unsigned char* p = reinterpret_cast<const unsigned char*>(tail);
  while (*p != '\0') {
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n' || *p == ';') {
      ++p;
    }
    if (*p == '\0') {
      return true;
    }
    if (p[0] == '-' && p[1] == '-') {
      p += 2;
      while (*p != '\0' && *p != '\n') {
        ++p;
      }
      continue;
    }
    if (p[0] == '/' && p[1] == '*') {
      p += 2;
      while (*p != '\0' && !(p[0] == '*' && p[1] == '/')) {
        ++p;
      }
      if (*p == '\0') {
        return false;
      }
      p += 2;
      continue;
    }
    return false;
  }
  return true;
}

bool IsBusyCode(int rc) noexcept {
  const int primary = rc & 0xFF;
  return primary == SQLITE_BUSY || primary == SQLITE_LOCKED;
}

absl::Status MapSqliteCode(sqlite3* absl_nullable db, int rc,
                           std::string_view context) {
  const int ext = db != nullptr ? sqlite3_extended_errcode(db) : rc;
  const int primary = ext & 0xFF;
  // Never echo user-bound parameter values; sqlite3_errstr / sanitized errmsg.
  const char* err_text = sqlite3_errstr(ext);
  std::string msg =
      absl::StrCat("SQLite ", context, " failed (code=", ext, "): ",
                   err_text != nullptr ? err_text : "unknown error");

  absl::Status st;
  SqlErrorCategory cat = SqlErrorCategory::kNone;
  std::string_view sqlstate{};

  switch (ext) {
    case SQLITE_CONSTRAINT_UNIQUE:
    case SQLITE_CONSTRAINT_PRIMARYKEY:
      st = absl::AlreadyExistsError(msg);
      cat = SqlErrorCategory::kUniqueViolation;
      sqlstate = "23505";
      break;
    case SQLITE_CONSTRAINT_FOREIGNKEY:
      st = absl::FailedPreconditionError(msg);
      cat = SqlErrorCategory::kForeignKeyViolation;
      sqlstate = "23503";
      break;
    case SQLITE_CONSTRAINT_NOTNULL:
      st = absl::InvalidArgumentError(msg);
      cat = SqlErrorCategory::kNotNullViolation;
      sqlstate = "23502";
      break;
    case SQLITE_CONSTRAINT_CHECK:
      st = absl::InvalidArgumentError(msg);
      cat = SqlErrorCategory::kCheckViolation;
      sqlstate = "23514";
      break;
    default:
      switch (primary) {
        case SQLITE_BUSY:
        case SQLITE_LOCKED:
          st = absl::AbortedError(msg);
          cat = SqlErrorCategory::kBusyOrLocked;
          sqlstate = "40001";
          break;
        case SQLITE_INTERRUPT:
          st = absl::CancelledError(msg);
          cat = SqlErrorCategory::kCancelled;
          sqlstate = "57014";
          break;
        case SQLITE_READONLY:
        case SQLITE_PERM:
        case SQLITE_AUTH:
          st = absl::PermissionDeniedError(msg);
          break;
        case SQLITE_TOOBIG:
        case SQLITE_FULL:
        case SQLITE_NOMEM:
          st = absl::ResourceExhaustedError(msg);
          break;
        case SQLITE_CONSTRAINT:
          st = absl::FailedPreconditionError(msg);
          break;
        case SQLITE_RANGE:
        case SQLITE_MISUSE:
        case SQLITE_ERROR:
          st = absl::InvalidArgumentError(msg);
          break;
        default:
          st = absl::InternalError(msg);
          break;
      }
      break;
  }

  st.SetPayload(kSqliteExtendedCodePayloadKey,
                absl::Cord(absl::StrCat(ext)));
  if (!sqlstate.empty()) {
    st.SetPayload(kSqlStatePayloadKey, absl::Cord(sqlstate));
  }
  if (cat != SqlErrorCategory::kNone) {
    AttachSqlErrorCategory(&st, cat);
  }
  return st;
}

absl::Status BindOneSqliteParam(sqlite3* absl_nonnull db,
                                sqlite3_stmt* absl_nonnull stmt, int idx,
                                const SqlValue& val,
                                bool* absl_nonnull has_pointer_param) {
  int rc = SQLITE_OK;
  if (std::holds_alternative<std::monostate>(val.data)) {
    rc = sqlite3_bind_null(stmt, idx);
  } else if (std::holds_alternative<bool>(val.data)) {
    rc = sqlite3_bind_int64(stmt, idx, std::get<bool>(val.data) ? 1 : 0);
  } else if (std::holds_alternative<int64_t>(val.data)) {
    rc = sqlite3_bind_int64(stmt, idx, std::get<int64_t>(val.data));
  } else if (std::holds_alternative<double>(val.data)) {
    rc = sqlite3_bind_double(stmt, idx, std::get<double>(val.data));
  } else if (std::holds_alternative<std::string>(val.data)) {
    *has_pointer_param = true;
    const auto& s = std::get<std::string>(val.data);
    // Preserve zero-length non-NULL text by always passing a non-null pointer.
    const char* ptr = s.empty() ? "" : s.data();
    rc = sqlite3_bind_text64(stmt, idx, ptr, static_cast<sqlite3_uint64>(s.size()),
                             SQLITE_STATIC, SQLITE_UTF8);
  } else if (std::holds_alternative<BlobData>(val.data)) {
    *has_pointer_param = true;
    const std::string_view v = std::get<BlobData>(val.data).view();
    // Preserve zero-length non-NULL blob by passing a non-null pointer.
    const void* ptr = v.empty() ? static_cast<const void*>("") : v.data();
    rc = sqlite3_bind_blob64(stmt, idx, ptr,
                             static_cast<sqlite3_uint64>(v.size()),
                             SQLITE_STATIC);
  } else if (std::holds_alternative<UuidData>(val.data)) {
    *has_pointer_param = true;
    const auto& s = std::get<UuidData>(val.data).canonical;
    rc = sqlite3_bind_text64(stmt, idx, s.data(),
                             static_cast<sqlite3_uint64>(s.size()),
                             SQLITE_STATIC, SQLITE_UTF8);
  } else if (std::holds_alternative<TimestampMicrosData>(val.data)) {
    rc = sqlite3_bind_int64(stmt, idx,
                            std::get<TimestampMicrosData>(val.data).micros);
  } else if (std::holds_alternative<JsonData>(val.data)) {
    *has_pointer_param = true;
    const auto& s = std::get<JsonData>(val.data).text;
    const char* ptr = s.empty() ? "" : s.data();
    rc = sqlite3_bind_text64(stmt, idx, ptr,
                             static_cast<sqlite3_uint64>(s.size()),
                             SQLITE_STATIC, SQLITE_UTF8);
  } else if (const auto* be = val.AsBackendEncoded()) {
    if (be->target_dialect != Dialect::kSqlite) {
      return absl::FailedPreconditionError(
          "BackendEncodedParam targets non-SQLite dialect");
    }
    if (be->is_null) {
      rc = sqlite3_bind_null(stmt, idx);
    } else if (be->wire_format == 1) {
      *has_pointer_param = true;
      const void* ptr = be->payload.empty() ? static_cast<const void*>("")
                                            : be->payload.data();
      rc = sqlite3_bind_blob64(stmt, idx, ptr,
                               static_cast<sqlite3_uint64>(be->payload.size()),
                               SQLITE_STATIC);
    } else {
      *has_pointer_param = true;
      const char* ptr = be->payload.empty() ? "" : be->payload.data();
      rc = sqlite3_bind_text64(stmt, idx, ptr,
                               static_cast<sqlite3_uint64>(be->payload.size()),
                               SQLITE_STATIC, SQLITE_UTF8);
    }
  }
  if (rc != SQLITE_OK) {
    return MapSqliteCode(db, rc, absl::StrCat("bind param ", idx));
  }
  return absl::OkStatus();
}

std::shared_ptr<const std::vector<std::string>> CaptureStmtColumns(
    sqlite3_stmt* absl_nonnull stmt) {
  const int col_count = sqlite3_column_count(stmt);
  if (col_count <= 0) {
    return nullptr;
  }
  auto cols = std::make_shared<std::vector<std::string>>();
  cols->reserve(static_cast<size_t>(col_count));
  for (int c = 0; c < col_count; ++c) {
    const char* cname = sqlite3_column_name(stmt, c);
    cols->emplace_back(cname != nullptr ? cname : "");
  }
  return cols;
}

struct ProgressContext {
  std::optional<absl::Time> deadline{};
  std::atomic<bool>* absl_nullable cancel_flag = nullptr;
  bool timed_out = false;
  bool cancelled = false;
};

int ProgressCallback(void* absl_nullable arg) {
  auto* ctx = static_cast<ProgressContext*>(arg);
  if (ctx == nullptr) {
    return 0;
  }
  if (ctx->cancel_flag != nullptr &&
      ctx->cancel_flag->load(std::memory_order_acquire)) {
    ctx->cancelled = true;
    return 1;
  }
  if (ctx->deadline.has_value() && absl::Now() >= *ctx->deadline) {
    ctx->timed_out = true;
    return 1;
  }
  return 0;
}

}  // namespace

// ---- SqliteBlob ----

SqliteBlob::SqliteBlob(std::weak_ptr<std::atomic<bool>> conn_alive,
                       sqlite3_blob* absl_nonnull blob, int64_t size)
    : conn_alive_(std::move(conn_alive)), blob_(blob), size_(size) {}

SqliteBlob::~SqliteBlob() { (void)Close(); }

SqliteBlob::SqliteBlob(SqliteBlob&& other) noexcept
    : conn_alive_(std::move(other.conn_alive_)),
      blob_(std::exchange(other.blob_, nullptr)),
      size_(std::exchange(other.size_, 0)) {}

SqliteBlob& SqliteBlob::operator=(SqliteBlob&& other) noexcept {
  if (this != &other) {
    (void)Close();
    conn_alive_ = std::move(other.conn_alive_);
    blob_ = std::exchange(other.blob_, nullptr);
    size_ = std::exchange(other.size_, 0);
  }
  return *this;
}

bool SqliteBlob::is_open() const noexcept {
  auto alive = conn_alive_.lock();
  return blob_ != nullptr && alive != nullptr &&
         alive->load(std::memory_order_acquire);
}

int64_t SqliteBlob::size() const noexcept { return size_; }

absl::Status SqliteBlob::Read(int64_t offset, std::span<std::byte> dst) {
  if (!is_open()) {
    return absl::FailedPreconditionError(
        "SQLite blob handle is closed or owning connection was destroyed");
  }
  if (offset < 0 || offset > size_ ||
      dst.size() > static_cast<size_t>(size_ - offset) ||
      dst.size() > static_cast<size_t>(std::numeric_limits<int>::max())) {
    return absl::OutOfRangeError("SQLite blob read range out of bounds");
  }
  if (dst.empty()) {
    return absl::OkStatus();
  }
  const int rc = sqlite3_blob_read(blob_, dst.data(), static_cast<int>(dst.size()),
                                   static_cast<int>(offset));
  if (rc != SQLITE_OK) {
    return MapSqliteCode(nullptr, rc, "blob_read");
  }
  return absl::OkStatus();
}

absl::StatusOr<std::string> SqliteBlob::ReadBytes(int64_t offset,
                                                  size_t length) {
  std::string out(length, '\0');
  ABSL_RETURN_IF_ERROR(
      Read(offset, std::span<std::byte>(reinterpret_cast<std::byte*>(out.data()),
                                        out.size())));
  return out;
}

absl::Status SqliteBlob::Write(int64_t offset, std::span<const std::byte> src) {
  if (!is_open()) {
    return absl::FailedPreconditionError(
        "SQLite blob handle is closed or owning connection was destroyed");
  }
  if (offset < 0 || offset > size_ ||
      src.size() > static_cast<size_t>(size_ - offset) ||
      src.size() > static_cast<size_t>(std::numeric_limits<int>::max())) {
    return absl::OutOfRangeError("SQLite blob write range out of bounds");
  }
  if (src.empty()) {
    return absl::OkStatus();
  }
  const int rc = sqlite3_blob_write(
      blob_, src.data(), static_cast<int>(src.size()), static_cast<int>(offset));
  if (rc != SQLITE_OK) {
    return MapSqliteCode(nullptr, rc, "blob_write");
  }
  return absl::OkStatus();
}

absl::Status SqliteBlob::WriteBytes(int64_t offset, std::string_view src) {
  return Write(offset,
               std::span<const std::byte>(
                   reinterpret_cast<const std::byte*>(src.data()), src.size()));
}

absl::Status SqliteBlob::Reopen(int64_t rowid) {
  if (!is_open()) {
    return absl::FailedPreconditionError(
        "SQLite blob handle is closed or owning connection was destroyed");
  }
  const int rc = sqlite3_blob_reopen(blob_, rowid);
  if (rc != SQLITE_OK) {
    return MapSqliteCode(nullptr, rc, "blob_reopen");
  }
  size_ = sqlite3_blob_bytes(blob_);
  return absl::OkStatus();
}

absl::Status SqliteBlob::Close() {
  if (blob_ == nullptr) {
    return absl::OkStatus();
  }
  auto alive = conn_alive_.lock();
  sqlite3_blob* handle = std::exchange(blob_, nullptr);
  size_ = 0;
  if (alive == nullptr || !alive->load(std::memory_order_acquire)) {
    return absl::OkStatus();
  }
  const int rc = sqlite3_blob_close(handle);
  if (rc != SQLITE_OK) {
    return MapSqliteCode(nullptr, rc, "blob_close");
  }
  return absl::OkStatus();
}

// ---- SqliteExtension ----

SqliteExtension::SqliteExtension(SqliteConnection* absl_nonnull conn)
    : conn_(conn) {}

absl::StatusOr<SqliteBlob> SqliteExtension::OpenBlob(
    std::string_view table_name, std::string_view column_name, int64_t rowid,
    bool read_write, std::string_view db_name) {
  ABSL_RETURN_IF_ERROR(conn_->CheckOpen());
  ABSL_ASSIGN_OR_RETURN(auto tbl_id, Identifier::Create(table_name));
  ABSL_ASSIGN_OR_RETURN(auto col_id, Identifier::Create(column_name));
  ABSL_ASSIGN_OR_RETURN(auto db_id, Identifier::Create(db_name));
  sqlite3_blob* blob = nullptr;
  const int rc = sqlite3_blob_open(conn_->db_, db_id.name().c_str(),
                                   tbl_id.name().c_str(), col_id.name().c_str(),
                                   rowid, read_write ? 1 : 0, &blob);
  if (rc != SQLITE_OK || blob == nullptr) {
    return conn_->MapSqliteError(rc, "blob_open");
  }
  return SqliteBlob(conn_->alive_, blob, sqlite3_blob_bytes(blob));
}

absl::Status SqliteExtension::SetUserVersion(int64_t version) {
  return conn_->ExecuteControlSql(absl::StrCat("PRAGMA user_version = ", version));
}

absl::StatusOr<int64_t> SqliteExtension::QueryUserVersion() {
  ABSL_ASSIGN_OR_RETURN(auto row,
                        conn_->QueryOne(Query(TrustedSql::From<"PRAGMA user_version">())));
  return row.Get<int64_t>(0);
}

absl::StatusOr<int64_t> SqliteExtension::QueryDataVersion() {
  ABSL_ASSIGN_OR_RETURN(auto row,
                        conn_->QueryOne(Query(TrustedSql::From<"PRAGMA data_version">())));
  return row.Get<int64_t>(0);
}

absl::Status SqliteExtension::SetCacheSize(int64_t cache_size) {
  return conn_->ExecuteControlSql(
      absl::StrCat("PRAGMA cache_size = ", cache_size));
}

absl::Status SqliteExtension::SetSynchronous(SqliteSynchronous mode) {
  switch (mode) {
    case SqliteSynchronous::kOff:
      return conn_->ExecuteControlSql("PRAGMA synchronous = OFF");
    case SqliteSynchronous::kNormal:
      return conn_->ExecuteControlSql("PRAGMA synchronous = NORMAL");
    case SqliteSynchronous::kFull:
      return conn_->ExecuteControlSql("PRAGMA synchronous = FULL");
  }
  return absl::InvalidArgumentError("Invalid SqliteSynchronous mode");
}

absl::StatusOr<std::string> SqliteExtension::QueryJournalMode() {
  ABSL_ASSIGN_OR_RETURN(auto row,
                        conn_->QueryOne(Query(TrustedSql::From<"PRAGMA journal_mode">())));
  return row.Get<std::string>(0);
}

absl::StatusOr<SqliteCheckpointResult> SqliteExtension::WalCheckpoint(
    SqliteCheckpointMode mode) {
  ABSL_RETURN_IF_ERROR(conn_->CheckOpen());
  int c_mode = SQLITE_CHECKPOINT_TRUNCATE;
  switch (mode) {
    case SqliteCheckpointMode::kPassive:
      c_mode = SQLITE_CHECKPOINT_PASSIVE;
      break;
    case SqliteCheckpointMode::kFull:
      c_mode = SQLITE_CHECKPOINT_FULL;
      break;
    case SqliteCheckpointMode::kRestart:
      c_mode = SQLITE_CHECKPOINT_RESTART;
      break;
    case SqliteCheckpointMode::kTruncate:
      c_mode = SQLITE_CHECKPOINT_TRUNCATE;
      break;
  }
  int log = 0;
  int ckpt = 0;
  const int rc = sqlite3_wal_checkpoint_v2(conn_->db_, "main", c_mode, &log, &ckpt);
  if (rc != SQLITE_OK) {
    return conn_->MapSqliteError(rc, "wal_checkpoint_v2");
  }
  return SqliteCheckpointResult{.log_frames = log, .checkpointed_frames = ckpt};
}

absl::Status SqliteExtension::IncrementalVacuum(int64_t pages) {
  if (pages <= 0) {
    return absl::InvalidArgumentError("IncrementalVacuum pages must be > 0");
  }
  return conn_->ExecuteControlSql(
      absl::StrCat("PRAGMA incremental_vacuum(", pages, ")"));
}

absl::StatusOr<std::vector<std::string>> SqliteExtension::QuickCheck(
    int64_t max_errors) {
  if (max_errors <= 0) {
    return absl::InvalidArgumentError("QuickCheck max_errors must be > 0");
  }
  ABSL_RETURN_IF_ERROR(conn_->CheckOpen());
  const std::string sql = absl::StrCat("PRAGMA quick_check(", max_errors, ")");
  ABSL_ASSIGN_OR_RETURN(
      auto handle,
      conn_->PrepareCached(sql, ExecutionPolicy::kCompileTimeOnly,
                           Provenance::kCompileTime));
  absl::Cleanup fin = [&] {
    if (handle.owned) {
      sqlite3_finalize(handle.stmt);
    }
  };
  std::vector<std::string> results;
  ABSL_RETURN_IF_ERROR(conn_->RunPreparedQueryPtrs(
      handle.stmt, handle.param_count, handle.columns, {},
      [&results](const RowView& row) -> absl::Status {
        ABSL_ASSIGN_OR_RETURN(std::string line, row.Get<std::string>(0));
        results.push_back(std::move(line));
        return absl::OkStatus();
      },
      {}, nullptr));
  return results;
}

absl::Status SqliteExtension::CreateFts5Table(
    std::string_view table_name, std::span<const std::string_view> columns,
    bool if_not_exists) {
  if (columns.empty()) {
    return absl::InvalidArgumentError("FTS5 table requires at least one column");
  }
  ABSL_ASSIGN_OR_RETURN(auto tbl_id, Identifier::Create(table_name));
  Query q;
  ABSL_RETURN_IF_ERROR(q.Append(
      if_not_exists ? TrustedSql::From<"CREATE VIRTUAL TABLE IF NOT EXISTS ">()
                    : TrustedSql::From<"CREATE VIRTUAL TABLE ">(),
      std::move(tbl_id), TrustedSql::From<" USING fts5(">()));
  for (size_t i = 0; i < columns.size(); ++i) {
    if (i > 0) {
      ABSL_RETURN_IF_ERROR(q.Append(TrustedSql::From<", ">()));
    }
    ABSL_ASSIGN_OR_RETURN(auto col_id, Identifier::Create(columns[i]));
    ABSL_RETURN_IF_ERROR(q.Append(std::move(col_id)));
  }
  ABSL_RETURN_IF_ERROR(q.Append(TrustedSql::From<")">()));
  q.RequireFeature(BackendFeature::kSqliteFts5);
  return conn_->Execute(q).status();
}

absl::Status SqliteExtension::SetChangeHooks(SqliteChangeHooks hooks) {
  ABSL_RETURN_IF_ERROR(conn_->CheckOpen());
  conn_->hooks_ = std::move(hooks);
  sqlite3_commit_hook(
      conn_->db_,
      conn_->hooks_.on_commit ? &SqliteConnection::CommitHookTrampoline
                              : nullptr,
      conn_->hooks_.on_commit ? conn_ : nullptr);
  sqlite3_rollback_hook(
      conn_->db_,
      conn_->hooks_.on_rollback ? &SqliteConnection::RollbackHookTrampoline
                                : nullptr,
      conn_->hooks_.on_rollback ? conn_ : nullptr);
  sqlite3_update_hook(
      conn_->db_,
      conn_->hooks_.on_update ? &SqliteConnection::UpdateHookTrampoline
                              : nullptr,
      conn_->hooks_.on_update ? conn_ : nullptr);
  return absl::OkStatus();
}

void SqliteExtension::ClearChangeHooks() {
  if (conn_->db_ != nullptr) {
    sqlite3_commit_hook(conn_->db_, nullptr, nullptr);
    sqlite3_rollback_hook(conn_->db_, nullptr, nullptr);
    sqlite3_update_hook(conn_->db_, nullptr, nullptr);
  }
  conn_->hooks_ = {};
}

void SqliteExtension::Interrupt() {
  if (conn_->db_ != nullptr) {
    sqlite3_interrupt(conn_->db_);
  }
}

void SqliteExtension::ResetAllCachedStatements() {
  conn_->ResetAllCachedStatements();
}

int64_t SqliteExtension::LastInsertRowId() const {
  return conn_->db_ != nullptr ? sqlite3_last_insert_rowid(conn_->db_) : 0;
}

// ---- SqlitePreparedStmtImpl ----

class SqlitePreparedStmtImpl final : public PreparedStatement {
 public:
  SqlitePreparedStmtImpl(SqliteConnection* absl_nonnull conn,
                         std::weak_ptr<std::atomic<bool>> alive,
                         sqlite3_stmt* absl_nonnull stmt,
                         size_t expected_params,
                         std::shared_ptr<const std::vector<std::string>> cols)
      : conn_(conn),
        alive_(std::move(alive)),
        stmt_(stmt),
        expected_params_(expected_params),
        columns_(std::move(cols)) {}

  ~SqlitePreparedStmtImpl() override {
    if (stmt_ != nullptr) {
      auto alive = alive_.lock();
      if (alive != nullptr && alive->load(std::memory_order_acquire)) {
        sqlite3_finalize(stmt_);
      }
      stmt_ = nullptr;
    }
  }

  absl::StatusOr<ResultSet> Query(std::span<const SqlValue> params,
                                  const QueryOptions& options) override {
    ABSL_RETURN_IF_ERROR(Validate(params));
    absl::InlinedVector<const SqlValue*, 16> ptrs;
    ptrs.reserve(params.size());
    for (const SqlValue& v : params) {
      ptrs.push_back(&v);
    }
    ResultSet rs;
    ABSL_RETURN_IF_ERROR(conn_->RunPreparedMaterializePtrs(
        stmt_, static_cast<int>(expected_params_), columns_, ptrs, options,
        &rs));
    return rs;
  }

  absl::StatusOr<int64_t> Execute(std::span<const SqlValue> params,
                                  const QueryOptions& options) override {
    ABSL_RETURN_IF_ERROR(Validate(params));
    absl::InlinedVector<const SqlValue*, 16> ptrs;
    ptrs.reserve(params.size());
    for (const SqlValue& v : params) {
      ptrs.push_back(&v);
    }
    int64_t affected = 0;
    ABSL_RETURN_IF_ERROR(conn_->RunPreparedQueryPtrs(
        stmt_, static_cast<int>(expected_params_), columns_, ptrs, nullptr,
        options, &affected));
    return affected;
  }

  absl::Status QueryRows(std::span<const SqlValue> params, RowCallback on_row,
                         const QueryOptions& options) override {
    ABSL_RETURN_IF_ERROR(Validate(params));
    absl::InlinedVector<const SqlValue*, 16> ptrs;
    ptrs.reserve(params.size());
    for (const SqlValue& v : params) {
      ptrs.push_back(&v);
    }
    return conn_->RunPreparedQueryPtrs(
        stmt_, static_cast<int>(expected_params_), columns_, ptrs,
        std::move(on_row), options, nullptr);
  }

 private:
  absl::Status Validate(std::span<const SqlValue> params) const {
    auto alive = alive_.lock();
    if (stmt_ == nullptr || alive == nullptr ||
        !alive->load(std::memory_order_acquire)) {
      return absl::FailedPreconditionError(
          "SQLite prepared statement's owning connection is closed");
    }
    if (params.size() != expected_params_) {
      return absl::InvalidArgumentError(absl::StrCat(
          "SQLite prepared statement parameter count mismatch: expected ",
          expected_params_, ", got ", params.size()));
    }
    return absl::OkStatus();
  }

  SqliteConnection* absl_nonnull conn_;
  std::weak_ptr<std::atomic<bool>> alive_;
  sqlite3_stmt* absl_nullable stmt_ = nullptr;
  size_t expected_params_ = 0;
  std::shared_ptr<const std::vector<std::string>> columns_{};
};

// ---- SqliteTransaction ----

SqliteTransaction::SqliteTransaction(SqliteConnection* absl_nonnull conn)
    : conn_(conn), active_(true) {}

SqliteTransaction::~SqliteTransaction() {
  if (active_ && conn_ != nullptr) {
    (void)Rollback();
  }
}

BackendCapabilities SqliteTransaction::Capabilities() const {
  return conn_ != nullptr ? conn_->Capabilities()
                          : BackendCapabilities::DefaultSqlite();
}

ExecutionPolicy SqliteTransaction::Policy() const {
  return conn_ != nullptr ? conn_->Policy() : ExecutionPolicy::kCompileTimeOnly;
}

absl::StatusOr<ResultSet> SqliteTransaction::Query(
    const class Query& query, const QueryOptions& options) {
  if (!active_ || conn_ == nullptr) {
    return absl::FailedPreconditionError("SQLite transaction is not active");
  }
  return conn_->Query(query, options);
}

absl::StatusOr<int64_t> SqliteTransaction::Execute(
    const class Query& query, const QueryOptions& options) {
  if (!active_ || conn_ == nullptr) {
    return absl::FailedPreconditionError("SQLite transaction is not active");
  }
  return conn_->Execute(query, options);
}

absl::Status SqliteTransaction::QueryRows(const class Query& query,
                                          RowCallback on_row,
                                          const QueryOptions& options) {
  if (!active_ || conn_ == nullptr) {
    return absl::FailedPreconditionError("SQLite transaction is not active");
  }
  return conn_->QueryRows(query, std::move(on_row), options);
}

absl::StatusOr<std::unique_ptr<PreparedStatement>> SqliteTransaction::Prepare(
    const class Query& template_query) {
  if (!active_ || conn_ == nullptr) {
    return absl::FailedPreconditionError("SQLite transaction is not active");
  }
  return conn_->Prepare(template_query);
}

absl::StatusOr<ResultSet> SqliteTransaction::QueryRaw(
    const ExplicitRawSql& raw, const QueryOptions& options) {
  if (!active_ || conn_ == nullptr) {
    return absl::FailedPreconditionError("SQLite transaction is not active");
  }
  return conn_->QueryRaw(raw, options);
}

absl::StatusOr<int64_t> SqliteTransaction::ExecuteRaw(
    const ExplicitRawSql& raw, const QueryOptions& options) {
  if (!active_ || conn_ == nullptr) {
    return absl::FailedPreconditionError("SQLite transaction is not active");
  }
  return conn_->ExecuteRaw(raw, options);
}

absl::Status SqliteTransaction::Commit() {
  if (!active_ || conn_ == nullptr) {
    return absl::FailedPreconditionError("SQLite transaction is not active");
  }
  absl::Status st =
      conn_->ExecuteCachedControlStmt(&conn_->commit_stmt_, "COMMIT");
  if (!st.ok()) {
    // If COMMIT failed while transaction is still open, roll back cleanly.
    if (conn_->in_transaction()) {
      (void)conn_->ExecuteCachedControlStmt(&conn_->rollback_stmt_, "ROLLBACK");
    }
  }
  active_ = false;
  conn_->active_tx_ = false;
  return st;
}

absl::Status SqliteTransaction::Rollback() {
  if (!active_ || conn_ == nullptr) {
    return absl::OkStatus();
  }
  absl::Status st = absl::OkStatus();
  if (conn_->in_transaction()) {
    st = conn_->ExecuteCachedControlStmt(&conn_->rollback_stmt_, "ROLLBACK");
  }
  active_ = false;
  conn_->active_tx_ = false;
  return st;
}

absl::Status SqliteTransaction::Savepoint(std::string_view name) {
  if (!active_ || conn_ == nullptr) {
    return absl::FailedPreconditionError("SQLite transaction is not active");
  }
  ABSL_ASSIGN_OR_RETURN(auto id, Identifier::Create(name));
  return conn_->ExecuteControlSql(absl::StrCat("SAVEPOINT ", id.Quote()));
}

absl::Status SqliteTransaction::ReleaseSavepoint(std::string_view name) {
  if (!active_ || conn_ == nullptr) {
    return absl::FailedPreconditionError("SQLite transaction is not active");
  }
  ABSL_ASSIGN_OR_RETURN(auto id, Identifier::Create(name));
  return conn_->ExecuteControlSql(
      absl::StrCat("RELEASE SAVEPOINT ", id.Quote()));
}

absl::Status SqliteTransaction::RollbackToSavepoint(std::string_view name) {
  if (!active_ || conn_ == nullptr) {
    return absl::FailedPreconditionError("SQLite transaction is not active");
  }
  ABSL_ASSIGN_OR_RETURN(auto id, Identifier::Create(name));
  return conn_->ExecuteControlSql(
      absl::StrCat("ROLLBACK TO SAVEPOINT ", id.Quote()));
}

SqliteExtension SqliteTransaction::Extension() { return SqliteExtension(conn_); }

// ---- SqliteConnection ----

SqliteConnection::SqliteConnection(SqliteOptions options)
    : options_(std::move(options)) {}

SqliteConnection::~SqliteConnection() { Close(); }

absl::Status SqliteConnection::Initialize() {
  ABSL_RETURN_IF_ERROR(EnsureSqliteInitialized());

  int flags = SQLITE_OPEN_NOMUTEX;
  if (options_.read_only) {
    flags |= SQLITE_OPEN_READONLY;
  } else {
    flags |= SQLITE_OPEN_READWRITE;
    if (options_.create_if_missing) {
      flags |= SQLITE_OPEN_CREATE;
    }
  }
  if (options_.uri) {
    flags |= SQLITE_OPEN_URI;
  }
  const char* vfs =
      options_.vfs_name.empty() ? nullptr : options_.vfs_name.c_str();

  sqlite3* raw_db = nullptr;
  const int rc = sqlite3_open_v2(options_.path.c_str(), &raw_db, flags, vfs);
  if (rc != SQLITE_OK || raw_db == nullptr) {
    absl::Status err = MapSqliteCode(raw_db, rc, "open");
    if (raw_db != nullptr) {
      sqlite3_close_v2(raw_db);
    }
    return err;
  }
  db_ = raw_db;
  alive_->store(true, std::memory_order_release);

  sqlite3_extended_result_codes(db_, 1);
  if (options_.max_sql_length > 0) {
    sqlite3_limit(db_, SQLITE_LIMIT_SQL_LENGTH, options_.max_sql_length);
  }
  if (options_.max_blob_length > 0) {
    sqlite3_limit(db_, SQLITE_LIMIT_LENGTH, options_.max_blob_length);
  }

  // Use C++ busy retry loop rather than SQLite's internal sleep so
  // cancellation and deadlines remain responsive.
  ABSL_RETURN_IF_ERROR(ExecuteControlSql("PRAGMA busy_timeout = 0"));
  if (options_.page_size > 0 && !options_.read_only) {
    ABSL_RETURN_IF_ERROR(
        ExecuteControlSql(absl::StrCat("PRAGMA page_size = ", options_.page_size)));
  }
  if (options_.auto_vacuum_incremental && !options_.read_only) {
    ABSL_RETURN_IF_ERROR(ExecuteControlSql("PRAGMA auto_vacuum = INCREMENTAL"));
  }
  if (options_.temp_store_memory) {
    ABSL_RETURN_IF_ERROR(ExecuteControlSql("PRAGMA temp_store = MEMORY"));
  }
  if (options_.foreign_keys) {
    ABSL_RETURN_IF_ERROR(ExecuteControlSql("PRAGMA foreign_keys = ON"));
  }
  if (options_.wal_mode && !options_.read_only && options_.path != ":memory:") {
    ABSL_RETURN_IF_ERROR(ExecuteControlSql("PRAGMA journal_mode = WAL"));
  }
  if (!options_.read_only) {
    ABSL_RETURN_IF_ERROR(Extension().SetSynchronous(options_.synchronous));
  }
  if (options_.cache_size != 0) {
    ABSL_RETURN_IF_ERROR(Extension().SetCacheSize(options_.cache_size));
  }

  // Probe live capabilities from the opened SQLite instance.
  capabilities_ = BackendCapabilities::DefaultSqlite();
  capabilities_.engine_version = sqlite3_libversion();
  capabilities_.version_number = sqlite3_libversion_number();
  capabilities_.max_parameters = static_cast<size_t>(
      std::max(1, sqlite3_limit(db_, SQLITE_LIMIT_VARIABLE_NUMBER, -1)));
  capabilities_.foreign_keys_enforced = options_.foreign_keys;
  capabilities_.read_only = options_.read_only;
  capabilities_.sqlite_fts5 =
      sqlite3_compileoption_used("ENABLE_FTS5") ? SupportLevel::kNative
                                                : SupportLevel::kUnsupported;

  return absl::OkStatus();
}

void SqliteConnection::Close() {
  if (db_ == nullptr) {
    return;
  }
  alive_->store(false, std::memory_order_release);
  sqlite3_commit_hook(db_, nullptr, nullptr);
  sqlite3_rollback_hook(db_, nullptr, nullptr);
  sqlite3_update_hook(db_, nullptr, nullptr);
  EvictStatementCache();
  sqlite3_close_v2(db_);
  db_ = nullptr;
  active_tx_ = false;
}

bool SqliteConnection::in_transaction() const noexcept {
  return db_ != nullptr && sqlite3_get_autocommit(db_) == 0;
}

SqliteExtension SqliteConnection::Extension() { return SqliteExtension(this); }

absl::Status SqliteConnection::CheckOpen() const {
  if (db_ == nullptr) {
    return absl::FailedPreconditionError("SQLite connection is closed");
  }
  return absl::OkStatus();
}

absl::Status SqliteConnection::MapSqliteError(int rc,
                                              std::string_view context) const {
  return MapSqliteCode(db_, rc, context);
}

void SqliteConnection::EvictStatementCache() {
  for (auto& entry : stmt_lru_) {
    if (entry.stmt != nullptr) {
      sqlite3_finalize(entry.stmt);
      entry.stmt = nullptr;
    }
  }
  stmt_map_.clear();
  stmt_lru_.clear();
  for (sqlite3_stmt** slot : {&begin_deferred_stmt_, &begin_immediate_stmt_,
                              &begin_exclusive_stmt_, &commit_stmt_,
                              &rollback_stmt_}) {
    if (*slot != nullptr) {
      sqlite3_finalize(*slot);
      *slot = nullptr;
    }
  }
}

void SqliteConnection::ResetAllCachedStatements() {
  for (auto& entry : stmt_lru_) {
    if (entry.stmt != nullptr) {
      sqlite3_reset(entry.stmt);
      sqlite3_clear_bindings(entry.stmt);
    }
  }
}

absl::StatusOr<SqliteConnection::PreparedHandle> SqliteConnection::PrepareCached(
    std::string_view sql, ExecutionPolicy policy, Provenance provenance) {
  ABSL_RETURN_IF_ERROR(CheckOpen());
  const CacheKeyView view{.sql = sql, .policy = policy, .provenance = provenance};
  if (auto it = stmt_map_.find(view); it != stmt_map_.end()) {
    if (it->second != stmt_lru_.begin()) {
      stmt_lru_.splice(stmt_lru_.begin(), stmt_lru_, it->second);
    }
    CachedStmt& entry = *it->second;
    return PreparedHandle{
        .stmt = entry.stmt,
        .param_count = entry.param_count,
        .columns = entry.columns,
        .owned = false,
    };
  }

  sqlite3_stmt* stmt = nullptr;
  const char* tail = nullptr;
  std::optional<absl::Time> deadline;
  absl::Duration backoff = absl::Milliseconds(1);
  int rc = SQLITE_OK;
  for (;;) {
    rc = sqlite3_prepare_v3(db_, sql.data(), static_cast<int>(sql.size()),
                            SQLITE_PREPARE_PERSISTENT, &stmt, &tail);
    if (!IsBusyCode(rc)) {
      break;
    }
    if (!deadline.has_value()) {
      deadline = absl::Now() + options_.busy_retry_budget;
    }
    if (absl::Now() >= *deadline) {
      break;
    }
    std::this_thread::sleep_for(
        std::chrono::microseconds(absl::ToInt64Microseconds(backoff)));
    backoff = std::min(backoff * 2, absl::Milliseconds(50));
  }
  if (rc != SQLITE_OK || stmt == nullptr) {
    if (stmt != nullptr) {
      sqlite3_finalize(stmt);
    }
    return MapSqliteError(rc, "prepare");
  }
  if (!IsTailEmptyOrComment(tail)) {
    sqlite3_finalize(stmt);
    return absl::InvalidArgumentError(
        "SQLite single-statement query contains trailing SQL statements");
  }

  const int param_count = sqlite3_bind_parameter_count(stmt);
  auto cols = CaptureStmtColumns(stmt);

  if (options_.statement_cache_capacity > 0) {
    while (stmt_lru_.size() >= options_.statement_cache_capacity) {
      auto& victim = stmt_lru_.back();
      stmt_map_.erase(victim.key);
      if (victim.stmt != nullptr) {
        sqlite3_finalize(victim.stmt);
      }
      stmt_lru_.pop_back();
    }
    CacheKey key{.sql = std::string(sql), .policy = policy, .provenance = provenance};
    stmt_lru_.push_front(CachedStmt{
        .key = std::move(key),
        .stmt = stmt,
        .param_count = param_count,
        .columns = cols,
    });
    stmt_map_.emplace(stmt_lru_.front().key, stmt_lru_.begin());
    return PreparedHandle{
        .stmt = stmt,
        .param_count = param_count,
        .columns = std::move(cols),
        .owned = false,
    };
  }
  return PreparedHandle{
      .stmt = stmt,
      .param_count = param_count,
      .columns = std::move(cols),
      .owned = true,
  };
}

absl::Status SqliteConnection::ExecuteCachedControlStmt(
    sqlite3_stmt* absl_nullable* slot, std::string_view sql) {
  ABSL_RETURN_IF_ERROR(CheckOpen());
  if (*slot == nullptr) {
    const char* tail = nullptr;
    const int rc = sqlite3_prepare_v3(
        db_, sql.data(), static_cast<int>(sql.size()),
        SQLITE_PREPARE_PERSISTENT, slot, &tail);
    if (rc != SQLITE_OK || *slot == nullptr) {
      if (*slot != nullptr) {
        sqlite3_finalize(*slot);
        *slot = nullptr;
      }
      return MapSqliteError(rc, "control prepare");
    }
  }
  sqlite3_stmt* stmt = *slot;
  absl::Cleanup reset_stmt = [&] { sqlite3_reset(stmt); };
  std::optional<absl::Time> deadline;
  absl::Duration backoff = absl::Milliseconds(1);
  for (;;) {
    const int step_rc = sqlite3_step(stmt);
    if (step_rc == SQLITE_DONE) {
      return absl::OkStatus();
    }
    if (step_rc == SQLITE_ROW) {
      continue;
    }
    if (IsBusyCode(step_rc)) {
      if (!deadline.has_value()) {
        deadline = absl::Now() + options_.busy_retry_budget;
      }
      if (absl::Now() < *deadline) {
        sqlite3_reset(stmt);
        std::this_thread::sleep_for(
            std::chrono::microseconds(absl::ToInt64Microseconds(backoff)));
        backoff = std::min(backoff * 2, absl::Milliseconds(50));
        continue;
      }
    }
    return MapSqliteError(step_rc, "control step");
  }
}

absl::Status SqliteConnection::ExecuteControlSql(std::string_view sql) {
  ABSL_RETURN_IF_ERROR(CheckOpen());
  sqlite3_stmt* stmt = nullptr;
  const char* tail = nullptr;
  const int rc = sqlite3_prepare_v2(db_, sql.data(), static_cast<int>(sql.size()),
                                    &stmt, &tail);
  if (rc != SQLITE_OK || stmt == nullptr) {
    if (stmt != nullptr) {
      sqlite3_finalize(stmt);
    }
    return MapSqliteError(rc, "control prepare");
  }
  absl::Cleanup finalize_stmt = [&] { sqlite3_finalize(stmt); };
  if (!IsTailEmptyOrComment(tail)) {
    return absl::InvalidArgumentError(
        "SQLite control statement contains trailing SQL");
  }
  std::optional<absl::Time> deadline;
  absl::Duration backoff = absl::Milliseconds(1);
  for (;;) {
    const int step_rc = sqlite3_step(stmt);
    if (step_rc == SQLITE_ROW) {
      continue;
    }
    if (step_rc == SQLITE_DONE) {
      return absl::OkStatus();
    }
    if (IsBusyCode(step_rc)) {
      if (!deadline.has_value()) {
        deadline = absl::Now() + options_.busy_retry_budget;
      }
      if (absl::Now() < *deadline) {
        sqlite3_reset(stmt);
        std::this_thread::sleep_for(
            std::chrono::microseconds(absl::ToInt64Microseconds(backoff)));
        backoff = std::min(backoff * 2, absl::Milliseconds(50));
        continue;
      }
    }
    return MapSqliteError(step_rc, "control step");
  }
}

absl::Status SqliteConnection::RunPreparedQueryPtrs(
    sqlite3_stmt* absl_nonnull stmt, int expected_params,
    const std::shared_ptr<const std::vector<std::string>>& cached_cols,
    std::span<const SqlValue* const> params, RowCallback on_row,
    const QueryOptions& options, int64_t* absl_nullable affected_out) {
  ABSL_RETURN_IF_ERROR(CheckOpen());
  if (busy_executing_) {
    return absl::FailedPreconditionError(
        "Concurrent execution on one SQLite connection is forbidden");
  }
  busy_executing_ = true;
  bool installed_progress = false;
  bool has_pointer_param = false;
  absl::Cleanup clear_busy = [&] {
    busy_executing_ = false;
    if (installed_progress) {
      sqlite3_progress_handler(db_, 0, nullptr, nullptr);
    }
    sqlite3_reset(stmt);
    if (has_pointer_param) {
      sqlite3_clear_bindings(stmt);
    }
  };

  if (static_cast<size_t>(expected_params) != params.size()) {
    return absl::InvalidArgumentError(absl::StrCat(
        "SQLite bound parameter count mismatch: statement expects ",
        expected_params, " slots, got ", params.size()));
  }

  for (size_t i = 0; i < params.size(); ++i) {
    ABSL_RETURN_IF_ERROR(BindOneSqliteParam(
        db_, stmt, static_cast<int>(i + 1), *params[i], &has_pointer_param));
  }

  ProgressContext prog;
  if (options.timeout.has_value()) {
    prog.deadline = absl::Now() + *options.timeout;
  }
  if (options.cancel_flag != nullptr) {
    prog.cancel_flag = options.cancel_flag.get();
    if (prog.cancel_flag->load(std::memory_order_acquire)) {
      return absl::CancelledError("SQLite query cancelled before execution");
    }
  }
  if (prog.deadline.has_value() || prog.cancel_flag != nullptr) {
    sqlite3_progress_handler(db_, 1000, &ProgressCallback, &prog);
    installed_progress = true;
  }

  int col_count =
      cached_cols != nullptr ? static_cast<int>(cached_cols->size())
                             : sqlite3_column_count(stmt);
  std::span<const std::string> col_span;
  std::vector<std::string> fallback_col_names;
  if (on_row && col_count > 0) {
    if (cached_cols != nullptr) {
      col_span = *cached_cols;
    } else {
      fallback_col_names.reserve(static_cast<size_t>(col_count));
      for (int c = 0; c < col_count; ++c) {
        const char* cname = sqlite3_column_name(stmt, c);
        fallback_col_names.emplace_back(cname != nullptr ? cname : "");
      }
      col_span = fallback_col_names;
    }
  }
  absl::InlinedVector<ReadContext::Cell, 16> cells;
  if (on_row && col_count > 0) {
    cells.resize(static_cast<size_t>(col_count));
  }

  std::optional<absl::Time> busy_deadline;
  absl::Duration backoff = absl::Milliseconds(1);
  size_t rows_emitted = 0;
  size_t bytes_emitted = 0;

  for (;;) {
    const int rc = sqlite3_step(stmt);
    if (rc == SQLITE_ROW) {
      ++rows_emitted;
      if (options.max_rows > 0 && rows_emitted > options.max_rows) {
        return absl::ResourceExhaustedError(
            "SQLite query exceeded max_rows limit");
      }
      if (on_row) {
        if (rows_emitted == 1) {
          const int live_cols = sqlite3_column_count(stmt);
          if (live_cols != col_count) {
            col_count = live_cols;
            fallback_col_names.clear();
            fallback_col_names.reserve(static_cast<size_t>(col_count));
            for (int c = 0; c < col_count; ++c) {
              const char* cname = sqlite3_column_name(stmt, c);
              fallback_col_names.emplace_back(cname != nullptr ? cname : "");
            }
            col_span = fallback_col_names;
            cells.resize(static_cast<size_t>(col_count));
          }
        }
        for (int c = 0; c < col_count; ++c) {
          auto& cell = cells[static_cast<size_t>(c)];
          const int ctype = sqlite3_column_type(stmt, c);
          switch (ctype) {
            case SQLITE_NULL:
              cell.kind = ReadContext::CellKind::kNull;
              break;
            case SQLITE_INTEGER:
              cell.kind = ReadContext::CellKind::kInt64;
              cell.int_val = sqlite3_column_int64(stmt, c);
              break;
            case SQLITE_FLOAT:
              cell.kind = ReadContext::CellKind::kDouble;
              cell.double_val = sqlite3_column_double(stmt, c);
              break;
            case SQLITE_TEXT: {
              const auto* txt =
                  reinterpret_cast<const char*>(sqlite3_column_text(stmt, c));
              const int len = sqlite3_column_bytes(stmt, c);
              const size_t ulen = len > 0 ? static_cast<size_t>(len) : 0;
              bytes_emitted += ulen;
              cell.kind = ReadContext::CellKind::kText;
              cell.bytes = (txt != nullptr && ulen > 0)
                               ? std::string_view(txt, ulen)
                               : std::string_view("", 0);
              break;
            }
            case SQLITE_BLOB: {
              const auto* ptr =
                  static_cast<const char*>(sqlite3_column_blob(stmt, c));
              const int len = sqlite3_column_bytes(stmt, c);
              const size_t ulen = len > 0 ? static_cast<size_t>(len) : 0;
              bytes_emitted += ulen;
              cell.kind = ReadContext::CellKind::kBlob;
              cell.bytes = (ptr != nullptr && ulen > 0)
                               ? std::string_view(ptr, ulen)
                               : std::string_view("", 0);
              break;
            }
            default:
              cell.kind = ReadContext::CellKind::kNull;
              break;
          }
        }
        if (options.max_bytes > 0 && bytes_emitted > options.max_bytes) {
          return absl::ResourceExhaustedError(
              "SQLite query exceeded max_bytes limit");
        }
        RowView view(col_span, cells);
        absl::Status cb_st = on_row(view);
        if (!cb_st.ok()) {
          if (IsStopStreaming(cb_st)) {
            if (affected_out != nullptr) {
              *affected_out = sqlite3_changes64(db_);
            }
            return absl::OkStatus();
          }
          return cb_st;
        }
      }
      continue;
    }
    if (rc == SQLITE_DONE) {
      if (affected_out != nullptr) {
        *affected_out = sqlite3_changes64(db_);
      }
      return absl::OkStatus();
    }
    if (rc == SQLITE_INTERRUPT) {
      if (prog.timed_out) {
        return absl::DeadlineExceededError("SQLite query timed out");
      }
      return absl::CancelledError("SQLite query cancelled");
    }
    if (IsBusyCode(rc) && rows_emitted == 0 && !in_transaction()) {
      if (!busy_deadline.has_value()) {
        busy_deadline = absl::Now() + options_.busy_retry_budget;
      }
      if (absl::Now() < *busy_deadline) {
        if (prog.cancel_flag != nullptr &&
            prog.cancel_flag->load(std::memory_order_acquire)) {
          return absl::CancelledError("SQLite query cancelled");
        }
        sqlite3_reset(stmt);
        std::this_thread::sleep_for(
            std::chrono::microseconds(absl::ToInt64Microseconds(backoff)));
        backoff = std::min(backoff * 2, absl::Milliseconds(50));
        continue;
      }
    }
    return MapSqliteError(rc, "step");
  }
}

absl::Status SqliteConnection::RunPreparedMaterializePtrs(
    sqlite3_stmt* absl_nonnull stmt, int expected_params,
    const std::shared_ptr<const std::vector<std::string>>& cached_cols,
    std::span<const SqlValue* const> params, const QueryOptions& options,
    ResultSet* absl_nonnull out) {
  ABSL_RETURN_IF_ERROR(CheckOpen());
  if (busy_executing_) {
    return absl::FailedPreconditionError(
        "Concurrent execution on one SQLite connection is forbidden");
  }
  busy_executing_ = true;
  bool installed_progress = false;
  bool has_pointer_param = false;
  absl::Cleanup clear_busy = [&] {
    busy_executing_ = false;
    if (installed_progress) {
      sqlite3_progress_handler(db_, 0, nullptr, nullptr);
    }
    sqlite3_reset(stmt);
    if (has_pointer_param) {
      sqlite3_clear_bindings(stmt);
    }
  };

  if (static_cast<size_t>(expected_params) != params.size()) {
    return absl::InvalidArgumentError(absl::StrCat(
        "SQLite bound parameter count mismatch: statement expects ",
        expected_params, " slots, got ", params.size()));
  }

  for (size_t i = 0; i < params.size(); ++i) {
    ABSL_RETURN_IF_ERROR(BindOneSqliteParam(
        db_, stmt, static_cast<int>(i + 1), *params[i], &has_pointer_param));
  }

  ProgressContext prog;
  if (options.timeout.has_value()) {
    prog.deadline = absl::Now() + *options.timeout;
  }
  if (options.cancel_flag != nullptr) {
    prog.cancel_flag = options.cancel_flag.get();
    if (prog.cancel_flag->load(std::memory_order_acquire)) {
      return absl::CancelledError("SQLite query cancelled before execution");
    }
  }
  if (prog.deadline.has_value() || prog.cancel_flag != nullptr) {
    sqlite3_progress_handler(db_, 1000, &ProgressCallback, &prog);
    installed_progress = true;
  }

  int col_count =
      cached_cols != nullptr ? static_cast<int>(cached_cols->size())
                             : sqlite3_column_count(stmt);
  std::shared_ptr<const std::vector<std::string>> cols_ptr = cached_cols;
  if (cols_ptr == nullptr && col_count > 0) {
    cols_ptr = CaptureStmtColumns(stmt);
  }
  out->columns = cols_ptr;

  std::optional<absl::Time> busy_deadline;
  absl::Duration backoff = absl::Milliseconds(1);
  size_t rows_emitted = 0;
  size_t bytes_emitted = 0;

  for (;;) {
    const int rc = sqlite3_step(stmt);
    if (rc == SQLITE_ROW) {
      ++rows_emitted;
      if (options.max_rows > 0 && rows_emitted > options.max_rows) {
        return absl::ResourceExhaustedError(
            "SQLite query exceeded max_rows limit");
      }
      if (rows_emitted == 1) {
        const int live_cols = sqlite3_column_count(stmt);
        if (live_cols != col_count) {
          col_count = live_cols;
          cols_ptr = CaptureStmtColumns(stmt);
          out->columns = cols_ptr;
        }
      } else if (rows_emitted == 2) {
        out->rows.reserve(32);
      }
      Row& row = out->rows.emplace_back(cols_ptr);
      Row::CellList& owned = row.mutable_cells();
      owned.reserve(static_cast<size_t>(col_count));
      for (int c = 0; c < col_count; ++c) {
        OwnedCell& oc = owned.emplace_back();
        const int ctype = sqlite3_column_type(stmt, c);
        switch (ctype) {
          case SQLITE_NULL:
            oc.kind = ReadContext::CellKind::kNull;
            break;
          case SQLITE_INTEGER:
            oc.kind = ReadContext::CellKind::kInt64;
            oc.int_val = sqlite3_column_int64(stmt, c);
            break;
          case SQLITE_FLOAT:
            oc.kind = ReadContext::CellKind::kDouble;
            oc.double_val = sqlite3_column_double(stmt, c);
            break;
          case SQLITE_TEXT: {
            oc.kind = ReadContext::CellKind::kText;
            const auto* txt =
                reinterpret_cast<const char*>(sqlite3_column_text(stmt, c));
            const int len = sqlite3_column_bytes(stmt, c);
            if (txt != nullptr && len > 0) {
              const size_t ulen = static_cast<size_t>(len);
              bytes_emitted += ulen;
              oc.bytes.assign(txt, ulen);
            }
            break;
          }
          case SQLITE_BLOB: {
            oc.kind = ReadContext::CellKind::kBlob;
            const auto* ptr =
                static_cast<const char*>(sqlite3_column_blob(stmt, c));
            const int len = sqlite3_column_bytes(stmt, c);
            if (ptr != nullptr && len > 0) {
              const size_t ulen = static_cast<size_t>(len);
              bytes_emitted += ulen;
              oc.bytes.assign(ptr, ulen);
            }
            break;
          }
          default:
            oc.kind = ReadContext::CellKind::kNull;
            break;
        }
      }
      if (options.max_bytes > 0 && bytes_emitted > options.max_bytes) {
        return absl::ResourceExhaustedError(
            "SQLite query exceeded max_bytes limit");
      }
      continue;
    }
    if (rc == SQLITE_DONE) {
      out->affected_rows = sqlite3_changes64(db_);
      return absl::OkStatus();
    }
    if (rc == SQLITE_INTERRUPT) {
      if (prog.timed_out) {
        return absl::DeadlineExceededError("SQLite query timed out");
      }
      return absl::CancelledError("SQLite query cancelled");
    }
    if (IsBusyCode(rc) && rows_emitted == 0 && !in_transaction()) {
      if (!busy_deadline.has_value()) {
        busy_deadline = absl::Now() + options_.busy_retry_budget;
      }
      if (absl::Now() < *busy_deadline) {
        if (prog.cancel_flag != nullptr &&
            prog.cancel_flag->load(std::memory_order_acquire)) {
          return absl::CancelledError("SQLite query cancelled");
        }
        sqlite3_reset(stmt);
        std::this_thread::sleep_for(
            std::chrono::microseconds(absl::ToInt64Microseconds(backoff)));
        backoff = std::min(backoff * 2, absl::Milliseconds(50));
        continue;
      }
    }
    return MapSqliteError(rc, "step");
  }
}

absl::StatusOr<ResultSet> SqliteConnection::Query(
    const class Query& query, const QueryOptions& options) {
  ABSL_RETURN_IF_ERROR(CheckOpen());
  ABSL_RETURN_IF_ERROR(
      CheckExecutionPolicy(query, options_.policy, options_.catalogue.get()));
  ABSL_RETURN_IF_ERROR(query.RenderBorrowed(Dialect::kSqlite, &render_buf_,
                                            &param_ptrs_buf_, &capabilities_));
  ABSL_ASSIGN_OR_RETURN(
      auto handle,
      PrepareCached(render_buf_, options_.policy, query.provenance()));
  absl::Cleanup finalize_if_uncached = [&] {
    if (handle.owned) {
      sqlite3_finalize(handle.stmt);
    }
  };
  ResultSet rs;
  ABSL_RETURN_IF_ERROR(RunPreparedMaterializePtrs(
      handle.stmt, handle.param_count, handle.columns, param_ptrs_buf_, options,
      &rs));
  return rs;
}

absl::StatusOr<int64_t> SqliteConnection::Execute(
    const class Query& query, const QueryOptions& options) {
  ABSL_RETURN_IF_ERROR(CheckOpen());
  ABSL_RETURN_IF_ERROR(
      CheckExecutionPolicy(query, options_.policy, options_.catalogue.get()));
  ABSL_RETURN_IF_ERROR(query.RenderBorrowed(Dialect::kSqlite, &render_buf_,
                                            &param_ptrs_buf_, &capabilities_));
  ABSL_ASSIGN_OR_RETURN(
      auto handle,
      PrepareCached(render_buf_, options_.policy, query.provenance()));
  absl::Cleanup finalize_if_uncached = [&] {
    if (handle.owned) {
      sqlite3_finalize(handle.stmt);
    }
  };
  int64_t affected = 0;
  ABSL_RETURN_IF_ERROR(RunPreparedQueryPtrs(
      handle.stmt, handle.param_count, handle.columns, param_ptrs_buf_, nullptr,
      options, &affected));
  return affected;
}

absl::Status SqliteConnection::QueryRows(const class Query& query,
                                         RowCallback on_row,
                                         const QueryOptions& options) {
  ABSL_RETURN_IF_ERROR(CheckOpen());
  ABSL_RETURN_IF_ERROR(
      CheckExecutionPolicy(query, options_.policy, options_.catalogue.get()));
  ABSL_RETURN_IF_ERROR(query.RenderBorrowed(Dialect::kSqlite, &render_buf_,
                                            &param_ptrs_buf_, &capabilities_));
  ABSL_ASSIGN_OR_RETURN(
      auto handle,
      PrepareCached(render_buf_, options_.policy, query.provenance()));
  absl::Cleanup finalize_if_uncached = [&] {
    if (handle.owned) {
      sqlite3_finalize(handle.stmt);
    }
  };
  return RunPreparedQueryPtrs(handle.stmt, handle.param_count, handle.columns,
                              param_ptrs_buf_, std::move(on_row), options,
                              nullptr);
}

absl::StatusOr<std::unique_ptr<PreparedStatement>> SqliteConnection::Prepare(
    const class Query& template_query) {
  ABSL_RETURN_IF_ERROR(CheckOpen());
  ABSL_RETURN_IF_ERROR(CheckExecutionPolicy(template_query, options_.policy,
                                            options_.catalogue.get()));
  ABSL_RETURN_IF_ERROR(template_query.RenderBorrowed(
      Dialect::kSqlite, &render_buf_, &param_ptrs_buf_, &capabilities_));
  sqlite3_stmt* stmt = nullptr;
  const char* tail = nullptr;
  const int rc = sqlite3_prepare_v3(
      db_, render_buf_.data(), static_cast<int>(render_buf_.size()),
      SQLITE_PREPARE_PERSISTENT, &stmt, &tail);
  if (rc != SQLITE_OK || stmt == nullptr) {
    if (stmt != nullptr) {
      sqlite3_finalize(stmt);
    }
    return MapSqliteError(rc, "prepare");
  }
  if (!IsTailEmptyOrComment(tail)) {
    sqlite3_finalize(stmt);
    return absl::InvalidArgumentError(
        "SQLite prepared statement contains trailing SQL");
  }
  const int param_count = sqlite3_bind_parameter_count(stmt);
  if (static_cast<size_t>(param_count) != param_ptrs_buf_.size()) {
    sqlite3_finalize(stmt);
    return absl::InvalidArgumentError(
        "SQLite prepared statement parameter layout mismatch");
  }
  auto cols = CaptureStmtColumns(stmt);
  return std::make_unique<SqlitePreparedStmtImpl>(
      this, alive_, stmt, param_ptrs_buf_.size(), std::move(cols));
}

absl::StatusOr<ResultSet> SqliteConnection::QueryRaw(
    const ExplicitRawSql& raw, const QueryOptions& options) {
  if (!options_.allow_explicit_raw_sql) {
    return absl::PermissionDeniedError(
        "Explicit raw SQL is disabled on this SQLite connection");
  }
  ABSL_RETURN_IF_ERROR(CheckOpen());
  sqlite3_stmt* stmt = nullptr;
  const char* tail = nullptr;
  const int rc = sqlite3_prepare_v2(
      db_, raw.sql().data(), static_cast<int>(raw.sql().size()), &stmt, &tail);
  if (rc != SQLITE_OK || stmt == nullptr) {
    if (stmt != nullptr) {
      sqlite3_finalize(stmt);
    }
    return MapSqliteError(rc, "raw prepare");
  }
  absl::Cleanup fin = [&] { sqlite3_finalize(stmt); };
  if (!IsTailEmptyOrComment(tail)) {
    return absl::InvalidArgumentError(
        "QueryRaw supports a single SQL statement");
  }
  absl::InlinedVector<const SqlValue*, 16> ptrs;
  ptrs.reserve(raw.params().size());
  for (const SqlValue& v : raw.params()) {
    ptrs.push_back(&v);
  }
  ResultSet rs;
  auto cols = CaptureStmtColumns(stmt);
  ABSL_RETURN_IF_ERROR(RunPreparedMaterializePtrs(
      stmt, sqlite3_bind_parameter_count(stmt), cols, ptrs, options, &rs));
  return rs;
}

absl::StatusOr<int64_t> SqliteConnection::ExecuteRaw(
    const ExplicitRawSql& raw, const QueryOptions& options) {
  if (!options_.allow_explicit_raw_sql) {
    return absl::PermissionDeniedError(
        "Explicit raw SQL is disabled on this SQLite connection");
  }
  ABSL_RETURN_IF_ERROR(CheckOpen());
  if (!raw.params().empty()) {
    sqlite3_stmt* stmt = nullptr;
    const char* tail = nullptr;
    const int rc = sqlite3_prepare_v2(
        db_, raw.sql().data(), static_cast<int>(raw.sql().size()), &stmt, &tail);
    if (rc != SQLITE_OK || stmt == nullptr) {
      if (stmt != nullptr) {
        sqlite3_finalize(stmt);
      }
      return MapSqliteError(rc, "raw prepare");
    }
    absl::Cleanup fin = [&] { sqlite3_finalize(stmt); };
    if (!IsTailEmptyOrComment(tail)) {
      return absl::InvalidArgumentError(
          "Parameterized ExecuteRaw supports a single SQL statement");
    }
    absl::InlinedVector<const SqlValue*, 16> ptrs;
    ptrs.reserve(raw.params().size());
    for (const SqlValue& v : raw.params()) {
      ptrs.push_back(&v);
    }
    int64_t affected = 0;
    ABSL_RETURN_IF_ERROR(RunPreparedQueryPtrs(
        stmt, sqlite3_bind_parameter_count(stmt), nullptr, ptrs, nullptr,
        options, &affected));
    return affected;
  }
  // Intentional multi-statement script execution (parameterless).
  char* errmsg = nullptr;
  const int rc = sqlite3_exec(db_, raw.sql().c_str(), nullptr, nullptr, &errmsg);
  if (errmsg != nullptr) {
    sqlite3_free(errmsg);
  }
  if (rc != SQLITE_OK) {
    return MapSqliteError(rc, "raw script exec");
  }
  return sqlite3_changes64(db_);
}

absl::StatusOr<std::unique_ptr<SqliteTransaction>>
SqliteConnection::BeginSqlite(TxOptions options) {
  ABSL_RETURN_IF_ERROR(CheckOpen());
  if (active_tx_ || in_transaction()) {
    return absl::FailedPreconditionError(
        "SQLite connection already has an active transaction (use Savepoint "
        "for nested transactions)");
  }
  if (options.read_only ||
      options.sqlite_mode == TxOptions::SqliteMode::kDeferred) {
    ABSL_RETURN_IF_ERROR(
        ExecuteCachedControlStmt(&begin_deferred_stmt_, "BEGIN DEFERRED"));
  } else if (options.sqlite_mode == TxOptions::SqliteMode::kExclusive) {
    ABSL_RETURN_IF_ERROR(
        ExecuteCachedControlStmt(&begin_exclusive_stmt_, "BEGIN EXCLUSIVE"));
  } else {
    ABSL_RETURN_IF_ERROR(
        ExecuteCachedControlStmt(&begin_immediate_stmt_, "BEGIN IMMEDIATE"));
  }
  active_tx_ = true;
  return std::unique_ptr<SqliteTransaction>(new SqliteTransaction(this));
}

absl::StatusOr<std::unique_ptr<Transaction>> SqliteConnection::Begin(
    TxOptions options) {
  ABSL_ASSIGN_OR_RETURN(auto tx, BeginSqlite(options));
  return std::unique_ptr<Transaction>(std::move(tx));
}

absl::Status SqliteConnection::Ping() {
  ABSL_ASSIGN_OR_RETURN(
      auto row, QueryOne(a11::sql::Query(TrustedSql::From<"SELECT 1">())));
  ABSL_ASSIGN_OR_RETURN(int64_t v, row.Get<int64_t>(0));
  return v == 1 ? absl::OkStatus()
                : absl::InternalError("SQLite ping returned unexpected value");
}

int SqliteConnection::CommitHookTrampoline(void* absl_nullable arg) {
  auto* self = static_cast<SqliteConnection*>(arg);
  if (self == nullptr || !self->hooks_.on_commit) {
    return 0;
  }
  return self->hooks_.on_commit().ok() ? 0 : 1;
}

void SqliteConnection::RollbackHookTrampoline(void* absl_nullable arg) {
  auto* self = static_cast<SqliteConnection*>(arg);
  if (self != nullptr && self->hooks_.on_rollback) {
    self->hooks_.on_rollback();
  }
}

void SqliteConnection::UpdateHookTrampoline(
    void* absl_nullable arg, int op, const char* absl_nullable /*db_name*/,
    const char* absl_nullable table_name, int64_t rowid) {
  auto* self = static_cast<SqliteConnection*>(arg);
  if (self != nullptr && self->hooks_.on_update) {
    self->hooks_.on_update(op, table_name != nullptr ? table_name : "", rowid);
  }
}

}  // namespace a11::sql
