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

#ifndef A11_SQL_ADAPTERS_UUID_H_
#define A11_SQL_ADAPTERS_UUID_H_

#include <string>
#include <string_view>

#include <absl/status/status.h>
#include <absl/status/statusor.h>

#include "a11/sql/bind.h"
#include "a11/sql/read.h"

namespace a11::sql {

// Validated canonical lowercase UUID value type usable across SQLite (TEXT)
// and PostgreSQL (UUID).
class Uuid final {
 public:
  static absl::StatusOr<Uuid> Parse(std::string_view text) {
    if (auto st = bind_detail::ValidateUuidText(text); !st.ok()) {
      return st;
    }
    std::string out(text);
    for (char& c : out) {
      if (c >= 'A' && c <= 'F') {
        c = static_cast<char>(c - 'A' + 'a');
      }
    }
    return Uuid(std::move(out));
  }

  [[nodiscard]] const std::string& str() const noexcept { return value_; }
  [[nodiscard]] std::string_view view() const noexcept { return value_; }
  [[nodiscard]] bool operator==(const Uuid& other) const noexcept {
    return value_ == other.value_;
  }

  friend absl::Status A11SqlBind(BindContext& ctx, const Uuid& id) {
    return ctx.BindUuid(id.value_);
  }

  friend absl::StatusOr<Uuid> A11SqlRead(TypeTag<Uuid>, ReadContext& ctx) {
    auto text = ctx.Read<BorrowedText>();
    if (!text.ok()) {
      return text.status();
    }
    auto parsed = Uuid::Parse(text->value);
    if (!parsed.ok()) {
      return ctx.ColumnError(absl::StatusCode::kInvalidArgument,
                             parsed.status().message());
    }
    return parsed;
  }

 private:
  explicit Uuid(std::string value) : value_(std::move(value)) {}
  std::string value_;
};

}  // namespace a11::sql

#endif  // A11_SQL_ADAPTERS_UUID_H_
