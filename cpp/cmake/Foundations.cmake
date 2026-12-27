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

set(A11_INSTALL_TARGETS a11_warnings a11_exception_guard a11_blocking a11_io_bytes a11_io_read a11_io_buffer a11_search_headers a11_io Thread)
if(A11_BUILD_SEARCH)
    list(APPEND A11_INSTALL_TARGETS a11_regex a11_search)
endif()
if(TARGET a11_search_git)
    list(APPEND A11_INSTALL_TARGETS a11_search_git)
endif()
if(A11_BUILD_IO_SHM)
    list(APPEND A11_INSTALL_TARGETS a11_io_shm)
endif()
if(TARGET a11_c_api)
    list(APPEND A11_INSTALL_TARGETS a11_c_api)
endif()
include(${CMAKE_CURRENT_LIST_DIR}/Package.cmake)
install(DIRECTORY a11/io a11/search
    DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/a11
    FILES_MATCHING PATTERN "*.h"
    PATTERN "internal" EXCLUDE)
install(FILES a11/internal/exception_guard_failure.h
    DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/a11/internal)
if(A11_BUILD_SEARCH)
    install(FILES a11/internal/regex.h
        DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/a11/internal)
endif()
install(FILES a11/concurrency/blocking_pool.h
              a11/concurrency/cancellation.h
              a11/concurrency/notification.h
              a11/concurrency/wait_group.h
    DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/a11/concurrency)
install(FILES a11/exception_guard.h a11/utf8.h a11/percent.h
    DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/a11)
install(DIRECTORY thread/thread/
    DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/thread
    FILES_MATCHING PATTERN "*.h" PATTERN "thread_pool.h" EXCLUDE)
configure_package_config_file(cmake/a11Config.cmake.in
    "${CMAKE_CURRENT_BINARY_DIR}/a11Config.cmake"
    INSTALL_DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/a11)
write_basic_package_version_file(
    "${CMAKE_CURRENT_BINARY_DIR}/a11ConfigVersion.cmake"
    VERSION ${PROJECT_VERSION} COMPATIBILITY SameMajorVersion)
install(FILES "${CMAKE_CURRENT_BINARY_DIR}/a11Config.cmake"
    "${CMAKE_CURRENT_BINARY_DIR}/a11ConfigVersion.cmake"
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/a11)
add_library(a11_header_canary STATIC tests/io_search_header_canary.cc)
target_link_libraries(a11_header_canary PRIVATE a11::io a11::warnings)
if(A11_BUILD_SEARCH)
    target_link_libraries(a11_header_canary PRIVATE a11::search)
else()
    target_compile_definitions(a11_header_canary PRIVATE A11_CANARY_IO_ONLY=1)
endif()
a11_disallow_exceptions(a11_header_canary)
include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/HeaderCanaries.cmake")
a11_header_checks(a11_header_canary ${A11_IO_PUBLIC_HEADERS}
    a11/search/sorted_table.h)
if(A11_BUILD_SEARCH)
    a11_header_checks(a11_header_canary ${A11_SEARCH_PUBLIC_HEADERS})
endif()

if(A11_BUILD_TESTING AND A11_BUILD_SEARCH)
    include(${CMAKE_CURRENT_LIST_DIR}/../tests/IoSearch.cmake)
endif()
if(A11_BUILD_BENCH)
    add_subdirectory(bench)
endif()
