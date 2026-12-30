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

#include <cmath>
#include <cstdint>
#include <iostream>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <absl/status/status.h>
#include <absl/status/status_macros.h>
#include <absl/status/statusor.h>
#include <absl/strings/numbers.h>
#include <nlohmann/json.hpp>

#include "a11/sql/adapters/json.h"
#include "a11/sql/adapters/uuid.h"
#include "a11/sql/postgres.h"
#include "a11/sql/sql.h"
#include "a11/sql/sqlite.h"

namespace {

using namespace a11::sql;

struct CliArgs {
  std::string driver{};
  std::string mode{};
  std::string table = "cross_lang_items";
  std::string sqlite_path{};
  std::string pg_host = "127.0.0.1";
  uint16_t pg_port = 5432;
  std::string pg_user = "a11test";
  std::string pg_password{};
  std::string pg_db = "a11test";
};

absl::StatusOr<CliArgs> ParseArgs(int argc, char** argv) {
  CliArgs out;
  for (int i = 1; i < argc; ++i) {
    std::string_view arg(argv[i]);
    auto take_val = [&](std::string_view prefix, std::string* dst) -> bool {
      if (arg.starts_with(prefix)) {
        *dst = std::string(arg.substr(prefix.size()));
        return true;
      }
      return false;
    };
    std::string port_str;
    if (take_val("--driver=", &out.driver) || take_val("--mode=", &out.mode) ||
        take_val("--table=", &out.table) ||
        take_val("--path=", &out.sqlite_path) ||
        take_val("--host=", &out.pg_host) ||
        take_val("--user=", &out.pg_user) ||
        take_val("--password=", &out.pg_password) ||
        take_val("--db=", &out.pg_db)) {
      continue;
    }
    if (take_val("--port=", &port_str)) {
      int port = 0;
      if (!absl::SimpleAtoi(port_str, &port) || port <= 0 || port > 65535) {
        return absl::InvalidArgumentError("Invalid --port value");
      }
      out.pg_port = static_cast<uint16_t>(port);
      continue;
    }
    return absl::InvalidArgumentError(
        absl::StrCat("Unknown argument: ", arg));
  }
  if (out.driver != "sqlite" && out.driver != "postgres") {
    return absl::InvalidArgumentError("--driver must be 'sqlite' or 'postgres'");
  }
  if (out.mode != "write" && out.mode != "verify_and_mutate") {
    return absl::InvalidArgumentError(
        "--mode must be 'write' or 'verify_and_mutate'");
  }
  return out;
}

absl::Status EnsureTable(Database& db, const std::string& table_name) {
  TableSchema schema;
  schema.name = table_name;
  schema.if_not_exists = true;
  schema.columns = {
      ColumnSchema{"id", LogicalType::kInt64, false, true},
      ColumnSchema{"uid", LogicalType::kUuid, false},
      ColumnSchema{"name", LogicalType::kText, false},
      ColumnSchema{"payload", LogicalType::kBlob, false},
      ColumnSchema{"meta", LogicalType::kJson, false},
      ColumnSchema{"score", LogicalType::kDouble, false},
      ColumnSchema{"active", LogicalType::kBool, false},
  };
  return db.ApplyMigration(schema);
}

absl::Status RunWrite(Database& db, const std::string& table_name) {
  ABSL_RETURN_IF_ERROR(EnsureTable(db, table_name));
  ABSL_ASSIGN_OR_RETURN(auto tbl, Id(table_name));
  ABSL_ASSIGN_OR_RETURN(
      auto uid, Uuid::Parse("11111111-2222-4333-8444-555555555555"));
  const std::string raw_blob("\x00\x01" "cpp\x00\xff\x7f\x00", 9);
  OwnedBlob blob = OwnedBlob::FromView(raw_blob);
  nlohmann::json meta = {{"origin", "cpp"}, {"count", 42}, {"ok", true}};

  ABSL_ASSIGN_OR_RETURN(
      auto q,
      (Format<"INSERT INTO {:id} (id, uid, name, payload, meta, score, active) "
              "VALUES ({}, {}, {}, {}, {}, {}, {})">(
          tbl, int64_t{101}, uid, std::string("from-cpp-\xce\xb1\xce\xb2\xce\xb3"),
          blob, meta, double{3.25}, true)));
  ABSL_ASSIGN_OR_RETURN(int64_t affected, db.Execute(q));
  if (affected != 1) {
    return absl::InternalError("Expected 1 affected row from C++ write");
  }
  return absl::OkStatus();
}

absl::Status RunVerifyAndMutate(Database& db, const std::string& table_name) {
  ABSL_ASSIGN_OR_RETURN(auto tbl, Id(table_name));
  ABSL_ASSIGN_OR_RETURN(
      auto sel_q,
      (Format<"SELECT id, uid, name, payload, meta, score, active "
              "FROM {:id} WHERE id = {}">(tbl, int64_t{202})));
  ABSL_ASSIGN_OR_RETURN(auto rs, db.Query(sel_q));
  if (rs.size() != 1u) {
    return absl::NotFoundError("Expected Python-written row id=202");
  }
  const Row& row = rs[0];
  ABSL_ASSIGN_OR_RETURN(auto uid, row.Get<Uuid>("uid"));
  ABSL_ASSIGN_OR_RETURN(auto expected_uid,
                        Uuid::Parse("aaaaaaaa-bbbb-4ccc-8ddd-eeeeeeeeeeee"));
  if (!(uid == expected_uid)) {
    return absl::DataLossError(
        absl::StrCat("UUID mismatch from Python: got ", uid.str()));
  }
  ABSL_ASSIGN_OR_RETURN(auto name, row.Get<std::string>("name"));
  if (name != "from-py-\xce\xb4\xcf\xb5\xce\xb6") {
    return absl::DataLossError(absl::StrCat("Name mismatch: got ", name));
  }
  ABSL_ASSIGN_OR_RETURN(auto payload, row.Get<OwnedBlob>("payload"));
  const std::string expected_blob("\x00py\x00\x02\xfe\x80\x00" "end", 11);
  if (payload.bytes != expected_blob) {
    return absl::DataLossError("BLOB mismatch on Python-written row");
  }
  ABSL_ASSIGN_OR_RETURN(auto meta, row.Get<nlohmann::json>("meta"));
  const nlohmann::json expected_meta = {
      {"origin", "python"}, {"items", {1, 2, 3}}, {"nested", {{"k", "v"}}}};
  if (meta != expected_meta) {
    return absl::DataLossError(
        absl::StrCat("JSON mismatch: got ", meta.dump()));
  }
  ABSL_ASSIGN_OR_RETURN(auto score, row.Get<double>("score"));
  if (std::fabs(score - 7.5) > 1e-9) {
    return absl::DataLossError("Score mismatch on Python-written row");
  }
  ABSL_ASSIGN_OR_RETURN(auto active, row.Get<bool>("active"));
  if (active) {
    return absl::DataLossError("Expected active=false on Python-written row");
  }

  // Mutate Python's row 202 and insert a brand new C++ row 303.
  const std::string mutated_blob("\x00mut\x00\xff", 6);
  ABSL_ASSIGN_OR_RETURN(
      auto upd_q,
      (Format<"UPDATE {:id} SET name = {}, payload = {}, active = {} "
              "WHERE id = {}">(tbl, std::string("mutated-by-cpp"),
                               OwnedBlob::FromView(mutated_blob), true,
                               int64_t{202})));
  ABSL_ASSIGN_OR_RETURN(int64_t updated, db.Execute(upd_q));
  if (updated != 1) {
    return absl::InternalError("Expected 1 row updated in C++ mutation");
  }

  ABSL_ASSIGN_OR_RETURN(
      auto uid303, Uuid::Parse("33333333-4444-4555-8666-777777777777"));
  const std::string blob303("\x00\xff\x00\xaa", 4);
  nlohmann::json meta303 = {{"origin", "cpp-followup"}, {"step", 2}};
  ABSL_ASSIGN_OR_RETURN(
      auto ins_q,
      (Format<"INSERT INTO {:id} (id, uid, name, payload, meta, score, active) "
              "VALUES ({}, {}, {}, {}, {}, {}, {})">(
          tbl, int64_t{303}, uid303, std::string("inserted-by-cpp"),
          OwnedBlob::FromView(blob303), meta303, double{-12.5}, false)));
  ABSL_ASSIGN_OR_RETURN(int64_t inserted, db.Execute(ins_q));
  if (inserted != 1) {
    return absl::InternalError("Expected 1 row inserted for id=303");
  }
  return absl::OkStatus();
}

absl::Status Run(const CliArgs& args) {
  std::unique_ptr<Database> db;
  if (args.driver == "sqlite") {
    SqliteOptions opts;
    opts.path = args.sqlite_path;
    ABSL_ASSIGN_OR_RETURN(auto conn,
                          SqliteConnection::Factory::CreateUnique(opts));
    db = std::move(conn);
  } else {
    PostgresOptions opts;
    opts.host = args.pg_host;
    opts.port = args.pg_port;
    opts.user = args.pg_user;
    opts.password = args.pg_password;
    opts.database = args.pg_db;
    opts.ssl_mode = "disable";
    opts.pool_size = 2;
    opts.connect_timeout_ms = 5000;
    opts.io_timeout_ms = 10000;
    auto pool = std::make_unique<PostgresPool>(opts);
    ABSL_RETURN_IF_ERROR(pool->Ping());
    db = std::move(pool);
  }

  absl::Status st;
  if (args.mode == "write") {
    st = RunWrite(*db, args.table);
  } else {
    st = RunVerifyAndMutate(*db, args.table);
  }
  db->Close();
  return st;
}

}  // namespace

int main(int argc, char** argv) {
  auto args = ParseArgs(argc, argv);
  if (!args.ok()) {
    std::cerr << "Argument error: " << args.status() << "\n";
    return 2;
  }
  absl::Status st = Run(*args);
  if (!st.ok()) {
    std::cerr << "Cross-language helper failed: " << st << "\n";
    return 1;
  }
  return 0;
}
