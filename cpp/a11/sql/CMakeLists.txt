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

set(A11_SQL_SOURCES
    ${CMAKE_CURRENT_SOURCE_DIR}/database.cc
    ${CMAKE_CURRENT_SOURCE_DIR}/query.cc
    ${CMAKE_CURRENT_SOURCE_DIR}/relational.cc
    PARENT_SCOPE)

set(A11_SQL_SQLITE_SOURCES
    ${CMAKE_CURRENT_SOURCE_DIR}/sqlite.cc
    PARENT_SCOPE)

set(A11_SQL_POSTGRES_SOURCES
    ${CMAKE_CURRENT_SOURCE_DIR}/postgres.cc
    PARENT_SCOPE)
