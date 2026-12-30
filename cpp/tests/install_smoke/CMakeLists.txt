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

cmake_minimum_required(VERSION 3.28)
project(a11_install_smoke LANGUAGES CXX)

set(A11_SMOKE_COMPONENTS
    ""
    CACHE STRING "A11 components to discover")
if(A11_SMOKE_COMPONENTS STREQUAL "core")
  add_library(CURL::libcurl SHARED IMPORTED)
  set_target_properties(CURL::libcurl PROPERTIES IMPORTED_LOCATION
                                                 "/unrelated/libcurl.so")
endif()
find_package(a11 CONFIG REQUIRED COMPONENTS ${A11_SMOKE_COMPONENTS})
if(A11_SMOKE_FORBIDDEN_PREFIX)
  cmake_path(CONVERT "${A11_SMOKE_FORBIDDEN_PREFIX}" TO_CMAKE_PATH_LIST
             A11_SMOKE_FORBIDDEN_PREFIX NORMALIZE)
  get_property(imported_targets DIRECTORY PROPERTY IMPORTED_TARGETS)
  foreach(target IN LISTS imported_targets)
    foreach(property IN ITEMS IMPORTED_LOCATION IMPORTED_LOCATION_RELEASE
            IMPORTED_LOCATION_DEBUG IMPORTED_LOCATION_RELWITHDEBINFO
            IMPORTED_IMPLIB IMPORTED_IMPLIB_RELEASE INTERFACE_INCLUDE_DIRECTORIES)
      get_target_property(paths ${target} ${property})
      foreach(path IN LISTS paths)
        if(IS_ABSOLUTE "${path}")
          cmake_path(IS_PREFIX A11_SMOKE_FORBIDDEN_PREFIX "${path}" NORMALIZE
                     uses_original)
          if(uses_original)
            message(FATAL_ERROR "Installed ${target} uses the original prefix: ${path}")
          endif()
        endif()
      endforeach()
    endforeach()
  endforeach()
endif()
enable_testing()
if(A11_SMOKE_COMPONENTS)
  if(A11_SMOKE_COMPONENTS STREQUAL "sql_sqlite")
    if(TARGET a11::sql_postgres)
      message(FATAL_ERROR "sql_sqlite component unexpectedly exposed a11::sql_postgres")
    endif()
    add_executable(a11_sql_sqlite_component_smoke sql_sqlite_smoke.cc)
    target_link_libraries(a11_sql_sqlite_component_smoke PRIVATE a11::sql_sqlite)
    target_compile_features(a11_sql_sqlite_component_smoke PRIVATE cxx_std_20)
    add_test(NAME a11_sql_sqlite_component_smoke COMMAND a11_sql_sqlite_component_smoke)
    return()
  elseif(A11_SMOKE_COMPONENTS STREQUAL "sql_postgres")
    if(TARGET a11::sql_sqlite OR TARGET a11::sqlite3)
      message(FATAL_ERROR "sql_postgres component unexpectedly exposed SQLite")
    endif()
    add_executable(a11_sql_postgres_component_smoke sql_postgres_smoke.cc)
    target_link_libraries(a11_sql_postgres_component_smoke PRIVATE a11::sql_postgres)
    target_compile_features(a11_sql_postgres_component_smoke PRIVATE cxx_std_20)
    add_test(NAME a11_sql_postgres_component_smoke COMMAND a11_sql_postgres_component_smoke)
    return()
  endif()
  add_executable(a11_component_smoke core_smoke.cc)
  target_link_libraries(a11_component_smoke PRIVATE a11::core)
  add_test(NAME a11_component_smoke COMMAND a11_component_smoke)
  return()
endif()

add_executable(a11_install_smoke smoke.cc)
target_link_libraries(a11_install_smoke PRIVATE a11::service)
if(TARGET a11::audio)
  target_link_libraries(a11_install_smoke PRIVATE a11::audio)
  target_compile_definitions(a11_install_smoke
                             PRIVATE A11_INSTALL_SMOKE_AUDIO=1)
endif()
target_compile_features(a11_install_smoke PRIVATE cxx_std_20)

# The header owns a compiled pattern without including RE2. Only A11's target
# supplies the matching implementation and its static link dependencies.
add_executable(a11_regex_install_smoke regex_smoke.cc)
target_link_libraries(a11_regex_install_smoke PRIVATE a11::regex)
target_compile_features(a11_regex_install_smoke PRIVATE cxx_std_20)
target_compile_options(
  a11_regex_install_smoke
  PRIVATE $<$<CXX_COMPILER_ID:AppleClang,Clang,GNU>:-fno-exceptions>)

add_executable(a11_core_install_smoke core_smoke.cc)
target_link_libraries(a11_core_install_smoke PRIVATE a11::core)
add_executable(a11_uv_install_smoke uv_smoke.cc)
target_link_libraries(a11_uv_install_smoke PRIVATE a11::uv)
add_executable(a11_flow_install_smoke flow_smoke.cc)
target_link_libraries(a11_flow_install_smoke PRIVATE a11::flow_runtime)
if(TARGET a11::flow_actions)
  target_link_libraries(a11_flow_install_smoke PRIVATE a11::flow_actions)
  target_compile_definitions(a11_flow_install_smoke
                             PRIVATE A11_SMOKE_FLOW_ACTIONS)
endif()
if(TARGET a11::http_actions)
  target_link_libraries(a11_flow_install_smoke PRIVATE a11::http_actions)
  target_compile_definitions(a11_flow_install_smoke
                             PRIVATE A11_SMOKE_HTTP_ACTIONS)
endif()
foreach(target IN
        ITEMS a11_install_smoke a11_regex_install_smoke a11_core_install_smoke
              a11_uv_install_smoke a11_flow_install_smoke)
  add_test(NAME ${target} COMMAND ${target})
  set_tests_properties(${target} PROPERTIES ENVIRONMENT "A11_FIBER_WATCHDOG=10"
                                            TIMEOUT 30)
endforeach()
