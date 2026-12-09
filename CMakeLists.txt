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

cmake_minimum_required(VERSION 3.28)

project(a11-superbuild LANGUAGES CXX)

set(A11_IS_TOP_LEVEL ${PROJECT_IS_TOP_LEVEL})
if(A11_IS_TOP_LEVEL)
  include(CTest)
endif()

add_subdirectory(cpp)
