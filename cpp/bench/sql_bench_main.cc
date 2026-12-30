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

// Comprehensive apples-to-apples benchmark for a11::sql core, a11::sql_sqlite
// vs raw sqlite3_* C API, SqliteChunkStore, and a11::sql_postgres.

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

#include <absl/strings/numbers.h>
#include <absl/strings/str_cat.h>
#include <sqlite3.h>

#include "a11/sql/sql.h"
#include "a11/sql/sqlite.h"
#include "a11/stores/sqlite_chunk_store.h"
#ifdef A11_BENCH_POSTGRES
#include "a11/sql/postgres.h"
#endif

namespace {

using Clock = std::chrono::steady_clock;
using namespace a11::sql::literals;

struct TenantId {
  int64_t raw = 0;
};

absl::Status A11SqlBind(a11::sql::BindContext& ctx, const TenantId& id) {
  return ctx.BindInt64(id.raw);
}

struct Stats {
  double mean_us = 0.0;
  double p50_us = 0.0;
  double p95_us = 0.0;
  double p99_us = 0.0;
  double ops_per_sec = 0.0;
};

template <typename Fn>
Stats MeasureSamples(int warmup, int iters, Fn&& fn) {
  for (int i = 0; i < warmup; ++i) {
    fn(i);
  }
  std::vector<double> samples;
  samples.reserve(static_cast<size_t>(iters));
  const auto total_start = Clock::now();
  for (int i = 0; i < iters; ++i) {
    const auto t0 = Clock::now();
    fn(i);
    const auto t1 = Clock::now();
    samples.push_back(
        std::chrono::duration<double, std::micro>(t1 - t0).count());
  }
  const double total_sec =
      std::chrono::duration<double>(Clock::now() - total_start).count();
  std::sort(samples.begin(), samples.end());
  double sum = 0.0;
  for (double s : samples) sum += s;
  auto pct = [&](double p) {
    const size_t idx = std::min(
        samples.size() - 1,
        static_cast<size_t>(p * static_cast<double>(samples.size())));
    return samples[idx];
  };
  return Stats{
      .mean_us = sum / static_cast<double>(samples.size()),
      .p50_us = pct(0.50),
      .p95_us = pct(0.95),
      .p99_us = pct(0.99),
      .ops_per_sec = static_cast<double>(iters) / std::max(total_sec, 1e-9),
  };
}

void PrintRow(const char* name, int iters, const Stats& s) {
  std::printf("%-48s %6d  mean=%8.3f us  p50=%8.3f us  p95=%8.3f us  "
              "(%10.0f ops/s)\n",
              name, iters, s.mean_us, s.p50_us, s.p95_us, s.ops_per_sec);
}

void RunRelationalWorkload(const char* label, a11::sql::Database& db, int rows,
                           int iters, volatile size_t* sink) {
  using namespace a11::sql;
  const std::string tbl = absl::StrCat("bench_rel_", label);
  auto drop = CompileMigration(DropTableOp{tbl, true, false}, db.Capabilities());
  if (drop.ok()) {
    for (const auto& s : drop->statements) (void)db.Execute(s);
  }
  TableSchema schema;
  schema.name = tbl;
  schema.columns = {
      ColumnSchema{"id", LogicalType::kInt64, false, true},
      ColumnSchema{"tenant_id", LogicalType::kInt64, false},
      ColumnSchema{"score", LogicalType::kDouble, true},
      ColumnSchema{"name", LogicalType::kText, false},
  };
  auto ddl = CompileMigration(schema, db.Capabilities());
  if (!ddl.ok()) return;
  for (const auto& s : ddl->statements) {
    if (!db.Execute(s).ok()) return;
  }
  {
    auto tx = db.Begin();
    if (!tx.ok()) return;
    auto id_t = Id(tbl);
    auto stmt = (*tx)->Prepare(*Format<
        "INSERT INTO {:id} (id, tenant_id, score, name) VALUES ({}, {}, {}, {})">(
        *id_t, int64_t{0}, int64_t{0}, double{0.0}, std::string{}));
    if (!stmt.ok()) return;
    for (int i = 1; i <= rows; ++i) {
      std::array<SqlValue, 4> vals = {SqlValue::Int64(i),
                                      SqlValue::Int64(i % 10),
                                      SqlValue::Double(static_cast<double>(i)),
                                      SqlValue::Text(absl::StrCat("item-", i))};
      (void)(*stmt)->Execute(vals);
    }
    (void)(*tx)->Commit();
  }

  SelectSpec spec;
  spec.table = tbl;
  spec.projections = {{Expr::Col("id")}, {Expr::Col("name")}, {Expr::Col("score")}};
  spec.where = Expr::And(
      Expr::Eq(Expr::Col("tenant_id"), Expr::Val(SqlValue::Int64(3))),
      Expr::Ge(Expr::Col("score"), Expr::Val(SqlValue::Double(50.0))));
  spec.order_by = {OrderByItem{Expr::Col("score"), true, NullsOrder::kLast},
                   OrderByItem{Expr::Col("id"), false, NullsOrder::kDefault}};
  spec.limit = 10;

  auto plan = CompileSelect(spec, db.Capabilities());
  if (!plan.ok()) return;
  const Query& q = plan->statements[0];

  PrintRow(absl::StrCat("relational_select[", label, "]").c_str(), iters,
           MeasureSamples(20, iters, [&](int) {
             auto rs = db.Query(q);
             if (!rs.ok() || rs->empty()) std::abort();
             *sink += rs->size();
           }));

  if (drop.ok()) {
    for (const auto& s : drop->statements) (void)db.Execute(s);
  }
}

}  // namespace

int main() {
  using namespace a11::sql;
  volatile size_t sink = 0;

  std::printf("=== 1. a11::sql Core Construction & Rendering ===\n");
  PrintRow("core: static_literal_render(sqlite)", 20000,
           MeasureSamples(1000, 20000, [&](int) {
             Query q("SELECT id, name FROM users WHERE active = 1"_sql);
             auto r = q.Render(Dialect::kSqlite);
             sink += r->sql.size();
           }));
  PrintRow("core: format_3_scalars_render(pg)", 20000,
           MeasureSamples(1000, 20000, [&](int i) {
             auto q = Format<
                 "SELECT id FROM users WHERE tenant_id = {} AND email = {} AND score >= {}">(
                 int64_t{i}, std::string_view("alice@example.com"), double{9.5});
             auto r = q->Render(Dialect::kPostgres);
             sink += r->sql.size() + r->params.size();
           }));
  PrintRow("core: strong_id_format_render(pg)", 20000,
           MeasureSamples(1000, 20000, [&](int i) {
             auto q = Format<"SELECT id FROM users WHERE tenant_id = {}">(
                 TenantId{i});
             auto r = q->Render(Dialect::kPostgres);
             sink += r->sql.size() + r->params.size();
           }));
  PrintRow("core: nested_compose_join_render(pg)", 10000,
           MeasureSamples(500, 10000, [&](int i) {
             auto p1 = *Format<"tenant_id = {}">(TenantId{i});
             auto p2 = *Format<"email = {}">(std::string_view("alice@example.com"));
             auto p3 = *Format<"active = {}">(true);
             auto where = Join(" AND "_sql, std::vector<Query>{p1, p2, p3});
             auto q = Compose("SELECT id FROM users WHERE "_sql, where,
                              " LIMIT "_sql, Bind(int64_t{25}));
             auto r = q->Render(Dialect::kPostgres);
             sink += r->sql.size() + r->params.size();
           }));
  std::vector<int64_t> ids100(100);
  for (int i = 0; i < 100; ++i) ids100[static_cast<size_t>(i)] = i + 1;
  PrintRow("core: in_list_100_render(pg)", 5000,
           MeasureSamples(200, 5000, [&](int) {
             auto q = Format<"SELECT id FROM items WHERE id IN ({:list})">(ids100);
             auto r = q->Render(Dialect::kPostgres);
             sink += r->sql.size() + r->params.size();
           }));
  auto shared_1mib = std::make_shared<const std::string>(1024 * 1024, 'x');
  PrintRow("core: shared_blob_1MiB_render(sqlite)", 2000,
           MeasureSamples(100, 2000, [&](int) {
             auto q = Format<"INSERT INTO blobs (data) VALUES ({})">(
                 SqlValue::SharedBlob(shared_1mib));
             auto r = q->Render(Dialect::kSqlite);
             sink += r->params.size();
           }));

  std::printf("\n=== 2. SQLite: Raw sqlite3_* Ceiling vs a11::sql_sqlite ===\n");
  // Raw sqlite3_* baseline DB
  sqlite3_initialize();
  sqlite3* raw_db = nullptr;
  sqlite3_open_v2(":memory:", &raw_db,
                  SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_NOMUTEX,
                  nullptr);
  sqlite3_exec(raw_db,
               "CREATE TABLE kv (k INTEGER PRIMARY KEY, v TEXT NOT NULL, score REAL NOT NULL)",
               nullptr, nullptr, nullptr);
  sqlite3_exec(raw_db, "BEGIN", nullptr, nullptr, nullptr);
  sqlite3_stmt* raw_ins = nullptr;
  sqlite3_prepare_v3(raw_db, "INSERT INTO kv (k, v, score) VALUES (?1, ?2, ?3)",
                     -1, SQLITE_PREPARE_PERSISTENT, &raw_ins, nullptr);
  for (int i = 0; i < 1000; ++i) {
    std::string val = absl::StrCat("val-", i);
    sqlite3_bind_int64(raw_ins, 1, i);
    sqlite3_bind_text(raw_ins, 2, val.data(), static_cast<int>(val.size()),
                      SQLITE_TRANSIENT);
    sqlite3_bind_double(raw_ins, 3, static_cast<double>(i) * 0.5);
    sqlite3_step(raw_ins);
    sqlite3_reset(raw_ins);
  }
  sqlite3_finalize(raw_ins);
  sqlite3_exec(raw_db, "COMMIT", nullptr, nullptr, nullptr);

  sqlite3_stmt* raw_sel_one = nullptr;
  sqlite3_prepare_v3(raw_db, "SELECT v FROM kv WHERE k = ?1", -1,
                     SQLITE_PREPARE_PERSISTENT, &raw_sel_one, nullptr);
  PrintRow("raw sqlite3: prepared point select", 20000,
           MeasureSamples(1000, 20000, [&](int i) {
             sqlite3_bind_int64(raw_sel_one, 1, i % 1000);
             if (sqlite3_step(raw_sel_one) == SQLITE_ROW) {
               const auto* txt = reinterpret_cast<const char*>(
                   sqlite3_column_text(raw_sel_one, 0));
               int len = sqlite3_column_bytes(raw_sel_one, 0);
               std::string s(txt, static_cast<size_t>(len));
               sink += s.size();
             }
             sqlite3_reset(raw_sel_one);
           }));

  sqlite3_stmt* raw_scan500 = nullptr;
  sqlite3_prepare_v3(raw_db, "SELECT k, v, score FROM kv WHERE k < ?1", -1,
                     SQLITE_PREPARE_PERSISTENT, &raw_scan500, nullptr);
  PrintRow("raw sqlite3: 500-row scan + decode", 1000,
           MeasureSamples(50, 1000, [&](int) {
             sqlite3_bind_int64(raw_scan500, 1, 500);
             size_t acc = 0;
             while (sqlite3_step(raw_scan500) == SQLITE_ROW) {
               acc += static_cast<size_t>(sqlite3_column_int64(raw_scan500, 0));
               acc += static_cast<size_t>(sqlite3_column_bytes(raw_scan500, 1));
               acc += static_cast<size_t>(sqlite3_column_double(raw_scan500, 2));
             }
             sink += acc;
             sqlite3_reset(raw_scan500);
           }));

  // Equivalent a11::sql_sqlite DB
  SqliteOptions sopts;
  sopts.path = ":memory:";
  auto sdb = SqliteConnection::Factory::CreateUnique(sopts);
  if (!sdb.ok()) return 1;
  (void)(*sdb)->Execute(
      "CREATE TABLE kv (k INTEGER PRIMARY KEY, v TEXT NOT NULL, score REAL NOT NULL)"_sql);
  {
    auto tx = (*sdb)->Begin();
    auto ins = (*tx)->Prepare(
        *Format<"INSERT INTO kv (k, v, score) VALUES ({}, {}, {})">(
            int64_t{0}, std::string{}, double{0.0}));
    for (int i = 0; i < 1000; ++i) {
      std::array<SqlValue, 3> args = {SqlValue::Int64(i),
                                      SqlValue::Text(absl::StrCat("val-", i)),
                                      SqlValue::Double(static_cast<double>(i) * 0.5)};
      (void)(*ins)->Execute(args);
    }
    (void)(*tx)->Commit();
  }

  auto prep_sel = (*sdb)->Prepare(
      *Format<"SELECT v FROM kv WHERE k = {}">(int64_t{0}));
  PrintRow("a11::sql_sqlite: prepared point select (Query)", 20000,
           MeasureSamples(1000, 20000, [&](int i) {
             std::array<SqlValue, 1> args = {SqlValue::Int64(i % 1000)};
             auto rs = (*prep_sel)->Query(args);
             sink += (*rs)[0].Get<std::string>(0)->size();
           }));
  PrintRow("a11::sql_sqlite: prepared point select (Stream)", 20000,
           MeasureSamples(1000, 20000, [&](int i) {
             std::array<SqlValue, 1> args = {SqlValue::Int64(i % 1000)};
             (void)(*prep_sel)->QueryRows(args, [&](const RowView& row) {
               sink += row.RawTextView(0)->size();
               return absl::OkStatus();
             });
           }));
  PrintRow("a11::sql_sqlite: Format ad-hoc point select", 20000,
           MeasureSamples(1000, 20000, [&](int i) {
             auto rs = (*sdb)->Query(
                 *Format<"SELECT v FROM kv WHERE k = {}">(int64_t{i % 1000}));
             sink += (*rs)[0].Get<std::string>(0)->size();
           }));

  auto prep_scan = (*sdb)->Prepare(
      *Format<"SELECT k, v, score FROM kv WHERE k < {}">(int64_t{500}));
  PrintRow("a11::sql_sqlite: 500-row scan (ResultSet)", 1000,
           MeasureSamples(50, 1000, [&](int) {
             std::array<SqlValue, 1> args = {SqlValue::Int64(500)};
             auto rs = (*prep_scan)->Query(args);
             size_t acc = 0;
             for (size_t r = 0; r < rs->size(); ++r) {
               acc += static_cast<size_t>(*(*rs)[r].Get<int64_t>(0));
               acc += (*rs)[r].Get<BorrowedText>(1)->value.size();
               acc += static_cast<size_t>(*(*rs)[r].Get<double>(2));
             }
             sink += acc;
           }));
  PrintRow("a11::sql_sqlite: 500-row scan (QueryRows)", 1000,
           MeasureSamples(50, 1000, [&](int) {
             std::array<SqlValue, 1> args = {SqlValue::Int64(500)};
             size_t acc = 0;
             (void)(*prep_scan)->QueryRows(args, [&](const RowView& row) {
               acc += static_cast<size_t>(*row.Get<int64_t>(0));
               acc += row.RawTextView(1)->size();
               acc += static_cast<size_t>(*row.Get<double>(2));
               return absl::OkStatus();
             });
             sink += acc;
           }));

  PrintRow("a11::sql_sqlite: Begin+Update+Commit tx", 5000,
           MeasureSamples(200, 5000, [&](int i) {
             auto tx = (*sdb)->Begin();
             (void)(*tx)->Execute(*Format<"UPDATE kv SET score = {} WHERE k = {}">(
                 static_cast<double>(i), int64_t{i % 1000}));
             (void)(*tx)->Commit();
           }));

  RunRelationalWorkload("sqlite", **sdb, 500, 1000, &sink);

  sqlite3_finalize(raw_sel_one);
  sqlite3_finalize(raw_scan500);
  sqlite3_close(raw_db);

  // SqliteChunkStore
  const auto tmp_dir =
      std::filesystem::temp_directory_path() / "a11_sql_bench_chunks";
  std::filesystem::remove_all(tmp_dir);
  std::filesystem::create_directories(tmp_dir);
  {
    auto store = a11::stores::SQLiteChunkStore::CreateShared("bench-stream",
                                                             tmp_dir.string());
    if (store.ok()) {
      const std::string chunk_bytes(4096, 'A');
      PrintRow("sqlite_chunk_store: put_4KiB", 500,
               MeasureSamples(20, 500, [&](int) {
                 a11::data::NodeFragment frag;
                 frag.continued = true;
                 a11::data::Chunk chunk;
                 chunk.data = chunk_bytes;
                 frag.data = std::move(chunk);
                 if (!(*store)->Put(std::move(frag)).Await().ok()) std::abort();
               }));
      PrintRow("sqlite_chunk_store: get_4KiB", 2000,
               MeasureSamples(50, 2000, [&](int i) {
                 auto r = (*store)->Get(static_cast<uint32_t>(i % 500)).Await();
                 if (!r.ok()) std::abort();
                 sink += std::get<a11::data::Chunk>(r->data).data.size();
               }));
    }
  }
  std::filesystem::remove_all(tmp_dir);

#ifdef A11_BENCH_POSTGRES
  if (const char* port_env = std::getenv("A11_TEST_POSTGRES_PORT")) {
    int port = 5432;
    if (absl::SimpleAtoi(port_env, &port)) {
      std::printf("\n=== 3. Live PostgreSQL 16 (Docker localhost TCP) ===\n");
      PostgresOptions pg_opts;
      pg_opts.host = std::getenv("A11_TEST_POSTGRES_HOST")
                         ? std::getenv("A11_TEST_POSTGRES_HOST")
                         : "127.0.0.1";
      pg_opts.port = static_cast<uint16_t>(port);
      pg_opts.user = std::getenv("A11_TEST_POSTGRES_USER")
                         ? std::getenv("A11_TEST_POSTGRES_USER")
                         : "a11test";
      pg_opts.password = std::getenv("A11_TEST_POSTGRES_PASSWORD")
                             ? std::getenv("A11_TEST_POSTGRES_PASSWORD")
                             : "a11testpass";
      pg_opts.database = std::getenv("A11_TEST_POSTGRES_DB")
                             ? std::getenv("A11_TEST_POSTGRES_DB")
                             : "a11test";
      pg_opts.ssl_mode = "disable";
      pg_opts.pool_size = 6;
      PostgresPool pool(pg_opts);
      if (pool.Ping().ok()) {
        pool.Prewarm(6);
        (void)pool.Execute("DROP TABLE IF EXISTS bench_pg_kv"_sql);
        (void)pool.Execute(
            "CREATE TABLE bench_pg_kv (k BIGINT PRIMARY KEY, v TEXT NOT NULL, score DOUBLE PRECISION NOT NULL)"_sql);
        {
          auto tx = pool.BeginPostgres();
          std::string tsv;
          tsv.reserve(20000);
          for (int i = 0; i < 1000; ++i) {
            absl::StrAppend(&tsv, i, "\tval-", i, "\t", i * 0.5, "\n");
          }
          const std::string_view cols[] = {"k", "v", "score"};
          (void)(*tx)->Extension().CopyFromStdin("bench_pg_kv", cols, tsv,
                                                 PgCopyFormat::kText);
          (void)(*tx)->Commit();
        }

        PrintRow("pg_pool: select_1_roundtrip (TCP floor)", 500,
                 MeasureSamples(30, 500, [&](int) {
                   auto rs = pool.Query("SELECT 1"_sql);
                   sink += static_cast<size_t>(*(*rs)[0].Get<int64_t>(0));
                 }));
        auto pg_prep = pool.Prepare(
            *Format<"SELECT v FROM bench_pg_kv WHERE k = {}">(int64_t{0}));
        PrintRow("pg_pool: prepared point select", 500,
                 MeasureSamples(30, 500, [&](int i) {
                   std::array<SqlValue, 1> args = {SqlValue::Int64(i % 1000)};
                   auto rs = (*pg_prep)->Query(args);
                   sink += (*rs)[0].Get<BorrowedText>(0)->value.size();
                 }));
        PrintRow("pg_pool: 500-row scan (ResultSet)", 200,
                 MeasureSamples(20, 200, [&](int) {
                   auto rs = pool.Query(
                       *Format<"SELECT k, v, score FROM bench_pg_kv WHERE k < {}">(
                           int64_t{500}));
                   size_t acc = 0;
                   for (size_t r = 0; r < rs->size(); ++r) {
                     acc += static_cast<size_t>(*(*rs)[r].Get<int64_t>(0));
                     acc += (*rs)[r].Get<BorrowedText>(1)->value.size();
                   }
                   sink += acc;
                 }));
        PrintRow("pg_pool: 500-row scan (QueryRows)", 200,
                 MeasureSamples(20, 200, [&](int) {
                   size_t acc = 0;
                   (void)pool.QueryRows(
                       *Format<"SELECT k, v, score FROM bench_pg_kv WHERE k < {}">(
                           int64_t{500}),
                       [&](const RowView& row) {
                         acc += static_cast<size_t>(*row.Get<int64_t>(0));
                         acc += row.RawTextView(1)->size();
                         return absl::OkStatus();
                       });
                   sink += acc;
                 }));
        PrintRow("pg_pool: pipelined 64x async fanout", 100,
                 MeasureSamples(10, 100, [&](int iter) {
                   std::vector<a11::Future<ResultSet>> futs;
                   futs.reserve(64);
                   for (int j = 0; j < 64; ++j) {
                     futs.push_back(pool.QueryAsync(
                         *Format<"SELECT v FROM bench_pg_kv WHERE k = {}">(
                             int64_t{(iter * 64 + j) % 1000})));
                   }
                   for (auto& f : futs) {
                     auto r = f.Await();
                     sink += (*r)[0].Get<BorrowedText>(0)->value.size();
                   }
                 }));
        auto blob_256k = std::make_shared<const std::string>(256 * 1024, '\x5a');
        PrintRow("pg_pool: bytea 256KiB echo roundtrip", 100,
                 MeasureSamples(10, 100, [&](int) {
                   auto rs = pool.Query(*Format<"SELECT {}::bytea">(
                       SqlValue::SharedBlob(blob_256k)));
                   sink += (*rs)[0].Get<OwnedBlob>(0)->bytes.size();
                 }));
        RunRelationalWorkload("postgres", pool, 500, 300, &sink);
        (void)pool.Execute("DROP TABLE IF EXISTS bench_pg_kv"_sql);
        pool.Close();
      }
    }
  }
#endif

  (void)sink;
  return 0;
}
