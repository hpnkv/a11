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

#include "a11/json_codec.h"
#include "a11/status.h"

int main() {
  const auto value = a11::ParseJson("{\"answer\":42}", "install smoke");
  return value.ok() && (*value)["answer"] == 42 &&
                 a11::StatusCodeFromHttp(200) == absl::StatusCode::kOk
             ? 0
             : 1;
}
