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

// External consumer proof for `a11::sql` + `a11::sql_sqlite` using ONLY
// installed public headers (no PostgreSQL, OpenSSL, Boost, libuv, or a11x).

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <optional>
#include <string>

#include "a11/sql/sql.h"
#include "a11/sql/sqlite.h"

namespace consumer {

// 1. ADL-bound domain type (no edits to A11).
struct TenantId {
  int64_t raw = 0;
  bool operator==(const TenantId&) const = default;
};

absl::Status A11SqlBind(a11::sql::BindContext& ctx, const TenantId& id) {
  return ctx.BindInt64(id.raw);
}

absl::StatusOr<TenantId> A11SqlRead(a11::sql::TypeTag<TenantId>,
                                    a11::sql::ReadContext& ctx) {
  auto v = ctx.Read<int64_t>();
  if (!v.ok()) return v.status();
  if (*v <= 0) return absl::InvalidArgumentError("tenant id must be positive");
  return TenantId{*v};
}

// 2. Third-party value type adapted via external Binder/Reader trait.
struct ThirdPartyMoney {
  int64_t cents = 0;
  bool operator==(const ThirdPartyMoney&) const = default;
};

// 3. Explicit representation adapter.
struct AsLowerText {
  std::string_view text;
};

absl::Status A11SqlBind(a11::sql::BindContext& ctx, const AsLowerText& v) {
  std::string lowered(v.text);
  std::transform(lowered.begin(), lowered.end(), lowered.begin(),
                 [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  return ctx.BindText(std::move(lowered));
}

// 4. Validated non-default-constructible reader type.
class NonEmptyEmail {
 public:
  NonEmptyEmail() = delete;
  static absl::StatusOr<NonEmptyEmail> Create(std::string value) {
    if (value.empty() || value.find('@') == std::string::npos) {
      return absl::InvalidArgumentError("invalid email");
    }
    return NonEmptyEmail(std::move(value));
  }
  [[nodiscard]] const std::string& value() const noexcept { return value_; }

 private:
  explicit NonEmptyEmail(std::string value) : value_(std::move(value)) {}
  std::string value_;
};

absl::StatusOr<NonEmptyEmail> A11SqlRead(a11::sql::TypeTag<NonEmptyEmail>,
                                         a11::sql::ReadContext& ctx) {
  auto s = ctx.Read<std::string>();
  if (!s.ok()) return s.status();
  return NonEmptyEmail::Create(std::move(*s));
}

// 5. Invalid implicit conversion check (type convertible to int64_t is NOT
//    implicitly Bindable unless explicitly opted in).
struct UnadaptedConvertible {
  operator int64_t() const { return 7; }
};

}  // namespace consumer

template <>
struct a11::sql::Binder<consumer::ThirdPartyMoney> {
  static absl::Status Bind(a11::sql::BindContext& ctx,
                           const consumer::ThirdPartyMoney& m) {
    return ctx.BindInt64(m.cents);
  }
};

template <>
struct a11::sql::Reader<consumer::ThirdPartyMoney> {
  static absl::StatusOr<consumer::ThirdPartyMoney> Read(
      a11::sql::ReadContext& ctx) {
    auto v = ctx.Read<int64_t>();
    if (!v.ok()) return v.status();
    return consumer::ThirdPartyMoney{*v};
  }
};

// Compile-time extensibility & safety assertions on installed headers:
static_assert(a11::sql::Bindable<consumer::TenantId>);
static_assert(a11::sql::Bindable<const consumer::TenantId&>);
static_assert(a11::sql::Bindable<std::optional<consumer::TenantId>>);
static_assert(a11::sql::Bindable<consumer::ThirdPartyMoney>);
static_assert(a11::sql::Bindable<consumer::AsLowerText>);
static_assert(a11::sql::Readable<consumer::TenantId>);
static_assert(a11::sql::Readable<consumer::ThirdPartyMoney>);
static_assert(a11::sql::Readable<consumer::NonEmptyEmail>);
static_assert(a11::sql::Readable<std::optional<consumer::NonEmptyEmail>>);
static_assert(!a11::sql::Bindable<consumer::UnadaptedConvertible>);

int main() {
  using namespace a11::sql::literals;
  a11::sql::SqliteOptions opts;
  opts.path = ":memory:";
  auto db = a11::sql::SqliteConnection::Factory::CreateUnique(opts);
  if (!db.ok()) {
    std::fprintf(stderr, "open failed: %s\n", db.status().ToString().c_str());
    return 1;
  }
  auto ddl = (*db)->Execute(
      "CREATE TABLE orders (tenant_id INTEGER NOT NULL, "
      "email TEXT NOT NULL, amount INTEGER NOT NULL, note TEXT)"_sql);
  if (!ddl.ok()) return 2;

  const consumer::TenantId tenant{42};
  const consumer::ThirdPartyMoney money{1999};
  const std::optional<consumer::TenantId> no_note_guard{};
  (void)no_note_guard;
  auto q = a11::sql::Format<
      "INSERT INTO orders (tenant_id, email, amount, note) "
      "VALUES ({}, {}, {}, {})">(
      tenant, consumer::AsLowerText{"Alice@Example.COM"}, money,
      std::optional<std::string>{});
  if (!q.ok()) return 3;
  if (!(*db)->Execute(*q).ok()) return 4;

  auto rs = (*db)->Query(
      "SELECT tenant_id, email, amount, note FROM orders"_sql);
  if (!rs.ok() || rs->size() != 1u) return 5;
  auto got_tenant = (*rs)[0].Get<consumer::TenantId>(0);
  auto got_email = (*rs)[0].Get<consumer::NonEmptyEmail>(1);
  auto got_money = (*rs)[0].Get<consumer::ThirdPartyMoney>(2);
  auto got_note = (*rs)[0].Get<std::optional<consumer::NonEmptyEmail>>(3);
  if (!got_tenant.ok() || *got_tenant != tenant) return 6;
  if (!got_email.ok() || got_email->value() != "alice@example.com") return 7;
  if (!got_money.ok() || *got_money != money) return 8;
  if (!got_note.ok() || got_note->has_value()) return 9;
  return 0;
}
