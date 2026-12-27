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

set(A11_DEPS_PREFIX
    "$ENV{A11_DEPS_PREFIX}"
    CACHE PATH
          "Reusable managed dependency prefix (empty uses this build directory)"
)
if(NOT A11_DEPS_PREFIX AND NOT "$ENV{A11_DEPS_PREFIX}" STREQUAL "")
  set(A11_DEPS_PREFIX
      "$ENV{A11_DEPS_PREFIX}"
      CACHE PATH "Reusable managed dependency prefix" FORCE)
endif()
if(NOT A11_DEPS_PREFIX)
  set(A11_DEPS_PREFIX "${CMAKE_CURRENT_BINARY_DIR}/_deps/a11-prefix")
endif()
get_filename_component(A11_DEPS_PREFIX "${A11_DEPS_PREFIX}" ABSOLUTE)
if(A11_TARGET_MOBILE)
  list(PREPEND CMAKE_FIND_ROOT_PATH "${A11_DEPS_PREFIX}")
endif()
option(A11_BUNDLE_DEPENDENCIES "Install the managed static dependency prefix"
       ${A11_IS_TOP_LEVEL})
set(A11_DEPS_JOBS
    8
    CACHE STRING "Parallel jobs for managed dependency builds")
foreach(
  dependency IN
  ITEMS ABSEIL
        RE2
        OPENTELEMETRY
        BOOST
        NLOHMANN_JSON
        OPENSSL
        CURL
        UVW
        NGHTTP2
        NGHTTP3
        NGTCP2
        HIREDIS
        PORTAUDIO
        WHISPER
        LIBDATACHANNEL
        MIMALLOC
        ZSTD
        PYBIND11
        GTEST)
  option(A11_USE_SYSTEM_${dependency}
         "Discover ${dependency} through standard package search paths" OFF)
endforeach()
if(NOT DEFINED FETCHCONTENT_UPDATES_DISCONNECTED)
  set(FETCHCONTENT_UPDATES_DISCONNECTED ON)
endif()
if(NOT A11_FETCH_MISSING_DEPS)
  set(FETCHCONTENT_FULLY_DISCONNECTED ON)
endif()

# Imported targets remain visible in the directory that defines A11's targets.
macro(a11_find_package key package)
  if(DEFINED _A11_LAST_SYSTEM_${key}
     AND NOT "${_A11_LAST_SYSTEM_${key}}" STREQUAL "${A11_USE_SYSTEM_${key}}"
     AND "${${package}_DIR}" STREQUAL "${_A11_LAST_DIR_${key}}")
    unset(${package}_DIR CACHE)
    unset(${package}_DIR)
  endif()
  if(A11_USE_SYSTEM_${key})
    find_package(${package} ${ARGN})
  else()
    if(DEFINED ${package}_DIR)
      cmake_path(IS_PREFIX A11_DEPS_PREFIX "${${package}_DIR}" NORMALIZE
                 _a11_in_prefix)
      if(NOT _a11_in_prefix)
        unset(${package}_DIR CACHE)
        unset(${package}_DIR)
      endif()
    endif()
    set(_a11_saved_prefix_path "${CMAKE_PREFIX_PATH}")
    set(_a11_saved_root_path "${CMAKE_FIND_ROOT_PATH}")
    list(PREPEND CMAKE_PREFIX_PATH "${A11_DEPS_PREFIX}")
    list(PREPEND CMAKE_FIND_ROOT_PATH "${A11_DEPS_PREFIX}")
    find_package(${package} ${ARGN} NO_DEFAULT_PATH NO_CMAKE_FIND_ROOT_PATH
                 PATHS "${A11_DEPS_PREFIX}")
    set(CMAKE_PREFIX_PATH "${_a11_saved_prefix_path}")
    set(CMAKE_FIND_ROOT_PATH "${_a11_saved_root_path}")
    unset(_a11_saved_prefix_path)
    unset(_a11_saved_root_path)
  endif()
  set(_A11_LAST_SYSTEM_${key}
      "${A11_USE_SYSTEM_${key}}"
      CACHE INTERNAL "")
  set(_A11_LAST_DIR_${key}
      "${${package}_DIR}"
      CACHE INTERNAL "")
endmacro()

function(a11_require_managed_targets key)
  if(A11_USE_SYSTEM_${key})
    return()
  endif()
  file(REAL_PATH "${A11_DEPS_PREFIX}" prefix)
  foreach(target IN LISTS ARGN)
    if(NOT TARGET ${target})
      continue()
    endif()
    get_target_property(imported ${target} IMPORTED)
    if(NOT imported)
      message(FATAL_ERROR "${target} is already defined by the parent; "
        "select A11_USE_SYSTEM_${key}=ON to reuse it")
    endif()
    foreach(property IN ITEMS IMPORTED_LOCATION IMPORTED_LOCATION_RELEASE
            IMPORTED_LOCATION_DEBUG IMPORTED_LOCATION_RELWITHDEBINFO
            IMPORTED_LOCATION_MINSIZEREL INTERFACE_INCLUDE_DIRECTORIES)
      get_target_property(paths ${target} ${property})
      foreach(path IN LISTS paths)
        if(IS_ABSOLUTE "${path}")
          file(REAL_PATH "${path}" real)
          cmake_path(IS_PREFIX prefix "${real}" NORMALIZE inside)
          if(NOT inside)
            message(FATAL_ERROR "${target} resolves outside A11_DEPS_PREFIX: "
              "${path}; select A11_USE_SYSTEM_${key}=ON to reuse it")
          endif()
        endif()
      endforeach()
    endforeach()
  endforeach()
endfunction()

if(NOT A11_FIBER_SPINLOCK)
  if(DEFINED ENV{A11_FIBER_SPINLOCK})
    set(A11_FIBER_SPINLOCK "$ENV{A11_FIBER_SPINLOCK}")
  elseif((A11_TARGET_MACOS OR A11_TARGET_IOS) AND NOT A11_USE_SYSTEM_BOOST)
    set(A11_FIBER_SPINLOCK BOOST_FIBERS_SPINLOCK_TTAS_ADAPTIVE_FUTEX)
  else()
    set(A11_FIBER_SPINLOCK BOOST_FIBERS_SPINLOCK_TTAS)
  endif()
endif()
if(NOT A11_FIBER_SPINLOCK MATCHES
   "^BOOST_FIBERS_SPINLOCK_TTAS(_(ADAPTIVE_)?FUTEX)?$")
  message(FATAL_ERROR "Unsupported A11_FIBER_SPINLOCK=${A11_FIBER_SPINLOCK}")
endif()
add_compile_definitions(${A11_FIBER_SPINLOCK})

if(A11_BUILD_RUNTIME AND A11_BUILD_WEBRTC AND NOT A11_BUILD_HTTP)
  message(FATAL_ERROR "A11_BUILD_WEBRTC requires A11_BUILD_HTTP")
endif()
if(A11_BUILD_RUNTIME AND A11_BUILD_AUDIO AND NOT A11_BUILD_HTTP)
  message(FATAL_ERROR "A11_BUILD_AUDIO requires A11_BUILD_HTTP")
endif()
set(OPENSSL_USE_STATIC_LIBS TRUE)
if(A11_BUILD_RUNTIME AND A11_USE_SYSTEM_OPENSSL)
  find_package(OpenSSL REQUIRED)
endif()

# Abseil sets its own CRT default after entering its source directory.
# Restore an explicit toolchain choice so STL types have one ABI throughout.
function(a11_honor_msvc_runtime directory)
  if(NOT WIN32 OR NOT DEFINED CMAKE_MSVC_RUNTIME_LIBRARY)
    return()
  endif()
  get_property(targets DIRECTORY "${directory}" PROPERTY BUILDSYSTEM_TARGETS)
  foreach(target IN LISTS targets)
    set_property(TARGET ${target} PROPERTY MSVC_RUNTIME_LIBRARY
      "${CMAKE_MSVC_RUNTIME_LIBRARY}")
  endforeach()
  get_property(children DIRECTORY "${directory}" PROPERTY SUBDIRECTORIES)
  foreach(child IN LISTS children)
    a11_honor_msvc_runtime("${child}")
  endforeach()
endfunction()

set(_a11_managed_components)
foreach(pair IN ITEMS "BOOST|boost" "NLOHMANN_JSON|json" "UVW|uvw")
  string(REPLACE "|" ";" pair "${pair}")
  list(GET pair 0 key)
  list(GET pair 1 component)
  if(NOT A11_USE_SYSTEM_${key} AND (A11_BUILD_RUNTIME OR key STREQUAL "BOOST"))
    list(APPEND _a11_managed_components ${component})
  endif()
endforeach()
if(A11_BUILD_RUNTIME)
if(NOT A11_USE_SYSTEM_OPENSSL)
  list(APPEND _a11_managed_components openssl)
endif()
if(A11_WITH_OTLP_HTTP AND NOT A11_USE_SYSTEM_CURL)
  list(APPEND _a11_managed_components curl)
endif()
if(A11_BUILD_HTTP AND NOT A11_USE_SYSTEM_NGHTTP2)
  list(APPEND _a11_managed_components nghttp2)
endif()
if(A11_BUILD_HTTP AND NOT A11_USE_SYSTEM_NGHTTP3)
  list(APPEND _a11_managed_components nghttp3)
endif()
if(A11_BUILD_HTTP AND NOT A11_USE_SYSTEM_NGTCP2)
  list(APPEND _a11_managed_components ngtcp2)
endif()
if(A11_BUILD_REDIS AND NOT A11_USE_SYSTEM_HIREDIS)
  list(APPEND _a11_managed_components hiredis)
endif()
if(A11_BUILD_AUDIO)
  if(NOT A11_TARGET_MOBILE AND NOT A11_USE_SYSTEM_PORTAUDIO)
    list(APPEND _a11_managed_components alsa portaudio)
  endif()
  if(NOT A11_USE_SYSTEM_WHISPER)
    list(APPEND _a11_managed_components whisper)
  endif()
endif()
if(A11_TARGET_MOBILE AND NOT A11_USE_SYSTEM_ZSTD)
  list(APPEND _a11_managed_components zstd)
endif()
if(NOT A11_SANITIZE
   AND NOT A11_TARGET_MOBILE
   AND A11_ALLOCATOR MATCHES "^(auto|mimalloc)$"
   AND NOT A11_USE_SYSTEM_MIMALLOC)
  list(APPEND _a11_managed_components mimalloc)
endif()
endif()
if(_a11_managed_components)
  string(JOIN " " _a11_components ${_a11_managed_components})
  message(STATUS "A11 managed dependencies: ${_a11_components}")
  message(STATUS "A11 dependency prefix: ${A11_DEPS_PREFIX}")
  set(_a11_dependency_arch "${CMAKE_SYSTEM_PROCESSOR}")
  if(APPLE AND CMAKE_OSX_ARCHITECTURES)
    list(LENGTH CMAKE_OSX_ARCHITECTURES _a11_arch_count)
    if(NOT _a11_arch_count EQUAL 1)
      message(FATAL_ERROR "A11 managed dependencies require one architecture")
    endif()
    set(_a11_dependency_arch "${CMAKE_OSX_ARCHITECTURES}")
  endif()
  set(_a11_no_download OFF)
  if(NOT A11_FETCH_MISSING_DEPS)
    set(_a11_no_download ON)
  endif()
  if(A11_TARGET_MOBILE)
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
      "${CMAKE_CURRENT_LIST_DIR}/../../scripts/bootstrap_mobile_deps.sh"
      "${CMAKE_CURRENT_LIST_DIR}/../../scripts/relocate_cmake_prefix.cmake"
      "${CMAKE_CURRENT_LIST_DIR}/../../scripts/patches/boost-fiber-macos-futex.patch")
    if(A11_TARGET_IOS)
      if(CMAKE_OSX_SYSROOT MATCHES "Simulator|iphonesimulator")
        set(_a11_mobile_target "ios-sim-arm64")
      else()
        set(_a11_mobile_target "ios-arm64")
      endif()
      set(_a11_mobile_min_os "${CMAKE_OSX_DEPLOYMENT_TARGET}")
      set(_a11_mobile_ndk "")
      set(_a11_mobile_stl "")
    else()
      set(_a11_mobile_target "android-${ANDROID_ABI}")
      string(REGEX REPLACE "^android-" "" _a11_mobile_min_os "${ANDROID_PLATFORM}")
      if(NOT _a11_mobile_min_os)
        set(_a11_mobile_min_os "28")
      endif()
      set(_a11_mobile_ndk "${ANDROID_NDK}")
      if(NOT _a11_mobile_ndk AND DEFINED ENV{ANDROID_NDK_HOME})
        set(_a11_mobile_ndk "$ENV{ANDROID_NDK_HOME}")
      endif()
      set(_a11_mobile_stl "${ANDROID_STL}")
      if(NOT _a11_mobile_stl)
        set(_a11_mobile_stl "c++_static")
      endif()
    endif()
    execute_process(
      COMMAND
        "${CMAKE_COMMAND}" -E env
        "A11_DEPS_PREFIX=${A11_DEPS_PREFIX}"
        "A11_MOBILE_TARGET=${_a11_mobile_target}"
        "A11_MOBILE_MIN_OS=${_a11_mobile_min_os}"
        "A11_ANDROID_NDK=${_a11_mobile_ndk}"
        "A11_ANDROID_STL=${_a11_mobile_stl}"
        "A11_DEPS_COMPONENTS=${_a11_components}"
        "A11_DEPS_JOBS=${A11_DEPS_JOBS}"
        "A11_DEPS_NO_DOWNLOAD=${_a11_no_download}"
        "A11_FIBER_SPINLOCK=${A11_FIBER_SPINLOCK}"
        bash "${CMAKE_CURRENT_LIST_DIR}/../../scripts/bootstrap_mobile_deps.sh"
      COMMAND_ERROR_IS_FATAL ANY)
  elseif(WIN32)
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
      "${CMAKE_CURRENT_LIST_DIR}/../../scripts/bootstrap_windows_deps.ps1"
      "${CMAKE_CURRENT_LIST_DIR}/../../scripts/relocate_cmake_prefix.cmake"
      "${CMAKE_CURRENT_LIST_DIR}/../../scripts/enter_windows_toolchain.ps1"
      "${CMAKE_CURRENT_LIST_DIR}/../../scripts/patches/boost-context-windows-arm64-fcontext.patch"
      "${CMAKE_CURRENT_LIST_DIR}/../../scripts/patches/boost-context-windows-stack-lifecycle.patch"
      "${CMAKE_CURRENT_LIST_DIR}/../../scripts/patches/whisper-windows-utf16-paths.patch"
      "${CMAKE_CURRENT_LIST_DIR}/../../scripts/windows/vcpkg.json"
      "${CMAKE_CURRENT_LIST_DIR}/../../scripts/windows/build-whisper.ps1"
      "${CMAKE_CURRENT_LIST_DIR}/../../scripts/windows/arm64-windows-static-md.cmake"
      "${CMAKE_CURRENT_LIST_DIR}/../../scripts/windows/x64-windows-static-md.cmake"
      "${CMAKE_CURRENT_LIST_DIR}/../../scripts/windows/nghttp2Config.cmake")
    set(A11_WINDOWS_CONTEXT_BACKEND fcontext CACHE STRING
      "Windows Boost.Context implementation: fcontext or winfib")
    if(NOT A11_WINDOWS_ARCHITECTURE)
      string(TOLOWER "${CMAKE_SYSTEM_PROCESSOR}" _a11_windows_architecture)
      if(_a11_windows_architecture MATCHES "^(arm64|aarch64)$")
        set(A11_WINDOWS_ARCHITECTURE arm64)
      elseif(_a11_windows_architecture MATCHES "^(amd64|x86_64)$")
        set(A11_WINDOWS_ARCHITECTURE x64)
      else()
        message(FATAL_ERROR "Unsupported Windows architecture: ${CMAKE_SYSTEM_PROCESSOR}")
      endif()
    endif()
    execute_process(
      COMMAND "${CMAKE_COMMAND}" -E env --unset=PSModulePath
        powershell -NoProfile -ExecutionPolicy Bypass -File
        "${CMAKE_CURRENT_LIST_DIR}/../../scripts/bootstrap_windows_deps.ps1"
        -Prefix "${A11_DEPS_PREFIX}" -Components "${_a11_components}"
        -NoDownload "${_a11_no_download}"
        -ContextBackend "${A11_WINDOWS_CONTEXT_BACKEND}"
        -Architecture "${A11_WINDOWS_ARCHITECTURE}" -Jobs "${A11_DEPS_JOBS}"
      COMMAND_ERROR_IS_FATAL ANY)
  else()
  execute_process(
    COMMAND
      "${CMAKE_COMMAND}" -E env "A11_DEPS_PREFIX=${A11_DEPS_PREFIX}"
      "A11_DEPS_COMPONENTS=${_a11_components}" "A11_DEPS_JOBS=${A11_DEPS_JOBS}"
      "A11_DEPS_NO_DOWNLOAD=${_a11_no_download}"
      "A11_FIBER_SPINLOCK=${A11_FIBER_SPINLOCK}"
      "A11_WHEEL_ARCH=${_a11_dependency_arch}"
      "MACOSX_DEPLOYMENT_TARGET=${CMAKE_OSX_DEPLOYMENT_TARGET}"
      "A11_DEPS_OPENSSL_INCLUDE=${OPENSSL_INCLUDE_DIR}"
      "A11_DEPS_OPENSSL_SSL=${OPENSSL_SSL_LIBRARY}"
      "A11_DEPS_OPENSSL_CRYPTO=${OPENSSL_CRYPTO_LIBRARY}" bash
      "${CMAKE_CURRENT_LIST_DIR}/../../scripts/bootstrap_wheel_deps.sh"
      COMMAND_ERROR_IS_FATAL ANY)
  endif()
endif()

block(SCOPE_FOR VARIABLES)
  set(BUILD_SHARED_LIBS OFF)
  set(CMAKE_POLICY_DEFAULT_CMP0077 NEW)
  set(CMAKE_POLICY_DEFAULT_CMP0126 NEW)
  set(ABSL_PROPAGATE_CXX_STD ON)
  set(ABSL_BUILD_TESTING OFF)
  set(ABSL_ENABLE_INSTALL ON)
  set(ABSL_BUILD_MONOLITHIC_SHARED_LIBS OFF)
  if(A11_USE_SYSTEM_ABSEIL)
    find_package(absl 20260526 EXACT CONFIG REQUIRED)
  else()
    FetchContent_Declare(
      abseil-cpp
      GIT_REPOSITORY https://github.com/abseil/abseil-cpp.git
      GIT_TAG 20260526.0
      GIT_SHALLOW TRUE
      SYSTEM)
    FetchContent_MakeAvailable(abseil-cpp)
    a11_honor_msvc_runtime("${abseil-cpp_SOURCE_DIR}")
    install(
      FILES "${abseil-cpp_SOURCE_DIR}/LICENSE"
      DESTINATION "${CMAKE_INSTALL_DATADIR}/licenses/a11"
      RENAME Abseil.txt)
  endif()
  if(A11_BUILD_RUNTIME OR A11_BUILD_SEARCH)
  set(RE2_BUILD_TESTING OFF)
  set(RE2_TEST OFF)
  set(RE2_BENCHMARK OFF)
  set(RE2_USE_ICU OFF)
  set(USEPCRE OFF)
  set(RE2_INSTALL ON)
  if(A11_USE_SYSTEM_RE2)
    find_package(re2 CONFIG REQUIRED)
  else()
    FetchContent_Declare(
      re2
      GIT_REPOSITORY https://github.com/google/re2.git
      GIT_TAG 2025-11-05
      GIT_SHALLOW TRUE
      SYSTEM)
    FetchContent_MakeAvailable(re2)
    install(
      FILES "${re2_SOURCE_DIR}/LICENSE"
      DESTINATION "${CMAKE_INSTALL_DATADIR}/licenses/a11"
      RENAME RE2.txt)
    install(
      FILES "${re2_SOURCE_DIR}/LICENSE"
      DESTINATION a11/licenses
      RENAME RE2.txt
      COMPONENT python)
  endif()
  endif()
  if(A11_BUILD_RUNTIME)
  # OpenTelemetry also consumes JSON; give it the selected dependency before
  # its configure step can create an independent download/target.
  a11_find_package(NLOHMANN_JSON nlohmann_json 3.12.0 EXACT CONFIG REQUIRED)
  set(WITH_STL CXX20)
  set(WITH_ABSEIL OFF)
  set(WITH_OTLP_HTTP OFF)
  set(WITH_OTLP_GRPC OFF)
  set(WITH_EXAMPLES OFF)
  set(WITH_FUNC_TESTS OFF)
  set(WITH_BENCHMARK OFF)
  set(OPENTELEMETRY_INSTALL ON)
  set(WITH_DEPRECATED_SDK_FACTORY OFF)
  unset(OPENTELEMETRY_BUILD_DLL)
  set(BUILD_TESTING OFF)
  if(A11_USE_SYSTEM_OPENTELEMETRY)
    find_package(opentelemetry-cpp 1.16.1 EXACT CONFIG REQUIRED)
    foreach(pair IN
            ITEMS "trace|trace" "exporter_in_memory|in_memory_span_exporter"
                  "exporter_ostream_span|ostream_span_exporter")
      string(REPLACE "|" ";" pair "${pair}")
      list(GET pair 0 local)
      list(GET pair 1 imported)
      if(NOT TARGET opentelemetry_${local})
        add_library(opentelemetry_${local} ALIAS opentelemetry-cpp::${imported})
      endif()
    endforeach()
  else()
    FetchContent_Declare(
      opentelemetry-cpp
      GIT_REPOSITORY https://github.com/open-telemetry/opentelemetry-cpp.git
      GIT_TAG v1.16.1
      GIT_SHALLOW TRUE
      # Trace, in-memory and ostream targets use no vendored submodules.
      GIT_SUBMODULES ""
      SYSTEM)
    FetchContent_MakeAvailable(opentelemetry-cpp)
    install(
      FILES "${opentelemetry-cpp_SOURCE_DIR}/LICENSE"
      DESTINATION "${CMAKE_INSTALL_DATADIR}/licenses/a11"
      RENAME OpenTelemetry.txt)
  endif()
  endif()
endblock()
# Python's include overlay also uses the pinned Abseil source directory.
FetchContent_GetProperties(abseil-cpp)

set(Boost_USE_STATIC_LIBS ON)
set(Boost_USE_STATIC_RUNTIME OFF)
a11_find_package(
  BOOST
  Boost
  1.82
  CONFIG
  REQUIRED
  COMPONENTS
  context
  fiber
  thread)
foreach(target IN ITEMS absl::base absl::status re2::re2
        Boost::context Boost::fiber Boost::thread)
  a11_require_static_target(${target})
endforeach()
a11_require_managed_targets(BOOST Boost::context Boost::fiber Boost::thread)
if(A11_BUILD_RUNTIME)
a11_find_package(NLOHMANN_JSON nlohmann_json 3.12.0 EXACT CONFIG REQUIRED)
a11_find_package(UVW uvw CONFIG REQUIRED)
a11_require_managed_targets(BOOST Boost::atomic Boost::chrono Boost::container
  Boost::context Boost::date_time Boost::fiber Boost::filesystem Boost::headers
  Boost::thread)
a11_require_managed_targets(NLOHMANN_JSON nlohmann_json::nlohmann_json)
a11_require_managed_targets(UVW uvw::uvw uvw::uv_a)
foreach(
  target IN
  ITEMS absl::base
        absl::log
        absl::status
        absl::strings
        absl::time
        re2::re2
        Boost::context
        Boost::fiber
        Boost::thread
        uvw::uvw
        uvw::uv_a
        opentelemetry_trace
        opentelemetry_exporter_in_memory
        opentelemetry_exporter_ostream_span)
  a11_require_static_target(${target})
endforeach()
if(NOT A11_USE_SYSTEM_OPENSSL)
  set(OPENSSL_ROOT_DIR "${A11_DEPS_PREFIX}")
  set(OPENSSL_INCLUDE_DIR "${A11_DEPS_PREFIX}/include")
  if(A11_TARGET_MOBILE)
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
      "${CMAKE_CURRENT_LIST_DIR}/../../scripts/bootstrap_mobile_deps.sh"
      "${CMAKE_CURRENT_LIST_DIR}/../../scripts/relocate_cmake_prefix.cmake"
      "${CMAKE_CURRENT_LIST_DIR}/../../scripts/patches/boost-fiber-macos-futex.patch")
    if(A11_TARGET_IOS)
      if(CMAKE_OSX_SYSROOT MATCHES "Simulator|iphonesimulator")
        set(_a11_mobile_target "ios-sim-arm64")
      else()
        set(_a11_mobile_target "ios-arm64")
      endif()
      set(_a11_mobile_min_os "${CMAKE_OSX_DEPLOYMENT_TARGET}")
      set(_a11_mobile_ndk "")
      set(_a11_mobile_stl "")
    else()
      set(_a11_mobile_target "android-${ANDROID_ABI}")
      string(REGEX REPLACE "^android-" "" _a11_mobile_min_os "${ANDROID_PLATFORM}")
      if(NOT _a11_mobile_min_os)
        set(_a11_mobile_min_os "28")
      endif()
      set(_a11_mobile_ndk "${ANDROID_NDK}")
      if(NOT _a11_mobile_ndk AND DEFINED ENV{ANDROID_NDK_HOME})
        set(_a11_mobile_ndk "$ENV{ANDROID_NDK_HOME}")
      endif()
      set(_a11_mobile_stl "${ANDROID_STL}")
      if(NOT _a11_mobile_stl)
        set(_a11_mobile_stl "c++_static")
      endif()
    endif()
    execute_process(
      COMMAND
        "${CMAKE_COMMAND}" -E env
        "A11_DEPS_PREFIX=${A11_DEPS_PREFIX}"
        "A11_MOBILE_TARGET=${_a11_mobile_target}"
        "A11_MOBILE_MIN_OS=${_a11_mobile_min_os}"
        "A11_ANDROID_NDK=${_a11_mobile_ndk}"
        "A11_ANDROID_STL=${_a11_mobile_stl}"
        "A11_DEPS_COMPONENTS=${_a11_components}"
        "A11_DEPS_JOBS=${A11_DEPS_JOBS}"
        "A11_DEPS_NO_DOWNLOAD=${_a11_no_download}"
        "A11_FIBER_SPINLOCK=${A11_FIBER_SPINLOCK}"
        bash "${CMAKE_CURRENT_LIST_DIR}/../../scripts/bootstrap_mobile_deps.sh"
      COMMAND_ERROR_IS_FATAL ANY)
  elseif(WIN32)
    set(OPENSSL_SSL_LIBRARY "${A11_DEPS_PREFIX}/lib/libssl.lib")
    set(OPENSSL_CRYPTO_LIBRARY "${A11_DEPS_PREFIX}/lib/libcrypto.lib")
    # FindOpenSSL's GNU-driver Windows branch uses these legacy inputs.
    set(SSL_EAY "${OPENSSL_SSL_LIBRARY}")
    set(LIB_EAY "${OPENSSL_CRYPTO_LIBRARY}")
  else()
    set(OPENSSL_SSL_LIBRARY "${A11_DEPS_PREFIX}/lib/libssl.a")
    set(OPENSSL_CRYPTO_LIBRARY "${A11_DEPS_PREFIX}/lib/libcrypto.a")
  endif()
endif()
find_package(OpenSSL REQUIRED)
a11_require_static_target(OpenSSL::SSL)
a11_require_static_target(OpenSSL::Crypto)
a11_require_managed_targets(OPENSSL OpenSSL::SSL OpenSSL::Crypto)
if(A11_WITH_OTLP_HTTP)
  if(WIN32 AND NOT A11_USE_SYSTEM_CURL)
    set(ZLIB_LIBRARY "${A11_DEPS_PREFIX}/lib/libzs.lib")
    set(ZLIB_INCLUDE_DIR "${A11_DEPS_PREFIX}/include")
  endif()
  set(CURL_USE_STATIC_LIBS TRUE)
  a11_find_package(CURL CURL REQUIRED)
  a11_require_static_target(CURL::libcurl)
  a11_require_managed_targets(CURL CURL::libcurl)
endif()
if(A11_BUILD_HTTP)
  a11_find_package(NGHTTP2 nghttp2 CONFIG REQUIRED)
  a11_require_static_target(nghttp2::nghttp2_static)
  a11_require_managed_targets(NGHTTP2 nghttp2::nghttp2_static)
  a11_find_package(NGHTTP3 nghttp3 1.20 CONFIG REQUIRED)
  a11_find_package(NGTCP2 ngtcp2 1.27 CONFIG REQUIRED)
  find_package(OpenSSL 3.5 REQUIRED)
  a11_require_static_target(nghttp3::nghttp3_static)
  a11_require_static_target(ngtcp2::ngtcp2_static)
  a11_require_static_target(ngtcp2::ngtcp2_crypto_ossl_static)
  a11_require_managed_targets(NGHTTP3 nghttp3::nghttp3_static)
  a11_require_managed_targets(NGTCP2 ngtcp2::ngtcp2_static ngtcp2::ngtcp2_crypto_ossl_static)
  add_library(a11_nghttp2 INTERFACE)
  add_library(a11::nghttp2 ALIAS a11_nghttp2)
  set_target_properties(a11_nghttp2 PROPERTIES EXPORT_NAME nghttp2)
  target_link_libraries(a11_nghttp2 INTERFACE nghttp2::nghttp2_static)
endif()
if(A11_BUILD_REDIS)
  a11_find_package(HIREDIS hiredis 1.3 CONFIG REQUIRED)
  a11_require_static_target(hiredis::hiredis)
  a11_require_managed_targets(HIREDIS hiredis::hiredis)
endif()
if(A11_BUILD_AUDIO)
  if(NOT A11_TARGET_MOBILE)
    a11_find_package(PORTAUDIO portaudio CONFIG REQUIRED)
    if(TARGET PortAudio::portaudio)
      set(A11_PORTAUDIO_TARGET PortAudio::portaudio)
    elseif(TARGET portaudio_static)
      set(A11_PORTAUDIO_TARGET portaudio_static)
    elseif(TARGET portaudio)
      set(A11_PORTAUDIO_TARGET portaudio)
    else()
      message(FATAL_ERROR "PortAudio package has no supported target")
    endif()
    set(A11_PORTAUDIO_INSTALL_TARGET "${A11_PORTAUDIO_TARGET}")
    a11_require_static_target(${A11_PORTAUDIO_TARGET})
    a11_require_managed_targets(PORTAUDIO ${A11_PORTAUDIO_TARGET})
  endif()
  a11_find_package(WHISPER whisper CONFIG REQUIRED)
  a11_require_static_target(whisper)
  a11_require_managed_targets(WHISPER whisper)
  if(NOT TARGET ggml::ggml-cpu)
    message(FATAL_ERROR
      "Whisper requires its CPU backend (ggml::ggml-cpu). Reprovision audio dependencies; a backend-free build aborts when loading a model.")
  endif()
  foreach(target IN ITEMS ggml ggml-base ggml-cpu ggml-blas ggml-metal)
    a11_require_static_target(ggml::${target})
  endforeach()
endif()

if(A11_BUILD_SQLITE)
  # SQLite uses a pinned amalgamation with hidden symbols. A11_SQLITE_SOURCE_DIR
  # supplies an extracted offline source tree.
  if(A11_SQLITE_SOURCE_DIR)
    FetchContent_Declare(sqlite3 SOURCE_DIR "${A11_SQLITE_SOURCE_DIR}")
  else()
    FetchContent_Declare(
      sqlite3
      URL https://sqlite.org/2025/sqlite-amalgamation-3500400.zip
      URL_HASH
        SHA3_256=f131b68e6ba5fb891cc13ebb5ff9555054c77294cb92d8d1268bad5dba4fa2a1
      DOWNLOAD_EXTRACT_TIMESTAMP TRUE SYSTEM)
  endif()
  FetchContent_MakeAvailable(sqlite3)

  add_library(a11_sqlite3 STATIC "${sqlite3_SOURCE_DIR}/sqlite3.c")
  add_library(a11::sqlite3 ALIAS a11_sqlite3)
  set_target_properties(
    a11_sqlite3
    PROPERTIES EXPORT_NAME sqlite3
               C_VISIBILITY_PRESET hidden
               VISIBILITY_INLINES_HIDDEN ON
               POSITION_INDEPENDENT_CODE ON)
  # Vendored C source uses its own warning policy.
  target_include_directories(
    a11_sqlite3 SYSTEM PUBLIC $<BUILD_INTERFACE:${sqlite3_SOURCE_DIR}>
                              $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)
  target_compile_options(a11_sqlite3 PRIVATE -w)
  # Hidden SQLite symbols keep the embedded copy local to the module.
  target_compile_definitions(
    a11_sqlite3
    PRIVATE "SQLITE_API=__attribute__((visibility(\"hidden\")))"
            SQLITE_THREADSAFE=1
            SQLITE_DQS=0
            SQLITE_DEFAULT_MEMSTATUS=0
            SQLITE_DEFAULT_WAL_SYNCHRONOUS=1
            SQLITE_LIKE_DOESNT_MATCH_BLOBS
            SQLITE_OMIT_DEPRECATED
            SQLITE_OMIT_LOAD_EXTENSION
            SQLITE_OMIT_SHARED_CACHE
            SQLITE_OMIT_AUTOINIT
            SQLITE_USE_ALLOCA
            # Bounds the recursive-descent expression parser's C-stack use. The
            # store issues only fixed, shallow, hand-written statements.
            SQLITE_MAX_EXPR_DEPTH=50)
  if(UNIX)
    find_package(Threads REQUIRED)
    target_link_libraries(a11_sqlite3 PRIVATE Threads::Threads ${CMAKE_DL_LIBS})
  endif()
endif()

if(A11_BUILD_WEBRTC)
  if(A11_USE_SYSTEM_LIBDATACHANNEL)
    find_package(LibDataChannel CONFIG REQUIRED)
  else()
    block(SCOPE_FOR VARIABLES)
      set(BUILD_SHARED_LIBS OFF)
      set(CMAKE_POLICY_DEFAULT_CMP0077 NEW)
      set(CMAKE_POLICY_DEFAULT_CMP0126 NEW)
      set(NO_MEDIA ON)
      set(NO_WEBSOCKET ON)
      set(NO_EXAMPLES ON)
      set(NO_TESTS ON)
      set(USE_SYSTEM_JSON ON)
      set(A11_LIBDATACHANNEL_PATCH
          "${CMAKE_CURRENT_SOURCE_DIR}/../scripts/patches/libdatachannel-live-pmtu.patch"
      )
      set(A11_USRSCTP_PATCH
          "${CMAKE_CURRENT_SOURCE_DIR}/../scripts/patches/usrsctp-raise-association-mtu.patch"
      )
      set(A11_USRSCTP_DRIVER_PATCH
          "${CMAKE_CURRENT_SOURCE_DIR}/../scripts/patches/usrsctp-windows-clang-driver.patch")
      set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
          "${A11_USRSCTP_DRIVER_PATCH}")
      set(A11_LIBDATACHANNEL_DTLS_PATCH
          "${CMAKE_CURRENT_SOURCE_DIR}/../scripts/patches/libdatachannel-dtls-buffer.patch"
      )
      set(A11_LIBJUICE_PATCH
          "${CMAKE_CURRENT_SOURCE_DIR}/../scripts/patches/libjuice-recv-buffer.patch"
      )
      # Patches apply to the checkout and its Git submodules.
      FetchContent_Declare(
        libdatachannel
        GIT_REPOSITORY https://github.com/paullouisageneau/libdatachannel.git
        GIT_TAG 443f6934d9007eb7076ab7825ba330f355fcbead
        GIT_SUBMODULES_RECURSE TRUE
        PATCH_COMMAND
          sh -c
          "git apply --reverse --check '${A11_LIBDATACHANNEL_PATCH}' || git apply '${A11_LIBDATACHANNEL_PATCH}'"
          && sh -c
          "git apply --reverse --check '${A11_LIBDATACHANNEL_DTLS_PATCH}' || git apply '${A11_LIBDATACHANNEL_DTLS_PATCH}'"
          && sh -c
          "git -C deps/libjuice apply --reverse --check '${A11_LIBJUICE_PATCH}' || git -C deps/libjuice apply '${A11_LIBJUICE_PATCH}'"
          && sh -c
          "git -C deps/usrsctp apply --reverse --check '${A11_USRSCTP_PATCH}' || git -C deps/usrsctp apply '${A11_USRSCTP_PATCH}'"
          && sh -c
          "git -C deps/usrsctp apply --reverse --check '${A11_USRSCTP_DRIVER_PATCH}' || git -C deps/usrsctp apply '${A11_USRSCTP_DRIVER_PATCH}'"
      )
      FetchContent_MakeAvailable(libdatachannel)
      foreach(pair IN ITEMS "LICENSE|libdatachannel"
              "deps/libjuice/LICENSE|libjuice" "deps/usrsctp/LICENSE.md|usrsctp"
              "deps/plog/LICENSE|plog")
        string(REPLACE "|" ";" pair "${pair}")
        list(GET pair 0 path)
        list(GET pair 1 name)
        install(FILES "${libdatachannel_SOURCE_DIR}/${path}"
          DESTINATION "${CMAKE_INSTALL_DATADIR}/licenses/a11" RENAME "${name}.txt")
      endforeach()

    endblock()
  endif()
  a11_require_static_target(LibDataChannel::LibDataChannel)
endif()

add_library(a11_allocator INTERFACE)
add_library(a11::allocator ALIAS a11_allocator)
set(A11_ALLOCATOR_SHARED_LIBRARY "")
set(A11_RESOLVED_ALLOCATOR system)
if(NOT A11_ALLOCATOR MATCHES "^(auto|mimalloc|tcmalloc|system)$")
  message(FATAL_ERROR "Unsupported A11_ALLOCATOR=${A11_ALLOCATOR}")
endif()
if(NOT A11_SANITIZE AND NOT A11_ALLOCATOR STREQUAL "system")
  if(A11_ALLOCATOR MATCHES "^(auto|tcmalloc)$"
     AND UNIX
     AND NOT APPLE)
    find_library(A11_TCMALLOC_LIBRARY NAMES libtcmalloc_minimal.a)
    if(A11_TCMALLOC_LIBRARY)
      set(A11_RESOLVED_ALLOCATOR tcmalloc)
      target_link_libraries(a11_allocator INTERFACE "${A11_TCMALLOC_LIBRARY}")
    elseif(A11_ALLOCATOR STREQUAL "tcmalloc")
      message(FATAL_ERROR "A11_ALLOCATOR=tcmalloc needs libtcmalloc_minimal.a")
    endif()
  endif()
  if(A11_RESOLVED_ALLOCATOR STREQUAL "system" AND A11_ALLOCATOR MATCHES
                                                  "^(auto|mimalloc)$")
    a11_find_package(MIMALLOC mimalloc 2.1 CONFIG QUIET)
    if(mimalloc_FOUND)
      a11_require_static_target(mimalloc-static)
      get_filename_component(_a11_mimalloc_libdir "${mimalloc_DIR}/../.."
                             ABSOLUTE)
      get_filename_component(_a11_mimalloc_version "${mimalloc_DIR}" NAME)
      find_file(
        A11_MIMALLOC_OBJECT mimalloc.o
        PATHS "${MIMALLOC_OBJECT_DIR}"
              "${_a11_mimalloc_libdir}/${_a11_mimalloc_version}"
              "${_a11_mimalloc_libdir}"
        NO_DEFAULT_PATH REQUIRED)
      # The replacement allocator must initialize before consumer global
      # constructors. Library propagation places this object after them, which
      # crashes during pre-main allocation/deallocation on macOS (including
      # GoogleTest registration). Link options precede every consumer object.
      target_link_options(a11_allocator INTERFACE "${A11_MIMALLOC_OBJECT}")
      set(A11_RESOLVED_ALLOCATOR mimalloc)
      if(TARGET mimalloc)
        get_target_property(A11_ALLOCATOR_SHARED_LIBRARY mimalloc
                            IMPORTED_LOCATION)
        if(NOT A11_ALLOCATOR_SHARED_LIBRARY)
          get_target_property(A11_ALLOCATOR_SHARED_LIBRARY mimalloc
                              IMPORTED_LOCATION_RELEASE)
        endif()
      endif()
    elseif(A11_ALLOCATOR STREQUAL "mimalloc")
      message(FATAL_ERROR "A11_ALLOCATOR=mimalloc needs a mimalloc package")
    endif()
  endif()
endif()
message(STATUS "A11 allocator: ${A11_RESOLVED_ALLOCATOR}")

endif()

if(A11_BUILD_TESTING)
  if(A11_USE_SYSTEM_GTEST)
    find_package(GTest CONFIG REQUIRED)
  else()
    block(SCOPE_FOR VARIABLES)
      set(BUILD_SHARED_LIBS OFF)
      set(BUILD_GMOCK OFF)
      set(INSTALL_GTEST OFF)
      set(CMAKE_POLICY_DEFAULT_CMP0077 NEW)
      FetchContent_Declare(
        googletest
        GIT_REPOSITORY https://github.com/google/googletest.git
        GIT_TAG v1.17.0
        GIT_SHALLOW TRUE
        SYSTEM)
      FetchContent_MakeAvailable(googletest)
    endblock()
  endif()
endif()
