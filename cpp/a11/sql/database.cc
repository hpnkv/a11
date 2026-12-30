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

#include "a11/sql/database.h"

#include <absl/status/status.h>
#include <absl/status/status_macros.h>
#include <absl/strings/cord.h>

namespace a11::sql {
namespace {
constexpr std::string_view kStopStreamingPayloadKey =
    "a11.sql.stop_streaming";
}  // namespace

absl::Status StopStreaming() {
  absl::Status st = absl::CancelledError("Row streaming stopped early");
  st.SetPayload(kStopStreamingPayloadKey, absl::Cord("1"));
  return st;
}

bool IsStopStreaming(const absl::Status& status) noexcept {
  return absl::IsCancelled(status) &&
         status.GetPayload(kStopStreamingPayloadKey).has_value();
}

absl::StatusOr<Row> Executor::QueryOne(const class Query& query,
                                       const QueryOptions& options) {
  ABSL_ASSIGN_OR_RETURN(auto rs, Query(query, options));
  if (rs.rows.empty()) {
    return absl::NotFoundError("Expected exactly one SQL row, got zero");
  }
  if (rs.rows.size() > 1) {
    return absl::FailedPreconditionError(
        "Expected exactly one SQL row, got multiple");
  }
  return std::move(rs.rows[0]);
}

absl::StatusOr<std::optional<Row>> Executor::QueryOptional(
    const class Query& query, const QueryOptions& options) {
  ABSL_ASSIGN_OR_RETURN(auto rs, Query(query, options));
  if (rs.rows.empty()) {
    return std::optional<Row>{std::nullopt};
  }
  if (rs.rows.size() > 1) {
    return absl::FailedPreconditionError(
        "Expected at most one SQL row, got multiple");
  }
  return std::optional<Row>{std::move(rs.rows[0])};
}

absl::StatusOr<std::unique_ptr<PreparedStatement>> Executor::Prepare(
    const class Query& /*template_query*/) {
  return UnsupportedFeatureError(BackendFeature::kPreparedStatements,
                                 GetDialect(), "prepare");
}

absl::StatusOr<ResultSet> Executor::Select(const SelectSpec& spec,
                                           const QueryOptions& options) {
  ABSL_ASSIGN_OR_RETURN(auto plan, CompileSelect(spec, Capabilities()));
  return Query(plan.statements.front(), options);
}

absl::StatusOr<ResultSet> Executor::Insert(const InsertSpec& spec,
                                           const QueryOptions& options) {
  ABSL_ASSIGN_OR_RETURN(auto plan, CompileInsert(spec, Capabilities()));
  if (!spec.returning.empty()) {
    return Query(plan.statements.front(), options);
  }
  ABSL_ASSIGN_OR_RETURN(int64_t affected,
                        Execute(plan.statements.front(), options));
  ResultSet rs;
  rs.affected_rows = affected;
  return rs;
}

absl::StatusOr<ResultSet> Executor::Update(const UpdateSpec& spec,
                                           const QueryOptions& options) {
  ABSL_ASSIGN_OR_RETURN(auto plan, CompileUpdate(spec, Capabilities()));
  if (!spec.returning.empty()) {
    return Query(plan.statements.front(), options);
  }
  ABSL_ASSIGN_OR_RETURN(int64_t affected,
                        Execute(plan.statements.front(), options));
  ResultSet rs;
  rs.affected_rows = affected;
  return rs;
}

absl::StatusOr<ResultSet> Executor::Delete(const DeleteSpec& spec,
                                           const QueryOptions& options) {
  ABSL_ASSIGN_OR_RETURN(auto plan, CompileDelete(spec, Capabilities()));
  if (!spec.returning.empty()) {
    return Query(plan.statements.front(), options);
  }
  ABSL_ASSIGN_OR_RETURN(int64_t affected,
                        Execute(plan.statements.front(), options));
  ResultSet rs;
  rs.affected_rows = affected;
  return rs;
}

absl::Status Executor::ApplyMigration(const MigrationOp& op,
                                      const QueryOptions& options) {
  ABSL_ASSIGN_OR_RETURN(auto plan, CompileMigration(op, Capabilities()));
  for (const auto& stmt : plan.statements) {
    ABSL_RETURN_IF_ERROR(Execute(stmt, options).status());
  }
  return absl::OkStatus();
}

absl::StatusOr<ResultSet> Executor::QueryRaw(
    const ExplicitRawSql& /*raw*/, const QueryOptions& /*options*/) {
  return absl::PermissionDeniedError(
      "Explicit raw SQL execution is disabled on this connection");
}

absl::StatusOr<int64_t> Executor::ExecuteRaw(
    const ExplicitRawSql& /*raw*/, const QueryOptions& /*options*/) {
  return absl::PermissionDeniedError(
      "Explicit raw SQL execution is disabled on this connection");
}

}  // namespace a11::sql
