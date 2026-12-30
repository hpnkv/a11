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

if(NOT A11_BUILD_RUNTIME)
  a11_find_package(NLOHMANN_JSON nlohmann_json 3.12.0 EXACT CONFIG REQUIRED)
  add_executable(a11_bench harness.cc io_search_main.cc io_search_suites.cc)
  target_sources(a11_bench PRIVATE allocation_counter.cc)
  if(UNIX AND NOT EMSCRIPTEN)
    target_compile_definitions(a11_bench PRIVATE A11_BENCH_ALLOCATION_SAMPLES=1)
  endif()
  add_executable(a11::bench ALIAS a11_bench)
  target_include_directories(a11_bench PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/..")
  target_link_libraries(a11_bench PRIVATE a11::io nlohmann_json::nlohmann_json)
  if(WIN32)
    target_link_libraries(a11_bench PRIVATE Psapi.lib)
  endif()
  if(A11_BUILD_SEARCH)
    target_sources(a11_bench PRIVATE search_perf_suites.cc)
    target_link_libraries(a11_bench PRIVATE a11::search)
  else()
    target_compile_definitions(a11_bench PRIVATE A11_BENCH_IO_ONLY=1)
  endif()
  return()
endif()

# The native benchmark binary. Its own executable rather than a mode of a test:
# a benchmark links the whole runtime and runs for minutes, and neither belongs
# in a target CI runs on every commit.
add_executable(a11_bench harness.cc bench_main.cc allocation_counter.cc io_search_suites.cc consumer_suites.cc adoption_suites.cc)
target_sources(a11_bench PRIVATE search_perf_suites.cc)
if(A11_ALLOCATOR STREQUAL "system")
  target_compile_definitions(a11_bench PRIVATE A11_BENCH_ALLOCATION_SAMPLES=1)
endif()
add_executable(a11::bench ALIAS a11_bench)
target_link_libraries(
  a11_bench PRIVATE a11::concurrency a11::data a11::net a11::nodes a11::stores
                    a11::actions a11::service a11::io a11::flow_lang a11::flow_runtime
                    nlohmann_json::nlohmann_json a11::allocator a11::warnings)
target_include_directories(a11_bench PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/..")
# The uv round-trip row includes a11/net/internal/http_transport.h, which pulls
# in uvw; uvw's headers only compile against its own target's definitions.
target_link_libraries(a11_bench PRIVATE uvw::uvw)
if(WIN32)
  target_compile_definitions(a11_bench PRIVATE BOOST_ALL_NO_LIB)
  target_link_libraries(a11_bench PRIVATE Psapi.lib Ws2_32.lib)
endif()

if(A11_BUILD_SEARCH)
  target_link_libraries(a11_bench PRIVATE a11::search)
else()
  target_compile_definitions(a11_bench PRIVATE A11_BENCH_IO_ONLY=1)
endif()

if(A11_BUILD_FLOW_ACTIONS)
  target_link_libraries(a11_bench PRIVATE a11::flow_actions)
  target_compile_definitions(a11_bench PRIVATE A11_BENCH_FLOW_ACTIONS=1)
endif()

add_executable(a11_bench_peer network_peer.cc)
target_link_libraries(a11_bench_peer PRIVATE a11::net a11::warnings)

if(A11_BUILD_RUNTIME AND A11_BUILD_SQLITE)
  target_compile_definitions(a11_bench PRIVATE A11_BENCH_SQLITE=1)
endif()
if(A11_BUILD_RUNTIME AND A11_BUILD_FLOW_ACTIONS)
  target_link_libraries(a11_bench PRIVATE a11::process)
endif()

if(A11_BUILD_HTTP)
  add_executable(a11_http3_bench http3_main.cc)
  target_link_libraries(a11_http3_bench PRIVATE a11::net a11::allocator
      absl::log absl::strings absl::time)
endif()

if(A11_BUILD_HTTP)
  add_executable(a11_http3_wire_bench http3_wire_main.cc)
  target_link_libraries(a11_http3_wire_bench PRIVATE a11::net a11::allocator
      absl::log absl::strings absl::time)
endif()

if(A11_BUILD_SQLITE)
  add_executable(a11_sql_bench sql_bench_main.cc)
  target_link_libraries(a11_sql_bench PRIVATE a11::sql a11::sql_sqlite a11::sqlite3 a11::stores
      a11::allocator absl::strings a11::warnings)
  if(A11_BUILD_POSTGRES)
    target_link_libraries(a11_sql_bench PRIVATE a11::sql_postgres)
    target_compile_definitions(a11_sql_bench PRIVATE A11_BENCH_POSTGRES=1)
  endif()
endif()

if(A11_BUILD_REDIS)
  add_executable(a11_redis_bench redis_bench_main.cc)
  target_link_libraries(a11_redis_bench PRIVATE a11::redis a11::stores
      a11::concurrency a11::data hiredis::hiredis a11::allocator
      absl::strings absl::time a11::warnings)
  target_include_directories(a11_redis_bench PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/..")
endif()
