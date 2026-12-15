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

#ifndef A11_DATA_STATUS_VALUE_H_
#define A11_DATA_STATUS_VALUE_H_

#include <utility>

#include "a11/data/serializable.h"
#include "a11/status.h"

namespace a11 {

/// A typed Status value uses an ordinary data mimetype, never node control.
inline std::string_view A11SerialTag(data::TypeTag<StatusValue>) {
  return "a11.StatusValue";
}

inline absl::StatusOr<nlohmann::json> A11ToJson(const StatusValue& value) {
  return StatusToJson(value.status);
}

inline absl::StatusOr<StatusValue> A11FromJson(data::TypeTag<StatusValue>,
                                               const nlohmann::json& value) {
  ABSL_ASSIGN_OR_RETURN(auto status, StatusFromJson(value));
  return StatusValue{std::move(status)};
}

}  // namespace a11

#endif  // A11_DATA_STATUS_VALUE_H_
