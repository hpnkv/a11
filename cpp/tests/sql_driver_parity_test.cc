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

#include <array>
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <absl/status/status.h>
#include <absl/status/statusor.h>
#include <absl/strings/numbers.h>
#include <absl/strings/str_cat.h>
#include <absl/time/clock.h>
#include <absl/time/time.h>
#include <gtest/gtest.h>

#include "a11/sql/adapters/json.h"
#include "a11/sql/adapters/time.h"
#include "a11/sql/adapters/uuid.h"
#include "a11/sql/postgres.h"
#include "a11/sql/sql.h"
#include "a11/sql/sqlite.h"

namespace a11::sql {
namespace {

using namespace a11::sql::literals;

struct CustomTag {
  std::string value;
  bool operator==(const CustomTag& other) const = default;
};

absl::Status A11SqlBind(BindContext& ctx, const CustomTag& tag) {
  return ctx.BindText("tag:" + tag.value);
}

absl::StatusOr<CustomTag> A11SqlRead(TypeTag<CustomTag>, ReadContext& ctx) {
  auto text = ctx.Read<std::string>();
  if (!text.ok()) {
    return text.status();
  }
  if (!text->starts_with("tag:")) {
    return absl::InvalidArgumentError("missing tag: prefix");
  }
  return CustomTag{std::string(text->substr(4))};
}

template <FixedString Fmt, typename... Args>
Query MustFormat(const Args&... args) {
  auto q = Format<Fmt>(args...);
  EXPECT_TRUE(q.ok()) << q.status();
  return std::move(*q);
}

std::optional<PostgresOptions> TestPostgresOptions() {
  const char* host = std::getenv("A11_TEST_POSTGRES_HOST");
  const char* port_env = std::getenv("A11_TEST_POSTGRES_PORT");
  const char* user = std::getenv("A11_TEST_POSTGRES_USER");
  const char* pass = std::getenv("A11_TEST_POSTGRES_PASSWORD");
  const char* db = std::getenv("A11_TEST_POSTGRES_DB");
  if (!host && !port_env) {
    return std::nullopt;
  }
  PostgresOptions opts;
  opts.host = host ? host : "127.0.0.1";
  int port = 5432;
  if (port_env && absl::SimpleAtoi(port_env, &port)) {
    opts.port = static_cast<uint16_t>(port);
  }
  opts.user = user ? user : "a11test";
  opts.password = pass ? pass : "a11testpass";
  opts.database = db ? db : "a11test";
  opts.ssl_mode = "disable";
  opts.pool_size = 4;
  opts.connect_timeout_ms = 5000;
  opts.io_timeout_ms = 10000;
  return opts;
}

bool PostgresTestRequired() {
  const char* req = std::getenv("A11_TEST_POSTGRES_REQUIRED");
  return req && std::string_view(req) == "1";
}

// ============================================================================
// Shared dialect-agnostic contract test suite run identically on SQLite AND PG
// ZERO dialect branches inside this suite!
// ============================================================================

void RunSharedParitySuite(Database& db, std::string_view table_prefix) {
  const std::string accounts_name = absl::StrCat(table_prefix, "_accounts");
  const std::string items_name = absl::StrCat(table_prefix, "_items");
  const auto accounts_id = Id(accounts_name);
  const auto items_id = Id(items_name);
  ASSERT_TRUE(accounts_id.ok());
  ASSERT_TRUE(items_id.ok());

  // 0. Portable schema provisioning via CompileMigration (zero dialect ifs!).
  auto exec_plan = [&](const absl::StatusOr<CompiledPlan>& plan) {
    ASSERT_TRUE(plan.ok()) << plan.status();
    for (const auto& stmt : plan->statements) {
      auto r = db.Execute(stmt);
      ASSERT_TRUE(r.ok()) << r.status();
    }
  };
  exec_plan(CompileMigration(DropTableOp{items_name, true, false},
                             db.Capabilities()));
  exec_plan(CompileMigration(DropTableOp{accounts_name, true, false},
                             db.Capabilities()));

  TableSchema accounts_schema;
  accounts_schema.name = accounts_name;
  accounts_schema.columns = {
      ColumnSchema{"id", LogicalType::kInt64, false, true},
      ColumnSchema{"email", LogicalType::kText, false, false, false, true},
      ColumnSchema{"score", LogicalType::kDouble, true},
      ColumnSchema{"active", LogicalType::kBool, false},
      ColumnSchema{"payload", LogicalType::kBlob, true},
      ColumnSchema{"tag", LogicalType::kText, true},
      ColumnSchema{"created_at", LogicalType::kText, true},
  };
  exec_plan(CompileMigration(accounts_schema, db.Capabilities()));

  TableSchema items_schema;
  items_schema.name = items_name;
  items_schema.columns = {
      ColumnSchema{"id", LogicalType::kInt64, false, true},
      ColumnSchema{"account_id", LogicalType::kInt64, false},
      ColumnSchema{"kind", LogicalType::kText, false},
      ColumnSchema{"amount", LogicalType::kInt64, false},
  };
  items_schema.foreign_keys = {ForeignKeySpec{
      {"account_id"}, accounts_name, {"id"}, ForeignKeyAction::kRestrict}};
  exec_plan(CompileMigration(items_schema, db.Capabilities()));

  // 1. Parameterless query & Ping.
  ASSERT_TRUE(db.Ping().ok());
  auto ping_rs = db.Query("SELECT 1 AS ok"_sql);
  ASSERT_TRUE(ping_rs.ok()) << ping_rs.status();
  ASSERT_EQ(ping_rs->size(), 1u);
  EXPECT_EQ(*(*ping_rs)[0].Get<int64_t>(0), 1);

  // 2. Typed CRUD round-trip: NULL vs empty string, embedded NUL blob, bool,
  // double, custom ADL type, absl::Time.
  const std::string raw_blob_str("\x00\x01\x7f\xff\x00hello\x00", 11);
  OwnedBlob blob = OwnedBlob::FromView(raw_blob_str);
  const absl::Time ts = absl::FromUnixMicros(1735689600123456LL);
  const CustomTag tag{"gold"};

  auto ins = db.Execute(MustFormat<
      "INSERT INTO {:id} (id, email, score, active, payload, tag, created_at) "
      "VALUES ({}, {}, {}, {}, {}, {}, {})">(
      *accounts_id, int64_t{1}, std::string("alice@example.com"), double{9.5},
      true, blob, tag, ts));
  ASSERT_TRUE(ins.ok()) << ins.status();
  EXPECT_EQ(*ins, 1);

  // Empty string vs NULL distinction.
  auto ins_empty = db.Execute(MustFormat<
      "INSERT INTO {:id} (id, email, score, active, payload, tag, created_at) "
      "VALUES ({}, {}, {}, {}, {}, {}, {})">(
      *accounts_id, int64_t{2}, std::string(""), std::optional<double>{}, false,
      std::optional<OwnedBlob>{}, std::optional<CustomTag>{},
      std::optional<absl::Time>{}));
  ASSERT_TRUE(ins_empty.ok()) << ins_empty.status();

  auto rs = db.Query(MustFormat<
      "SELECT id, email, score, active, payload, tag, created_at "
      "FROM {:id} ORDER BY id ASC">(*accounts_id));
  ASSERT_TRUE(rs.ok()) << rs.status();
  ASSERT_EQ(rs->size(), 2u);

  // Row 0: Alice
  EXPECT_EQ(*(*rs)[0].Get<int64_t>("id"), 1);
  EXPECT_EQ(*(*rs)[0].Get<std::string>("email"), "alice@example.com");
  EXPECT_NEAR(*(*rs)[0].Get<double>("score"), 9.5, 1e-9);
  EXPECT_TRUE(*(*rs)[0].Get<bool>("active"));
  auto got_blob = (*rs)[0].Get<OwnedBlob>("payload");
  ASSERT_TRUE(got_blob.ok()) << got_blob.status();
  EXPECT_EQ(got_blob->bytes.size(), raw_blob_str.size());
  EXPECT_EQ(std::string(reinterpret_cast<const char*>(got_blob->bytes.data()),
                        got_blob->bytes.size()),
            raw_blob_str);
  auto got_tag = (*rs)[0].Get<CustomTag>("tag");
  ASSERT_TRUE(got_tag.ok()) << got_tag.status();
  EXPECT_EQ(*got_tag, tag);
  auto got_ts = (*rs)[0].Get<absl::Time>("created_at");
  ASSERT_TRUE(got_ts.ok()) << got_ts.status();
  EXPECT_EQ(absl::ToUnixMicros(*got_ts), absl::ToUnixMicros(ts));

  // Row 1: empty string is NOT NULL; optional fields ARE NULL.
  EXPECT_FALSE((*rs)[1].IsNull(1));
  EXPECT_EQ(*(*rs)[1].Get<std::string>("email"), "");
  EXPECT_TRUE((*rs)[1].IsNull(2));
  EXPECT_FALSE((*rs)[1].Get<std::optional<double>>("score")->has_value());
  EXPECT_FALSE(*(*rs)[1].Get<bool>("active"));
  EXPECT_TRUE((*rs)[1].IsNull(4));
  EXPECT_TRUE((*rs)[1].IsNull(5));

  // 3. Normalized constraint errors: UNIQUE & FOREIGN KEY.
  auto dup = db.Execute(MustFormat<
      "INSERT INTO {:id} (id, email, score, active) VALUES ({}, {}, {}, {})">(
      *accounts_id, int64_t{3}, std::string("alice@example.com"), double{1.0},
      true));
  EXPECT_FALSE(dup.ok());
  EXPECT_EQ(GetSqlErrorCategory(dup.status()), "unique_violation")
      << dup.status();

  auto fk = db.Execute(MustFormat<
      "INSERT INTO {:id} (id, account_id, kind, amount) VALUES ({}, {}, {}, {})">(
      *items_id, int64_t{100}, int64_t{999}, std::string("book"), int64_t{50}));
  EXPECT_FALSE(fk.ok());
  EXPECT_EQ(GetSqlErrorCategory(fk.status()), "foreign_key_violation")
      << fk.status();

  // 4. Prepared statement reuse across calls and after a constraint error.
  auto stmt = db.Prepare(MustFormat<
      "INSERT INTO {:id} (id, account_id, kind, amount) VALUES ({}, {}, {}, {})">(
      *items_id, int64_t{0}, int64_t{0}, std::string{}, int64_t{0}));
  ASSERT_TRUE(stmt.ok()) << stmt.status();
  std::vector<SqlValue> p1 = {SqlValue::Int64(10), SqlValue::Int64(1),
                              SqlValue::Text("book"), SqlValue::Int64(20)};
  std::vector<SqlValue> p2 = {SqlValue::Int64(11), SqlValue::Int64(1),
                              SqlValue::Text("book"), SqlValue::Int64(30)};
  std::vector<SqlValue> p_bad = {SqlValue::Int64(10), SqlValue::Int64(1),
                                 SqlValue::Text("dup"), SqlValue::Int64(1)};
  std::vector<SqlValue> p3 = {SqlValue::Int64(12), SqlValue::Int64(2),
                              SqlValue::Text("pen"), SqlValue::Int64(15)};
  ASSERT_TRUE((*stmt)->Execute(p1).ok());
  ASSERT_TRUE((*stmt)->Execute(p2).ok());
  EXPECT_FALSE((*stmt)->Execute(p_bad).ok());  // error must not poison stmt!
  ASSERT_TRUE((*stmt)->Execute(p3).ok());

  // 5. Transactions + nested savepoints + RAII rollback.
  {
    auto tx = db.Begin();
    ASSERT_TRUE(tx.ok()) << tx.status();
    ASSERT_TRUE((*tx)
                    ->Execute(MustFormat<
                              "INSERT INTO {:id} (id, email, score, active) "
                              "VALUES ({}, {}, {}, {})">(
                        *accounts_id, int64_t{3},
                        std::string("bob@example.com"), double{7.0}, true))
                    .ok());
    ASSERT_TRUE((*tx)->Savepoint("sp1").ok());
    ASSERT_TRUE((*tx)
                    ->Execute(MustFormat<
                              "INSERT INTO {:id} (id, email, score, active) "
                              "VALUES ({}, {}, {}, {})">(
                        *accounts_id, int64_t{4},
                        std::string("rolledback@example.com"), double{1.0},
                        false))
                    .ok());
    ASSERT_TRUE((*tx)->RollbackToSavepoint("sp1").ok());
    ASSERT_TRUE((*tx)->ReleaseSavepoint("sp1").ok());
    ASSERT_TRUE((*tx)->Commit().ok());
  }
  {
    auto tx = db.Begin();
    ASSERT_TRUE(tx.ok()) << tx.status();
    ASSERT_TRUE((*tx)
                    ->Execute(MustFormat<
                              "INSERT INTO {:id} (id, email, score, active) "
                              "VALUES ({}, {}, {}, {})">(
                        *accounts_id, int64_t{5},
                        std::string("raii_aborted@example.com"), double{0.0},
                        false))
                    .ok());
    // Destroy without Commit -> automatic rollback.
  }
  auto count_rs =
      db.Query(MustFormat<"SELECT COUNT(*) FROM {:id}">(*accounts_id));
  ASSERT_TRUE(count_rs.ok());
  EXPECT_EQ(*(*count_rs)[0].Get<int64_t>(0), 3);  // ids 1, 2, 3 only.

  // 6. Streaming QueryRows with early StopStreaming leaves connection reusable.
  int seen = 0;
  auto stream_status = db.QueryRows(
      MustFormat<"SELECT id FROM {:id} ORDER BY id ASC">(*accounts_id),
      [&](const RowView& row) -> absl::Status {
        EXPECT_TRUE(row.Get<int64_t>(0).ok());
        ++seen;
        if (seen == 1) {
          return StopStreaming();
        }
        return absl::OkStatus();
      });
  ASSERT_TRUE(stream_status.ok()) << stream_status;
  EXPECT_EQ(seen, 1);
  // Connection is clean immediately after early stop:
  auto after_stop = db.Query(
      MustFormat<"SELECT id FROM {:id} WHERE id = {}">(*accounts_id,
                                                       int64_t{3}));
  ASSERT_TRUE(after_stop.ok()) << after_stop.status();
  ASSERT_EQ(after_stop->size(), 1u);

  // 7. Portable Relational IR (Upsert RETURNING + JOIN + GROUP BY +
  // ORDER BY NULLS LAST + LIMIT) compiled unchanged for both dialects!
  InsertSpec upsert;
  upsert.table = accounts_name;
  upsert.columns = {"id", "email", "score", "active"};
  upsert.rows = {{SqlValue::Int64(3), SqlValue::Text("bob@example.com"),
                  SqlValue::Double(8.5), SqlValue::Bool(true)}};
  upsert.on_conflict = ConflictAction::kDoUpdate;
  upsert.conflict_columns = {"id"};
  upsert.update_columns = {"score"};
  upsert.returning = {"id", "score"};
  auto upsert_plan = CompileInsert(upsert, db.Capabilities());
  ASSERT_TRUE(upsert_plan.ok()) << upsert_plan.status();
  auto upserted = db.Query(upsert_plan->statements[0]);
  ASSERT_TRUE(upserted.ok()) << upserted.status();
  ASSERT_EQ(upserted->size(), 1u);
  EXPECT_EQ(*(*upserted)[0].Get<int64_t>(0), 3);
  EXPECT_NEAR(*(*upserted)[0].Get<double>(1), 8.5, 1e-9);

  SelectSpec agg;
  agg.table = accounts_name;
  agg.alias = "a";
  agg.projections.push_back(
      Projection{Expr::QualifiedCol("a", "id"), "account_id"});
  agg.projections.push_back(
      Projection{Expr::QualifiedCol("a", "score"), "score"});
  agg.projections.push_back(
      Projection{Expr::Sum(Expr::QualifiedCol("i", "amount")), "total"});
  agg.joins.push_back(JoinClause{
      JoinKind::kLeft, items_name, "i",
      Expr::Eq(Expr::QualifiedCol("i", "account_id"),
               Expr::QualifiedCol("a", "id"))});
  agg.group_by = {Expr::QualifiedCol("a", "id"),
                  Expr::QualifiedCol("a", "score")};
  agg.order_by.push_back(OrderByItem{Expr::QualifiedCol("a", "score"), true,
                                     NullsOrder::kLast});
  agg.order_by.push_back(OrderByItem{Expr::QualifiedCol("a", "id"), false,
                                     NullsOrder::kDefault});
  agg.limit = 3;
  auto agg_plan = CompileSelect(agg, db.Capabilities());
  ASSERT_TRUE(agg_plan.ok()) << agg_plan.status();
  auto agg_rs = db.Query(agg_plan->statements[0]);
  ASSERT_TRUE(agg_rs.ok()) << agg_rs.status();
  ASSERT_EQ(agg_rs->size(), 3u);
  // Ordered by score DESC NULLS LAST: Alice (9.5, total 50), Bob (8.5, NULL),
  // Empty (NULL, total 15).
  EXPECT_EQ(*(*agg_rs)[0].Get<int64_t>("account_id"), 1);
  EXPECT_EQ(*(*agg_rs)[0].Get<int64_t>("total"), 50);
  EXPECT_EQ(*(*agg_rs)[1].Get<int64_t>("account_id"), 3);
  EXPECT_TRUE((*agg_rs)[1].IsNull(2));
  EXPECT_EQ(*(*agg_rs)[2].Get<int64_t>("account_id"), 2);
  EXPECT_EQ(*(*agg_rs)[2].Get<int64_t>("total"), 15);

  // Clean up tables via portable migration.
  exec_plan(CompileMigration(DropTableOp{items_name, true, false},
                             db.Capabilities()));
  exec_plan(CompileMigration(DropTableOp{accounts_name, true, false},
                             db.Capabilities()));
}

TEST(SqlDriverParityTest, SqliteRunsSharedContract) {
  SqliteOptions opts;
  opts.path = ":memory:";
  auto db = SqliteConnection::Factory::CreateUnique(opts);
  ASSERT_TRUE(db.ok()) << db.status();
  RunSharedParitySuite(**db, "parity_sqlite");
}

TEST(SqlDriverParityTest, PostgresRunsSharedContractAndExtensions) {
  auto opts = TestPostgresOptions();
  if (!opts.has_value()) {
    if (PostgresTestRequired()) {
      FAIL() << "A11_TEST_POSTGRES_REQUIRED=1 but A11_TEST_POSTGRES_HOST/PORT "
                "not set";
    }
    GTEST_SKIP() << "Set A11_TEST_POSTGRES_HOST/PORT to run live Postgres tests";
  }

  auto pool = std::make_unique<PostgresPool>(*opts);
  ASSERT_TRUE(pool->Ping().ok());

  // 1. Exact same shared contract suite as SQLite!
  RunSharedParitySuite(*pool, "parity_pg");

  // 2. PgTextArray BackendEncoder + Reader round-trip.
  ASSERT_TRUE(pool->Execute("DROP TABLE IF EXISTS parity_pg_ext"_sql).ok());
  ASSERT_TRUE(pool->Execute(
      "CREATE TABLE parity_pg_ext (id BIGINT PRIMARY KEY, tags TEXT[])"_sql)
                  .ok());
  PgTextArray arr({"alpha", "beta,gamma", "quote\"here", "back\\slash", ""});
  auto ins = pool->Execute(MustFormat<
      "INSERT INTO parity_pg_ext (id, tags) VALUES ({}, {})">(
      int64_t{1}, EncodeFor<PostgresTag>(arr)));
  ASSERT_TRUE(ins.ok()) << ins.status();
  auto arr_rs =
      pool->Query("SELECT tags FROM parity_pg_ext WHERE id = 1"_sql);
  ASSERT_TRUE(arr_rs.ok()) << arr_rs.status();
  ASSERT_EQ(arr_rs->size(), 1u);
  auto decoded_arr = (*arr_rs)[0].Get<PgTextArray>(0);
  ASSERT_TRUE(decoded_arr.ok()) << decoded_arr.status();
  EXPECT_EQ(*decoded_arr, arr);

  // 3. PostgresExtension: AdvisoryXactLock + CopyFromStdin inside a transaction.
  {
    auto tx = pool->BeginPostgres();
    ASSERT_TRUE(tx.ok()) << tx.status();
    auto ext = (*tx)->Extension();
    auto locked = ext.TryAdvisoryXactLock(987654321LL);
    ASSERT_TRUE(locked.ok()) << locked.status();
    EXPECT_TRUE(*locked);
    ASSERT_TRUE((*tx)->Execute("DROP TABLE IF EXISTS parity_pg_copy"_sql).ok());
    ASSERT_TRUE(
        (*tx)
            ->Execute(
                "CREATE TABLE parity_pg_copy (id BIGINT, name TEXT)"_sql)
            .ok());
    const std::string_view cols[] = {"id", "name"};
    auto copied = ext.CopyFromStdin("parity_pg_copy", cols,
                                    "10,alice\n20,bob\n30,carol\n",
                                    PgCopyFormat::kCsv);
    ASSERT_TRUE(copied.ok()) << copied.status();
    EXPECT_EQ(*copied, 3);
    auto verify = (*tx)->Query("SELECT COUNT(*) FROM parity_pg_copy"_sql);
    ASSERT_TRUE(verify.ok()) << verify.status();
    EXPECT_EQ(*(*verify)[0].Get<int64_t>(0), 3);
    ASSERT_TRUE((*tx)->Commit().ok());
  }

  // 4. Async pipelined fan-out across PostgresPool.
  std::vector<a11::Future<ResultSet>> futures;
  futures.reserve(16);
  for (int64_t i = 0; i < 16; ++i) {
    futures.push_back(
        pool->QueryAsync(MustFormat<"SELECT {}::bigint * 2 AS v">(i)));
  }
  for (int64_t i = 0; i < 16; ++i) {
    auto r = futures[static_cast<size_t>(i)].Await();
    ASSERT_TRUE(r.ok()) << r.status();
    ASSERT_EQ(r->size(), 1u);
    EXPECT_EQ(*(*r)[0].Get<int64_t>(0), i * 2);
  }

  // 5. Real out-of-band PGWire CancelRequest cancelling pg_sleep(10) promptly!
  auto conn = std::make_unique<PostgresConnection>(*opts);
  ASSERT_TRUE(conn->Connect().ok());
  ASSERT_GT(conn->backend_pid(), 0);
  auto cancel_flag = std::make_shared<std::atomic<bool>>(false);
  std::thread canceller([cancel_flag] {
    absl::SleepFor(absl::Milliseconds(150));
    cancel_flag->store(true, std::memory_order_release);
  });
  QueryOptions cancel_opts;
  cancel_opts.cancel_flag = cancel_flag;
  const absl::Time start = absl::Now();
  auto sleep_res = conn->Query("SELECT pg_sleep(10)"_sql, cancel_opts);
  const absl::Duration elapsed = absl::Now() - start;
  canceller.join();
  EXPECT_FALSE(sleep_res.ok());
  EXPECT_LT(elapsed, absl::Seconds(4))
      << "CancelRequest did not interrupt pg_sleep(10) promptly: " << elapsed;
  // Connection remains healthy after CancelRequest!
  auto post_cancel = conn->Query("SELECT 42"_sql);
  ASSERT_TRUE(post_cancel.ok()) << post_cancel.status();
  EXPECT_EQ(*(*post_cancel)[0].Get<int64_t>(0), 42);
  conn->Close();

  ASSERT_TRUE(pool->Execute("DROP TABLE IF EXISTS parity_pg_copy"_sql).ok());
  ASSERT_TRUE(pool->Execute("DROP TABLE IF EXISTS parity_pg_ext"_sql).ok());
  pool->Close();
}

TEST(SqlDriverParityTest, PostgresPoolShardedConfigAndLifecycle) {
  // 1. Explicit io_loops > 1 creates dedicated per-loop shards even when
  //    use_shared_uv_loop is left at its default (true).
  {
    PostgresOptions opts;
    opts.pool_size = 8;
    opts.io_loops = 4;
    PostgresPool pool(opts);
    EXPECT_EQ(pool.shard_count(), 4u);
    EXPECT_EQ(pool.pool_size(), 8u);

    // Concurrent lock-free Capabilities() reads across threads.
    std::vector<std::thread> cap_threads;
    for (int t = 0; t < 4; ++t) {
      cap_threads.emplace_back([&] {
        for (int i = 0; i < 200; ++i) {
          auto caps = pool.Capabilities();
          EXPECT_EQ(caps.dialect, Dialect::kPostgres);
        }
      });
    }
    for (auto& th : cap_threads) th.join();

    // Concurrent Close() across threads must be idempotent and race-free.
    std::vector<std::thread> closers;
    for (int t = 0; t < 4; ++t) {
      closers.emplace_back([&] { pool.Close(); });
    }
    for (auto& th : closers) th.join();

    EXPECT_TRUE(
        absl::IsFailedPrecondition(pool.Query("SELECT 1"_sql).status()));
    EXPECT_TRUE(
        absl::IsFailedPrecondition(pool.Execute("SELECT 1"_sql).status()));
    EXPECT_TRUE(absl::IsFailedPrecondition(pool.Ping()));
  }

  // 2. io_loops = 0 auto-scales to min(pool_size, hardware_concurrency).
  {
    PostgresOptions opts;
    opts.pool_size = 6;
    opts.io_loops = 0;
    PostgresPool pool(opts);
    const size_t hw =
        std::max<size_t>(1, static_cast<size_t>(std::thread::hardware_concurrency()));
    EXPECT_EQ(pool.shard_count(), std::min<size_t>(6, hw));
    pool.Close();
  }

  // 3. io_loops > pool_size caps shards to pool_size.
  {
    PostgresOptions opts;
    opts.pool_size = 3;
    opts.io_loops = 16;
    PostgresPool pool(opts);
    EXPECT_EQ(pool.shard_count(), 3u);
    pool.Close();
  }

  // 4. io_loops = 1 with use_shared_uv_loop = true uses 1 shard.
  {
    PostgresOptions opts;
    opts.pool_size = 4;
    opts.io_loops = 1;
    opts.use_shared_uv_loop = true;
    PostgresPool pool(opts);
    EXPECT_EQ(pool.shard_count(), 1u);
    pool.Close();
  }
}

TEST(SqlDriverParityTest, PostgresPoolShardedConcurrencyAndTxPinning) {
  auto base_opts = TestPostgresOptions();
  if (!base_opts.has_value()) {
    if (PostgresTestRequired()) {
      FAIL() << "A11_TEST_POSTGRES_REQUIRED=1 but A11_TEST_POSTGRES_HOST/PORT "
                "not set";
    }
    GTEST_SKIP() << "Set A11_TEST_POSTGRES_HOST/PORT to run live Postgres tests";
  }

  PostgresOptions opts = *base_opts;
  opts.pool_size = 8;
  opts.io_loops = 4;
  PostgresPool pool(opts);
  ASSERT_EQ(pool.shard_count(), 4u);
  ASSERT_TRUE(pool.Ping().ok());
  pool.Prewarm(8);

  ASSERT_TRUE(pool.Execute("DROP TABLE IF EXISTS parity_pg_sharded"_sql).ok());
  ASSERT_TRUE(
      pool.Execute(
              "CREATE TABLE parity_pg_sharded (id BIGINT PRIMARY KEY, worker INT NOT NULL)"_sql)
          .ok());

  // 8 concurrent threads exercising shard-affinity queries + prepared stmts.
  auto prep = pool.Prepare(*Format<"SELECT {}::bigint + 1">(int64_t{0}));
  ASSERT_TRUE(prep.ok()) << prep.status();

  std::atomic<bool> failed{false};
  std::vector<std::thread> workers;
  workers.reserve(8);
  for (int t = 0; t < 8; ++t) {
    workers.emplace_back([&, t] {
      for (int i = 0; i < 40; ++i) {
        const int64_t val = t * 1000 + i;
        if ((i & 1) == 0) {
          auto rs = pool.Query(*Format<"SELECT {}::bigint * 3">(val));
          if (!rs.ok() || rs->size() != 1u ||
              *(*rs)[0].Get<int64_t>(0) != val * 3) {
            failed.store(true, std::memory_order_release);
            return;
          }
        } else {
          std::array<SqlValue, 1> args = {SqlValue::Int64(val)};
          auto rs = (*prep)->Query(args);
          if (!rs.ok() || rs->size() != 1u ||
              *(*rs)[0].Get<int64_t>(0) != val + 1) {
            failed.store(true, std::memory_order_release);
            return;
          }
        }
      }
    });
  }
  for (auto& th : workers) th.join();
  EXPECT_FALSE(failed.load(std::memory_order_acquire));

  // 4 concurrent threads running pinned transactions across shards.
  std::vector<std::thread> tx_workers;
  for (int t = 0; t < 4; ++t) {
    tx_workers.emplace_back([&, t] {
      for (int i = 0; i < 10; ++i) {
        auto tx = pool.BeginPostgres();
        if (!tx.ok()) {
          failed.store(true, std::memory_order_release);
          return;
        }
        const int64_t row_id = t * 100 + i;
        if (!(*tx)
                 ->Execute(*Format<
                           "INSERT INTO parity_pg_sharded (id, worker) VALUES ({}, {})">(
                     row_id, int64_t{t}))
                 .ok()) {
          failed.store(true, std::memory_order_release);
          return;
        }
        if (!(*tx)->Savepoint("sp").ok() ||
            !(*tx)
                 ->Execute(*Format<
                           "INSERT INTO parity_pg_sharded (id, worker) VALUES ({}, {})">(
                     row_id + 10000, int64_t{t}))
                 .ok() ||
            !(*tx)->RollbackToSavepoint("sp").ok() ||
            !(*tx)->ReleaseSavepoint("sp").ok() || !(*tx)->Commit().ok()) {
          failed.store(true, std::memory_order_release);
          return;
        }
      }
    });
  }
  for (auto& th : tx_workers) th.join();
  EXPECT_FALSE(failed.load(std::memory_order_acquire));

  auto count_rs = pool.Query("SELECT COUNT(*) FROM parity_pg_sharded"_sql);
  ASSERT_TRUE(count_rs.ok()) << count_rs.status();
  EXPECT_EQ(*(*count_rs)[0].Get<int64_t>(0), 40);

  // Single-thread 64x async fan-out burst spills cleanly across all 4 shards.
  std::vector<a11::Future<ResultSet>> futs;
  futs.reserve(64);
  for (int64_t i = 0; i < 64; ++i) {
    futs.push_back(pool.QueryAsync(*Format<"SELECT {}::bigint">(i)));
  }
  for (int64_t i = 0; i < 64; ++i) {
    auto r = futs[static_cast<size_t>(i)].Await();
    ASSERT_TRUE(r.ok()) << r.status();
    EXPECT_EQ(*(*r)[0].Get<int64_t>(0), i);
  }

  ASSERT_TRUE(pool.Execute("DROP TABLE IF EXISTS parity_pg_sharded"_sql).ok());
  pool.Close();
}

}  // namespace
}  // namespace a11::sql
