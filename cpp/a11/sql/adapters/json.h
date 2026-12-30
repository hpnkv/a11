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

#ifndef A11_SQL_ADAPTERS_JSON_H_
#define A11_SQL_ADAPTERS_JSON_H_

#include <string>
#include <string_view>

#include <absl/status/status.h>
#include <absl/status/statusor.h>
#include <nlohmann/json.hpp>

#include "a11/sql/bind.h"
#include "a11/sql/read.h"

namespace a11::sql {

// Optional adapter binding/reading nlohmann::json through SqlValue::Json.
// Keeps nlohmann_json out of a11::sql core unless callers include this header.
template <>
struct Binder<nlohmann::json> {
  static absl::Status Bind(BindContext& ctx, const nlohmann::json& value) {
    return ctx.BindJson(
        value.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace));
  }
};

template <>
struct Reader<nlohmann::json> {
  static absl::StatusOr<nlohmann::json> Read(ReadContext& ctx) {
    auto text = ctx.Read<BorrowedText>();
    if (!text.ok()) {
      return text.status();
    }
    nlohmann::json parsed =
        nlohmann::json::parse(text->value.begin(), text->value.end(),
                              /*cb=*/nullptr, /*allow_exceptions=*/false);
    if (parsed.is_discarded()) {
      return ctx.ColumnError(absl::StatusCode::kInvalidArgument,
                             "malformed JSON document");
    }
    return parsed;
  }
};

}  // namespace a11::sql

#endif  // A11_SQL_ADAPTERS_JSON_H_
