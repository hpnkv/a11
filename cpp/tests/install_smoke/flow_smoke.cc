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

#include "a11/flow/runtime.h"
#ifdef A11_SMOKE_FLOW_ACTIONS
#include "sdk/flow/actions/flow_actions.h"
#endif
#ifdef A11_SMOKE_HTTP_ACTIONS
#include "sdk/http/actions/http_actions.h"
#endif

int main() {
  const auto program = a11::flow::CompiledProgram::Compile("flow {}", "smoke");
  return program.ok() && a11::flow::MakeEntryHandler(*program).ok() ? 0 : 1;
}
