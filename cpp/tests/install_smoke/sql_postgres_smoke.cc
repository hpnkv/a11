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

// External consumer proof for `a11::sql_postgres` without SQLite or any ORM.

#include <cstdio>
#include <cstdlib>

#include <absl/strings/numbers.h>

#include "a11/sql/postgres.h"
#include "a11/sql/sql.h"

int main() {
  using namespace a11::sql::literals;

  // Verify dialect-specific Postgres relational extension compiles & renders
  // cleanly with zero SQLite/ORM headers linked.
  a11::sql::SelectSpec spec;
  spec.table = "articles";
  spec.projections = {{a11::sql::Expr::Col("id")}};
  spec.where = a11::sql::PgFtsMatchExpr(
      "english", {a11::sql::Expr::Col("title")}, "trusted & sql");
  spec.row_lock = a11::sql::RowLockMode::kForUpdateSkipLocked;
  auto plan = a11::sql::CompileSelect(
      spec, a11::sql::BackendCapabilities::DefaultPostgres());
  if (!plan.ok() || plan->statements.size() != 1u) {
    std::fprintf(stderr, "CompileSelect failed: %s\n",
                 plan.status().ToString().c_str());
    return 1;
  }
  auto rendered = plan->statements[0].Render(a11::sql::Dialect::kPostgres);
  if (!rendered.ok()) return 2;

  // Verify PgTextArray BackendEncoder works standalone.
  a11::sql::PgTextArray tags({"a", "b,c"});
  auto q = a11::sql::Format<"SELECT {}">(
      a11::sql::EncodeFor<a11::sql::PostgresTag>(tags));
  if (!q.ok()) return 3;

  // Optional live check when disposable Postgres env is provided.
  if (const char* port_env = std::getenv("A11_TEST_POSTGRES_PORT")) {
    int port = 5432;
    if (absl::SimpleAtoi(port_env, &port)) {
      a11::sql::PostgresOptions opts;
      opts.host = std::getenv("A11_TEST_POSTGRES_HOST")
                      ? std::getenv("A11_TEST_POSTGRES_HOST")
                      : "127.0.0.1";
      opts.port = static_cast<uint16_t>(port);
      opts.user = std::getenv("A11_TEST_POSTGRES_USER")
                      ? std::getenv("A11_TEST_POSTGRES_USER")
                      : "a11test";
      opts.password = std::getenv("A11_TEST_POSTGRES_PASSWORD")
                          ? std::getenv("A11_TEST_POSTGRES_PASSWORD")
                          : "a11testpass";
      opts.database = std::getenv("A11_TEST_POSTGRES_DB")
                          ? std::getenv("A11_TEST_POSTGRES_DB")
                          : "a11test";
      opts.ssl_mode = "disable";
      a11::sql::PostgresPool pool(opts);
      auto rs = pool.Query("SELECT 7"_sql);
      if (!rs.ok() || rs->size() != 1u || *(*rs)[0].Get<int64_t>(0) != 7) {
        return 4;
      }
      pool.Close();
    }
  }
  return 0;
}
