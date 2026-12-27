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

add_library(Thread STATIC)
add_library(a11::thread ALIAS Thread)
set_target_properties(Thread PROPERTIES EXPORT_NAME thread)
target_include_directories(
        Thread SYSTEM PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_LIST_DIR}>
        $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
)
target_sources(
        Thread PRIVATE
        thread/boost_primitives.cc
        thread/channel/waiter_state.cc
        thread/channel/waiter_state.h
        thread/fiber.cc
        thread/internal/stack_walk.cc
        thread/introspect.cc
        thread/select.cc
        thread/selectables.cc
        thread/thread_pool.cc
        thread/util.cc
)
target_sources(
        Thread PRIVATE
        thread/cases.h
        thread/boost_primitives.h
        thread/fiber_diagnostics.h
        thread/internal/stack_walk.h
        thread/internal/native_park.h
        thread/internal/spinlock.h
        thread/internal/striped_rw_lock.h
        thread/internal/work_queue.h
        thread/introspect.h
        thread/channel.h
        thread/concurrency.h
        thread/executor.h
        thread/fiber.h
        thread/select.h
        thread/selectables.h
        thread/thread_pool.h
        thread/util.h
)
target_link_libraries(
        Thread PUBLIC
        $<BUILD_INTERFACE:absl::base> $<INSTALL_INTERFACE:absl::base>
        $<BUILD_INTERFACE:absl::flags> $<INSTALL_INTERFACE:absl::flags>
        $<BUILD_INTERFACE:absl::flat_hash_map> $<INSTALL_INTERFACE:absl::flat_hash_map>
        $<BUILD_INTERFACE:absl::log> $<INSTALL_INTERFACE:absl::log>
        $<BUILD_INTERFACE:absl::log_initialize> $<INSTALL_INTERFACE:absl::log_initialize>
        $<BUILD_INTERFACE:absl::log_internal_check_op> $<INSTALL_INTERFACE:absl::log_internal_check_op>
        $<BUILD_INTERFACE:absl::stacktrace> $<INSTALL_INTERFACE:absl::stacktrace>
        $<BUILD_INTERFACE:absl::str_format> $<INSTALL_INTERFACE:absl::str_format>
        $<BUILD_INTERFACE:absl::strings> $<INSTALL_INTERFACE:absl::strings>
        $<BUILD_INTERFACE:absl::symbolize> $<INSTALL_INTERFACE:absl::symbolize>
        $<BUILD_INTERFACE:absl::random_random> $<INSTALL_INTERFACE:absl::random_random>
        $<BUILD_INTERFACE:absl::time> $<INSTALL_INTERFACE:absl::time>
        Boost::thread
)
target_link_libraries(
        Thread PUBLIC
        Boost::fiber
)
if(UNIX AND NOT APPLE)
  target_link_libraries(Thread PRIVATE ${CMAKE_DL_LIBS})
endif()
target_compile_options(
        Thread PRIVATE
        $<$<CXX_COMPILER_ID:AppleClang,Clang>:-Wall;-Wextra;-Wno-nullability-completeness;-Wno-sign-compare;-Wthread-safety;-Werror=thread-safety>
        $<$<CXX_COMPILER_ID:GNU>:-Wall;-Wextra;-Wno-sign-compare>
)
target_compile_features(Thread PUBLIC cxx_std_20)
if(WIN32)
  # Use the explicit .lib suffix so CMake does not resolve to Abseil's
  # `synchronization` target.
  target_link_libraries(Thread PUBLIC synchronization.lib)
  target_link_libraries(Thread PRIVATE ntdll)
  target_compile_definitions(Thread PUBLIC NOMINMAX WIN32_LEAN_AND_MEAN)
  # Boost's CMake targets supply the libraries, including MSVC-built archives
  # consumed by Clang. Header auto-link directives select a different toolset.
  target_compile_definitions(Thread PRIVATE BOOST_ALL_NO_LIB)
  if(A11_WINDOWS_CONTEXT_BACKEND STREQUAL "winfib")
    target_compile_definitions(Thread PRIVATE BOOST_USE_WINFIB)
  endif()
endif()

# Boost.Fiber and Boost.Context throw -- fiber_error, and the forced_unwind that
# tears a fiber down -- and these two translation units are the only ones that
# include them. Everything else here, including the public headers, is
# boost-free by design (see the pImpl in boost_primitives.h), so the exception
# boundary stops at these two files.
a11_disallow_exceptions(Thread)
a11_allow_exceptions(thread/boost_primitives.cc thread/thread_pool.cc)

# 512 KiB, not 64 KiB, and the reason is measured rather than cautious.
#
# A store write driven inline needs 67,695 B below Drive() once it tees to an
# attached WireStream (see the table in stores/chunk_store_writer.cc), which is
# more than a 64 KiB stack holds -- and `DriveInline` permits four nested drives,
# so the worst case is ~271 KiB. That is what blocked FINDINGS.md item 3: the
# ~9x available from flushing a confirmed write inline could not be taken because
# the caller's stack could not hold the work.
#
# Raised globally rather than per store or per call site. A per-store stack would
# mean every *caller* of a store write needed to know it was one, which is exactly
# the knowledge a pump that drives on the caller's thread does not have.
#
# Only touched pages become resident. Windows reserves the usable capacity and
# commits an initial 64 KiB plus a guard, with further pages committed on demand;
# its commit charge therefore also depends on actual stack growth. `memory_slope`
# and the resource rows in `python -m bench` measure the allocation costs.
set(THREAD_DEFAULT_FIBER_STACK_SIZE "524288" CACHE STRING
    "Default stack size in bytes for root fibers whose TreeOptions use zero")
target_compile_definitions(
  Thread PRIVATE
  THREAD_DEFAULT_FIBER_STACK_SIZE=${THREAD_DEFAULT_FIBER_STACK_SIZE})

if(A11_BUILD_TESTING)
  add_executable(thread_test tests/thread_test.cc)
  target_link_libraries(thread_test PRIVATE Thread GTest::gtest_main)
  target_compile_options(
    thread_test PRIVATE
    $<$<CXX_COMPILER_ID:AppleClang,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wno-nullability-extension>
    $<$<CXX_COMPILER_ID:GNU>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow>)
  add_test(NAME thread_test COMMAND thread_test)
  set_tests_properties(thread_test PROPERTIES TIMEOUT 30)

  # Its own main, so absl's symbolizer and log are initialized before any
  # report is formatted.
  add_executable(fiber_introspect_test tests/fiber_introspect_test.cc)
  if(CMAKE_SYSTEM_NAME STREQUAL "Android")
    set_target_properties(fiber_introspect_test PROPERTIES ENABLE_EXPORTS ON)
  endif()
  target_link_libraries(fiber_introspect_test PRIVATE Thread GTest::gtest)
  target_compile_options(
    fiber_introspect_test PRIVATE
    $<$<CXX_COMPILER_ID:AppleClang,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wno-nullability-extension>
    $<$<CXX_COMPILER_ID:GNU>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow>)
  add_test(NAME fiber_introspect_test COMMAND fiber_introspect_test)
  set_tests_properties(fiber_introspect_test PROPERTIES TIMEOUT 60)

  # Not a test: what the instrumentation costs, with owner tracking on and off.
  add_executable(fiber_introspect_bench EXCLUDE_FROM_ALL
                 tests/fiber_introspect_bench.cc)
  target_link_libraries(fiber_introspect_bench PRIVATE Thread)

  # Same-thread Boost.Context transfers, without the A11 scheduler or channels.
  add_executable(fiber_context_bench EXCLUDE_FROM_ALL
                 tests/context_bench_exceptions.cc)
  target_link_libraries(fiber_context_bench PRIVATE Boost::context)
  target_compile_features(fiber_context_bench PRIVATE cxx_std_20)
  # callcc allocation and continuation teardown use Boost's exception boundary.
  a11_allow_exceptions(tests/context_bench_exceptions.cc)
  if(WIN32)
    # OS wake-up baseline, without Thread, Boost.Context or a language binding.
    add_executable(windows_native_wait_bench EXCLUDE_FROM_ALL
                   tests/windows_native_wait_bench.cc)
    target_link_libraries(windows_native_wait_bench PRIVATE absl::nullability
                                                         absl::flags
                                                         absl::flags_parse
                                                         winmm)
    target_compile_features(windows_native_wait_bench PRIVATE cxx_std_20)
    if(A11_WINDOWS_ARCHITECTURE STREQUAL "arm64" AND
       CMAKE_CXX_COMPILER_ID MATCHES "Clang")
      add_executable(windows_arm_wait_probe EXCLUDE_FROM_ALL
                     tests/windows_arm_wait_probe.cc)
      target_link_libraries(windows_arm_wait_probe PRIVATE absl::nullability)
      target_compile_features(windows_arm_wait_probe PRIVATE cxx_std_20)
    endif()
    target_compile_definitions(fiber_context_bench PRIVATE BOOST_ALL_NO_LIB)
    if(A11_WINDOWS_CONTEXT_BACKEND STREQUAL "winfib")
      target_compile_definitions(fiber_context_bench PRIVATE BOOST_USE_WINFIB)
      target_compile_definitions(thread_test PRIVATE THREAD_WINDOWS_WINFIB)
    else()
      add_executable(windows_context_lifecycle_test
                     tests/windows_context_lifecycle_exceptions.cc)
      target_link_libraries(windows_context_lifecycle_test PRIVATE Boost::context
                            absl::nullability GTest::gtest_main)
      target_compile_features(windows_context_lifecycle_test PRIVATE cxx_std_20)
      target_compile_definitions(windows_context_lifecycle_test PRIVATE BOOST_ALL_NO_LIB)
      # Boost.Context allocation and forced unwinding are exception boundaries.
      a11_disallow_exceptions(windows_context_lifecycle_test)
      a11_allow_exceptions(tests/windows_context_lifecycle_exceptions.cc)
      add_test(NAME windows_context_lifecycle_test COMMAND windows_context_lifecycle_test)
      set_tests_properties(windows_context_lifecycle_test PROPERTIES TIMEOUT 30)
    endif()
  endif()

  # Not a test: a process that hangs on purpose, for exercising the report, the
  # watchdog, the dump signal and scripts/a11_fibers.py by hand.
  add_executable(fiber_deadlock_demo EXCLUDE_FROM_ALL
                 tests/fiber_deadlock_demo.cc)
  target_link_libraries(fiber_deadlock_demo PRIVATE Thread)

  # A11_FIBER_WATCHDOG on the fiber tests: a test that hangs prints the fiber
  # report before ctest's TIMEOUT kills it with nothing to look at.
  set_tests_properties(
    thread_test fiber_introspect_test PROPERTIES
    ENVIRONMENT "A11_FIBER_WATCHDOG=10")

  # A11_POOL_PIN. Its own executable because it has to set the variable before
  # anything touches the pool -- which reads its environment when it starts, and
  # starts on first use -- so it provides its own main and links gtest without
  # gtest_main.
  add_executable(thread_affinity_test tests/thread_affinity_test.cc)
  target_link_libraries(thread_affinity_test PRIVATE Thread GTest::gtest)
  target_compile_options(
    thread_affinity_test PRIVATE
    $<$<CXX_COMPILER_ID:AppleClang,Clang>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-Wno-nullability-extension>
    $<$<CXX_COMPILER_ID:GNU>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow>)
  add_test(NAME thread_affinity_test COMMAND thread_affinity_test)
  set_tests_properties(thread_affinity_test PROPERTIES TIMEOUT 30)
endif()
