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

if (POLICY CMP0167)
    cmake_policy(SET CMP0167 NEW)
endif ()

file(STRINGS "${CMAKE_CURRENT_LIST_DIR}/../VERSION" A11_VERSION_STRING
        LIMIT_COUNT 1)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
        "${CMAKE_CURRENT_LIST_DIR}/../VERSION")
if (NOT A11_VERSION_STRING MATCHES "^[0-9]+\\.[0-9]+\\.[0-9]+$")
    message(FATAL_ERROR "VERSION must contain one semantic version")
endif ()

project(
        a11
        VERSION ${A11_VERSION_STRING}
        DESCRIPTION "A11 streaming action runtime"
        LANGUAGES C CXX)

set(A11_TARGET_IOS FALSE)
set(A11_TARGET_ANDROID FALSE)
set(A11_TARGET_MACOS FALSE)
set(A11_TARGET_LINUX FALSE)
set(A11_TARGET_MOBILE FALSE)
if(CMAKE_SYSTEM_NAME STREQUAL "iOS")
    set(A11_TARGET_IOS TRUE)
    set(A11_TARGET_MOBILE TRUE)
    enable_language(OBJCXX)
elseif(CMAKE_SYSTEM_NAME STREQUAL "Android")
    set(A11_TARGET_ANDROID TRUE)
    set(A11_TARGET_MOBILE TRUE)
elseif(CMAKE_SYSTEM_NAME STREQUAL "Darwin")
    set(A11_TARGET_MACOS TRUE)
elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    set(A11_TARGET_LINUX TRUE)
endif()

if(WIN32)
    add_compile_definitions(NOMINMAX WIN32_LEAN_AND_MEAN)
endif()

if(NOT DEFINED A11_IS_TOP_LEVEL)
    set(A11_IS_TOP_LEVEL ${PROJECT_IS_TOP_LEVEL})
endif()
if(A11_IS_TOP_LEVEL)
    include(CTest)
endif()
set(A11_TESTING_DEFAULT OFF)
if(A11_IS_TOP_LEVEL AND BUILD_TESTING)
    set(A11_TESTING_DEFAULT ON)
endif()
option(A11_BUILD_TESTING "Build A11 tests" ${A11_TESTING_DEFAULT})
include(CMakePackageConfigHelpers)
include(FetchContent)
include(GNUInstallDirs)

set(A11_IO_URING_DEFAULT ON)
if(A11_TARGET_MOBILE)
    set(A11_IO_URING_DEFAULT OFF)
endif()
option(A11_IO_URING "Use native Linux io_uring when available"
        ${A11_IO_URING_DEFAULT})
option(A11_IO_HIGHWAY "Use pinned Highway for byte processing" ON)
set(A11_IO_USE_HIGHWAY ${A11_IO_HIGHWAY})
if(A11_IO_USE_HIGHWAY)
    set(_a11_io_proc "${CMAKE_SYSTEM_PROCESSOR}")
    if(A11_TARGET_IOS AND CMAKE_OSX_ARCHITECTURES)
        list(GET CMAKE_OSX_ARCHITECTURES 0 _a11_io_proc)
    endif()
    string(TOLOWER "${_a11_io_proc}" A11_IO_ARCH)
    if(NOT CMAKE_SYSTEM_NAME MATCHES "^(Linux|Darwin|Windows|Emscripten|Android|FreeBSD|iOS)$" OR
       NOT CMAKE_CXX_COMPILER_ID MATCHES "^(GNU|Clang|AppleClang|MSVC)$" OR
       NOT A11_IO_ARCH MATCHES "^(arm64|aarch64|x86_64|amd64|x86|i.86|armv[78].*|ppc64.*|powerpc64.*|riscv64|wasm32|wasm64|loongarch64)$" OR
       (CMAKE_CXX_COMPILER_ID STREQUAL "GNU" AND CMAKE_CXX_COMPILER_VERSION VERSION_LESS 11) OR
       (CMAKE_CXX_COMPILER_ID MATCHES "Clang" AND CMAKE_CXX_COMPILER_VERSION VERSION_LESS 14) OR
       (MSVC AND MSVC_VERSION LESS 1930))
        set(A11_IO_USE_HIGHWAY OFF)
        message(STATUS "A11 byte processing: portable backend for this toolchain")
    endif()
    unset(_a11_io_proc)
endif()
option(A11_USE_SYSTEM_HIGHWAY "Discover Highway through standard package paths" OFF)
option(A11_BUILD_IO_SHM "Build optional named shared memory administration" OFF)
if(A11_BUILD_IO_SHM AND A11_TARGET_MOBILE)
    message(FATAL_ERROR
        "A11_BUILD_IO_SHM is unsupported on mobile platforms (${CMAKE_SYSTEM_NAME})")
endif()
set(A11_SHM_WIRE_STREAM_DEFAULT ON)
if(A11_TARGET_MOBILE)
    set(A11_SHM_WIRE_STREAM_DEFAULT OFF)
endif()
option(A11_BUILD_SHM_WIRE_STREAM "Build shared-memory WireStream"
        ${A11_SHM_WIRE_STREAM_DEFAULT})
option(A11_BUILD_C_API "Build the shared C ABI target (a11::c_api)" OFF)
option(A11_BUILD_SEARCH_ACTIONS "Build optional search and I/O Actions" ON)
option(A11_BUILD_SEARCH "Build reusable search facilities" ON)
option(A11_SEARCH_GIT "Build the optional native Git tree adapter" ON)
set(A11_SEARCH_EXAMPLE_DEFAULT ${A11_IS_TOP_LEVEL})
if(A11_TARGET_MOBILE)
    set(A11_SEARCH_EXAMPLE_DEFAULT OFF)
endif()
option(A11_BUILD_SEARCH_EXAMPLE "Build native search consumption example"
        ${A11_SEARCH_EXAMPLE_DEFAULT})
option(A11_BUILD_RUNTIME "Build application runtime and its dependencies" ON)
option(A11_BUILD_PYTHON "Build the pybind11 extension" OFF)
option(A11_BUILD_JVM "Build the JNI bindings for JVM languages" OFF)
# Standalone native builds include the language tools. Embedded and wheel
# builds select their libraries independently of the executables.
set(A11_FLOW_TOOL_DEFAULT ${A11_IS_TOP_LEVEL})
if(DEFINED SKBUILD OR A11_TARGET_MOBILE)
    set(A11_FLOW_TOOL_DEFAULT OFF)
endif()
option(A11_BUILD_FLOW_TOOL "Build the standalone a11-flow language tool"
        ${A11_FLOW_TOOL_DEFAULT})
option(A11_BUILD_FLOW_INTERPRETER "Build the standalone Flow interpreter"
        ${A11_FLOW_TOOL_DEFAULT})
option(A11_BUILD_BENCH "Build the native benchmark binary a11_bench" OFF)
option(A11_BUILD_HTTP "Build HTTP wire streams and servers" ON)
option(A11_BUILD_WEB_RENDER_WPE
        "Build the Linux web-render helper against system WPEPlatform" OFF)
option(A11_BUILD_FLOW_ACTIONS
        "Build the Flow standard library of Actions (files, time, processes)"
        ON)
if(A11_BUILD_PYTHON AND NOT A11_BUILD_FLOW_ACTIONS)
    message(FATAL_ERROR "A11_BUILD_PYTHON requires A11_BUILD_FLOW_ACTIONS: the Python API includes the standard library and interpreter")
endif()
option(A11_BUILD_WEBRTC "Build WebRTC wire streams and signalling" ON)
option(A11_BUILD_REDIS "Build the Redis client and Redis ChunkStore" ON)
option(A11_BUILD_SQLITE "Build the SQLite driver and SQLite ChunkStore" ON)
option(A11_BUILD_POSTGRES "Build the native PostgreSQL driver" ON)
option(A11_BUILD_AUDIO
        "Build PortAudio capture and whisper.cpp speech recognition" ON)
option(A11_FETCH_MISSING_DEPS "Fetch required dependencies not installed" ON)
# Replaces the C library's malloc in A11's native executables. Worth ~+25%
# throughput on the server benchmark and nothing else changes; see
# bench/PERF_PLAN.md for the measurements behind the per-platform default.
# "auto" means tcmalloc on Linux, mimalloc on macOS, and the system allocator
# anywhere else. Deliberately *not* applied to the Python extension -- see the
# a11_allocator block below, and a11/allocator.py for what happens instead.
set(A11_ALLOCATOR_DEFAULT system)
if((A11_IS_TOP_LEVEL OR A11_BUILD_PYTHON) AND NOT A11_TARGET_MOBILE)
    set(A11_ALLOCATOR_DEFAULT auto)
endif()
set(A11_ALLOCATOR "${A11_ALLOCATOR_DEFAULT}" CACHE STRING
        "Allocator for A11's native executables: auto, mimalloc, tcmalloc, system")
set_property(CACHE A11_ALLOCATOR PROPERTY STRINGS
        auto mimalloc tcmalloc system)
option(A11_REQUIRE_STATIC_DEPS
        "Fail configuration when a non-system dependency is only shared" ON)
option(A11_WARNINGS_AS_ERRORS "Treat compiler warnings as errors" OFF)
option(A11_WITH_OTLP_HTTP
        "Build the native OTLP/HTTP (JSON) span exporter (needs libcurl)" ON)
set(A11_PYBIND11_ABSEIL_SOURCE_DIR "" CACHE PATH
        "Optional local pybind11_abseil checkout")
# Semicolon- or comma-separated sanitizer list for debugging memory/UB bugs,
# e.g. "address" or "address;undefined". Applied to every target configured
# under this project (A11 and fetched deps) plus the link line, so the whole
# extension shares one sanitizer runtime. Loading the resulting _native.so from
# a non-instrumented python needs the runtime preloaded, e.g.
#   LD_PRELOAD=$(gcc -print-file-name=libasan.so) \
#   ASAN_OPTIONS=detect_leaks=0:abort_on_error=1 \
#   A11_DISABLE_FAILURE_SIGNAL_HANDLER=1 python -m pytest ...
set(A11_SANITIZE "" CACHE STRING
        "Sanitizers to enable (e.g. address, undefined, 'address;undefined')")

# A11's own code does not throw, and these two functions say so to the compiler.
#
# a11_disallow_exceptions(<targets>) compiles a target's sources with
# -fno-exceptions; a11_allow_exceptions(<sources>) hands exceptions back to the
# few translation units that genuinely need them. Exceptions survive only at the
# boundaries that call code which may throw -- boost fiber's internals,
# libdatachannel's API, a callable a caller handed us, and pybind11 -- and each of
# those files names itself in a a11_allow_exceptions() call beside its target.
# Everywhere else a `throw` is a compile error, which is the point: it keeps the
# boundary from drifting inward one convenient catch at a time.
#
# **There is no option to turn this off.** It is not a build configuration but
# part of what A11 is: its errors are `absl::Status` and its invariant violations
# are `CHECK`s, so a build in which A11 could let an exception out would be a
# build whose error handling nobody has written. A switch would also be a promise
# that both halves stay correct, and the half nobody compiles is the half that
# rots -- the `try` that a future edit puts in a hot path would be invisible until
# somebody flipped the flag back.
#
# This constrains A11's build, not its consumers'. -fno-exceptions is a per
# translation unit flag on A11's own sources; a consumer compiles its own
# translation units however it likes, links normally against these objects, and
# may throw freely in its own frames -- A11 simply catches at the boundary where
# it adopts a callable rather than letting one unwind through its internals. The
# public headers compile both ways, which a11_header_canary pins in the direction
# that is easy to break.
#
# The opt-out is per source file rather than per target because the split does not
# follow target boundaries: a11_net holds both the two libdatachannel translation
# units and the HTTP transport, and splitting the target to express that would put
# a build-system seam where there is no design seam. Source COMPILE_OPTIONS are
# emitted after the target's, so the -fexceptions of an opted-out file wins over
# its target's -fno-exceptions.
#
# Both are PRIVATE, so neither reaches the installed export set nor a consumer:
# how A11 was compiled is A11's business.
#
# Source-file properties are directory-scoped, so call a11_allow_exceptions from
# the directory that defines the target consuming the file -- which for every A11
# library is this one, and for the bundled thread library is thread/.
#
# RTTI is deliberately left alone: pybind11 and OpenTelemetry both need it, and
# the serialization registry keys on std::type_index.
function(a11_disallow_exceptions)
    foreach (a11_target IN LISTS ARGN)
        target_compile_options(
                ${a11_target} PRIVATE
                $<$<CXX_COMPILER_ID:AppleClang,Clang,GNU>:-fno-exceptions>)
    endforeach ()
endfunction()

function(a11_allow_exceptions)
    set_property(SOURCE ${ARGN} APPEND PROPERTY COMPILE_OPTIONS
                 $<$<CXX_COMPILER_ID:AppleClang,Clang,GNU>:-fexceptions>)
endfunction()

function(a11_require_static_target target_name)
    if (NOT A11_REQUIRE_STATIC_DEPS OR NOT TARGET ${target_name})
        return()
    endif ()
    get_target_property(A11_DEPENDENCY_TYPE ${target_name} TYPE)
    if (A11_DEPENDENCY_TYPE STREQUAL "SHARED_LIBRARY" OR
            A11_DEPENDENCY_TYPE STREQUAL "MODULE_LIBRARY")
        message(FATAL_ERROR "${target_name} resolved to a shared library")
    endif ()
    foreach (A11_LOCATION_PROPERTY IN ITEMS
            IMPORTED_LOCATION IMPORTED_LOCATION_DEBUG IMPORTED_LOCATION_RELEASE
            IMPORTED_LOCATION_RELWITHDEBINFO IMPORTED_LOCATION_MINSIZEREL)
        get_target_property(
                A11_DEPENDENCY_LOCATION ${target_name} ${A11_LOCATION_PROPERTY})
        if (A11_DEPENDENCY_LOCATION AND
                A11_DEPENDENCY_LOCATION MATCHES "\\.(dylib|so)(\\.|$)")
            message(FATAL_ERROR
                    "${target_name} resolved to shared object: ${A11_DEPENDENCY_LOCATION}")
        endif ()
    endforeach ()
    unset(A11_DEPENDENCY_LOCATION)
    unset(A11_DEPENDENCY_TYPE)
    unset(A11_LOCATION_PROPERTY)
endfunction()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
set(CMAKE_BUILD_RPATH_USE_ORIGIN ON)
set(CMAKE_INSTALL_RPATH_USE_LINK_PATH OFF)
if (A11_TARGET_MACOS)
    if (NOT CMAKE_OSX_DEPLOYMENT_TARGET)
        set(CMAKE_OSX_DEPLOYMENT_TARGET 14.4)
    elseif (CMAKE_OSX_DEPLOYMENT_TARGET VERSION_LESS 14.4)
        message(FATAL_ERROR
                "A11 on macOS needs CMAKE_OSX_DEPLOYMENT_TARGET >= 14.4 for the "
                "Boost.Fiber futex spinlock (got ${CMAKE_OSX_DEPLOYMENT_TARGET}). "
                "Rebuild the deps prefix at the same target.")
    endif ()
    set(CMAKE_INSTALL_RPATH "@loader_path;@loader_path/.libs;@loader_path/../lib")
elseif (A11_TARGET_IOS)
    if (NOT CMAKE_OSX_DEPLOYMENT_TARGET)
        set(CMAKE_OSX_DEPLOYMENT_TARGET 17.4)
    elseif (CMAKE_OSX_DEPLOYMENT_TARGET VERSION_LESS 17.4)
        message(FATAL_ERROR
                "A11 on iOS needs CMAKE_OSX_DEPLOYMENT_TARGET >= 17.4 "
                "(got ${CMAKE_OSX_DEPLOYMENT_TARGET}).")
    endif ()
    set(CMAKE_INSTALL_RPATH "@loader_path;@loader_path/Frameworks")
elseif (UNIX)
    set(CMAKE_INSTALL_RPATH "$ORIGIN;$ORIGIN/.libs;$ORIGIN/../lib")
endif ()

# Rewrites __FILE__/__builtin_FILE() (assertions, source_location, logging
# macros) to a path relative to the source tree so build-host absolute paths
# never end up embedded in shipped binaries. Set directory-wide, before any
# FetchContent_MakeAvailable() below, so it also reaches dependencies built
# from source (Abseil, libdatachannel, pybind11/pybind11_abseil) and not just
# A11's own targets.
add_compile_options(
        $<$<CXX_COMPILER_ID:AppleClang,Clang,GNU>:-ffile-prefix-map=${CMAKE_SOURCE_DIR}=.>)
add_compile_definitions(A11_CPP_SOURCE_ROOT="${CMAKE_CURRENT_LIST_DIR}")

# Frame pointers. thread/introspect.h unwinds a parked fiber's stack from a
# frame pointer recorded at its blocking call, and -fomit-frame-pointer removes
# the frame record that walk follows. Set directory-wide before any
# FetchContent_MakeAvailable() below so Abseil and the other from-source
# dependencies keep theirs too; a trace otherwise stops at the first frame from
# one of them.
option(A11_FRAME_POINTERS
        "Keep frame pointers so fiber stacks can be unwound (see \
thread/introspect.h)" ON)
if (A11_FRAME_POINTERS)
    add_compile_options(
            $<$<CXX_COMPILER_ID:AppleClang,Clang,GNU>:-fno-omit-frame-pointer>)
endif ()

# Sanitizer wiring. Set directory-wide before any FetchContent_MakeAvailable()
# below so fetched dependencies are instrumented too; a partially instrumented
# process gives ASan false negatives across the boundary. Keep frame pointers so
# the reports carry readable stacks.
if (A11_SANITIZE)
    string(REPLACE ";" "," A11_SANITIZE_FLAG "${A11_SANITIZE}")
    message(STATUS "A11 sanitizers enabled: ${A11_SANITIZE_FLAG}")
    add_compile_options(-fsanitize=${A11_SANITIZE_FLAG}
            -fno-omit-frame-pointer -g)
    add_link_options(-fsanitize=${A11_SANITIZE_FLAG})
endif ()

include(cmake/Dependencies.cmake)

# Each A11 component owns its source list beside the implementation. Targets
# remain here so their public dependency graph is visible in one place.
add_subdirectory(a11)
add_subdirectory(a11/concurrency)
if(A11_BUILD_RUNTIME)
add_subdirectory(a11/actions)
add_subdirectory(a11/data)
add_subdirectory(a11/flow)
add_subdirectory(a11/net)
add_subdirectory(a11/obs)
add_subdirectory(a11/nodes)
add_subdirectory(a11/service)
add_subdirectory(a11/sql)
add_subdirectory(a11/stores)
if (A11_BUILD_REDIS)
    add_subdirectory(redis)
endif ()
if (A11_BUILD_AUDIO)
    add_subdirectory(sdk/audio)
endif ()
if (A11_BUILD_HTTP)
    add_subdirectory(sdk/http)
endif ()
if (A11_BUILD_FLOW_ACTIONS)
    add_subdirectory(sdk/flow)
endif ()
if (A11_BUILD_BENCH)
    add_subdirectory(bench)
endif ()
add_subdirectory(sdk/llm_context)
add_subdirectory(python)
endif()

# The bundled thread library is the scheduling substrate for every A11 task.
add_subdirectory(thread)

add_library(a11_warnings INTERFACE)
add_library(a11::warnings ALIAS a11_warnings)
set_target_properties(a11_warnings PROPERTIES EXPORT_NAME warnings)
# One list per compiler rather than one long generator expression: a warning is
# added here often enough that the line has to stay readable.
#
# Two of these are deliberately absent. -Wpadded reports ~440 sites, nearly all
# of them a `bool` next to an eight-aligned member, and reordering 170-odd
# structs by field size to silence it would trade the order a reader wants for
# tail padding nobody measured. -Wunused-member-function fires on the complete
# rule-of-five of small internal helpers -- deleting an unused move-assignment
# to satisfy it makes the type worse, not the build cleaner.
set(A11_CLANG_WARNINGS
        -Wall
        -Wextra
        -Wpedantic
        -Wconversion
        -Wshadow
        -Wmissing-field-initializers
        -Wthread-safety
        -Werror=thread-safety
        # `_Nullable` and friends are a clang extension, which is not news; a
        # pointer in an annotated file that has no annotation is.
        -Wno-nullability-extension
        -Wnullability-completeness
        -Wimplicit-fallthrough
        -Wextra-semi
        -Wcast-qual
        -Wcomma
        -Wloop-analysis
        -Wredundant-move
        -Wunreachable-code-aggressive)
set(A11_GNU_WARNINGS
        -Wall
        -Wextra
        -Wpedantic
        -Wconversion
        # `=local` rather than plain -Wshadow, which on GCC also reports a
        # constructor parameter that shares a name with the member it
        # initialises -- `S(int value) : value(value) {}`, the canonical way to
        # write one. The subset kept is what clang's -Wshadow reports: a local
        # or parameter hidden by another one.
        -Wshadow=local
        -Wimplicit-fallthrough
        -Wextra-semi
        -Wcast-qual
        -Wredundant-move)
target_compile_options(
        a11_warnings
        INTERFACE
        $<$<CXX_COMPILER_ID:AppleClang,Clang>:${A11_CLANG_WARNINGS}>
        $<$<CXX_COMPILER_ID:GNU>:${A11_GNU_WARNINGS}>)
if (A11_WARNINGS_AS_ERRORS)
    target_compile_options(
            a11_warnings INTERFACE
            $<$<CXX_COMPILER_ID:AppleClang,Clang,GNU>:-Werror>)
endif ()


if(A11_BUILD_RUNTIME OR A11_BUILD_SEARCH)
add_library(a11_regex STATIC ${A11_REGEX_SOURCES})
add_library(a11::regex ALIAS a11_regex)
set_target_properties(a11_regex PROPERTIES EXPORT_NAME regex)
target_include_directories(
        a11_regex PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}>
        $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)
target_link_libraries(
        a11_regex
        PUBLIC $<BUILD_INTERFACE:absl::statusor> $<INSTALL_INTERFACE:absl::statusor>
        PRIVATE re2::re2
        $<BUILD_INTERFACE:absl::status> $<INSTALL_INTERFACE:absl::status>
        $<BUILD_INTERFACE:absl::strings> $<INSTALL_INTERFACE:absl::strings>
        a11::warnings)

a11_disallow_exceptions(a11_regex)
endif()

add_library(a11_exception_guard STATIC a11/exception_guard.cc)
add_library(a11::exception_guard ALIAS a11_exception_guard)
set_target_properties(a11_exception_guard PROPERTIES EXPORT_NAME exception_guard)
target_include_directories(a11_exception_guard PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)
target_link_libraries(a11_exception_guard PUBLIC absl::status
    PRIVATE absl::strings absl::log a11::warnings)
a11_disallow_exceptions(a11_exception_guard)

if(A11_IO_USE_HIGHWAY)
    include(cmake/Highway.cmake)
endif()
add_library(a11_blocking STATIC ${A11_BLOCKING_SOURCES})
add_library(a11::blocking ALIAS a11_blocking)
set_target_properties(a11_blocking PROPERTIES EXPORT_NAME blocking)
target_link_libraries(a11_blocking PUBLIC a11::exception_guard Thread absl::statusor
    absl::any_invocable
    PRIVATE absl::log a11::warnings)
a11_disallow_exceptions(a11_blocking)
# std::thread construction throws system_error; callback adoption uses Wrap.
a11_allow_exceptions(a11/concurrency/blocking_pool.cc
    a11/concurrency/blocking_boundary.cc)
add_subdirectory(a11/io)
if(A11_BUILD_SEARCH)
add_subdirectory(a11/search)
endif()
add_library(a11_io_bytes INTERFACE)
add_library(a11::io_bytes ALIAS a11_io_bytes)
set_target_properties(a11_io_bytes PROPERTIES EXPORT_NAME io_bytes)
target_include_directories(a11_io_bytes INTERFACE
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)
target_compile_features(a11_io_bytes INTERFACE cxx_std_20)

add_library(a11_search_headers INTERFACE)
add_library(a11::search_headers ALIAS a11_search_headers)
set_target_properties(a11_search_headers PROPERTIES EXPORT_NAME search_headers)
target_link_libraries(a11_search_headers INTERFACE a11::io_bytes)

add_library(a11_io_read INTERFACE)
add_library(a11::io_read ALIAS a11_io_read)
set_target_properties(a11_io_read PROPERTIES EXPORT_NAME io_read)
target_link_libraries(a11_io_read INTERFACE a11::io_bytes
    a11::exception_guard absl::statusor absl::status_macros)

set(A11_IO_BUFFER_SOURCES ${CMAKE_CURRENT_SOURCE_DIR}/a11/io/buffer.cc)
if(A11_IO_USE_HIGHWAY)
    list(APPEND A11_IO_BUFFER_SOURCES ${CMAKE_CURRENT_SOURCE_DIR}/a11/io/byte_simd.cc)
endif()
list(REMOVE_ITEM A11_IO_SOURCES
    ${CMAKE_CURRENT_SOURCE_DIR}/a11/io/buffer.cc
    ${CMAKE_CURRENT_SOURCE_DIR}/a11/io/byte_simd.cc)

add_library(a11_io_buffer STATIC ${A11_IO_BUFFER_SOURCES})
add_library(a11::io_buffer ALIAS a11_io_buffer)
set_target_properties(a11_io_buffer PROPERTIES EXPORT_NAME io_buffer)
target_include_directories(a11_io_buffer PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)
target_link_libraries(a11_io_buffer PUBLIC a11::io_bytes a11::exception_guard
    absl::cord absl::statusor absl::span
    PRIVATE absl::status_macros a11::warnings)
if(A11_IO_USE_HIGHWAY)
    target_compile_definitions(a11_io_buffer PRIVATE A11_IO_HIGHWAY=1)
    target_link_libraries(a11_io_buffer PRIVATE
        $<BUILD_INTERFACE:hwy::hwy> $<INSTALL_INTERFACE:hwy::hwy>)
endif()
if(WIN32)
    target_compile_definitions(a11_io_buffer PUBLIC NOMINMAX WIN32_LEAN_AND_MEAN)
endif()
a11_disallow_exceptions(a11_io_buffer)

add_library(a11_io STATIC ${A11_IO_SOURCES})
add_library(a11::io ALIAS a11_io)
set_target_properties(a11_io PROPERTIES EXPORT_NAME io)
target_include_directories(a11_io PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)
target_link_libraries(a11_io PUBLIC a11::io_buffer a11::io_bytes a11::io_read Thread a11::exception_guard absl::cord
    absl::statusor absl::status_macros absl::span
    PRIVATE a11::blocking absl::strings absl::flat_hash_map a11::warnings)
if(WIN32)
    target_link_libraries(a11_io PRIVATE ws2_32 mswsock Advapi32.lib)
elseif(A11_TARGET_ANDROID)
    target_link_libraries(a11_io PRIVATE android)
endif()
if(A11_IO_USE_URING)
    target_compile_definitions(a11_io PRIVATE A11_IO_URING=1)
endif()
if(A11_BUILD_SEARCH)
add_library(a11_search STATIC ${A11_SEARCH_SOURCES})
add_library(a11::search ALIAS a11_search)
set_target_properties(a11_search PROPERTIES EXPORT_NAME search)
target_link_libraries(a11_search PUBLIC a11::search_headers a11::io a11::regex a11::blocking absl::flat_hash_map
    absl::flat_hash_set PRIVATE absl::strings absl::crc32c absl::cleanup a11::warnings)
a11_disallow_exceptions(a11_search)
a11_allow_exceptions(a11/search/boundary.cc a11/search/query_boundary.cc)
endif()
if(A11_BUILD_SEARCH AND A11_SEARCH_GIT AND NOT EMSCRIPTEN AND (UNIX OR WIN32))
    include(cmake/Git.cmake)
    add_library(a11_search_git STATIC a11/search/git_tree.cc)
    add_library(a11::search_git ALIAS a11_search_git)
    set_target_properties(a11_search_git PROPERTIES EXPORT_NAME search_git)
    target_include_directories(a11_search_git SYSTEM PRIVATE ${A11_GIT_INCLUDE_DIRS})
    target_link_libraries(a11_search_git PUBLIC a11::search PRIVATE
        $<BUILD_INTERFACE:libgit2package> $<INSTALL_INTERFACE:libgit2::libgit2package>
        a11::warnings)
    a11_disallow_exceptions(a11_search_git)
endif()
a11_disallow_exceptions(a11_io)
a11_allow_exceptions(a11/io/boundary.cc)
if(A11_BUILD_IO_SHM)
    if((NOT UNIX AND NOT WIN32) OR EMSCRIPTEN)
        message(FATAL_ERROR "Named shared memory administration requires native POSIX or Windows")
    endif()
    add_subdirectory(a11/io/shm)
    add_library(a11_io_shm STATIC ${A11_IO_SHM_SOURCES})
    add_library(a11::io_shm ALIAS a11_io_shm)
    set_target_properties(a11_io_shm PROPERTIES EXPORT_NAME io_shm)
    target_link_libraries(a11_io_shm PUBLIC a11::io
        PRIVATE absl::flat_hash_map absl::strings a11::warnings)
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        target_link_libraries(a11_io_shm PRIVATE rt)
    elseif(WIN32)
        target_link_libraries(a11_io_shm PRIVATE advapi32 bcrypt)
    endif()
    a11_disallow_exceptions(a11_io_shm)
    add_executable(a11_shm_manager a11/io/shm/manager_main.cc)
    set_target_properties(a11_shm_manager PROPERTIES OUTPUT_NAME a11-shm-manager)
    target_link_libraries(a11_shm_manager PRIVATE a11::io_shm absl::log)
    a11_disallow_exceptions(a11_shm_manager)
    install(TARGETS a11_shm_manager RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
endif()

if(A11_BUILD_SEARCH AND A11_BUILD_SEARCH_EXAMPLE)
    add_executable(a11_search_example ../examples/014-native-search/main.cc)
    set_target_properties(a11_search_example PROPERTIES OUTPUT_NAME a11-search-example)
    target_link_libraries(a11_search_example PRIVATE a11::search)
    a11_disallow_exceptions(a11_search_example)
    add_executable(a11_index_example ../examples/015-native-index/main.cc)
    set_target_properties(a11_index_example PROPERTIES OUTPUT_NAME a11-index-example)
    target_link_libraries(a11_index_example PRIVATE a11::search)
    a11_disallow_exceptions(a11_index_example)
endif()
if(NOT A11_BUILD_RUNTIME)
    if(A11_BUILD_C_API)
        add_subdirectory(a11/c_api)
    endif()
    include(cmake/Foundations.cmake)
    return()
endif()

add_library(a11_core STATIC ${A11_CORE_SOURCES})
add_library(a11::core ALIAS a11_core)
set_target_properties(a11_core PROPERTIES EXPORT_NAME core)
if(WIN32)
    target_compile_definitions(a11_core PUBLIC NOMINMAX WIN32_LEAN_AND_MEAN)
endif()
target_include_directories(
        a11_core PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}>
        $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)
target_link_libraries(
        a11_core
        PUBLIC $<BUILD_INTERFACE:absl::status> $<INSTALL_INTERFACE:absl::status> $<BUILD_INTERFACE:absl::status_macros> $<INSTALL_INTERFACE:absl::status_macros> $<BUILD_INTERFACE:absl::statusor> $<INSTALL_INTERFACE:absl::statusor> $<BUILD_INTERFACE:absl::strings> $<INSTALL_INTERFACE:absl::strings>
        $<BUILD_INTERFACE:absl::time> $<INSTALL_INTERFACE:absl::time>
        PUBLIC nlohmann_json::nlohmann_json a11::exception_guard
        PRIVATE absl::flat_hash_set absl::inlined_vector
        PRIVATE $<BUILD_INTERFACE:absl::log> $<INSTALL_INTERFACE:absl::log> a11::warnings
        $<BUILD_INTERFACE:absl::random_random> $<INSTALL_INTERFACE:absl::random_random>
        $<BUILD_INTERFACE:absl::str_format> $<INSTALL_INTERFACE:absl::str_format>)

add_library(a11_data STATIC ${A11_DATA_SOURCES})
add_library(a11::data ALIAS a11_data)
target_link_libraries(a11_data PRIVATE a11::io_bytes)
set_target_properties(a11_data PROPERTIES EXPORT_NAME data)
target_link_libraries(
        a11_data
        PUBLIC a11::core Thread $<BUILD_INTERFACE:absl::flat_hash_map> $<INSTALL_INTERFACE:absl::flat_hash_map> $<BUILD_INTERFACE:absl::status> $<INSTALL_INTERFACE:absl::status> $<BUILD_INTERFACE:absl::statusor> $<INSTALL_INTERFACE:absl::statusor>
        nlohmann_json::nlohmann_json
        PRIVATE $<BUILD_INTERFACE:absl::log> $<INSTALL_INTERFACE:absl::log> $<BUILD_INTERFACE:absl::strings> $<INSTALL_INTERFACE:absl::strings> $<BUILD_INTERFACE:absl::time> $<INSTALL_INTERFACE:absl::time> a11::warnings)
target_include_directories(
        a11_data PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}>
        $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)

# Observability (tracing) core. OpenTelemetry is linked PRIVATE and never
# appears in a11_obs's public headers (they use a fast pImpl), so it is fully
# linked through the installed target without exposing OTel in A11 headers.
# The Flow language: text to tokens to a syntax tree to a resolved plan, plus
# the diagnostics, highlighting, formatting and completion every editor and CI
# job needs. This layer uses RE2 for regex literals but has no socket or node
# dependencies.
add_library(a11_flow_lang STATIC ${A11_FLOW_LANG_SOURCES})
if(WIN32)
    target_link_libraries(a11_flow_lang PRIVATE ntdll)
    target_compile_definitions(a11_flow_lang PUBLIC NOMINMAX WIN32_LEAN_AND_MEAN)
endif()
add_library(a11::flow_lang ALIAS a11_flow_lang)
target_link_libraries(a11_flow_lang PRIVATE a11::io_bytes a11::io_read a11::search_headers)
set_target_properties(a11_flow_lang PROPERTIES EXPORT_NAME flow_lang)
target_include_directories(
        a11_flow_lang PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}>
        $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)
target_link_libraries(
        a11_flow_lang
        PUBLIC $<BUILD_INTERFACE:absl::status> $<INSTALL_INTERFACE:absl::status>
        $<BUILD_INTERFACE:absl::status_macros> $<INSTALL_INTERFACE:absl::status_macros>
        $<BUILD_INTERFACE:absl::statusor> $<INSTALL_INTERFACE:absl::statusor>
        $<BUILD_INTERFACE:absl::span> $<INSTALL_INTERFACE:absl::span>
        $<BUILD_INTERFACE:absl::flat_hash_map> $<INSTALL_INTERFACE:absl::flat_hash_map>
        $<BUILD_INTERFACE:absl::flat_hash_set> $<INSTALL_INTERFACE:absl::flat_hash_set>
        # A duration token carries an absl::Duration, in a public header.
        $<BUILD_INTERFACE:absl::time> $<INSTALL_INTERFACE:absl::time>
        nlohmann_json::nlohmann_json
        PRIVATE $<BUILD_INTERFACE:absl::strings> $<INSTALL_INTERFACE:absl::strings>
        $<BUILD_INTERFACE:absl::str_format> $<INSTALL_INTERFACE:absl::str_format>
        a11::warnings a11::regex)

add_library(a11_flow_module_codec STATIC
        a11/flow/module_json.h a11/flow/module_json.cc)
add_library(a11::flow_module_codec ALIAS a11_flow_module_codec)
set_target_properties(a11_flow_module_codec PROPERTIES EXPORT_NAME flow_module_codec)
target_link_libraries(a11_flow_module_codec PUBLIC a11::flow_lang a11::data
        PRIVATE a11::warnings)

# The VS Code extension runs the standalone language tool as an LSP server.
if (A11_BUILD_FLOW_TOOL)
    add_executable(a11_flow_tool ${A11_FLOW_TOOL_SOURCES})
    add_executable(a11::flow_tool ALIAS a11_flow_tool)
    set_target_properties(
            a11_flow_tool PROPERTIES OUTPUT_NAME a11-flow EXPORT_NAME flow_tool)
    target_link_libraries(
            a11_flow_tool
            PRIVATE a11::flow_lang a11::flow_module_codec nlohmann_json::nlohmann_json
            absl::strings absl::str_format absl::flat_hash_map a11::warnings
            a11::allocator)
endif ()

add_library(a11_obs STATIC ${A11_OBS_SOURCES})
add_library(a11::obs ALIAS a11_obs)
set_target_properties(a11_obs PROPERTIES EXPORT_NAME obs)
target_compile_definitions(a11_obs PRIVATE A11_VERSION="${PROJECT_VERSION}")
target_include_directories(
        a11_obs PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}>
        $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)
target_link_libraries(
        a11_obs
        PUBLIC a11::data $<BUILD_INTERFACE:absl::status> $<INSTALL_INTERFACE:absl::status> $<BUILD_INTERFACE:absl::statusor> $<INSTALL_INTERFACE:absl::statusor>
        PRIVATE opentelemetry_trace opentelemetry_exporter_in_memory
        opentelemetry_exporter_ostream_span
        $<BUILD_INTERFACE:absl::random_random> $<INSTALL_INTERFACE:absl::random_random> $<BUILD_INTERFACE:absl::strings> $<INSTALL_INTERFACE:absl::strings> $<BUILD_INTERFACE:absl::synchronization> $<INSTALL_INTERFACE:absl::synchronization>
        a11::warnings)
if (A11_WITH_OTLP_HTTP)
    target_compile_definitions(a11_obs PRIVATE A11_WITH_OTLP_HTTP)
    target_link_libraries(a11_obs PRIVATE CURL::libcurl)
endif ()

# Remaining components are added by their own source lists below as the public
# targets are intentionally independently linkable.
add_library(a11_concurrency STATIC ${A11_CONCURRENCY_SOURCES})
add_library(a11::concurrency ALIAS a11_concurrency)
set_target_properties(a11_concurrency PROPERTIES EXPORT_NAME concurrency)
target_include_directories(
        a11_concurrency PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}>
        $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)
target_link_libraries(
        a11_concurrency PUBLIC a11::core a11::blocking Thread $<BUILD_INTERFACE:absl::any_invocable> $<INSTALL_INTERFACE:absl::any_invocable> $<BUILD_INTERFACE:absl::status> $<INSTALL_INTERFACE:absl::status>
        $<BUILD_INTERFACE:absl::statusor> $<INSTALL_INTERFACE:absl::statusor>
        PRIVATE $<BUILD_INTERFACE:absl::log> $<INSTALL_INTERFACE:absl::log> a11::warnings)

if (A11_BUILD_REDIS)
    add_library(a11_redis STATIC ${A11_REDIS_SOURCES})
    add_library(a11::redis ALIAS a11_redis)
    set_target_properties(a11_redis PROPERTIES EXPORT_NAME redis)
    target_include_directories(
            a11_redis PUBLIC
            $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}>
            $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)
    target_link_libraries(
            a11_redis
            PUBLIC a11::concurrency
            $<BUILD_INTERFACE:absl::status> $<INSTALL_INTERFACE:absl::status>
            $<BUILD_INTERFACE:absl::statusor> $<INSTALL_INTERFACE:absl::statusor>
            $<BUILD_INTERFACE:absl::time> $<INSTALL_INTERFACE:absl::time>
            PRIVATE hiredis::hiredis uvw::uv_a uvw::uvw
            OpenSSL::SSL OpenSSL::Crypto
            $<BUILD_INTERFACE:absl::flat_hash_map>
            $<INSTALL_INTERFACE:absl::flat_hash_map>
            $<BUILD_INTERFACE:absl::log> $<INSTALL_INTERFACE:absl::log>
            $<BUILD_INTERFACE:absl::strings> $<INSTALL_INTERFACE:absl::strings>
            a11::warnings)
endif ()

if (A11_BUILD_AUDIO)
    add_library(a11_audio STATIC ${A11_AUDIO_SOURCES})
    add_library(a11::audio ALIAS a11_audio)
    set_target_properties(a11_audio PROPERTIES EXPORT_NAME audio)
    target_include_directories(
            a11_audio PUBLIC
            $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}>
            $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)
    target_link_libraries(
            a11_audio
            PUBLIC a11::concurrency
            $<BUILD_INTERFACE:absl::status> $<INSTALL_INTERFACE:absl::status>
            $<BUILD_INTERFACE:absl::statusor> $<INSTALL_INTERFACE:absl::statusor>
            $<BUILD_INTERFACE:absl::time> $<INSTALL_INTERFACE:absl::time>
            PRIVATE
            $<BUILD_LOCAL_INTERFACE:whisper>
            $<INSTALL_INTERFACE:whisper::whisper>
            $<BUILD_INTERFACE:absl::log> $<INSTALL_INTERFACE:absl::log>
            $<BUILD_INTERFACE:absl::strings> $<INSTALL_INTERFACE:absl::strings>
            a11::warnings)
    if (NOT A11_TARGET_MOBILE)
        target_link_libraries(
                a11_audio PRIVATE
                $<BUILD_LOCAL_INTERFACE:${A11_PORTAUDIO_TARGET}>
                $<INSTALL_INTERFACE:${A11_PORTAUDIO_INSTALL_TARGET}>)
    endif ()
    if (A11_TARGET_MACOS)
        target_link_libraries(
                a11_audio PRIVATE
                "-framework CoreAudio" "-framework AudioToolbox"
                "-framework AudioUnit" "-framework CoreFoundation"
                "-framework CoreServices")
    elseif (A11_TARGET_IOS)
        target_link_libraries(
                a11_audio PRIVATE
                "-framework AVFoundation" "-framework AudioToolbox"
                "-framework CoreAudio" "-framework CoreFoundation")
    elseif (A11_TARGET_ANDROID)
        target_link_libraries(a11_audio PRIVATE aaudio log)
    elseif (UNIX)
        find_package(Threads REQUIRED)
        # Static ALSA uses dlsym for its plugin loader. On pre-glibc-2.34
        # manylinux hosts that symbol still lives in a separate libdl.
        target_link_libraries(
                a11_audio PRIVATE Threads::Threads ${CMAKE_DL_LIBS})
    endif ()
    # whisper.cpp installs its unrelated parakeet library unconditionally.
    # Building the focused A11 audio target must therefore also produce that
    # archive so a subsequent `cmake --install` cannot reference a missing
    # build artifact.
    if (TARGET parakeet)
        add_dependencies(a11_audio parakeet)
    endif ()
endif ()

# Reusable low-level trusted SQL core (zero driver SDKs, zero scheduler,
# zero Python/a11x/Whim dependency).
add_library(a11_sql STATIC ${A11_SQL_SOURCES})
add_library(a11::sql ALIAS a11_sql)
set_target_properties(a11_sql PROPERTIES EXPORT_NAME sql)
target_include_directories(
        a11_sql PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}>
        $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)
target_link_libraries(
        a11_sql
        PUBLIC $<BUILD_INTERFACE:absl::status> $<INSTALL_INTERFACE:absl::status>
               $<BUILD_INTERFACE:absl::status_macros> $<INSTALL_INTERFACE:absl::status_macros>
               $<BUILD_INTERFACE:absl::statusor> $<INSTALL_INTERFACE:absl::statusor>
               $<BUILD_INTERFACE:absl::strings> $<INSTALL_INTERFACE:absl::strings>
               $<BUILD_INTERFACE:absl::time> $<INSTALL_INTERFACE:absl::time>
               $<BUILD_INTERFACE:absl::flat_hash_map> $<INSTALL_INTERFACE:absl::flat_hash_map>
               $<BUILD_INTERFACE:absl::inlined_vector> $<INSTALL_INTERFACE:absl::inlined_vector>
               $<BUILD_INTERFACE:absl::cord> $<INSTALL_INTERFACE:absl::cord>
        PRIVATE a11::warnings)
a11_disallow_exceptions(a11_sql)

if (A11_BUILD_SQLITE)
    add_library(a11_sql_sqlite STATIC ${A11_SQL_SQLITE_SOURCES})
    add_library(a11::sql_sqlite ALIAS a11_sql_sqlite)
    set_target_properties(a11_sql_sqlite PROPERTIES EXPORT_NAME sql_sqlite)
    target_include_directories(
            a11_sql_sqlite PUBLIC
            $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}>
            $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)
    target_link_libraries(
            a11_sql_sqlite
            PUBLIC a11::sql
            PRIVATE a11::sqlite3 absl::cleanup a11::warnings)
    a11_disallow_exceptions(a11_sql_sqlite)
endif ()

add_library(a11_stores STATIC ${A11_STORES_SOURCES})
add_library(a11::stores ALIAS a11_stores)
set_target_properties(a11_stores PROPERTIES EXPORT_NAME stores)
target_include_directories(
        a11_stores PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}>
        $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)
target_link_libraries(
        a11_stores PUBLIC a11::concurrency a11::data $<BUILD_INTERFACE:absl::status> $<INSTALL_INTERFACE:absl::status> $<BUILD_INTERFACE:absl::statusor> $<INSTALL_INTERFACE:absl::statusor>
        PRIVATE a11::io absl::btree absl::cleanup
        PRIVATE $<BUILD_INTERFACE:absl::strings> $<INSTALL_INTERFACE:absl::strings> a11::warnings)
if (A11_BUILD_REDIS)
    target_link_libraries(a11_stores PUBLIC a11::redis)
endif ()
if (A11_BUILD_SQLITE)
    # PRIVATE: sqlite3.h never appears in a public A11 header, so consumers of
    # a11::stores do not inherit it.
    target_link_libraries(a11_stores PRIVATE a11::sql_sqlite)
endif ()

# A11's one libuv loop. Header-only, and its own target because an event loop is
# not an HTTP concept: a11_net was simply where it grew up, and the Flow standard
# library needs the same loop for watching a directory and accepting a
# connection. Two loops would mean two threads and two answers to "which thread
# owns this handle". Unconditional, so anything that wants a timer or a
# descriptor can simply have one.
add_library(a11_uv INTERFACE)
add_library(a11::uv ALIAS a11_uv)
set_target_properties(a11_uv PROPERTIES EXPORT_NAME uv)
if(WIN32)
    # libuv's Windows pipe cancellation uses WaitOnAddress/WakeByAddressSingle.
    target_link_libraries(a11_uv INTERFACE Synchronization.lib)
endif()
target_include_directories(
        a11_uv INTERFACE
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}>
        $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)
target_link_libraries(
        a11_uv INTERFACE a11::concurrency uvw::uvw
        $<BUILD_INTERFACE:absl::log> $<INSTALL_INTERFACE:absl::log>
        $<BUILD_INTERFACE:absl::status> $<INSTALL_INTERFACE:absl::status>
        $<BUILD_INTERFACE:absl::statusor> $<INSTALL_INTERFACE:absl::statusor>
        $<BUILD_INTERFACE:absl::strings> $<INSTALL_INTERFACE:absl::strings>
        $<BUILD_INTERFACE:absl::time> $<INSTALL_INTERFACE:absl::time>)

if (A11_BUILD_POSTGRES)
    add_library(a11_sql_postgres STATIC ${A11_SQL_POSTGRES_SOURCES})
    add_library(a11::sql_postgres ALIAS a11_sql_postgres)
    set_target_properties(a11_sql_postgres PROPERTIES EXPORT_NAME sql_postgres)
    target_include_directories(
            a11_sql_postgres PUBLIC
            $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}>
            $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)
    target_link_libraries(
            a11_sql_postgres
            PUBLIC a11::sql a11::concurrency a11::uv
            PRIVATE OpenSSL::SSL OpenSSL::Crypto
                    $<BUILD_INTERFACE:absl::log> $<INSTALL_INTERFACE:absl::log>
                    $<BUILD_INTERFACE:absl::random_random> $<INSTALL_INTERFACE:absl::random_random>
                    a11::warnings)
    a11_disallow_exceptions(a11_sql_postgres)
endif ()

add_library(a11_net STATIC ${A11_NET_SOURCES})
if (A11_BUILD_HTTP)
    target_sources(a11_net PRIVATE ${A11_NET_HTTP_SOURCES})
    if(A11_BUILD_SHM_WIRE_STREAM)
        target_sources(a11_net PRIVATE ${A11_NET_SHM_SOURCES})
    endif()
    if(WIN32)
        target_sources(a11_net PRIVATE a11/net/internal/tls_windows.cc
            a11/net/internal/tls_windows.h)
        target_link_libraries(a11_net PRIVATE Crypt32.lib)
    elseif(A11_TARGET_IOS)
        target_sources(a11_net PRIVATE a11/net/internal/tls_apple.cc
            a11/net/internal/tls_apple.h)
        target_link_libraries(a11_net PRIVATE
            "-framework Security" "-framework CoreFoundation")
    elseif(A11_TARGET_ANDROID)
        target_sources(a11_net PRIVATE a11/net/internal/tls_android.cc
            a11/net/internal/tls_android.h)
    endif()
endif ()
if (A11_BUILD_WEBRTC)
    target_sources(a11_net PRIVATE ${A11_NET_WEBRTC_SOURCES})
endif ()
add_library(a11::net ALIAS a11_net)
set_target_properties(a11_net PROPERTIES EXPORT_NAME net)
target_include_directories(
        a11_net PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}>
        $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)
target_link_libraries(
        a11_net PUBLIC a11::concurrency a11::data a11::io_buffer $<BUILD_INTERFACE:absl::status> $<INSTALL_INTERFACE:absl::status> $<BUILD_INTERFACE:absl::statusor> $<INSTALL_INTERFACE:absl::statusor>
        PRIVATE a11::obs $<BUILD_INTERFACE:absl::random_random> $<INSTALL_INTERFACE:absl::random_random> $<BUILD_INTERFACE:absl::strings> $<INSTALL_INTERFACE:absl::strings> a11::warnings
)
find_package(ZLIB REQUIRED)
target_link_libraries(a11_net PRIVATE ZLIB::ZLIB)
set(A11_ZSTD_TARGET "")
if(A11_TARGET_MOBILE AND NOT A11_USE_SYSTEM_ZSTD)
    a11_find_package(ZSTD zstd CONFIG QUIET)
else()
    find_package(zstd CONFIG QUIET)
endif()
if(TARGET zstd::libzstd_static)
    set(A11_ZSTD_TARGET zstd::libzstd_static)
elseif(NOT A11_REQUIRE_STATIC_DEPS AND TARGET zstd::libzstd_shared)
    set(A11_ZSTD_TARGET zstd::libzstd_shared)
elseif(TARGET zstd::libzstd)
    set(A11_ZSTD_TARGET zstd::libzstd)
else()
    find_path(A11_ZSTD_INCLUDE_DIR NAMES zstd.h)
    if(A11_REQUIRE_STATIC_DEPS)
        find_library(A11_ZSTD_LIBRARY NAMES libzstd.a)
    else()
        find_library(A11_ZSTD_LIBRARY NAMES libzstd.a zstd)
    endif()
    if(A11_ZSTD_INCLUDE_DIR AND A11_ZSTD_LIBRARY)
        add_library(a11_zstd UNKNOWN IMPORTED)
        set_target_properties(a11_zstd PROPERTIES
            IMPORTED_LOCATION "${A11_ZSTD_LIBRARY}"
            INTERFACE_INCLUDE_DIRECTORIES "${A11_ZSTD_INCLUDE_DIR}")
        set(A11_ZSTD_TARGET a11_zstd)
    endif()
endif()
if(A11_ZSTD_TARGET)
    a11_require_static_target(${A11_ZSTD_TARGET})
    target_compile_definitions(a11_net PUBLIC A11_HAS_ZSTD=1)
    target_link_libraries(a11_net PRIVATE ${A11_ZSTD_TARGET})
endif()
if (A11_BUILD_WEBRTC)
    target_link_libraries(a11_net PUBLIC LibDataChannel::LibDataChannel)
endif ()
if (A11_BUILD_HTTP)
    target_link_libraries(a11_net PRIVATE a11::io a11::blocking a11::nghttp2 uvw::uvw a11::uv $<BUILD_INTERFACE:absl::log> $<INSTALL_INTERFACE:absl::log>
            OpenSSL::SSL OpenSSL::Crypto
            nghttp3::nghttp3_static ngtcp2::ngtcp2_static
            ngtcp2::ngtcp2_crypto_ossl_static)
endif ()
# ChunkStoreWriter tees persisted fragments through this transport interface.
# a11_net itself deliberately has no dependency on stores, so this is acyclic.
target_link_libraries(a11_stores PUBLIC a11::net)

add_library(a11_nodes STATIC ${A11_NODES_SOURCES})
add_library(a11::nodes ALIAS a11_nodes)
set_target_properties(a11_nodes PROPERTIES EXPORT_NAME nodes)
target_include_directories(
        a11_nodes PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}>
        $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)
target_link_libraries(
        a11_nodes PUBLIC a11::data a11::stores $<BUILD_INTERFACE:absl::status> $<INSTALL_INTERFACE:absl::status> $<BUILD_INTERFACE:absl::statusor> $<INSTALL_INTERFACE:absl::statusor>
        PRIVATE a11::warnings)

add_library(a11_actions STATIC ${A11_ACTIONS_SOURCES})
add_library(a11::actions ALIAS a11_actions)
set_target_properties(a11_actions PROPERTIES EXPORT_NAME actions)
target_include_directories(
        a11_actions PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}>
        $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)
target_link_libraries(
        a11_actions PUBLIC a11::data a11::net a11::nodes a11::stores
        $<BUILD_INTERFACE:absl::status> $<INSTALL_INTERFACE:absl::status> $<BUILD_INTERFACE:absl::statusor> $<INSTALL_INTERFACE:absl::statusor>
        # nlohmann for a11/actions/describe.cc, which builds the a11.actions/v1
        # document. Private, and the public header includes only json_fwd.hpp,
        # so describing an action costs a consumer no nlohmann dependency.
        PRIVATE a11::regex a11::obs $<BUILD_INTERFACE:absl::random_random> $<INSTALL_INTERFACE:absl::random_random> $<BUILD_INTERFACE:absl::strings> $<INSTALL_INTERFACE:absl::strings> a11::warnings nlohmann_json::nlohmann_json)

target_link_libraries(a11_actions PRIVATE OpenSSL::Crypto)

add_library(a11_service STATIC ${A11_SERVICE_SOURCES})
add_library(a11::service ALIAS a11_service)
set_target_properties(a11_service PROPERTIES EXPORT_NAME service)
target_include_directories(
        a11_service PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}>
        $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)
target_link_libraries(
        a11_service PUBLIC a11::actions a11::data a11::net a11::nodes
        $<BUILD_INTERFACE:absl::status> $<INSTALL_INTERFACE:absl::status> $<BUILD_INTERFACE:absl::statusor> $<INSTALL_INTERFACE:absl::statusor>
        PRIVATE a11::obs $<BUILD_INTERFACE:absl::random_random> $<INSTALL_INTERFACE:absl::random_random> $<BUILD_INTERFACE:absl::strings> $<INSTALL_INTERFACE:absl::strings> a11::warnings
        nlohmann_json::nlohmann_json)

# Action method bodies call Session hooks, while Session owns Actions. Static
# archives tolerate this intentional interface cycle; final consumers link
# both public components through their transitive target metadata.
target_link_libraries(a11_actions PUBLIC a11::service)

# The executing half of Flow: the value model and the runtime driving nodes and
# actions with it. Defined here rather than beside a11_flow_lang because this is
# the first point at which the layers it stands on exist.
add_library(a11_flow_runtime STATIC ${A11_FLOW_RUNTIME_SOURCES})
add_library(a11::flow_runtime ALIAS a11_flow_runtime)
set_target_properties(a11_flow_runtime PROPERTIES EXPORT_NAME flow_runtime)
target_include_directories(
        a11_flow_runtime PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}>
        $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)
target_link_libraries(
        a11_flow_runtime
        PUBLIC a11::actions a11::core a11::data a11::flow_lang a11::nodes
        $<BUILD_INTERFACE:absl::status> $<INSTALL_INTERFACE:absl::status>
        $<BUILD_INTERFACE:absl::statusor> $<INSTALL_INTERFACE:absl::statusor>
        $<BUILD_INTERFACE:absl::time> $<INSTALL_INTERFACE:absl::time>
        nlohmann_json::nlohmann_json
        PRIVATE $<BUILD_INTERFACE:absl::strings> $<INSTALL_INTERFACE:absl::strings>
        $<BUILD_INTERFACE:absl::str_format> $<INSTALL_INTERFACE:absl::str_format>
        a11::regex a11::warnings)

if (A11_BUILD_AUDIO)
    # The Action-based audio interface: schemas, streaming handlers and the
    # serialization of the audio value types. Sits above both the raw audio SDK
    # and the actions/nodes layer.
    add_library(a11_audio_actions STATIC ${A11_AUDIO_ACTIONS_SOURCES})
    add_library(a11::audio_actions ALIAS a11_audio_actions)
    set_target_properties(a11_audio_actions PROPERTIES EXPORT_NAME audio_actions)
    target_include_directories(
            a11_audio_actions PUBLIC
            $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}>
            $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)
    target_link_libraries(
            a11_audio_actions
            # a11::net for the model downloader: a shorthand like "base.en" is
            # fetched into the shared cache the first time it is asked for.
            PUBLIC a11::actions a11::audio a11::concurrency a11::data a11::net
            a11::nodes
            $<BUILD_INTERFACE:absl::status> $<INSTALL_INTERFACE:absl::status>
            $<BUILD_INTERFACE:absl::statusor> $<INSTALL_INTERFACE:absl::statusor>
            PRIVATE
            $<BUILD_INTERFACE:absl::strings> $<INSTALL_INTERFACE:absl::strings>
            $<BUILD_INTERFACE:absl::time> $<INSTALL_INTERFACE:absl::time>
            nlohmann_json::nlohmann_json a11::warnings)
endif ()

add_library(a11_llm_context STATIC ${A11_LLM_CONTEXT_SOURCES})
add_library(a11::llm_context ALIAS a11_llm_context)
set_target_properties(a11_llm_context PROPERTIES EXPORT_NAME llm_context)
target_include_directories(a11_llm_context PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)
target_link_libraries(a11_llm_context PUBLIC a11::core absl::status absl::statusor
    PRIVATE absl::flat_hash_map nlohmann_json::nlohmann_json a11::warnings)

if (A11_BUILD_HTTP)
    # HTTP as Actions. Above a11::net because it
    # is a client of it, and above a11::actions because that is what it produces;
    # its own target so neither of those has to know about the other.
    add_library(a11_http_actions STATIC ${A11_HTTP_ACTIONS_SOURCES})
    add_library(a11::http_actions ALIAS a11_http_actions)
    set_target_properties(a11_http_actions PROPERTIES EXPORT_NAME http_actions)
    target_include_directories(
            a11_http_actions PUBLIC
            $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}>
            $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)
    target_link_libraries(
            a11_http_actions
            PUBLIC a11::actions a11::concurrency a11::core a11::data a11::net
            a11::nodes
            $<BUILD_INTERFACE:absl::status> $<INSTALL_INTERFACE:absl::status>
            $<BUILD_INTERFACE:absl::statusor> $<INSTALL_INTERFACE:absl::statusor>
            PRIVATE
            $<BUILD_INTERFACE:absl::strings> $<INSTALL_INTERFACE:absl::strings>
            $<BUILD_INTERFACE:absl::time> $<INSTALL_INTERFACE:absl::time>
            nlohmann_json::nlohmann_json ${CMAKE_DL_LIBS} a11::warnings)
    if (A11_TARGET_IOS)
        target_link_libraries(
                a11_http_actions PRIVATE
                "-framework Foundation" "-framework UIKit" "-framework WebKit")
    endif ()

    if (A11_TARGET_MACOS)
        enable_language(OBJCXX)
        add_executable(
                a11_web_render_helper
                helpers/web_render/macos/main.mm
                sdk/http/render/protocol.cc)
        set_target_properties(
                a11_web_render_helper PROPERTIES
                OUTPUT_NAME a11-web-render-webkit)
        if (NOT SKBUILD)
            set_target_properties(
                    a11_web_render_helper PROPERTIES
                    RUNTIME_OUTPUT_DIRECTORY
                    "${CMAKE_CURRENT_SOURCE_DIR}/../a11/libexec")
        endif ()
        target_compile_options(
                a11_web_render_helper PRIVATE
                $<$<COMPILE_LANGUAGE:OBJCXX>:-fobjc-arc>)
        target_include_directories(
                a11_web_render_helper PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
        target_link_libraries(
                a11_web_render_helper PRIVATE
                a11::concurrency a11::core
                absl::status absl::statusor absl::strings absl::time
                nlohmann_json::nlohmann_json a11::warnings
                "-framework AppKit" "-framework Foundation"
                "-framework WebKit")
        a11_disallow_exceptions(a11_web_render_helper)
        install(
                TARGETS a11_web_render_helper
                RUNTIME DESTINATION a11/libexec
                COMPONENT python)
        install(
                TARGETS a11_web_render_helper
                RUNTIME DESTINATION ${CMAKE_INSTALL_LIBEXECDIR}/a11
                COMPONENT runtime)
    elseif (CMAKE_SYSTEM_NAME STREQUAL "Linux" AND A11_BUILD_WEB_RENDER_WPE)
        find_package(PkgConfig REQUIRED)
        pkg_check_modules(
                WPE_WEBKIT REQUIRED IMPORTED_TARGET wpe-webkit-2.0>=2.52)
        pkg_check_modules(
                WPE_PLATFORM REQUIRED IMPORTED_TARGET wpe-platform-2.0)
        pkg_check_modules(
                WPE_PLATFORM_HEADLESS REQUIRED IMPORTED_TARGET
                wpe-platform-headless-2.0)
        find_package(ZLIB REQUIRED)
        add_executable(
                a11_web_render_helper
                helpers/web_render/linux/main.cc
                sdk/http/render/protocol.cc)
        set_target_properties(
                a11_web_render_helper PROPERTIES
                OUTPUT_NAME a11-web-render-wpe)
        if (NOT SKBUILD)
            set_target_properties(
                    a11_web_render_helper PROPERTIES
                    RUNTIME_OUTPUT_DIRECTORY
                    "${CMAKE_CURRENT_SOURCE_DIR}/../a11/libexec")
        endif ()
        target_include_directories(
                a11_web_render_helper PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
        target_link_libraries(
                a11_web_render_helper PRIVATE
                a11::concurrency a11::core
                absl::status absl::statusor absl::strings absl::time
                nlohmann_json::nlohmann_json a11::warnings
                PkgConfig::WPE_WEBKIT PkgConfig::WPE_PLATFORM
                PkgConfig::WPE_PLATFORM_HEADLESS ZLIB::ZLIB)
        a11_disallow_exceptions(a11_web_render_helper)
        install(
                TARGETS a11_web_render_helper
                RUNTIME DESTINATION ${CMAKE_INSTALL_LIBEXECDIR}/a11
                COMPONENT runtime)
    endif ()
endif ()

if (NOT EMSCRIPTEN AND (UNIX OR WIN32))
    add_subdirectory(a11/process)
endif ()

if (A11_BUILD_FLOW_ACTIONS)
    # The Flow standard library. Above a11::actions because that is what it
    # produces, and above nothing else: a host that wants `read_file` should not
    # link the flow engine to get it, which is also why the duration parser in
    # options.cc is its own rather than the runtime's.
    add_library(a11_flow_actions STATIC ${A11_FLOW_ACTIONS_SOURCES})
    add_library(a11::flow_actions ALIAS a11_flow_actions)
    set_target_properties(a11_flow_actions PROPERTIES EXPORT_NAME flow_actions)
    target_include_directories(
            a11_flow_actions PUBLIC
            $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}>
            $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)
    target_link_libraries(
            a11_flow_actions
            PUBLIC a11::actions a11::concurrency a11::core a11::data a11::nodes
            $<BUILD_INTERFACE:absl::status> $<INSTALL_INTERFACE:absl::status>
            $<BUILD_INTERFACE:absl::statusor> $<INSTALL_INTERFACE:absl::statusor>
            PRIVATE
            $<BUILD_INTERFACE:absl::strings> $<INSTALL_INTERFACE:absl::strings>
            $<BUILD_INTERFACE:absl::time> $<INSTALL_INTERFACE:absl::time>
            nlohmann_json::nlohmann_json a11::warnings)
    # The loop. Unconditional: a deadline, a directory watch and a listening
    # socket all want it, and an action that has it only in some builds is an
    # action with two implementations, one of which nothing ever runs.
    target_link_libraries(a11_flow_actions PRIVATE a11::uv a11::process a11::blocking a11::io)
    if(WIN32)
        include(cmake/WindowsSandbox.cmake)
    endif()
endif ()

if(A11_BUILD_SEARCH AND A11_BUILD_FLOW_ACTIONS AND A11_BUILD_SEARCH_ACTIONS)
    add_subdirectory(sdk/search)
    add_library(a11_search_actions STATIC ${A11_SEARCH_ACTION_SOURCES})
    add_library(a11::search_actions ALIAS a11_search_actions)
    set_target_properties(a11_search_actions PROPERTIES EXPORT_NAME search_actions)
    target_link_libraries(a11_search_actions PUBLIC a11::search a11::flow_actions
        PRIVATE a11::warnings)
    a11_disallow_exceptions(a11_search_actions)
    a11_allow_exceptions(sdk/search/boundary.cc)
    install(DIRECTORY sdk/search/ DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/sdk/search
        FILES_MATCHING PATTERN "*.h")
endif()

if (A11_BUILD_FLOW_ACTIONS)
    # The interpreter: a11-flow-run, which runs a .flow file as a program.
    #
    # A separate binary from a11-flow, and deliberately so: that one is the
    # language's own tool and links nothing but a11::flow_lang, which is the
    # proof the language needs no runtime to be checked, formatted or described.
    # Running a file needs the runtime, the actions layer and the standard
    # library, so it is its own executable rather than a heavier a11-flow.
    # The interpreter itself, as a library: the CLI below and the Python binding
    # both call it, so a program behaves identically whichever started it.
    add_library(a11_flow_interpreter_lib STATIC
            ${CMAKE_CURRENT_SOURCE_DIR}/a11/flow/interpreter/interpreter.cc)
    add_library(a11::flow_interpreter_lib ALIAS a11_flow_interpreter_lib)
    set_target_properties(
            a11_flow_interpreter_lib PROPERTIES EXPORT_NAME flow_interpreter_lib)
    target_include_directories(
            a11_flow_interpreter_lib PUBLIC
            $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}>
            $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)
    target_link_libraries(
            a11_flow_interpreter_lib
            # a11::service for the session a program is given when its `call`
            # steps are to reach a peer.
            PUBLIC a11::flow_runtime a11::flow_lang a11::flow_actions
            a11::actions a11::concurrency a11::data a11::nodes a11::service
            $<BUILD_INTERFACE:absl::status> $<INSTALL_INTERFACE:absl::status>
            $<BUILD_INTERFACE:absl::statusor> $<INSTALL_INTERFACE:absl::statusor>
            PRIVATE
            $<BUILD_INTERFACE:absl::strings> $<INSTALL_INTERFACE:absl::strings>
            $<BUILD_INTERFACE:absl::time> $<INSTALL_INTERFACE:absl::time>
            a11::warnings)
    a11_disallow_exceptions(a11_flow_interpreter_lib)

    if(A11_BUILD_FLOW_INTERPRETER)
        add_executable(a11_flow_interpreter
                ${CMAKE_CURRENT_SOURCE_DIR}/a11/flow/interpreter/main.cc)
        add_executable(a11::flow_interpreter ALIAS a11_flow_interpreter)
        set_target_properties(
                a11_flow_interpreter PROPERTIES
                OUTPUT_NAME a11-flow-run EXPORT_NAME flow_interpreter)
        target_link_libraries(
                a11_flow_interpreter
                PRIVATE a11::flow_interpreter_lib a11::flow_runtime a11::flow_lang
                a11::flow_actions a11::actions a11::concurrency a11::data
                a11::nodes a11::stores absl::status absl::statusor absl::strings
                absl::time nlohmann_json::nlohmann_json a11::warnings
                a11::allocator)
        a11_disallow_exceptions(a11_flow_interpreter)
    endif()
endif ()

if (A11_BUILD_JVM)
    if (NOT A11_BUILD_C_API)
        message(FATAL_ERROR "A11_BUILD_JVM requires A11_BUILD_C_API=ON")
    endif ()
    if (NOT A11_TARGET_ANDROID)
        find_package(JNI REQUIRED COMPONENTS JVM)
    endif ()
    add_subdirectory(jvm)
    add_library(a11_jvm SHARED ${A11_JVM_JNI_SOURCES})
    set_target_properties(a11_jvm PROPERTIES
            CXX_VISIBILITY_PRESET hidden
            VISIBILITY_INLINES_HIDDEN ON)
    if (NOT A11_TARGET_ANDROID)
        target_include_directories(a11_jvm PRIVATE ${JNI_INCLUDE_DIRS})
    endif ()
    target_link_libraries(a11_jvm PRIVATE a11::c_api a11::warnings)
    if (A11_TARGET_ANDROID)
        target_link_libraries(a11_jvm PRIVATE log)
    endif ()
    target_compile_options(a11_jvm PRIVATE
            $<$<CXX_COMPILER_ID:AppleClang,Clang,GNU>:-fno-exceptions>)
    # JNI entry points form this module's ABI; dependency symbols stay private.
    if (APPLE)
        target_link_options(a11_jvm PRIVATE
                "LINKER:-exported_symbol,_Java_a11_*"
                "LINKER:-exported_symbol,_JNI_OnLoad"
                "LINKER:-exported_symbol,_JNI_OnUnload"
                "LINKER:-dead_strip")
    elseif (CMAKE_SYSTEM_NAME STREQUAL "Linux" OR A11_TARGET_ANDROID)
        set(A11_JVM_EXPORTS "${CMAKE_CURRENT_SOURCE_DIR}/jvm/exports.map")
        target_link_options(a11_jvm PRIVATE
                "LINKER:--version-script,${A11_JVM_EXPORTS}"
                "LINKER:--gc-sections")
        if (A11_TARGET_ANDROID)
            target_link_options(a11_jvm PRIVATE
                    "LINKER:-z,max-page-size=16384")
        endif ()
        set_property(TARGET a11_jvm APPEND PROPERTY LINK_DEPENDS
                "${A11_JVM_EXPORTS}")
        target_compile_options(a11_jvm PRIVATE
                -ffunction-sections -fdata-sections)
    endif ()
    install(TARGETS a11_jvm LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR})
endif ()

if (A11_BUILD_PYTHON)
    # PEP 517 frontends run CMake through a temporary build environment. Cache a
    # stable interpreter from its Python root so an editable rebuild remains
    # valid after that environment is removed.
    if (SKBUILD AND Python3_ROOT_DIR)
        if(WIN32)
            set(A11_STABLE_PYTHON_EXECUTABLE "${Python3_ROOT_DIR}/python.exe")
        else()
            set(A11_STABLE_PYTHON_EXECUTABLE "${Python3_ROOT_DIR}/bin/python")
        endif()
        if (EXISTS "${A11_STABLE_PYTHON_EXECUTABLE}")
            set(PYTHON_EXECUTABLE "${A11_STABLE_PYTHON_EXECUTABLE}" CACHE PATH ""
                    FORCE)
            set(Python_EXECUTABLE "${A11_STABLE_PYTHON_EXECUTABLE}" CACHE PATH ""
                    FORCE)
            set(Python3_EXECUTABLE "${A11_STABLE_PYTHON_EXECUTABLE}" CACHE PATH ""
                    FORCE)
        endif ()
        unset(A11_STABLE_PYTHON_EXECUTABLE)
    endif ()
    find_package(Python3 3.11 REQUIRED COMPONENTS Interpreter Development.Module)
    if(NOT A11_USE_SYSTEM_PYBIND11)
        set(PYBIND11_FINDPYTHON ON)
        FetchContent_Declare(
                pybind11
                GIT_REPOSITORY https://github.com/pybind/pybind11.git
                GIT_TAG v3.0.4
                GIT_SHALLOW TRUE
                SYSTEM)
        FetchContent_MakeAvailable(pybind11)
    else ()
        find_package(pybind11 3.0 CONFIG REQUIRED)
    endif ()

    if(NOT A11_USE_SYSTEM_PYBIND11)
        # Fetched headers occupy a dedicated include tree.
        set(pybind11_INCLUDE_DIRS
                "${pybind11_SOURCE_DIR}/include;${Python3_INCLUDE_DIRS}")
    else ()
        # Some package managers expose pybind11 through a broad include directory
        # that also contains a different Abseil release. Restrict that imported
        # target to a generated pybind11-only overlay so <absl/...> always resolves
        # to the pinned source tree above.
        get_target_property(
                A11_PYBIND11_INCLUDE_DIRS pybind11::pybind11_headers
                INTERFACE_INCLUDE_DIRECTORIES)
        set(A11_PYBIND11_INCLUDE_OVERLAY
                "${CMAKE_CURRENT_BINARY_DIR}/pybind11_include_overlay")
        file(MAKE_DIRECTORY "${A11_PYBIND11_INCLUDE_OVERLAY}")
        foreach (A11_PYBIND11_INCLUDE_DIR IN LISTS A11_PYBIND11_INCLUDE_DIRS)
            if (EXISTS "${A11_PYBIND11_INCLUDE_DIR}/pybind11" AND
                    NOT EXISTS "${A11_PYBIND11_INCLUDE_OVERLAY}/pybind11")
                file(CREATE_LINK
                        "${A11_PYBIND11_INCLUDE_DIR}/pybind11"
                        "${A11_PYBIND11_INCLUDE_OVERLAY}/pybind11"
                        SYMBOLIC)
            endif ()
        endforeach ()
        set_target_properties(
                pybind11::pybind11_headers PROPERTIES
                INTERFACE_INCLUDE_DIRECTORIES "${A11_PYBIND11_INCLUDE_OVERLAY}")
        # pybind11_abseil also consumes this variable through a directory-wide
        # include_directories() call, so narrow it to the same overlay.
        set(pybind11_INCLUDE_DIRS
                "${A11_PYBIND11_INCLUDE_OVERLAY};${Python3_INCLUDE_DIRS}")
        unset(A11_PYBIND11_INCLUDE_DIR)
        unset(A11_PYBIND11_INCLUDE_DIRS)
    endif ()

    if (NOT TARGET pybind11_abseil::status_casters)
        include(FetchContent)
        set(USE_SYSTEM_ABSEIL ON)
        set(USE_SYSTEM_PYBIND ON)
        # pybind11_abseil follows the top-level BUILD_TESTING option. Suppress its
        # own suite while it is added, then restore A11's setting for our tests.
        set(A11_SAVED_BUILD_TESTING "${BUILD_TESTING}")
        set(BUILD_TESTING OFF)
        if (A11_PYBIND11_ABSEIL_SOURCE_DIR)
            FetchContent_Declare(
                    pybind11_abseil SOURCE_DIR "${A11_PYBIND11_ABSEIL_SOURCE_DIR}")
        else ()
            # A source archive rather than a git checkout, and pinned by content
            # hash. pybind11_abseil publishes one tag (v202402.0) and the commit
            # A11 needs is not it, so the pin is a SHA -- and `GIT_SHALLOW TRUE`
            # with a SHA is the combination that made this step flaky: a shallow
            # fetch can only ask for advertised refs, so the clone depended on
            # the server being willing to serve an unadvertised object and fell
            # over intermittently in CI. Codeload has neither problem, and
            # URL_HASH turns a changed archive into a loud failure instead of a
            # silently different dependency.
            FetchContent_Declare(
                    pybind11_abseil
                    URL "https://github.com/pybind/pybind11_abseil/archive/dba6e38b79d93bc718e28b8f8ea2e8b00b60cdec.tar.gz"
                    URL_HASH
                    SHA256=c54a260dcb34ad2d83cdb273855f79ac4f98a34130aae1ddbf39da2d771f4090
                    DOWNLOAD_EXTRACT_TIMESTAMP TRUE)
        endif ()
        FetchContent_MakeAvailable(pybind11_abseil)

        # pybind11 is commonly installed in the same prefix as a system Abseil.
        # Its project adds that broad prefix as a regular -I path, which otherwise
        # wins over transitive -isystem paths and mixes Abseil LTS ABIs. Force all
        # of the dependency's compiled targets to see our pinned headers first.
        foreach (A11_PYBIND11_ABSEIL_TARGET IN ITEMS
                import_status_module
                ok_status_singleton
                ok_status_singleton_lib
                ok_status_singleton_pyinit_google3
                py_base_utilities
                register_status_bindings
                status_from_core_py_exc
                status_from_py_exc
                status_py_extension_stub
                status_pyinit_google3
                utils_pybind11_absl
                void_ptr_from_capsule)
            if (TARGET ${A11_PYBIND11_ABSEIL_TARGET})
                target_include_directories(
                        ${A11_PYBIND11_ABSEIL_TARGET}
                        BEFORE PRIVATE ${abseil-cpp_SOURCE_DIR})
            endif ()
        endforeach ()
        unset(A11_PYBIND11_ABSEIL_TARGET)

        set(BUILD_TESTING "${A11_SAVED_BUILD_TESTING}")
        unset(A11_SAVED_BUILD_TESTING)
    endif ()

    # pybind11_abseil is an external dependency. Keep warnings in its headers
    # from being attributed to A11 consumers, including warnings-as-errors builds.
    get_target_property(A11_STATUS_CASTERS_TARGET
            pybind11_abseil::status_casters ALIASED_TARGET)
    if (A11_STATUS_CASTERS_TARGET)
        set_target_properties(${A11_STATUS_CASTERS_TARGET} PROPERTIES SYSTEM ON)
    endif ()
    unset(A11_STATUS_CASTERS_TARGET)

    pybind11_add_module(a11_python MODULE ${A11_PYTHON_SOURCES})
    if(TARGET a11_windows_console_signal)
        add_dependencies(a11_python a11_windows_console_signal)
    endif()
    set_target_properties(a11_python PROPERTIES OUTPUT_NAME "_native")
    if(WIN32)
        set_target_properties(a11_python PROPERTIES
                PDB_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}")
    endif()
    target_compile_definitions(a11_python PRIVATE
            A11_VERSION="${PROJECT_VERSION}")
    if (A11_BUILD_REDIS)
        target_compile_definitions(a11_python PRIVATE A11_BUILD_REDIS=1)
    endif ()
    if (A11_BUILD_SQLITE)
        target_compile_definitions(a11_python PRIVATE A11_BUILD_SQLITE=1)
    endif ()
    if (A11_BUILD_POSTGRES)
        target_compile_definitions(a11_python PRIVATE A11_BUILD_POSTGRES_SQL=1)
    endif ()
    if (A11_BUILD_AUDIO)
        target_compile_definitions(a11_python PRIVATE A11_BUILD_AUDIO=1)
    endif ()
    if (A11_BUILD_WEBRTC)
        target_compile_definitions(a11_python PRIVATE A11_BUILD_WEBRTC=1)
    endif ()
    # Direct CMake builds place the module beside the Python sources for a fast
    # edit/build/test loop. scikit-build keeps every ABI in its isolated build
    # directory and installs it into the wheel, avoiding cross-ABI artifacts in
    # the shared source package during matrix builds.
    if (NOT SKBUILD AND NOT A11_TARGET_MOBILE)
        set_target_properties(a11_python PROPERTIES
                LIBRARY_OUTPUT_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/../a11")
    elseif (A11_TARGET_MOBILE AND NOT SKBUILD)
        set_target_properties(a11_python PROPERTIES
                LIBRARY_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/python-stage/a11")
    endif ()
    target_include_directories(a11_python PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    # Homebrew installs pybind11 and Abseil under the same include prefix. Put
    # the pinned Abseil first so binding translation units cannot accidentally
    # compile against a different LTS inline namespace.
    target_include_directories(
            a11_python SYSTEM BEFORE PRIVATE ${abseil-cpp_SOURCE_DIR})
    target_link_libraries(
            a11_python
            PRIVATE a11::llm_context a11::actions a11::concurrency a11::core a11::data
            a11::flow_lang a11::flow_runtime a11::net a11::process
            a11::nodes a11::obs a11::service a11::sql a11::stores
            pybind11_abseil::status_casters a11::warnings
            absl::failure_signal_handler absl::symbolize)
    if (A11_BUILD_SQLITE)
        target_link_libraries(a11_python PRIVATE a11::sql_sqlite)
    endif ()
    if (A11_BUILD_POSTGRES)
        target_link_libraries(a11_python PRIVATE a11::sql_postgres)
    endif ()
    if (A11_BUILD_AUDIO)
        target_link_libraries(a11_python PRIVATE a11::audio a11::audio_actions)
    endif ()
    if (A11_BUILD_HTTP)
        target_link_libraries(a11_python PRIVATE a11::http_actions)
    endif ()
    if (A11_BUILD_FLOW_ACTIONS)
        # The interpreter, so `a11.flow.run_program` is the same code the CLI is.
        target_link_libraries(a11_python PRIVATE a11::flow_interpreter_lib)
    endif ()

    # pybind11_abseil's status caster imports this extension by its canonical
    # package path. Keep direct-CMake outputs beside the source package and
    # install both runtime modules into editable/wheel install trees.
    if (TARGET status_py_extension_stub)
        if (NOT SKBUILD)
            set_target_properties(status_py_extension_stub PROPERTIES
                    LIBRARY_OUTPUT_DIRECTORY
                    "${CMAKE_CURRENT_SOURCE_DIR}/../pybind11_abseil")
        endif ()
    endif ()
    if (TARGET ok_status_singleton)
        if (NOT SKBUILD)
            set_target_properties(ok_status_singleton PROPERTIES
                    LIBRARY_OUTPUT_DIRECTORY
                    "${CMAKE_CURRENT_SOURCE_DIR}/../pybind11_abseil")
        endif ()
    endif ()
    install(TARGETS a11_python LIBRARY DESTINATION a11 COMPONENT python)
    if(WIN32)
        include(cmake/WindowsPythonRuntime.cmake)
    endif()

    # Ship the shared mimalloc beside the extension.
    #
    # The extension itself is deliberately *not* built against it (see the
    # a11_allocator block): replacing malloc from inside a module that an
    # interpreter dlopens after it has already allocated is not a safe thing to
    # do to somebody else's process. Replacing it from the start, before the
    # interpreter allocates anything, is entirely safe -- and that is a preload,
    # which is a property of how the process is launched and cannot be decided
    # from inside it.
    #
    # So the wheel carries the library and A11 activates it where it launches its
    # own processes; see a11/allocator.py, which finds it here. Nothing imports
    # or loads it as a side effect of `import a11`.
    if (A11_ALLOCATOR_SHARED_LIBRARY)
        install(FILES "${A11_ALLOCATOR_SHARED_LIBRARY}"
                DESTINATION a11/_allocator COMPONENT python)
        if (NOT SKBUILD)
            # Direct CMake builds keep the fast edit/test loop working by putting
            # it where the installed layout puts it. A custom command rather than
            # file(COPY), because for a fetched mimalloc the path is a generator
            # expression that has no value at configure time.
            add_custom_command(TARGET a11_python POST_BUILD
                    COMMAND ${CMAKE_COMMAND} -E make_directory
                    "$<TARGET_FILE_DIR:a11_python>/_allocator"
                    COMMAND ${CMAKE_COMMAND} -E copy_if_different
                    "${A11_ALLOCATOR_SHARED_LIBRARY}"
                    "$<TARGET_FILE_DIR:a11_python>/_allocator"
                    COMMENT "Staging the preloadable allocator in a11/_allocator")
        endif ()
    endif ()
    install(FILES
            "${CMAKE_CURRENT_SOURCE_DIR}/../a11/py.typed"
            DESTINATION a11 COMPONENT python)
    # The stubs are a package, one file per module of the extension. See
    # scripts/generate_stubs.py.
    install(DIRECTORY
            "${CMAKE_CURRENT_SOURCE_DIR}/../a11/_native/"
            DESTINATION a11/_native COMPONENT python
            FILES_MATCHING PATTERN "*.pyi")
    if (NOT SKBUILD)
        add_custom_target(
                a11_python_stubs
                COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_CURRENT_SOURCE_DIR}/../scripts/generate_stubs.py"
                DEPENDS a11_python
                WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/.."
                COMMENT "Generating a11/_native/*.pyi")
    endif ()
    if (TARGET status_py_extension_stub)
        install(TARGETS status_py_extension_stub
                LIBRARY DESTINATION pybind11_abseil COMPONENT python)
    endif ()
    if (TARGET ok_status_singleton)
        install(TARGETS ok_status_singleton
                LIBRARY DESTINATION pybind11_abseil COMPONENT python)
    endif ()
endif ()

# --- Exception policy -------------------------------------------------------
#
# One place that says which of A11 may throw, and it is not configurable: see
# a11_disallow_exceptions and a11_allow_exceptions near the top of this file for
# how it is applied, why the opt-out is per file, and why there is no flag. The
# rule for adding to the opted-out list: the translation unit must *call* code
# that can throw. Catching an exception that A11 itself would have to raise is not
# a reason, because A11 does not raise any.
a11_disallow_exceptions(
        a11_regex a11_llm_context a11_core a11_data a11_concurrency a11_obs a11_stores a11_net a11_nodes
        a11_actions a11_service a11_flow_lang a11_flow_runtime)
if (A11_BUILD_REDIS)
    a11_disallow_exceptions(a11_redis)
endif ()
if (A11_BUILD_AUDIO)
    a11_disallow_exceptions(a11_audio a11_audio_actions)
endif ()
if (A11_BUILD_HTTP)
    a11_disallow_exceptions(a11_http_actions)
endif ()
if (A11_BUILD_FLOW_ACTIONS)
    # Nothing here throws, which is worth stating for a library made of
    # std::filesystem and nlohmann calls: both have throwing overloads that are
    # the default, and -fno-exceptions is what stops one being reached for.
    a11_disallow_exceptions(a11_flow_actions)
endif ()

# The boundaries, each with the throwing code it calls.
a11_allow_exceptions(
        # Parses text and dumps bytes through nlohmann. Two of its five entry
        # points have no non-throwing overload to use instead.
        a11/json_codec.cc
        # The definition of exception_guard::Wrap, which is the `try` every
        # boundary below is built out of. Listed even though a header compiles as
        # part of whatever includes it: this is the file that must never be
        # included anywhere else, and naming it here is what says so in the same
        # place as the rest of the policy. If it is ever added to a target's
        # sources -- for an IDE, or a unity build -- the property is already right.
        #
        # It now enforces that itself with an #error, because the property here
        # cannot: a11/exception_guard.cc included it while being compiled
        # -fno-exceptions, and whether the `try` blocks in an uninstantiated
        # template are a diagnostic turned out to be compiler-dependent (Apple
        # clang 21 accepts them, the CI runner's older one and GCC do not). The
        # trait that file actually wanted lives in exception_guard_failure.h,
        # which needs no opt-out and is deliberately absent from this list.
        a11/internal/exception_guard_impl.h
        # Wrap a callable a caller handed us, so that whatever it throws becomes a
        # Status in this file's frame rather than unwinding through one of A11's.
        a11/concurrency/boundary.cc a11/net/boundary.cc
        a11/nodes/boundary.cc
        a11/service/boundary.cc a11/actions/boundary.cc)
if (A11_BUILD_AUDIO)
    # whisper.cpp is C++ behind a C API that promises no noexcept, and this file
    # is where A11 calls into it.
    a11_allow_exceptions(sdk/audio/speech_recognizer.cc)
endif ()
if (A11_BUILD_WEBRTC)
    # libdatachannel's rtc:: API throws. The path MTU search
    # (a11/net/internal/path_mtu.cc) touches no rtc:: type and stays
    # -fno-exceptions; only the stream that calls into libdatachannel needs the
    # opt-out.
    a11_allow_exceptions(
            a11/net/webrtc_wire_stream.cc a11/net/internal/rtc_binary_channel.cc)
endif ()
if (A11_BUILD_FLOW_TOOL)
    # A development tool, not part of the shipped library: dense LSP JSON where
    # nlohmann's own throw-on-mistyped-field is the error handling.
    a11_allow_exceptions(a11/flow/tool/main.cc a11/flow/tool/lsp.cc)
endif ()

set(A11_INSTALL_TARGETS
        a11_warnings a11_regex a11_exception_guard a11_blocking a11_io_bytes a11_io_read a11_io_buffer a11_search_headers a11_io a11_core a11_data a11_concurrency a11_obs a11_flow_lang a11_flow_module_codec a11_sql a11_stores
        a11_net a11_nodes a11_actions a11_service a11_flow_runtime Thread)
if (A11_BUILD_REDIS)
    list(APPEND A11_INSTALL_TARGETS a11_redis)
endif ()
if (A11_BUILD_SQLITE)
    # a11_stores links this, so the exported a11Targets set must contain it or
    # the installed config references a missing target.
    list(APPEND A11_INSTALL_TARGETS a11_sqlite3 a11_sql_sqlite)
endif ()
if (A11_BUILD_POSTGRES)
    list(APPEND A11_INSTALL_TARGETS a11_sql_postgres)
endif ()
if (A11_BUILD_AUDIO)
    list(APPEND A11_INSTALL_TARGETS a11_audio a11_audio_actions)
endif ()
if (A11_BUILD_HTTP)
    list(APPEND A11_INSTALL_TARGETS a11_http_actions a11_nghttp2)
endif ()
if (A11_BUILD_FLOW_ACTIONS)
    list(APPEND A11_INSTALL_TARGETS a11_flow_actions a11_flow_interpreter_lib)
endif ()
if (TARGET a11_process)
    list(APPEND A11_INSTALL_TARGETS a11_process)
endif ()
list(APPEND A11_INSTALL_TARGETS a11_llm_context a11_uv)
if(A11_BUILD_SEARCH)
    list(APPEND A11_INSTALL_TARGETS a11_search)
endif()
if(TARGET a11_search_actions)
    list(APPEND A11_INSTALL_TARGETS a11_search_actions)
endif()
if(TARGET a11_search_git)
    list(APPEND A11_INSTALL_TARGETS a11_search_git)
endif()
if(A11_BUILD_C_API)
    add_subdirectory(a11/c_api)
endif()

if(A11_BUILD_IO_SHM)
    list(APPEND A11_INSTALL_TARGETS a11_io_shm)
endif()
if(TARGET a11_c_api)
    list(APPEND A11_INSTALL_TARGETS a11_c_api)
endif()
include(cmake/Package.cmake)
set(A11_INSTALL_FLOW_TOOLS)
if (A11_BUILD_FLOW_TOOL)
    list(APPEND A11_INSTALL_FLOW_TOOLS a11_flow_tool)
endif ()
if(TARGET a11_flow_interpreter)
    list(APPEND A11_INSTALL_FLOW_TOOLS a11_flow_interpreter)
endif ()
if (A11_INSTALL_FLOW_TOOLS)
    if(WIN32)
        include(cmake/WindowsRuntime.cmake)
        install(FILES ${A11_WINDOWS_CRT_LIBRARIES}
                DESTINATION ${CMAKE_INSTALL_BINDIR} COMPONENT flow-tools)
    endif()
    install(
            TARGETS ${A11_INSTALL_FLOW_TOOLS}
            EXPORT a11ToolsTargets
            RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
            COMPONENT flow-tools)
    install(EXPORT a11ToolsTargets NAMESPACE a11::
            DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/a11
            COMPONENT flow-tools)
endif ()
install(
        DIRECTORY a11/
        DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/a11
        FILES_MATCHING PATTERN "*.h"
        PATTERN "c_api/internal.h" EXCLUDE
        PATTERN "c_api/future_bridge.h" EXCLUDE)
install(
        DIRECTORY thread/thread/
        DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/thread
        FILES_MATCHING PATTERN "*.h"
        PATTERN "thread_pool.h" EXCLUDE)
if (A11_BUILD_REDIS)
    install(
            DIRECTORY redis/
            DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/redis
            FILES_MATCHING PATTERN "*.h")
endif ()
install(DIRECTORY sdk/llm_context/
        DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/sdk/llm_context
        FILES_MATCHING PATTERN "*.h")
foreach(sdk IN ITEMS audio http flow)
    string(TOUPPER "${sdk}" sdk_upper)
    if((sdk STREQUAL "flow" AND A11_BUILD_FLOW_ACTIONS) OR
       (NOT sdk STREQUAL "flow" AND A11_BUILD_${sdk_upper}))
        install(DIRECTORY sdk/${sdk}/
                DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/sdk/${sdk}
                FILES_MATCHING PATTERN "*.h")
    endif()
endforeach()
if(A11_BUILD_AUDIO)
    # whisper.cpp's package config validates its binary directory even when
    # WHISPER_BUILD_EXAMPLES is disabled and no executable is installed.
    install(DIRECTORY DESTINATION ${CMAKE_INSTALL_BINDIR})
endif ()
configure_package_config_file(
        cmake/a11Config.cmake.in
        "${CMAKE_CURRENT_BINARY_DIR}/a11Config.cmake"
        INSTALL_DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/a11)
write_basic_package_version_file(
        "${CMAKE_CURRENT_BINARY_DIR}/a11ConfigVersion.cmake"
        VERSION ${PROJECT_VERSION}
        COMPATIBILITY SameMajorVersion)
install(
        FILES "${CMAKE_CURRENT_BINARY_DIR}/a11Config.cmake"
        "${CMAKE_CURRENT_BINARY_DIR}/a11ConfigVersion.cmake"
        DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/a11)

if(A11_BUILD_TESTING)
    add_subdirectory(tests)
endif ()

# The public headers must compile for a consumer whose build has exceptions
# disabled, which is also how A11 builds itself. See tests/header_canary.cc.
add_library(a11_header_canary STATIC EXCLUDE_FROM_ALL tests/header_canary.cc)
if(A11_IS_TOP_LEVEL)
    set_target_properties(a11_header_canary PROPERTIES EXCLUDE_FROM_ALL FALSE)
endif()
target_link_libraries(
        a11_header_canary PRIVATE
        a11::actions a11::concurrency a11::core a11::data a11::net a11::nodes
        a11::obs a11::service a11::sql a11::stores a11::regex a11::io a11::warnings)
if(A11_BUILD_SQLITE)
    target_link_libraries(a11_header_canary PRIVATE a11::sql_sqlite)
    target_compile_definitions(a11_header_canary PRIVATE A11_CANARY_SQL_SQLITE=1)
endif()
if(A11_BUILD_POSTGRES)
    target_link_libraries(a11_header_canary PRIVATE a11::sql_postgres)
    target_compile_definitions(a11_header_canary PRIVATE A11_CANARY_SQL_POSTGRES=1)
endif()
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


if(TARGET a11_search_actions)
    a11_header_checks(a11_header_canary sdk/search/actions.h sdk/search/log_tree.h)
    target_link_libraries(a11_header_canary PRIVATE a11::search_actions)
    target_compile_definitions(a11_header_canary PRIVATE A11_CANARY_SEARCH_ACTIONS=1)
endif()
