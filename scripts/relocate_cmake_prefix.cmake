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

if(NOT IS_DIRECTORY "${A11_RELOCATE_PREFIX}")
  message(FATAL_ERROR "A11_RELOCATE_PREFIX must name a dependency prefix")
endif()
set(prefix "${A11_RELOCATE_PREFIX}")
file(REAL_PATH "${prefix}" real_prefix)
file(
  GLOB_RECURSE
  metadata
  "${prefix}/lib/*.cmake"
  "${prefix}/lib64/*.cmake"
  "${prefix}/share/*.cmake"
  "${prefix}/lib/*.pc"
  "${prefix}/lib64/*.pc"
  "${prefix}/share/*.pc")
foreach(path IN LISTS metadata)
  get_filename_component(directory "${path}" DIRECTORY)
  file(RELATIVE_PATH relative "${directory}" "${prefix}")
  string(REGEX REPLACE "/$" "" relative "${relative}")
  file(READ "${path}" original)
  set(content "${original}")
  if(path MATCHES "[.]pc$")
    set(anchor "\${pcfiledir}")
    string(REPLACE "\${CMAKE_CURRENT_LIST_DIR}" "${anchor}" content
                   "${content}")
  else()
    set(anchor "\${CMAKE_CURRENT_LIST_DIR}")
  endif()
  foreach(previous IN ITEMS "${prefix}" "${real_prefix}")
    string(REPLACE "${previous}" "${anchor}/${relative}" content "${content}")
  endforeach()
  string(
    REGEX
    REPLACE
      "/([A-Za-z0-9_. +:-]+/)*System/Library/Frameworks/([A-Za-z0-9_]+)[.]framework"
      "-framework \\2"
      content
      "${content}")
  if(NOT content STREQUAL original)
    file(WRITE "${path}" "${content}")
  endif()
endforeach()
