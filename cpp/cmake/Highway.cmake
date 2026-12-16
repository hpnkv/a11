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

if(A11_USE_SYSTEM_HIGHWAY)
    find_package(hwy 1.3.0 EXACT CONFIG REQUIRED)
else()
    block(SCOPE_FOR VARIABLES)
        set(CMAKE_POLICY_DEFAULT_CMP0077 NEW)
        set(CMAKE_POLICY_DEFAULT_CMP0126 NEW)
        set(BUILD_SHARED_LIBS OFF)
        set(HWY_ENABLE_TESTS OFF CACHE BOOL "" FORCE)
        set(HWY_ENABLE_EXAMPLES OFF CACHE BOOL "" FORCE)
        set(HWY_ENABLE_CONTRIB OFF CACHE BOOL "" FORCE)
        set(HWY_ENABLE_INSTALL ON CACHE BOOL "" FORCE)
        FetchContent_Declare(highway
            GIT_REPOSITORY https://github.com/google/highway.git
            GIT_TAG 1.3.0 GIT_SHALLOW TRUE SYSTEM)
        FetchContent_MakeAvailable(highway)
        install(FILES "${highway_SOURCE_DIR}/LICENSE"
            DESTINATION "${CMAKE_INSTALL_DATADIR}/licenses/a11"
            RENAME Highway.txt)
    endblock()
    if(NOT TARGET hwy::hwy)
        add_library(hwy::hwy ALIAS hwy)
    endif()
endif()
a11_require_static_target(hwy::hwy)
