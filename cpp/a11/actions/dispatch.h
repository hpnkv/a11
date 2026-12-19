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

#ifndef A11_ACTIONS_DISPATCH_H_
#define A11_ACTIONS_DISPATCH_H_

#include <string_view>

#include <absl/status/status.h>
#include <nlohmann/json.hpp>

#include "a11/status.h"

namespace a11::actions {
// Present only on a receiver's actual pre-handler dispatch rejection. A
// completion Status can arrive before the dispatch receipt; its error code
// alone cannot distinguish an unknown Action from a handler's missing file.
inline constexpr std::string_view kDispatchRejectedPayload =
    "a11.actions.dispatch-rejected";

inline constexpr std::string_view kUnknownActionDispatchReason =
    "unknown-action";
inline constexpr std::string_view kDisabledActionDispatchReason = "no-handler";
inline constexpr std::string_view kOtherDispatchReason = "rejected";

inline std::string DispatchRejectionReason(const absl::Status& status) {
  if (const auto payload = status.GetPayload(kDispatchRejectedPayload)) {
    return std::string(*payload);
  }
  for (const auto& detail : StatusDetails(status)) {
    if (detail.is_object() && detail.contains("type") &&
        detail["type"].is_string() &&
        detail["type"].get_ref<const std::string&>() ==
            kDispatchRejectedPayload &&
        detail.contains("reason") && detail["reason"].is_string()) {
      return detail["reason"].get<std::string>();
    }
  }
  return {};
}

inline bool WasDispatchRejected(const absl::Status& status) {
  return !DispatchRejectionReason(status).empty();
}

inline bool WasActionUnknown(const absl::Status& status) {
  return DispatchRejectionReason(status) == kUnknownActionDispatchReason;
}

inline bool WasActionDisabled(const absl::Status& status) {
  return DispatchRejectionReason(status) == kDisabledActionDispatchReason;
}
}  // namespace a11::actions
#endif
