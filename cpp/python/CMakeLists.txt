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

set(A11_PYTHON_SOURCES
    ${CMAKE_CURRENT_SOURCE_DIR}/actions_bindings.cc
    ${CMAKE_CURRENT_SOURCE_DIR}/llm_context_bindings.cc
    ${CMAKE_CURRENT_SOURCE_DIR}/local_chunk_object.cc
    ${CMAKE_CURRENT_SOURCE_DIR}/core_bindings.cc
    ${CMAKE_CURRENT_SOURCE_DIR}/data_bindings.cc
    ${CMAKE_CURRENT_SOURCE_DIR}/debug_bindings.cc
    ${CMAKE_CURRENT_SOURCE_DIR}/flow_bindings.cc
    ${CMAKE_CURRENT_SOURCE_DIR}/file_bindings.cc
    ${CMAKE_CURRENT_SOURCE_DIR}/http_bindings.cc
    ${CMAKE_CURRENT_SOURCE_DIR}/interop.cc
    ${CMAKE_CURRENT_SOURCE_DIR}/logging_bindings.cc
    ${CMAKE_CURRENT_SOURCE_DIR}/module.cc
    ${CMAKE_CURRENT_SOURCE_DIR}/net_bindings.cc
    ${CMAKE_CURRENT_SOURCE_DIR}/nodes_bindings.cc
    ${CMAKE_CURRENT_SOURCE_DIR}/obs_bindings.cc
    ${CMAKE_CURRENT_SOURCE_DIR}/process_bindings.cc
    ${CMAKE_CURRENT_SOURCE_DIR}/service_bindings.cc
    ${CMAKE_CURRENT_SOURCE_DIR}/sql_bindings.cc
    ${CMAKE_CURRENT_SOURCE_DIR}/stores_bindings.cc)
if (A11_BUILD_WEBRTC)
    list(APPEND A11_PYTHON_SOURCES
         ${CMAKE_CURRENT_SOURCE_DIR}/webrtc_bindings.cc)
endif ()
if (A11_BUILD_REDIS)
    list(APPEND A11_PYTHON_SOURCES
         ${CMAKE_CURRENT_SOURCE_DIR}/redis_bindings.cc)
endif ()
if (A11_BUILD_AUDIO)
    list(APPEND A11_PYTHON_SOURCES
         ${CMAKE_CURRENT_SOURCE_DIR}/audio_bindings.cc)
endif ()
set(A11_PYTHON_SOURCES ${A11_PYTHON_SOURCES} PARENT_SCOPE)

if(WIN32)
    add_executable(a11_windows_console_signal windows_console_signal.cc)
    target_link_libraries(a11_windows_console_signal PRIVATE
        absl::flags absl::flags_parse a11::warnings)
    target_compile_features(a11_windows_console_signal PRIVATE cxx_std_20)
    a11_disallow_exceptions(a11_windows_console_signal)
    set_target_properties(a11_windows_console_signal PROPERTIES
        OUTPUT_NAME "_windows_console_signal")
    if(NOT SKBUILD)
        set_target_properties(a11_windows_console_signal PROPERTIES
            RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/../../a11")
    endif()
    install(TARGETS a11_windows_console_signal RUNTIME DESTINATION a11
        COMPONENT python)
endif()
