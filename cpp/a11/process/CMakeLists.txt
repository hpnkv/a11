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

# This optional native capability is independent of Flow, actions and services.
add_library(a11_process STATIC process.h terminal.h)
if(A11_TARGET_MOBILE)
    target_sources(a11_process PRIVATE process_mobile.cc terminal_mobile.cc)
elseif(WIN32)
    target_sources(a11_process PRIVATE internal/pipe.cc internal/pipe.h
        process_windows.cc terminal_windows.cc)
else()
    target_sources(a11_process PRIVATE internal/pipe.cc internal/pipe.h
        process.cc terminal.cc internal/launch.cc
        internal/launch.h internal/working_directory.h)
    if(A11_TARGET_MACOS)
        target_sources(a11_process PRIVATE internal/launch_macos.cc)
    else()
        target_sources(a11_process PRIVATE internal/launch_posix.cc)
    endif()
endif()
add_library(a11::process ALIAS a11_process)
set_target_properties(a11_process PROPERTIES EXPORT_NAME process)
target_include_directories(a11_process PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/../..>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)
target_link_libraries(a11_process PUBLIC a11::concurrency
    absl::status absl::statusor PRIVATE a11::uv a11::io_read absl::strings a11::warnings)
if(WIN32)
    target_link_libraries(a11_process PRIVATE a11::core Psapi.lib)
endif()
a11_disallow_exceptions(a11_process)
