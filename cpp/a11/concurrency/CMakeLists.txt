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

set(A11_CONCURRENCY_SOURCES
    ${CMAKE_CURRENT_SOURCE_DIR}/boundary.cc
    ${CMAKE_CURRENT_SOURCE_DIR}/callback_scheduler.cc
    ${CMAKE_CURRENT_SOURCE_DIR}/executor.cc
    ${CMAKE_CURRENT_SOURCE_DIR}/parallel.cc
    ${CMAKE_CURRENT_SOURCE_DIR}/semaphore.cc
    ${CMAKE_CURRENT_SOURCE_DIR}/strand.cc
    ${CMAKE_CURRENT_SOURCE_DIR}/task_group.cc
    PARENT_SCOPE)

set(A11_BLOCKING_SOURCES
    ${CMAKE_CURRENT_SOURCE_DIR}/blocking_pool.cc
    ${CMAKE_CURRENT_SOURCE_DIR}/blocking_boundary.cc
    ${CMAKE_CURRENT_SOURCE_DIR}/cancellation.cc
    ${CMAKE_CURRENT_SOURCE_DIR}/notification.cc
    ${CMAKE_CURRENT_SOURCE_DIR}/wait_group.cc
    PARENT_SCOPE)
