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

#ifndef A11_SQL_ADAPTERS_TIME_H_
#define A11_SQL_ADAPTERS_TIME_H_

#include <absl/status/status.h>
#include <absl/status/statusor.h>
#include <absl/time/time.h>

#include "a11/sql/bind.h"
#include "a11/sql/read.h"

namespace a11::sql {

// Explicit absl::Time representation helpers:
//   - a11::sql::UnixMicros(t): signed 64-bit microseconds since Unix epoch
//   - a11::sql::Iso8601Utc(t): RFC 3339 / ISO-8601 UTC text with microsecond
//     precision ("2026-12-30T15:43:40.123456Z")
//
// Direct absl::Time binding/reading is intentionally opt-in via this header
// (or via explicit UnixMicros / Iso8601Utc wrappers) so representation choice
// is always clear. Including this header binds/reads bare absl::Time as
// Iso8601Utc (matching PostgreSQL TIMESTAMPTZ and portable UTC TEXT).
template <>
struct Binder<absl::Time> {
  static absl::Status Bind(BindContext& ctx, const absl::Time& value) {
    return ctx.Bind(Iso8601Utc(value));
  }
};

template <>
struct Reader<absl::Time> {
  static absl::StatusOr<absl::Time> Read(ReadContext& ctx) {
    auto iso = ctx.Read<Iso8601Utc>();
    if (!iso.ok()) {
      return iso.status();
    }
    return iso->value;
  }
};

}  // namespace a11::sql

#endif  // A11_SQL_ADAPTERS_TIME_H_
