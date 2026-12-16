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

set(A11_SEARCH_SOURCES
    ${CMAKE_CURRENT_SOURCE_DIR}/query.cc
    ${CMAKE_CURRENT_SOURCE_DIR}/query_boundary.cc
    ${CMAKE_CURRENT_SOURCE_DIR}/keys.cc
    ${CMAKE_CURRENT_SOURCE_DIR}/scan.cc
    ${CMAKE_CURRENT_SOURCE_DIR}/native_tree.cc
    ${CMAKE_CURRENT_SOURCE_DIR}/prefab.cc
    ${CMAKE_CURRENT_SOURCE_DIR}/tree.cc
    ${CMAKE_CURRENT_SOURCE_DIR}/walk.cc
    ${CMAKE_CURRENT_SOURCE_DIR}/index.cc
    ${CMAKE_CURRENT_SOURCE_DIR}/index_budget.cc
    ${CMAKE_CURRENT_SOURCE_DIR}/indexing.cc
    ${CMAKE_CURRENT_SOURCE_DIR}/persistence.cc
    ${CMAKE_CURRENT_SOURCE_DIR}/boundary.cc
    PARENT_SCOPE)

set(A11_SEARCH_PUBLIC_HEADERS
    a11/search/git_tree.h
    a11/search/index.h
    a11/search/index_budget.h
    a11/search/indexing.h
    a11/search/keys.h
    a11/search/query.h
    a11/search/scan.h
    a11/search/tree.h
    PARENT_SCOPE)
