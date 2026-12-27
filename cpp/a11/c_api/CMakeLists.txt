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

set(A11_C_API_SOURCES
    ${CMAKE_CURRENT_SOURCE_DIR}/core.cc
    ${CMAKE_CURRENT_SOURCE_DIR}/io.cc
    ${CMAKE_CURRENT_SOURCE_DIR}/concurrency.cc)

set(A11_C_API_PUBLIC_HEADERS
    ${CMAKE_CURRENT_SOURCE_DIR}/a11_c_api.h
    ${CMAKE_CURRENT_SOURCE_DIR}/core.h
    ${CMAKE_CURRENT_SOURCE_DIR}/io.h
    ${CMAKE_CURRENT_SOURCE_DIR}/concurrency.h)

add_library(a11_c_api STATIC ${A11_C_API_SOURCES})
add_library(a11::c_api ALIAS a11_c_api)
set_target_properties(a11_c_api PROPERTIES EXPORT_NAME c_api)

target_include_directories(
    a11_c_api PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/../..>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)

target_compile_definitions(a11_c_api PRIVATE A11_VERSION="${PROJECT_VERSION}")
if(A11_BUILD_SEARCH)
  target_compile_definitions(a11_c_api PRIVATE A11_C_API_HAS_SEARCH=1)
endif()
if(TARGET a11_search_git)
  target_compile_definitions(a11_c_api PRIVATE A11_C_API_HAS_SEARCH_GIT=1)
endif()
if(A11_BUILD_IO_SHM)
  target_compile_definitions(a11_c_api PRIVATE A11_C_API_HAS_IO_SHM=1)
endif()

target_link_libraries(
    a11_c_api
    PUBLIC a11::io_buffer a11::io Thread
    PRIVATE a11::blocking absl::status absl::cord absl::time absl::strings
            a11::warnings)

if(A11_BUILD_RUNTIME)
  target_sources(
      a11_c_api PRIVATE
      ${CMAKE_CURRENT_SOURCE_DIR}/data.cc
      ${CMAKE_CURRENT_SOURCE_DIR}/stores.cc
      ${CMAKE_CURRENT_SOURCE_DIR}/nodes.cc
      ${CMAKE_CURRENT_SOURCE_DIR}/actions.cc
      ${CMAKE_CURRENT_SOURCE_DIR}/net.cc
      ${CMAKE_CURRENT_SOURCE_DIR}/service.cc
      ${CMAKE_CURRENT_SOURCE_DIR}/flow.cc
      ${CMAKE_CURRENT_SOURCE_DIR}/sdk.cc)
  list(APPEND A11_C_API_PUBLIC_HEADERS
       ${CMAKE_CURRENT_SOURCE_DIR}/data.h
       ${CMAKE_CURRENT_SOURCE_DIR}/stores.h
       ${CMAKE_CURRENT_SOURCE_DIR}/nodes.h
       ${CMAKE_CURRENT_SOURCE_DIR}/actions.h
       ${CMAKE_CURRENT_SOURCE_DIR}/net.h
       ${CMAKE_CURRENT_SOURCE_DIR}/service.h
       ${CMAKE_CURRENT_SOURCE_DIR}/flow.h
       ${CMAKE_CURRENT_SOURCE_DIR}/sdk.h)
  target_compile_definitions(a11_c_api PUBLIC A11_C_API_WITH_RUNTIME=1)
  target_link_libraries(
      a11_c_api
      PUBLIC a11::core a11::data a11::concurrency a11::stores a11::nodes
             a11::actions a11::service a11::net a11::obs a11::flow_lang
             a11::flow_runtime
      PRIVATE nlohmann_json::nlohmann_json)
  if(A11_BUILD_SQLITE)
    target_compile_definitions(a11_c_api PRIVATE A11_C_API_HAS_SQLITE=1)
  endif()
  if(A11_BUILD_REDIS)
    target_compile_definitions(a11_c_api PRIVATE A11_C_API_HAS_REDIS=1)
    target_link_libraries(a11_c_api PUBLIC a11::redis)
  endif()
  if(A11_BUILD_HTTP)
    target_compile_definitions(a11_c_api PRIVATE A11_C_API_HAS_HTTP=1)
    target_link_libraries(a11_c_api PUBLIC a11::http_actions)
  endif()
  if(A11_BUILD_WEBRTC)
    target_compile_definitions(a11_c_api PRIVATE A11_C_API_HAS_WEBRTC=1)
  endif()
  if(A11_BUILD_AUDIO)
    target_compile_definitions(a11_c_api PRIVATE A11_C_API_HAS_AUDIO=1)
    target_link_libraries(a11_c_api PUBLIC a11::audio a11::audio_actions)
  endif()
  if(A11_BUILD_FLOW_ACTIONS)
    target_compile_definitions(a11_c_api PRIVATE A11_C_API_HAS_FLOW_ACTIONS=1)
    target_link_libraries(a11_c_api PUBLIC a11::flow_actions
                          a11::flow_interpreter_lib)
  endif()
  if(A11_BUILD_SEARCH_ACTIONS AND TARGET a11_search_actions)
    target_compile_definitions(a11_c_api PRIVATE A11_C_API_HAS_SEARCH_ACTIONS=1)
    target_link_libraries(a11_c_api PUBLIC a11::search_actions)
  endif()
  if(A11_WITH_OTLP_HTTP)
    target_compile_definitions(a11_c_api PRIVATE A11_C_API_HAS_OTLP_HTTP=1)
  endif()
  if(A11_BUILD_SHM_WIRE_STREAM)
    target_compile_definitions(a11_c_api PRIVATE A11_C_API_HAS_SHM_WIRE_STREAM=1)
  endif()
  if(NOT A11_TARGET_MOBILE)
    target_compile_definitions(a11_c_api PRIVATE A11_C_API_HAS_PROCESS_LOCAL=1)
  endif()
endif()

a11_disallow_exceptions(a11_c_api)

install(
    FILES ${A11_C_API_PUBLIC_HEADERS}
    DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/a11/c_api)
