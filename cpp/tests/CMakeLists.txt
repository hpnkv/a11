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

if(TARGET a11_flow_tool)
  set(flow_cli_interpreter)
  if(TARGET a11_flow_interpreter)
    set(flow_cli_interpreter "$<TARGET_FILE:a11_flow_interpreter>")
  endif()
  add_test(NAME a11_flow_cli_contract
    COMMAND ${CMAKE_COMMAND}
      "-DA11_FLOW_TOOL=$<TARGET_FILE:a11_flow_tool>"
      "-DA11_FLOW_INTERPRETER=${flow_cli_interpreter}"
      "-DA11_TEST_ROOT=${CMAKE_CURRENT_BINARY_DIR}/flow-cli-contract"
      -P "${CMAKE_CURRENT_SOURCE_DIR}/flow_cli_contract.cmake")
  set_tests_properties(a11_flow_cli_contract PROPERTIES TIMEOUT 60)
endif()

if(TARGET a11_c_api)
  add_executable(a11_c_api_conformance_test c_api_conformance_test.c)
  set_target_properties(a11_c_api_conformance_test PROPERTIES
    C_STANDARD 11
    C_STANDARD_REQUIRED ON
    C_EXTENSIONS OFF)
  target_link_libraries(a11_c_api_conformance_test PRIVATE a11::c_api)
  add_test(NAME a11_c_api_conformance_test COMMAND a11_c_api_conformance_test)
  set_tests_properties(a11_c_api_conformance_test PROPERTIES TIMEOUT 30
    ENVIRONMENT "A11_FIBER_WATCHDOG=15")
endif()

add_executable(a11_factory_test factory_test.cc)
target_link_libraries(a11_factory_test PRIVATE a11::core GTest::gtest_main
  a11::warnings)
add_test(NAME a11_factory_test COMMAND a11_factory_test)
set_tests_properties(a11_factory_test PROPERTIES TIMEOUT 10)

add_executable(a11_future_teardown_test future_teardown_test.cc)
target_link_libraries(a11_future_teardown_test PRIVATE a11::concurrency a11::warnings)
add_test(NAME a11_future_teardown_test COMMAND a11_future_teardown_test)
set_tests_properties(a11_future_teardown_test PROPERTIES TIMEOUT 15)

add_executable(a11_concurrency_test
  cancellation_test.cc
  future_combinators_test.cc
  future_wait_test.cc
  notification_wait_group_test.cc
  queue_parallel_test.cc
  semaphore_test.cc
  strand_test.cc
  task_group_test.cc)
target_link_libraries(a11_concurrency_test PRIVATE a11::concurrency
  GTest::gtest_main a11::warnings a11::allocator)
add_test(NAME a11_concurrency_test COMMAND a11_concurrency_test)
set_tests_properties(a11_concurrency_test PROPERTIES TIMEOUT 60
  ENVIRONMENT "A11_FIBER_WATCHDOG=15")

add_executable(a11_core_test
  activity_contract_test.cc
  byte_chunking_test.cc
  data_json_test.cc
  data_types_test.cc
  json_codec_test.cc
  msgpack_decode_test.cc
  msgpack_writer_encoding_test.cc
  string_codec_test.cc
  uuid_test.cc
  future_test.cc
  http1_codec_test.cc
  http1_connection_test.cc
  http3_test.cc
  http2_test.cc
  http2_flow_control_test.cc
  http2_concurrency_test.cc
  http_connect_cleanup_test.cc
  http_url_test.cc
  http_fetch_test.cc
  http_connection_pool_test.cc
  http_download_test.cc
  http_sse_wire_stream_test.cc
  chunk_store_reader_test.cc
  chunk_store_reader_wedge_test.cc
  fiber_reaping_test.cc
  remote_call_wedge_test.cc
  chunk_store_writer_test.cc
  async_node_test.cc
  action_test.cc
  action_log_test.cc
  actions_describe_test.cc
  exception_boundary_test.cc
  service_test.cc
  session_test.cc
  in_process_wire_stream_test.cc
  compressing_wire_stream_test.cc
  wire_stream_with_recv_test.cc
  udp_wire_stream_test.cc
  websocket_wire_stream_test.cc
  local_chunk_store_test.cc
  obs_trace_context_test.cc
  obs_tracer_test.cc
  obs_action_span_test.cc
  obs_session_stream_test.cc)
if(A11_BUILD_SHM_WIRE_STREAM)
  target_sources(a11_core_test PRIVATE shm_wire_stream_test.cc)
endif()
if(A11_BUILD_WEBRTC)
  set_property(SOURCE http3_test.cc APPEND PROPERTY
    COMPILE_DEFINITIONS A11_TEST_WEBRTC=1)
  target_sources(a11_core_test PRIVATE
    signalling_test.cc
    webrtc_wire_stream_test.cc
    multiplexed_binary_channel_test.cc
    path_mtu_test.cc
    websocket_signalling_test.cc)
endif()
# a11::allocator so the suite runs against the allocator the executables ship
# with: swapping malloc under a fiber runtime is exactly the kind of change that
# should be exercised by 200-odd tests rather than only by the benchmark.
target_link_libraries(
  a11_core_test PRIVATE a11::concurrency a11::data a11::net a11::nodes
                        a11::stores a11::actions a11::service a11::obs
                        GTest::gtest_main a11::warnings a11::allocator
                        nlohmann_json::nlohmann_json a11::uv ZLIB::ZLIB
                        OpenSSL::Crypto)
if(A11_ZSTD_TARGET)
  target_link_libraries(a11_core_test PRIVATE ${A11_ZSTD_TARGET})
endif()
add_test(NAME a11_core_test COMMAND a11_core_test)

add_executable(a11_allocator_test allocator_initialization_test.cc)
target_link_libraries(a11_allocator_test PRIVATE GTest::gtest_main
  a11::warnings a11::allocator)
add_test(NAME a11_allocator_test COMMAND a11_allocator_test)
set_tests_properties(a11_allocator_test PROPERTIES TIMEOUT 10)

# Isolate the process-wide executor so the test can inspect its handle list.
add_executable(a11_uv_test uv_loop_test.cc)
target_link_libraries(a11_uv_test PRIVATE a11::uv GTest::gtest_main a11::warnings a11::allocator)
add_test(NAME a11_uv_test COMMAND a11_uv_test)
set_tests_properties(a11_uv_test PROPERTIES TIMEOUT 10)

# The Flow language has its own test binary to check its dependency boundary.
add_executable(a11_flow_test
  flow_complete_test.cc
  flow_diagnostic_test.cc
  flow_discover_test.cc
  flow_dto_test.cc
  flow_emit_json_test.cc
  flow_highlight_test.cc
  flow_inspect_test.cc
  flow_format_test.cc
  flow_fuzzy_test.cc
  flow_module_test.cc
  flow_lexer_test.cc
  flow_navigate_test.cc
  flow_offsets_test.cc
  flow_parser_test.cc
  flow_pattern_test.cc
  flow_resolve_test.cc)
target_link_libraries(
  a11_flow_test PRIVATE a11::flow_lang GTest::gtest_main a11::warnings)
add_test(NAME a11_flow_test COMMAND a11_flow_test)

add_executable(a11_flow_module_codec_test flow_module_codec_test.cc
  flow_module_lsp_test.cc ../a11/flow/tool/lsp.cc)
target_link_libraries(a11_flow_module_codec_test PRIVATE a11::flow_module_codec
  GTest::gtest_main a11::warnings a11::allocator)
add_test(NAME a11_flow_module_codec_test COMMAND a11_flow_module_codec_test)

# The executing half, which does link the node and action layers. Kept out of
# a11_flow_test: the language tests run without the executing half.
add_executable(a11_flow_runtime_test
  flow_interactive_test.cc
  flow_runtime_test.cc
  flow_frame_test.cc
  flow_shape_test.cc
  flow_values_test.cc)
target_link_libraries(
  a11_flow_runtime_test PRIVATE a11::flow_runtime GTest::gtest_main
                                a11::warnings)
add_test(NAME a11_flow_runtime_test COMMAND a11_flow_runtime_test)

if (A11_BUILD_REDIS)
  add_executable(a11_redis_test
    redis_test_environment.h
    redis_client_test.cc
    redis_chunk_store_test.cc)
  target_link_libraries(
    a11_redis_test PRIVATE a11::concurrency a11::data a11::redis a11::stores
                           GTest::gtest_main a11::warnings)
  add_test(NAME a11_redis_test COMMAND a11_redis_test)
endif ()

add_executable(a11_sql_core_test
  sql_core_test.cc)
target_link_libraries(
  a11_sql_core_test PRIVATE a11::sql GTest::gtest_main a11::warnings)
if (A11_BUILD_SQLITE)
  target_compile_definitions(a11_sql_core_test PRIVATE A11_TEST_SQLITE=1)
  target_link_libraries(a11_sql_core_test PRIVATE a11::sql_sqlite)
endif ()
add_test(NAME a11_sql_core_test COMMAND a11_sql_core_test)

if (A11_BUILD_SQLITE)
  add_executable(a11_sqlite_test
    sqlite_chunk_store_test.cc)
  target_include_directories(a11_sqlite_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
  target_link_libraries(
    a11_sqlite_test PRIVATE a11::concurrency a11::data a11::stores
                            GTest::gtest_main a11::warnings)
  add_test(NAME a11_sqlite_test COMMAND a11_sqlite_test)
endif ()

if (A11_BUILD_HTTP)
  # The HTTP Actions, against a real Http2Server. Its own executable because
  # a11::http_actions is the only thing under test and a focused link line is
  # what proves that.
  add_executable(a11_http_actions_test
    http_actions_test.cc)
  target_link_libraries(
    a11_http_actions_test PRIVATE a11::http_actions a11::actions a11::concurrency
                                  a11::data a11::net a11::nodes a11::stores
                                  GTest::gtest_main a11::warnings)
  add_test(NAME a11_http_actions_test COMMAND a11_http_actions_test)

  # Pins the renderer pipe wait to cooperative behavior with one worker.
  if(A11_TARGET_MACOS OR A11_TARGET_LINUX)
  add_executable(a11_web_render_concurrency_test
    web_render_concurrency_test.cc)
  target_link_libraries(
    a11_web_render_concurrency_test PRIVATE a11::http_actions a11::concurrency
                                            GTest::gtest a11::warnings)
  add_test(NAME a11_web_render_concurrency_test
           COMMAND a11_web_render_concurrency_test)
  endif()
endif ()

if (A11_BUILD_FLOW_ACTIONS)
  # The Flow standard library. Its own executable for the same reason the HTTP
  # one has its own: a focused link line is the proof that these actions sit on
  # top of a11::actions and drag nothing else in with them.
  add_executable(a11_flow_actions_test
    flow_actions_test.cc)
  target_link_libraries(
    a11_flow_actions_test PRIVATE a11::flow_actions a11::actions
                                  a11::concurrency a11::data a11::nodes
                                  a11::stores GTest::gtest_main a11::warnings)
  add_test(NAME a11_flow_actions_test COMMAND a11_flow_actions_test)
  add_executable(a11_flow_interpreter_test flow_interpreter_test.cc)
  target_link_libraries(a11_flow_interpreter_test PRIVATE
    a11::flow_interpreter_lib GTest::gtest_main a11::warnings)
  add_test(NAME a11_flow_interpreter_test COMMAND a11_flow_interpreter_test)
  set_tests_properties(a11_flow_interpreter_test PROPERTIES TIMEOUT 20)
endif ()

if (A11_BUILD_AUDIO)
  add_executable(a11_audio_test
    audio_buffer_test.cc
    audio_input_test.cc
    audio_processing_test.cc
    sample_ring_test.cc
    speech_recognizer_test.cc)
  target_link_libraries(
    a11_audio_test PRIVATE a11::audio a11::concurrency GTest::gtest_main
                           a11::warnings)
  add_test(NAME a11_audio_test COMMAND a11_audio_test)

  add_executable(a11_audio_actions_test
    audio_serialization_test.cc
    audio_actions_test.cc
    audio_model_registry_test.cc
    serial_tags_test.cc)
  target_link_libraries(
    a11_audio_actions_test PRIVATE a11::audio_actions a11::actions a11::audio
                                   a11::concurrency a11::data a11::net
                                   a11::nodes GTest::gtest_main a11::warnings)
  add_test(NAME a11_audio_actions_test COMMAND a11_audio_actions_test)
endif ()

add_executable(a11_llm_context_test llm_context_transform_test.cc)
target_link_libraries(a11_llm_context_test PRIVATE a11::llm_context GTest::gtest_main a11::warnings)
add_test(NAME a11_llm_context_test COMMAND a11_llm_context_test)

find_package(Python3 QUIET COMPONENTS Interpreter)
if(Python3_Interpreter_FOUND)
  add_test(NAME a11_dependency_fetch
    COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/../../scripts/tests/test_dependency_fetch.py")
  set_tests_properties(a11_dependency_fetch PROPERTIES TIMEOUT 30)
  add_test(NAME a11_sql_compile_fail_test
    COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/sql_compile_fail_test.py"
      "--cxx" "${CMAKE_CXX_COMPILER}"
      "--include" "${CMAKE_CURRENT_SOURCE_DIR}/.."
      "--include" "$<TARGET_PROPERTY:absl::base,INTERFACE_INCLUDE_DIRECTORIES>")
  set_tests_properties(a11_sql_compile_fail_test PROPERTIES TIMEOUT 120)
endif()

if(A11_BUILD_SQLITE AND A11_BUILD_POSTGRES)
  add_executable(a11_sql_driver_parity_test sql_driver_parity_test.cc)
  target_link_libraries(
    a11_sql_driver_parity_test
    PRIVATE a11::sql a11::sql_sqlite a11::sql_postgres
            GTest::gtest_main a11::warnings)
  add_test(NAME a11_sql_driver_parity_test COMMAND a11_sql_driver_parity_test)
  set_tests_properties(a11_sql_driver_parity_test PROPERTIES TIMEOUT 60)

  add_executable(a11_sql_cross_lang_helper sql_cross_lang_helper.cc)
  target_link_libraries(
    a11_sql_cross_lang_helper
    PRIVATE a11::sql a11::sql_sqlite a11::sql_postgres
            nlohmann_json::nlohmann_json a11::warnings)
endif()

if(TARGET a11_process AND UNIX AND NOT A11_TARGET_MOBILE)
  add_executable(a11_native_process_test native_process_test.cc)
  target_link_libraries(a11_native_process_test PRIVATE a11::process GTest::gtest_main absl::time)
  add_test(NAME a11_native_process_test COMMAND a11_native_process_test)
endif()

if(TARGET a11_process AND NOT A11_TARGET_MOBILE)
  add_executable(a11_native_process_child native_process_child.cc)
  target_include_directories(a11_native_process_child PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/..")
  target_link_libraries(a11_native_process_child PRIVATE absl::statusor)
  if(WIN32)
    target_link_libraries(a11_native_process_child PRIVATE Ws2_32.lib Gdi32.lib)
  endif()
  add_executable(a11_process_contract_test process_contract_test.cc)
  target_link_libraries(a11_process_contract_test PRIVATE a11::process a11::core GTest::gtest absl::time)
  add_test(NAME a11_process_contract_test COMMAND a11_process_contract_test
      "$<TARGET_FILE:a11_native_process_child>")
  set_tests_properties(a11_process_contract_test PROPERTIES TIMEOUT 90
      ENVIRONMENT "A11_FIBER_WATCHDOG=5")
  if(A11_BUILD_FLOW_ACTIONS)
    target_compile_definitions(a11_flow_actions_test PRIVATE
        A11_TEST_PROCESS_CHILD="$<TARGET_FILE:a11_native_process_child>")
    add_dependencies(a11_flow_actions_test a11_native_process_child)
    add_executable(a11_sandbox_process_test sandbox_process_test.cc)
    target_link_libraries(a11_sandbox_process_test PRIVATE a11::flow_actions
        a11::process a11::core GTest::gtest absl::time)
    add_test(NAME a11_sandbox_process_test COMMAND a11_sandbox_process_test
        "$<TARGET_FILE:a11_native_process_child>")
    set_tests_properties(a11_sandbox_process_test PROPERTIES TIMEOUT 90
        ENVIRONMENT "A11_FIBER_WATCHDOG=5")
  endif()
elseif(TARGET a11_process AND A11_TARGET_MOBILE)
  add_executable(a11_mobile_process_test mobile_process_test.cc)
  target_link_libraries(a11_mobile_process_test PRIVATE a11::process
      GTest::gtest_main a11::warnings)
  add_test(NAME a11_mobile_process_test COMMAND a11_mobile_process_test)
endif()

if(A11_BUILD_SEARCH)
  include(IoSearch.cmake)
endif()
