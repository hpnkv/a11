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

if(WIN32)
  set(A11_IO_NATIVE_SOURCE ${CMAKE_CURRENT_SOURCE_DIR}/file_windows.cc)
else()
  set(A11_IO_NATIVE_SOURCE ${CMAKE_CURRENT_SOURCE_DIR}/file.cc)
endif()
set(A11_IO_BATCH_SOURCES)
if(WIN32)
  list(APPEND A11_IO_BATCH_SOURCES ${CMAKE_CURRENT_SOURCE_DIR}/batch_windows.cc)
elseif(A11_IO_URING AND CMAKE_SYSTEM_NAME STREQUAL "Linux")
  include(CheckCXXSourceCompiles)
  check_cxx_source_compiles("
#include <linux/io_uring.h>
#include <sys/eventfd.h>
#include <sys/syscall.h>
int main() {
  io_uring_sqe operation{};
  operation.opcode = IORING_OP_READ;
  operation.opcode = IORING_OP_WRITE;
  operation.opcode = IORING_OP_ASYNC_CANCEL;
  operation.cancel_flags = 0;
  io_uring_params parameters{};
  parameters.features = IORING_FEAT_SINGLE_MMAP;
  return SYS_io_uring_setup == SYS_io_uring_enter;
}" A11_HAVE_IO_URING_ABI)
  if(A11_HAVE_IO_URING_ABI)
    list(APPEND A11_IO_BATCH_SOURCES ${CMAKE_CURRENT_SOURCE_DIR}/batch_linux.cc)
    set(A11_IO_USE_URING ON PARENT_SCOPE)
  endif()
endif()
set(A11_IO_SIMD_SOURCES)
if(A11_IO_USE_HIGHWAY)
  list(APPEND A11_IO_SIMD_SOURCES ${CMAKE_CURRENT_SOURCE_DIR}/byte_simd.cc)
endif()
set(A11_IO_SOURCES
    ${CMAKE_CURRENT_SOURCE_DIR}/buffer.cc
    ${CMAKE_CURRENT_SOURCE_DIR}/shared_memory.cc
    ${CMAKE_CURRENT_SOURCE_DIR}/native_transfer.cc
    ${CMAKE_CURRENT_SOURCE_DIR}/cache.cc
    ${CMAKE_CURRENT_SOURCE_DIR}/batch.cc
    ${A11_IO_BATCH_SOURCES}
    ${CMAKE_CURRENT_SOURCE_DIR}/atomic_file.cc
    ${CMAKE_CURRENT_SOURCE_DIR}/source.cc
    ${A11_IO_NATIVE_SOURCE}
    ${A11_IO_SIMD_SOURCES}
    ${CMAKE_CURRENT_SOURCE_DIR}/navigation.cc
    ${CMAKE_CURRENT_SOURCE_DIR}/boundary.cc
    PARENT_SCOPE)

set(A11_IO_PUBLIC_HEADERS
    a11/io/arena.h
    a11/io/atomic_file.h
    a11/io/batch.h
    a11/io/buffer.h
    a11/io/buffer_builder.h
    a11/io/bytes.h
    a11/io/cache.h
    a11/io/file.h
    a11/io/native_transfer.h
    a11/io/navigation.h
    a11/io/read_all.h
    a11/io/read_buffer.h
    a11/io/record_buffer.h
    a11/io/source.h)
if(A11_BUILD_IO_SHM OR NOT A11_TARGET_MOBILE)
  list(APPEND A11_IO_PUBLIC_HEADERS a11/io/shm/manager.h)
endif()
set(A11_IO_PUBLIC_HEADERS ${A11_IO_PUBLIC_HEADERS} PARENT_SCOPE)
