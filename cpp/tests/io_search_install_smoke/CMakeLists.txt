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
project(io_search_consumer LANGUAGES CXX)
option(A11_IO_ONLY "Consume only io" OFF)
option(A11_IO_BYTES_ONLY "Consume only pure byte headers" OFF)
option(A11_LIGHTWEIGHT_ONLY "Consume read and ordered-table headers" OFF)
option(A11_FLOW_LANG_ONLY "Consume language tooling without runtime" OFF)
if(A11_FLOW_LANG_ONLY)
  find_package(a11 CONFIG REQUIRED COMPONENTS flow_lang)
elseif(A11_LIGHTWEIGHT_ONLY)
  find_package(a11 CONFIG REQUIRED COMPONENTS io_read search_headers)
elseif(A11_IO_BYTES_ONLY)
  find_package(a11 CONFIG REQUIRED COMPONENTS io_bytes)
elseif(A11_IO_ONLY)
  find_package(a11 CONFIG REQUIRED COMPONENTS io)
else()
  find_package(a11 CONFIG REQUIRED COMPONENTS search)
endif()
foreach(unrelated IN ITEMS a11::core a11::data a11::net a11::nodes
    a11::service a11::actions)
  if(TARGET ${unrelated})
    message(FATAL_ERROR "Unexpected component ${unrelated}")
  endif()
endforeach()
if(A11_LIGHTWEIGHT_ONLY OR A11_FLOW_LANG_ONLY)
  foreach(unrelated IN ITEMS a11::io a11::blocking a11::concurrency Thread)
    if(TARGET ${unrelated})
      message(FATAL_ERROR "Unexpected runtime component ${unrelated}")
    endif()
  endforeach()
  add_executable(consume lightweight.cc)
else()
  add_executable(consume main.cc)
endif()
if(A11_FLOW_LANG_ONLY)
  target_compile_definitions(consume PRIVATE A11_FLOW_LANG_ONLY=1)
  target_link_libraries(consume PRIVATE a11::flow_lang)
elseif(A11_LIGHTWEIGHT_ONLY)
  target_link_libraries(consume PRIVATE a11::io_read a11::search_headers)
elseif(A11_IO_BYTES_ONLY)
  target_compile_definitions(consume PRIVATE A11_IO_BYTES_ONLY=1)
  target_link_libraries(consume PRIVATE a11::io_bytes)
elseif(A11_IO_ONLY)
  target_compile_definitions(consume PRIVATE A11_IO_ONLY=1)
  target_link_libraries(consume PRIVATE a11::io)
else()
  target_link_libraries(consume PRIVATE a11::search)
endif()
target_compile_options(consume PRIVATE
    $<$<CXX_COMPILER_ID:AppleClang,Clang,GNU>:-fno-exceptions>)
enable_testing()
add_test(NAME consume COMMAND consume)
