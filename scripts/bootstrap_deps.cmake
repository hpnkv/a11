# Copyright 2026 The A11 Authors
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.

file(MAKE_DIRECTORY "${A11_DEPS_PREFIX}")
file(
  LOCK "${A11_DEPS_PREFIX}/.a11-deps.lock"
  GUARD PROCESS
  TIMEOUT 3600
  RESULT_VARIABLE result)
if(NOT result STREQUAL "0")
  message(FATAL_ERROR "Cannot lock A11 dependency prefix: ${result}")
endif()
if(NOT A11_BOOTSTRAP_SCRIPT)
  set(A11_BOOTSTRAP_SCRIPT "${CMAKE_CURRENT_LIST_DIR}/bootstrap_wheel_deps.sh")
endif()
execute_process(
  COMMAND
    "${CMAKE_COMMAND}" -E env "A11_DEPS_LOCKED=1"
    "A11_DEPS_PREFIX=${A11_DEPS_PREFIX}" bash
    "${A11_BOOTSTRAP_SCRIPT}" COMMAND_ERROR_IS_FATAL
    ANY)
