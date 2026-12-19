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

add_executable(a11_io_search_test
    ${CMAKE_CURRENT_LIST_DIR}/io_search_test.cc
    ${CMAKE_CURRENT_LIST_DIR}/io_search_advanced_test.cc)
if(WIN32)
  target_sources(a11_io_search_test PRIVATE
      ${CMAKE_CURRENT_LIST_DIR}/io_windows_test.cc)
endif()
target_link_libraries(a11_io_search_test PRIVATE a11::search
    GTest::gtest_main a11::warnings)
if(A11_IO_USE_HIGHWAY)
  target_link_libraries(a11_io_search_test PRIVATE hwy::hwy)
  target_compile_definitions(a11_io_search_test PRIVATE A11_TEST_HIGHWAY=1)
endif()
add_test(NAME a11_io_search_test COMMAND a11_io_search_test)
set_tests_properties(a11_io_search_test PROPERTIES
    TIMEOUT 180 ENVIRONMENT "A11_FIBER_WATCHDOG=10")

if(A11_BUILD_IO_SHM)
  add_executable(a11_io_shm_test ${CMAKE_CURRENT_LIST_DIR}/io_shm_test.cc)
  target_link_libraries(a11_io_shm_test PRIVATE a11::io_shm GTest::gtest_main)
  add_test(NAME a11_io_shm_test COMMAND a11_io_shm_test)
  set_tests_properties(a11_io_shm_test PROPERTIES TIMEOUT 30
      ENVIRONMENT "A11_FIBER_WATCHDOG=10")
endif()

if(TARGET a11_search_git)
  add_executable(a11_search_git_test ${CMAKE_CURRENT_LIST_DIR}/search_git_test.cc)
  target_include_directories(a11_search_git_test SYSTEM PRIVATE ${A11_GIT_INCLUDE_DIRS})
  target_link_libraries(a11_search_git_test PRIVATE a11::search_git libgit2package GTest::gtest_main)
  add_test(NAME a11_search_git_test COMMAND a11_search_git_test)
  set_tests_properties(a11_search_git_test PROPERTIES TIMEOUT 30)
endif()

if(TARGET a11_search_actions)
  add_executable(a11_search_actions_test ${CMAKE_CURRENT_LIST_DIR}/search_actions_test.cc)
  target_link_libraries(a11_search_actions_test PRIVATE a11::search_actions GTest::gtest_main)
  add_test(NAME a11_search_actions_test COMMAND a11_search_actions_test)
  set_tests_properties(a11_search_actions_test PROPERTIES TIMEOUT 30
      ENVIRONMENT "A11_FIBER_WATCHDOG=5")
endif()
