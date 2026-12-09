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
project(a11_source_consumer LANGUAGES CXX)
include(CTest)
set(BUILD_SHARED_LIBS
    ON
    CACHE BOOL "Parent library linkage")
set(WITH_EXAMPLES
    ON
    CACHE BOOL "Parent dependency option")
set(CMAKE_CXX_STANDARD 17)
set(A11_SOURCE_DIR
    "${CMAKE_CURRENT_LIST_DIR}/../../.."
    CACHE PATH "A11 checkout")
get_filename_component(A11_SOURCE_DIR "${A11_SOURCE_DIR}" REALPATH)
set(A11_SOURCE_SUBDIR
    ""
    CACHE STRING "A11 CMake entry point")
option(A11_SMOKE_FETCHCONTENT "Consume A11 through FetchContent" OFF)
if(A11_SMOKE_FETCHCONTENT)
  include(FetchContent)
  FetchContent_Declare(a11 SOURCE_DIR "${A11_SOURCE_DIR}" SOURCE_SUBDIR
                           "${A11_SOURCE_SUBDIR}" OVERRIDE_FIND_PACKAGE)
  FetchContent_MakeAvailable(a11)
  find_package(a11 CONFIG REQUIRED)
else()
  add_subdirectory("${A11_SOURCE_DIR}/${A11_SOURCE_SUBDIR}" a11
                   EXCLUDE_FROM_ALL)
endif()

if(NOT BUILD_SHARED_LIBS
   OR NOT WITH_EXAMPLES
   OR NOT BUILD_TESTING
   OR NOT CMAKE_CXX_STANDARD EQUAL 17)
  message(FATAL_ERROR "A11 changed a parent project setting")
endif()
if(A11_BUILD_TESTING
   OR A11_BUILD_PYTHON
   OR A11_BUILD_FLOW_TOOL
   OR A11_BUILD_FLOW_INTERPRETER
   OR TARGET thread_test)
  message(FATAL_ERROR "A11 enabled development targets in a consumer")
endif()

configure_file("${A11_SOURCE_DIR}/cpp/a11/uuid.cc" uuid.cc COPYONLY)
get_target_property(core_sources a11_core SOURCES)
list(REMOVE_ITEM core_sources "${A11_SOURCE_DIR}/cpp/a11/uuid.cc")
set_property(TARGET a11_core PROPERTY SOURCES ${core_sources}
                                      "${CMAKE_CURRENT_BINARY_DIR}/uuid.cc")
file(
  GENERATE
  OUTPUT a11-core-path.txt
  CONTENT "$<TARGET_FILE:a11_core>")

add_library(consumer shared.cc)
get_target_property(consumer_type consumer TYPE)
if(NOT consumer_type STREQUAL "SHARED_LIBRARY")
  message(FATAL_ERROR "Parent library must retain shared linkage")
endif()
target_link_libraries(consumer PRIVATE a11::service)
add_executable(a11_source_smoke main.cc)
target_link_libraries(a11_source_smoke PRIVATE consumer)
add_test(NAME a11_source_smoke COMMAND a11_source_smoke)
set_tests_properties(a11_source_smoke
                     PROPERTIES ENVIRONMENT "A11_FIBER_WATCHDOG=10" TIMEOUT 30)
