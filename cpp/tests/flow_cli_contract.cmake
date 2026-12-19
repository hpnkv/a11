# Copyright 2026 The A11 Authors
# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.28)
if(NOT IS_DIRECTORY "${A11_TEST_ROOT}")
  file(MAKE_DIRECTORY "${A11_TEST_ROOT}")
endif()
set(directory "${A11_TEST_ROOT}/Unicode 雪 λ 😀")
file(MAKE_DIRECTORY "${directory}")
set(source "${directory}/program.flow")
file(WRITE "${source}" "flow { out result: string\n\"hello\" -> result\n}\n")

function(run_tool expected)
  execute_process(COMMAND "${A11_FLOW_TOOL}" ${ARGN}
    RESULT_VARIABLE code OUTPUT_VARIABLE output ERROR_VARIABLE errors TIMEOUT 15)
  if(NOT code STREQUAL "${expected}")
    message(FATAL_ERROR "Flow tool failed (${code}): ${output}${errors}")
  endif()
endfunction()

run_tool(0 check "${source}")
file(READ "${source}" before_format)
run_tool(1 fmt --in-place "${source}")
file(READ "${source}" after_format)
if(before_format STREQUAL after_format)
  message(FATAL_ERROR "The formatter fixture did not exercise a file write")
endif()
run_tool(0 fmt --check "${source}")
if(A11_FLOW_INTERPRETER)
  execute_process(COMMAND "${A11_FLOW_INTERPRETER}" --check "${source}"
    RESULT_VARIABLE code OUTPUT_VARIABLE output ERROR_VARIABLE errors TIMEOUT 15)
  if(NOT code STREQUAL "0")
    message(FATAL_ERROR "Flow interpreter failed (${code}): ${output}${errors}")
  endif()
  execute_process(COMMAND "${A11_FLOW_INTERPRETER}" "${source}"
    RESULT_VARIABLE code OUTPUT_VARIABLE output ERROR_VARIABLE errors TIMEOUT 15)
  if(NOT code STREQUAL "0")
    message(FATAL_ERROR "Flow execution failed (${code}): ${output}${errors}")
  endif()
endif()

file(WRITE "${A11_TEST_ROOT}/request.bin" "")
set(line_end "\r\n")
if(CMAKE_HOST_WIN32)
  # file(APPEND) already expands LF through the host's text stream.
  set(line_end "\n")
endif()
foreach(request IN ITEMS
    "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{\"capabilities\":{}}}"
    "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"shutdown\",\"params\":null}"
    "{\"jsonrpc\":\"2.0\",\"method\":\"exit\"}")
  string(LENGTH "${request}" length)
  file(APPEND "${A11_TEST_ROOT}/request.bin" "Content-Length: ${length}${line_end}${line_end}${request}")
endforeach()
execute_process(COMMAND "${A11_FLOW_TOOL}" serve --protocol lsp
  INPUT_FILE "${A11_TEST_ROOT}/request.bin"
  OUTPUT_FILE "${A11_TEST_ROOT}/response.bin"
  RESULT_VARIABLE code ERROR_VARIABLE errors TIMEOUT 15)
if(NOT code STREQUAL "0")
  message(FATAL_ERROR "LSP failed (${code}): ${errors}")
endif()
file(READ "${A11_TEST_ROOT}/response.bin" response HEX)
if(NOT response MATCHES "0d0a0d0a" OR response MATCHES "0d0d0a")
  message(FATAL_ERROR "LSP output does not preserve CRLF byte framing: ${response}")
endif()
