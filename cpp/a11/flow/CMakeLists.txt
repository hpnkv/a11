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

# The Flow language depends on the standard library, Abseil, nlohmann and RE2.
#
# The tooling runs without OpenSSL, libuv, nghttp2, libdatachannel and
# PortAudio. The executing half lives in A11_FLOW_RUNTIME_SOURCES and links
# the node and action layers.
set(A11_FLOW_LANG_SOURCES
    ${CMAKE_CURRENT_SOURCE_DIR}/casefold.cc
    ${CMAKE_CURRENT_SOURCE_DIR}/catalogue.cc
    ${CMAKE_CURRENT_SOURCE_DIR}/complete.cc
    ${CMAKE_CURRENT_SOURCE_DIR}/contract.cc
    ${CMAKE_CURRENT_SOURCE_DIR}/document.cc
    ${CMAKE_CURRENT_SOURCE_DIR}/diagnostic.cc
    ${CMAKE_CURRENT_SOURCE_DIR}/discover.cc
    ${CMAKE_CURRENT_SOURCE_DIR}/escape.cc
    ${CMAKE_CURRENT_SOURCE_DIR}/emit_json.cc
    ${CMAKE_CURRENT_SOURCE_DIR}/format.cc
    ${CMAKE_CURRENT_SOURCE_DIR}/fuzzy.cc
    ${CMAKE_CURRENT_SOURCE_DIR}/generate.cc
    ${CMAKE_CURRENT_SOURCE_DIR}/graph.cc
    ${CMAKE_CURRENT_SOURCE_DIR}/highlight.cc
    ${CMAKE_CURRENT_SOURCE_DIR}/inspect.cc
    ${CMAKE_CURRENT_SOURCE_DIR}/lexer.cc
    ${CMAKE_CURRENT_SOURCE_DIR}/module.cc
    ${CMAKE_CURRENT_SOURCE_DIR}/navigate.cc
    ${CMAKE_CURRENT_SOURCE_DIR}/offsets.cc
    ${CMAKE_CURRENT_SOURCE_DIR}/parser.cc
    ${CMAKE_CURRENT_SOURCE_DIR}/pattern.cc
    ${CMAKE_CURRENT_SOURCE_DIR}/resolve.cc
    ${CMAKE_CURRENT_SOURCE_DIR}/schema.cc
    ${CMAKE_CURRENT_SOURCE_DIR}/single_item.cc
    ${CMAKE_CURRENT_SOURCE_DIR}/service.cc
    ${CMAKE_CURRENT_SOURCE_DIR}/temporal.cc
    ${CMAKE_CURRENT_SOURCE_DIR}/syntax.cc
    ${CMAKE_CURRENT_SOURCE_DIR}/vocabulary.cc)
if(WIN32)
  list(APPEND A11_FLOW_LANG_SOURCES
    ${CMAKE_CURRENT_SOURCE_DIR}/file_modules_windows.cc)
endif()
set(A11_FLOW_LANG_SOURCES ${A11_FLOW_LANG_SOURCES} PARENT_SCOPE)

# The executing half: the value model and the runtime that drives A11's nodes
# and actions with it. Separate from the language because it is the only part
# that needs a node, a session or a socket -- an editor wants everything above
# and none of this, and keeping the two apart is what lets the tooling binary
# stay small enough to bundle per platform.
set(A11_FLOW_RUNTIME_SOURCES
    ${CMAKE_CURRENT_SOURCE_DIR}/action_declaration.cc
    ${CMAKE_CURRENT_SOURCE_DIR}/interactive.cc
    ${CMAKE_CURRENT_SOURCE_DIR}/interactive_actions.cc
    ${CMAKE_CURRENT_SOURCE_DIR}/runtime.cc
    ${CMAKE_CURRENT_SOURCE_DIR}/runtime_calls.cc
    ${CMAKE_CURRENT_SOURCE_DIR}/runtime_destination.cc
    ${CMAKE_CURRENT_SOURCE_DIR}/runtime_expressions.cc
    ${CMAKE_CURRENT_SOURCE_DIR}/runtime_interactive.cc
    ${CMAKE_CURRENT_SOURCE_DIR}/runtime_layout.cc
    ${CMAKE_CURRENT_SOURCE_DIR}/runtime_monitor.cc
    ${CMAKE_CURRENT_SOURCE_DIR}/runtime_schema.cc
    ${CMAKE_CURRENT_SOURCE_DIR}/runtime_scope.cc
    ${CMAKE_CURRENT_SOURCE_DIR}/runtime_steps.cc
    ${CMAKE_CURRENT_SOURCE_DIR}/runtime_streams.cc
    ${CMAKE_CURRENT_SOURCE_DIR}/runtime_transport.cc
    ${CMAKE_CURRENT_SOURCE_DIR}/values.cc
    PARENT_SCOPE)

# The standalone tool: the language, a command line and two protocols, linking
# nothing the library above does not. This is what an editor that cannot embed
# Python runs, and what the IntelliJ plugin bundles instead of carrying a lexer,
# a parser and an inspector of its own.
set(A11_FLOW_TOOL_SOURCES
    ${CMAKE_CURRENT_SOURCE_DIR}/tool/lsp.cc
    ${CMAKE_CURRENT_SOURCE_DIR}/tool/main.cc
    PARENT_SCOPE)
