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

set(A11_PACKAGE_COMPONENTS)
set(A11_PACKAGE_DEPENDENCIES "")
foreach(target IN LISTS A11_INSTALL_TARGETS)
  get_target_property(component ${target} EXPORT_NAME)
  list(APPEND A11_PACKAGE_COMPONENTS ${component})
  set(_a11_component_${target} ${component})
  set(_a11_target_${component} ${target})
  get_target_property(type ${target} TYPE)
  if(type STREQUAL "INTERFACE_LIBRARY")
    target_compile_features(${target} INTERFACE cxx_std_20)
  else()
    target_compile_features(${target} PUBLIC cxx_std_20)
  endif()
endforeach()
foreach(target IN LISTS A11_INSTALL_TARGETS)
  set(component ${_a11_component_${target}})
  set(dependencies)
  get_target_property(links ${target} LINK_LIBRARIES)
  get_target_property(interface ${target} INTERFACE_LINK_LIBRARIES)
  string(REGEX REPLACE "\\$<[A-Z_]+:" "" links "${links};${interface}")
  string(REGEX MATCHALL "[A-Za-z0-9_.:+-]+" references "${links}")
  foreach(reference IN LISTS references)
    set(resolved "${reference}")
    if(TARGET ${reference})
      get_target_property(aliased ${reference} ALIASED_TARGET)
      if(aliased)
        set(resolved "${aliased}")
      endif()
    endif()
    if(DEFINED _a11_component_${resolved})
      list(APPEND dependencies ${_a11_component_${resolved}})
    elseif(reference MATCHES "^absl::")
      list(APPEND dependencies Abseil)
    elseif(reference MATCHES "^hwy::" OR reference STREQUAL "hwy")
      list(APPEND dependencies Highway)
    elseif(reference STREQUAL "libgit2package" OR reference MATCHES "^libgit2::")
      list(APPEND dependencies LibGit2)
    elseif(reference MATCHES "^re2::")
      list(APPEND dependencies RE2)
    elseif(reference MATCHES "^Boost::")
      list(APPEND dependencies Boost)
    elseif(reference MATCHES "^nlohmann_json::")
      list(APPEND dependencies JSON)
    elseif(reference MATCHES "^opentelemetry")
      list(APPEND dependencies OpenTelemetry)
    elseif(reference MATCHES "^CURL::")
      list(APPEND dependencies CURL)
    elseif(reference MATCHES "^OpenSSL::")
      list(APPEND dependencies OpenSSL)
    elseif(reference MATCHES "^nghttp2::")
      list(APPEND dependencies NGHTTP2)
    elseif(reference MATCHES "^nghttp3::")
      list(APPEND dependencies NGHTTP3)
    elseif(reference MATCHES "^ngtcp2::")
      list(APPEND dependencies NGTCP2)
    elseif(reference MATCHES "^uvw::")
      list(APPEND dependencies UVW)
    elseif(reference MATCHES "^hiredis::")
      list(APPEND dependencies Hiredis)
    elseif(reference MATCHES "^(PortAudio::|portaudio)")
      list(APPEND dependencies PortAudio)
    elseif(reference MATCHES "^whisper")
      list(APPEND dependencies Whisper)
    elseif(reference MATCHES "^LibDataChannel::")
      list(APPEND dependencies LibDataChannel)
    elseif(reference MATCHES "^ZLIB::")
      list(APPEND dependencies ZLIB)
    elseif(reference MATCHES "^zstd::" OR reference STREQUAL "a11_zstd")
      list(APPEND dependencies zstd)
    elseif(reference STREQUAL "Threads::Threads")
      list(APPEND dependencies Threads)
    endif()
  endforeach()
  list(REMOVE_DUPLICATES dependencies)
  set(_a11_direct_${component} ${dependencies})
  string(APPEND A11_PACKAGE_DEPENDENCIES
         "set(_a11_dependencies_${component} \"${dependencies}\")\n")
endforeach()

# Mutually dependent libraries share an export file.
foreach(component IN LISTS A11_PACKAGE_COMPONENTS)
  set(pending ${component})
  set(reachable)
  while(pending)
    list(POP_FRONT pending item)
    if(item IN_LIST reachable OR NOT item IN_LIST A11_PACKAGE_COMPONENTS)
      continue()
    endif()
    list(APPEND reachable ${item})
    list(APPEND pending ${_a11_direct_${item}})
  endwhile()
  set(_a11_reachable_${component} ${reachable})
endforeach()
set(groups)
foreach(component IN LISTS A11_PACKAGE_COMPONENTS)
  if(DEFINED _a11_group_${component})
    continue()
  endif()
  list(APPEND groups ${component})
  foreach(peer IN LISTS _a11_reachable_${component})
    if(component IN_LIST _a11_reachable_${peer})
      set(_a11_group_${peer} ${component})
      list(APPEND _a11_group_targets_${component} ${_a11_target_${peer}})
    endif()
  endforeach()
endforeach()
foreach(component IN LISTS A11_PACKAGE_COMPONENTS)
  set(group ${_a11_group_${component}})
  string(APPEND A11_PACKAGE_DEPENDENCIES
         "set(_a11_group_${component} ${group})\n")
  foreach(dependency IN LISTS _a11_direct_${component})
    if(dependency IN_LIST A11_PACKAGE_COMPONENTS
       AND NOT _a11_group_${dependency} STREQUAL group)
      list(APPEND _a11_group_dependencies_${group} ${_a11_group_${dependency}})
    endif()
  endforeach()
endforeach()
set(A11_PACKAGE_GROUP_ORDER)
while(groups)
  set(progress FALSE)
  foreach(group IN LISTS groups)
    set(ready TRUE)
    foreach(dependency IN LISTS _a11_group_dependencies_${group})
      if(NOT dependency IN_LIST A11_PACKAGE_GROUP_ORDER)
        set(ready FALSE)
      endif()
    endforeach()
    if(ready)
      list(APPEND A11_PACKAGE_GROUP_ORDER ${group})
      list(REMOVE_ITEM groups ${group})
      set(progress TRUE)
    endif()
  endforeach()
  if(NOT progress)
    message(FATAL_ERROR "A11 package export groups contain a dependency cycle")
  endif()
endwhile()
foreach(group IN LISTS A11_PACKAGE_GROUP_ORDER)
  install(
    TARGETS ${_a11_group_targets_${group}}
    EXPORT a11-${group}Targets
    ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
    LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
    RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
  install(
    EXPORT a11-${group}Targets
    NAMESPACE a11::
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/a11)
endforeach()

if(A11_BUNDLE_DEPENDENCIES AND _a11_managed_components)
  set(_a11_bundle_exclusions)
  set(_a11_patterns_BOOST "[Bb]oost*;libboost*")
  set(_a11_patterns_NLOHMANN_JSON "nlohmann*")
  set(_a11_patterns_OPENSSL "[Oo]pen[Ss][Ss][Ll]*;libssl*;libcrypto*")
  set(_a11_patterns_CURL "[Cc][Uu][Rr][Ll]*;libcurl*")
  set(_a11_patterns_UVW "uvw*;uv;uv.h;libuv*")
  set(_a11_patterns_NGHTTP3 "nghttp3*;libnghttp3*")
  set(_a11_patterns_NGTCP2 "ngtcp2*;libngtcp2*")
  set(_a11_patterns_NGHTTP2 "nghttp2*;libnghttp2*")
  set(_a11_patterns_HIREDIS "hiredis*;libhiredis*")
  set(_a11_patterns_PORTAUDIO
      "portaudio*;libportaudio*;alsa*;asound*;libasound*")
  set(_a11_patterns_WHISPER
      "whisper*;libwhisper*;ggml*;libggml*;parakeet*;libparakeet*")
  set(_a11_patterns_ZSTD "zstd*;libzstd*")
  foreach(
    pair IN
    ITEMS "BOOST|boost"
          "NLOHMANN_JSON|json"
          "OPENSSL|openssl"
          "CURL|curl"
          "UVW|uvw"
          "NGHTTP2|nghttp2"
          "NGHTTP3|nghttp3"
          "NGTCP2|ngtcp2"
          "HIREDIS|hiredis"
          "PORTAUDIO|portaudio"
          "WHISPER|whisper"
          "ZSTD|zstd")
    string(REPLACE "|" ";" pair "${pair}")
    list(GET pair 0 key)
    list(GET pair 1 component)
    if(NOT component IN_LIST _a11_managed_components)
      foreach(pattern IN LISTS _a11_patterns_${key})
        list(APPEND _a11_bundle_exclusions PATTERN "${pattern}" EXCLUDE)
      endforeach()
    endif()
  endforeach()
  set(_a11_bundle_directories)
  foreach(directory IN ITEMS include lib share bin)
    if(IS_DIRECTORY "${A11_DEPS_PREFIX}/${directory}")
      list(APPEND _a11_bundle_directories "${A11_DEPS_PREFIX}/${directory}")
    endif()
  endforeach()
  install(
    DIRECTORY ${_a11_bundle_directories}
    DESTINATION "${CMAKE_INSTALL_LIBDIR}/a11/deps"
    PATTERN ".a11-*" EXCLUDE
    PATTERN "*mimalloc*" EXCLUDE
    PATTERN "*.dylib" EXCLUDE
    PATTERN "*.so" EXCLUDE
    PATTERN "*.so.*" EXCLUDE ${_a11_bundle_exclusions})
endif()
