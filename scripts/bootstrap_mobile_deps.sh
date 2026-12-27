#!/usr/bin/env bash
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

# Cross-build static A11 dependencies for iOS and Android slices.
# Usage:
#   scripts/bootstrap_mobile_deps.sh <target>
#   A11_MOBILE_TARGET=<target> A11_DEPS_PREFIX=<prefix> scripts/bootstrap_mobile_deps.sh
set -euo pipefail

script_dir=$(cd "$(dirname "$0")" && pwd)
if [[ $# -ge 1 && -z "${A11_MOBILE_TARGET:-}" ]]; then
  export A11_MOBILE_TARGET="$1"
fi
target=${A11_MOBILE_TARGET:?A11_MOBILE_TARGET must be set (ios-arm64|ios-sim-arm64|android-arm64-v8a|android-x86_64)}
if [[ -z "${A11_DEPS_PREFIX:-}" ]]; then
  export A11_DEPS_PREFIX="${HOME}/.cache/a11-deps/${target}"
fi
prefix="${A11_DEPS_PREFIX}"
export A11_MOBILE_TARGET="${target}"
if [[ "${A11_DEPS_LOCKED:-}" != 1 ]]; then
  exec cmake -DA11_DEPS_PREFIX="${prefix}" \
    -DA11_BOOTSTRAP_SCRIPT="${script_dir}/bootstrap_mobile_deps.sh" \
    -P "${script_dir}/bootstrap_deps.cmake"
fi

jobs=${A11_DEPS_JOBS:-${CMAKE_BUILD_PARALLEL_LEVEL:-8}}
archive_cache=${A11_ARCHIVE_CACHE:-"${HOME}/.cache/a11-deps/archives"}
work=${A11_DEPS_BUILD_DIR:-"${prefix}/.a11-build"}

host_os=$(uname -s)
host_arch=$(uname -m)

# Determine target platform specifics.
is_ios=false
is_android=false
ios_sdk=
ios_arch=
ios_triple=
android_abi=
android_api=
android_stl=${A11_ANDROID_STL:-c++_static}
android_ndk=${A11_ANDROID_NDK:-${ANDROID_NDK_HOME:-${ANDROID_NDK_ROOT:-}}}
openssl_target=
min_os=

case "${target}" in
  ios-arm64)
    is_ios=true
    ios_sdk=iphoneos
    ios_arch=arm64
    min_os=${A11_MOBILE_MIN_OS:-17.4}
    ios_triple="arm64-apple-ios${min_os}"
    openssl_target=ios64-xcrun
    ;;
  ios-sim-arm64)
    is_ios=true
    ios_sdk=iphonesimulator
    ios_arch=arm64
    min_os=${A11_MOBILE_MIN_OS:-17.4}
    ios_triple="arm64-apple-ios${min_os}-simulator"
    openssl_target=iossimulator-arm64-xcrun
    ;;
  android-arm64-v8a)
    is_android=true
    android_abi=arm64-v8a
    min_os=${A11_MOBILE_MIN_OS:-28}
    android_api="${min_os}"
    openssl_target=android-arm64
    ;;
  android-x86_64)
    is_android=true
    android_abi=x86_64
    min_os=${A11_MOBILE_MIN_OS:-28}
    android_api="${min_os}"
    openssl_target=android-x86_64
    ;;
  *)
    echo "Unsupported A11_MOBILE_TARGET: ${target}" >&2
    exit 2
    ;;
esac

if [[ "${is_ios}" == true ]]; then
  if [[ "${host_os}" != Darwin ]]; then
    echo "iOS dependency builds require a macOS host" >&2
    exit 2
  fi
  fiber_spinlock=${A11_FIBER_SPINLOCK:-BOOST_FIBERS_SPINLOCK_TTAS_ADAPTIVE_FUTEX}
  sdk_path=$(xcrun --sdk "${ios_sdk}" --show-sdk-path)
  xcode_dev=$(xcode-select -p)
  cc_bin=$(xcrun --sdk "${ios_sdk}" -f clang)
  cxx_bin=$(xcrun --sdk "${ios_sdk}" -f clang++)
  ar_bin=$(xcrun --sdk "${ios_sdk}" -f ar)
  ranlib_bin=$(xcrun --sdk "${ios_sdk}" -f ranlib)
  nm_bin=$(xcrun --sdk "${ios_sdk}" -f nm)
  if [[ "${ios_sdk}" == iphoneos ]]; then
    ios_min_flag="-miphoneos-version-min=${min_os}"
  else
    ios_min_flag="-mios-simulator-version-min=${min_os}"
  fi
  target_cflags="-target ${ios_triple} -isysroot ${sdk_path} ${ios_min_flag} -fPIC -fno-omit-frame-pointer"
  target_cxxflags="${target_cflags}"
  target_ldflags="-target ${ios_triple} -isysroot ${sdk_path} ${ios_min_flag}"
  cmake_toolchain_args=(
    -DCMAKE_SYSTEM_NAME=iOS
    -DCMAKE_OSX_SYSROOT="${sdk_path}"
    -DCMAKE_OSX_ARCHITECTURES="${ios_arch}"
    -DCMAKE_OSX_DEPLOYMENT_TARGET="${min_os}"
    -DCMAKE_FIND_ROOT_PATH="${prefix};${sdk_path}"
    -DCMAKE_FIND_ROOT_PATH_MODE_PROGRAM=NEVER
    -DCMAKE_FIND_ROOT_PATH_MODE_LIBRARY=ONLY
    -DCMAKE_FIND_ROOT_PATH_MODE_INCLUDE=ONLY
    -DCMAKE_FIND_ROOT_PATH_MODE_PACKAGE=ONLY
    -DCMAKE_C_FLAGS="-fPIC -fno-omit-frame-pointer"
    -DCMAKE_CXX_FLAGS="-fPIC -fno-omit-frame-pointer"
  )
  target_tag="ios-${ios_sdk}-${ios_arch}-${min_os}"
else
  if [[ -z "${android_ndk}" ]]; then
    if [[ -n "${ANDROID_HOME:-}" && -d "${ANDROID_HOME}/ndk" ]]; then
      android_ndk=$(ls -d "${ANDROID_HOME}"/ndk/* 2>/dev/null | sort -V | tail -n 1 || true)
    elif [[ -d "${HOME}/Library/Android/sdk/ndk" ]]; then
      android_ndk=$(ls -d "${HOME}/Library/Android/sdk"/ndk/* 2>/dev/null | sort -V | tail -n 1 || true)
    fi
  fi
  if [[ -z "${android_ndk}" || ! -d "${android_ndk}" ]]; then
    echo "Android NDK not found. Set A11_ANDROID_NDK or ANDROID_NDK_HOME." >&2
    exit 2
  fi
  fiber_spinlock=${A11_FIBER_SPINLOCK:-BOOST_FIBERS_SPINLOCK_TTAS}
  case "${host_os}:${host_arch}" in
    Darwin:*) ndk_host_tag=darwin-x86_64 ;;
    Linux:x86_64) ndk_host_tag=linux-x86_64 ;;
    *) echo "Unsupported Android NDK host: ${host_os} ${host_arch}" >&2; exit 2 ;;
  esac
  ndk_llvm="${android_ndk}/toolchains/llvm/prebuilt/${ndk_host_tag}"
  if [[ ! -d "${ndk_llvm}" ]]; then
    echo "NDK LLVM prebuilt directory missing: ${ndk_llvm}" >&2
    exit 2
  fi
  case "${android_abi}" in
    arm64-v8a)
      android_triple="aarch64-linux-android"
      ;;
    x86_64)
      android_triple="x86_64-linux-android"
      ;;
  esac
  cc_bin="${ndk_llvm}/bin/${android_triple}${android_api}-clang"
  cxx_bin="${ndk_llvm}/bin/${android_triple}${android_api}-clang++"
  ar_bin="${ndk_llvm}/bin/llvm-ar"
  ranlib_bin="${ndk_llvm}/bin/llvm-ranlib"
  nm_bin="${ndk_llvm}/bin/llvm-nm"
  target_cflags="-fPIC -fno-omit-frame-pointer"
  target_cxxflags="-fPIC -fno-omit-frame-pointer"
  target_ldflags="-Wl,-z,max-page-size=16384"
  cmake_toolchain_args=(
    -DCMAKE_TOOLCHAIN_FILE="${android_ndk}/build/cmake/android.toolchain.cmake"
    -DANDROID_ABI="${android_abi}"
    -DANDROID_PLATFORM="android-${android_api}"
    -DANDROID_STL="${android_stl}"
    -DANDROID_SUPPORT_FLEXIBLE_PAGE_SIZES=ON
    -DCMAKE_FIND_ROOT_PATH="${prefix}"
    -DCMAKE_FIND_ROOT_PATH_MODE_PACKAGE=BOTH
    -DCMAKE_C_FLAGS="-fPIC -fno-omit-frame-pointer"
    -DCMAKE_CXX_FLAGS="-fPIC -fno-omit-frame-pointer"
    -DCMAKE_SHARED_LINKER_FLAGS="-Wl,-z,max-page-size=16384"
    -DCMAKE_EXE_LINKER_FLAGS="-Wl,-z,max-page-size=16384"
  )
  ndk_ver=$(basename "${android_ndk}")
  target_tag="android-${android_abi}-api${android_api}-${android_stl}-${ndk_ver}"
fi

case "${fiber_spinlock}" in
  BOOST_FIBERS_SPINLOCK_TTAS_ADAPTIVE_FUTEX | BOOST_FIBERS_SPINLOCK_TTAS_FUTEX \
    | BOOST_FIBERS_SPINLOCK_TTAS) ;;
  *)
    echo "Unsupported A11_FIBER_SPINLOCK=${fiber_spinlock}" >&2
    exit 2
    ;;
esac

read -r boost_patch_sum _ < <(cksum "${script_dir}/patches/boost-fiber-macos-futex.patch")
spinlock_tag="-${fiber_spinlock}-p${boost_patch_sum}"

components=" ${A11_DEPS_COMPONENTS:-openssl curl boost json nghttp2 nghttp3 ngtcp2 hiredis uvw whisper zstd} "

component_stamp() {
  local component=$1
  local version
  local extra=
  case "${component}" in
    openssl) version=3.5.2 ;;
    curl) version=8.11.0 ;;
    boost) version=1.90.0; extra="${spinlock_tag}" ;;
    json) version=3.12.0 ;;
    nghttp2) version=1.69.0 ;;
    nghttp3) version=1.20.0 ;;
    ngtcp2) version=1.27.0 ;;
    hiredis) version=1.3.0 ;;
    uvw) version=3.4.0-libuv-1.48 ;;
    whisper) version=1.9.2 ;;
    zstd) version=1.5.7 ;;
    *) echo "Unknown mobile managed dependency: ${component}" >&2; return 2 ;;
  esac
  printf '%s' "${prefix}/.a11-mdep-${component}-${version}-${target_tag}${extra}"
}

needs_component() {
  [[ "${components}" == *" $1 "* && ! -f "$(component_stamp "$1")" ]]
}

finish_component() {
  rm -f "${prefix}"/.a11-relocated-*
  mkdir -p "${prefix}/share/licenses/a11"
  cp "$2" "${prefix}/share/licenses/a11/$1.txt"
  touch "$(component_stamp "$1")"
}

read -r relocation_checksum _ < <(cksum "${script_dir}/relocate_cmake_prefix.cmake")
relocation_stamp="${prefix}/.a11-relocated-${relocation_checksum}"

ready=true
for component in ${components}; do
  component_stamp "${component}" >/dev/null
  if needs_component "${component}" \
      || [[ ! -f "${prefix}/share/licenses/a11/${component}.txt" ]]; then
    ready=false
  fi
done
if [[ "${components}" == *" uvw "* \
      && ! -f "${prefix}/share/licenses/a11/libuv.txt" ]]; then
  ready=false
fi
if [[ "${ready}" == true && -f "${relocation_stamp}" ]]; then
  exit 0
fi

if [[ "${ready}" == false && "${A11_DEPS_NO_DOWNLOAD:-OFF}" == ON ]]; then
  echo "Missing mobile dependencies in ${prefix} for ${target_tag}." >&2
  exit 2
fi

mkdir -p "${prefix}" "${work}" "${archive_cache}"

download_and_extract() {
  local url=$1
  local archive=$2
  local cached="${archive_cache}/${archive}"
  local attempt
  if [[ ! -f "${cached}" ]]; then
    local tmp="${cached}.tmp.$$"
    for attempt in 1 2 3 4 5; do
      if curl --fail --location --retry 3 --connect-timeout 30 \
          --output "${tmp}" "${url}"; then
        mv -f "${tmp}" "${cached}"
        break
      fi
      rm -f "${tmp}"
      if [[ "${attempt}" -lt 5 ]]; then
        sleep "$((attempt * 5))"
      else
        echo "Failed to download ${url}" >&2
        return 1
      fi
    done
  fi
  if [[ ! -f "${work}/${archive}.extracted" ]]; then
    tar -xf "${cached}" -C "${work}"
    touch "${work}/${archive}.extracted"
  fi
}

# --- Boost 1.90.0 ------------------------------------------------------------
if needs_component boost; then
  download_and_extract \
    "https://archives.boost.io/release/1.90.0/source/boost_1_90_0.tar.bz2" \
    boost-1.90.0.tar.bz2
  (
    cd "${work}/boost_1_90_0"
    patch -f -R -p1 --dry-run \
      < "${script_dir}/patches/boost-fiber-macos-futex.patch" >/dev/null 2>&1 \
      || patch -f -p1 < "${script_dir}/patches/boost-fiber-macos-futex.patch"
    if [[ ! -x ./b2 ]]; then
      ./bootstrap.sh --prefix="${prefix}" \
        --with-libraries=atomic,chrono,container,context,date_time,fiber,filesystem,thread
    fi
    user_cfg="${work}/boost-user-config-${target}.jam"
    if [[ "${is_ios}" == true ]]; then
      cat > "${user_cfg}" <<EOF
using clang : ios
  : "${cxx_bin}"
  : <compileflags>"${target_cxxflags}"
    <linkflags>"${target_ldflags}"
    <archiver>"${ar_bin}"
    <ranlib>"${ranlib_bin}"
  ;
EOF
      boost_args=(
        toolset=clang-ios target-os=iphone
        architecture=arm address-model=64 abi=aapcs binary-format=mach-o
      )
    else
      cat > "${user_cfg}" <<EOF
using clang : android
  : "${cxx_bin}"
  : <compileflags>"${target_cxxflags}"
    <linkflags>"${target_ldflags}"
    <archiver>"${ar_bin}"
    <ranlib>"${ranlib_bin}"
  ;
EOF
      if [[ "${android_abi}" == arm64-v8a ]]; then
        boost_args=(
          toolset=clang-android target-os=android
          architecture=arm address-model=64 abi=aapcs binary-format=elf
        )
      else
        boost_args=(
          toolset=clang-android target-os=android
          architecture=x86 address-model=64 abi=sysv binary-format=elf
        )
      fi
    fi
    ./b2 --user-config="${user_cfg}" --prefix="${prefix}" \
      --build-dir="${work}/boost-build-${target}" \
      --with-atomic --with-chrono --with-container --with-context \
      --with-date_time --with-fiber --with-filesystem --with-thread \
      -j "${jobs}" "${boost_args[@]}" \
      "define=${fiber_spinlock}" cxxstd=20 variant=release \
      link=static runtime-link=shared threading=multi install

    # Verify Boost.Context assembled jump/make/ontop_fcontext for this target.
    ctx_lib="${prefix}/lib/libboost_context.a"
    for sym in jump_fcontext make_fcontext ontop_fcontext; do
      if ! "${nm_bin}" "${ctx_lib}" | grep -q "${sym}"; then
        echo "ERROR: ${ctx_lib} is missing ${sym} for ${target}" >&2
        exit 1
      fi
    done
  )
  finish_component boost "${work}/boost_1_90_0/LICENSE_1_0.txt"
fi

# --- OpenSSL 3.5.2 -----------------------------------------------------------
if needs_component openssl; then
  download_and_extract \
    "https://github.com/openssl/openssl/releases/download/openssl-3.5.2/openssl-3.5.2.tar.gz" \
    openssl-3.5.2.tar.gz
  rm -rf "${work}/openssl-build-${target}"
  mkdir -p "${work}/openssl-build-${target}"
  (
    cd "${work}/openssl-build-${target}"
    if [[ "${is_ios}" == true ]]; then
      if [[ "${ios_sdk}" == iphoneos ]]; then
        export CROSS_TOP="${xcode_dev}/Platforms/iPhoneOS.platform/Developer"
        export CROSS_SDK=$(basename "${sdk_path}")
        "${work}/openssl-3.5.2/Configure" ios64-xcrun \
          no-shared no-tests no-module no-apps no-docs \
          "${ios_min_flag}" -fno-omit-frame-pointer \
          --prefix="${prefix}" --libdir=lib
      else
        # OpenSSL 3.5's iossimulator-xcrun defaults to x86_64; configure explicit
        # arm64 simulator target with Darwin arm64 assembly disabled for clean sim.
        CC="${cc_bin}" AR="${ar_bin}" RANLIB="${ranlib_bin}" \
        CFLAGS="-target ${ios_triple} -isysroot ${sdk_path} ${ios_min_flag} -fPIC -fno-omit-frame-pointer" \
        LDFLAGS="-target ${ios_triple} -isysroot ${sdk_path} ${ios_min_flag}" \
        "${work}/openssl-3.5.2/Configure" darwin64-arm64-cc \
          no-shared no-tests no-module no-apps no-docs \
          --prefix="${prefix}" --libdir=lib
      fi
    else
      export ANDROID_NDK_ROOT="${android_ndk}"
      export PATH="${ndk_llvm}/bin:${PATH}"
      "${work}/openssl-3.5.2/Configure" "${openssl_target}" \
        "-D__ANDROID_API__=${android_api}" \
        no-shared no-tests no-module no-apps no-docs \
        -fno-omit-frame-pointer \
        --prefix="${prefix}" --libdir=lib
    fi
    make -j "${jobs}" build_libs
    make install_dev
  )
  finish_component openssl "${work}/openssl-3.5.2/LICENSE.txt"
fi

# --- zstd 1.5.7 --------------------------------------------------------------
if needs_component zstd; then
  download_and_extract \
    "https://github.com/facebook/zstd/releases/download/v1.5.7/zstd-1.5.7.tar.gz" \
    zstd-1.5.7.tar.gz
  cmake -S "${work}/zstd-1.5.7/build/cmake" -B "${work}/zstd-build-${target}" \
    -G Ninja -DCMAKE_BUILD_TYPE=Release \
    -DZSTD_BUILD_STATIC=ON -DZSTD_BUILD_SHARED=OFF \
    -DZSTD_BUILD_PROGRAMS=OFF -DZSTD_BUILD_TESTS=OFF \
    -DZSTD_BUILD_CONTRIB=OFF -DZSTD_LEGACY_SUPPORT=OFF \
    -DCMAKE_POSITION_INDEPENDENT_CODE=ON \
    -DCMAKE_INSTALL_PREFIX="${prefix}" -DCMAKE_INSTALL_LIBDIR=lib \
    "${cmake_toolchain_args[@]}"
  cmake --build "${work}/zstd-build-${target}" --target install -j "${jobs}"
  finish_component zstd "${work}/zstd-1.5.7/LICENSE"
fi

# --- curl 8.11.0 -------------------------------------------------------------
if needs_component curl; then
  download_and_extract \
    "https://github.com/curl/curl/releases/download/curl-8_11_0/curl-8.11.0.tar.gz" \
    curl-8.11.0.tar.gz
  rm -rf "${work}/curl-build-${target}"
  cmake -S "${work}/curl-8.11.0" -B "${work}/curl-build-${target}" \
    -G Ninja -DBUILD_SHARED_LIBS=OFF -DBUILD_CURL_EXE=OFF \
    -DBUILD_TESTING=OFF -DCURL_USE_OPENSSL=ON \
    -DHAVE__FSEEKI64=0 -DHAVE_FSEEKO=1 \
    -DOPENSSL_ROOT_DIR="${prefix}" \
    -DOPENSSL_INCLUDE_DIR="${prefix}/include" \
    -DOPENSSL_SSL_LIBRARY="${prefix}/lib/libssl.a" \
    -DOPENSSL_CRYPTO_LIBRARY="${prefix}/lib/libcrypto.a" \
    -DCURL_ZLIB=OFF -DCURL_BROTLI=OFF \
    -DCURL_ZSTD=OFF -DUSE_NGHTTP2=OFF -DUSE_LIBIDN2=OFF \
    -DCURL_USE_LIBPSL=OFF -DCURL_USE_LIBSSH2=OFF -DCURL_DISABLE_LDAP=ON \
    -DCURL_DISABLE_LDAPS=ON -DBUILD_LIBCURL_DOCS=OFF -DBUILD_MISC_DOCS=OFF \
    -DENABLE_CURL_MANUAL=OFF -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_POSITION_INDEPENDENT_CODE=ON \
    -DCMAKE_INSTALL_PREFIX="${prefix}" -DCMAKE_INSTALL_LIBDIR=lib \
    "${cmake_toolchain_args[@]}"
  cmake --build "${work}/curl-build-${target}" --target install -j "${jobs}"
  finish_component curl "${work}/curl-8.11.0/COPYING"
fi

# --- nlohmann_json 3.12.0 ----------------------------------------------------
if needs_component json; then
  download_and_extract \
    "https://github.com/nlohmann/json/archive/refs/tags/v3.12.0.tar.gz" \
    nlohmann-json-3.12.0.tar.gz
  cmake -S "${work}/json-3.12.0" -B "${work}/json-build-${target}" \
    -G Ninja -DJSON_BuildTests=OFF -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_INSTALL_PREFIX="${prefix}" -DCMAKE_INSTALL_LIBDIR=lib \
    "${cmake_toolchain_args[@]}"
  cmake --build "${work}/json-build-${target}" --target install -j "${jobs}"
  finish_component json "${work}/json-3.12.0/LICENSE.MIT"
fi

# --- nghttp2 1.69.0 ----------------------------------------------------------
if needs_component nghttp2; then
  download_and_extract \
    "https://github.com/nghttp2/nghttp2/archive/refs/tags/v1.69.0.tar.gz" \
    nghttp2-1.69.0.tar.gz
  cmake -S "${work}/nghttp2-1.69.0" -B "${work}/nghttp2-build-${target}" \
    -G Ninja -DENABLE_LIB_ONLY=ON -DBUILD_SHARED_LIBS=OFF \
    -DBUILD_STATIC_LIBS=ON -DBUILD_TESTING=OFF -DENABLE_WERROR=OFF \
    -DCMAKE_BUILD_TYPE=Release -DCMAKE_POSITION_INDEPENDENT_CODE=ON \
    -DCMAKE_INSTALL_PREFIX="${prefix}" -DCMAKE_INSTALL_LIBDIR=lib \
    "${cmake_toolchain_args[@]}"
  cmake --build "${work}/nghttp2-build-${target}" --target install -j "${jobs}"
  finish_component nghttp2 "${work}/nghttp2-1.69.0/COPYING"
fi

# --- nghttp3 1.20.0 ----------------------------------------------------------
if needs_component nghttp3; then
  download_and_extract \
    "https://github.com/ngtcp2/nghttp3/releases/download/v1.20.0/nghttp3-1.20.0.tar.xz" \
    nghttp3-1.20.0.tar.xz
  cmake -S "${work}/nghttp3-1.20.0" -B "${work}/nghttp3-build-${target}" \
    -G Ninja -DENABLE_LIB_ONLY=ON -DENABLE_STATIC_LIB=ON \
    -DENABLE_SHARED_LIB=OFF -DBUILD_TESTING=OFF \
    -DCMAKE_BUILD_TYPE=Release -DCMAKE_POSITION_INDEPENDENT_CODE=ON \
    -DCMAKE_INSTALL_PREFIX="${prefix}" -DCMAKE_INSTALL_LIBDIR=lib \
    "${cmake_toolchain_args[@]}"
  cmake --build "${work}/nghttp3-build-${target}" --target install -j "${jobs}"
  finish_component nghttp3 "${work}/nghttp3-1.20.0/COPYING"
fi

# --- ngtcp2 1.27.0 -----------------------------------------------------------
if needs_component ngtcp2; then
  download_and_extract \
    "https://github.com/ngtcp2/ngtcp2/releases/download/v1.27.0/ngtcp2-1.27.0.tar.xz" \
    ngtcp2-1.27.0.tar.xz
  cmake -S "${work}/ngtcp2-1.27.0" -B "${work}/ngtcp2-build-${target}" \
    -G Ninja -DENABLE_LIB_ONLY=ON -DENABLE_STATIC_LIB=ON \
    -DENABLE_SHARED_LIB=OFF -DBUILD_TESTING=OFF -DENABLE_OPENSSL=ON \
    -DOPENSSL_USE_STATIC_LIBS=ON -DOPENSSL_ROOT_DIR="${prefix}" \
    -DOPENSSL_INCLUDE_DIR="${prefix}/include" \
    -DOPENSSL_SSL_LIBRARY="${prefix}/lib/libssl.a" \
    -DOPENSSL_CRYPTO_LIBRARY="${prefix}/lib/libcrypto.a" \
    -DCMAKE_BUILD_TYPE=Release -DCMAKE_POSITION_INDEPENDENT_CODE=ON \
    -DCMAKE_INSTALL_PREFIX="${prefix}" -DCMAKE_INSTALL_LIBDIR=lib \
    "${cmake_toolchain_args[@]}"
  cmake --build "${work}/ngtcp2-build-${target}" --target install -j "${jobs}"
  finish_component ngtcp2 "${work}/ngtcp2-1.27.0/COPYING"
fi

# --- hiredis 1.3.0 -----------------------------------------------------------
if needs_component hiredis; then
  download_and_extract \
    "https://github.com/redis/hiredis/archive/refs/tags/v1.3.0.tar.gz" \
    hiredis-1.3.0.tar.gz
  cmake -S "${work}/hiredis-1.3.0" -B "${work}/hiredis-build-${target}" \
    -G Ninja -DBUILD_SHARED_LIBS=OFF -DDISABLE_TESTS=ON \
    -DENABLE_SSL=OFF -DENABLE_SSL_TESTS=OFF -DENABLE_ASYNC_TESTS=OFF \
    -DENABLE_EXAMPLES=OFF -DENABLE_NUGET=OFF \
    -DCMAKE_BUILD_TYPE=Release -DCMAKE_POSITION_INDEPENDENT_CODE=ON \
    -DCMAKE_INSTALL_PREFIX="${prefix}" -DCMAKE_INSTALL_LIBDIR=lib \
    "${cmake_toolchain_args[@]}"
  cmake --build "${work}/hiredis-build-${target}" --target install -j "${jobs}"
  finish_component hiredis "${work}/hiredis-1.3.0/COPYING"
fi

# --- uvw 3.4.0 + libuv 1.48 --------------------------------------------------
if needs_component uvw; then
  download_and_extract \
    "https://github.com/skypjack/uvw/archive/refs/tags/v3.4.0_libuv_v1.48.tar.gz" \
    uvw-3.4.0-libuv-1.48.tar.gz
  cmake -S "${work}/uvw-3.4.0_libuv_v1.48" -B "${work}/uvw-build-${target}" \
    -G Ninja -DBUILD_UVW_LIBS=ON -DBUILD_UVW_SHARED_LIB=OFF \
    -DFETCH_LIBUV=ON -DUSE_LIBCPP=OFF -DBUILD_TESTING=OFF \
    -DLIBUV_BUILD_TESTS=OFF -DLIBUV_BUILD_BENCH=OFF \
    -DCMAKE_BUILD_TYPE=Release -DCMAKE_POSITION_INDEPENDENT_CODE=ON \
    -DCMAKE_INSTALL_PREFIX="${prefix}" -DCMAKE_INSTALL_LIBDIR=lib \
    "${cmake_toolchain_args[@]}"
  cmake --build "${work}/uvw-build-${target}" --target install -j "${jobs}"
  uv_bundled_include="${prefix}/include/uvw/uv/include"
  if [[ -f "${uv_bundled_include}/uv.h" ]]; then
    cp -R "${uv_bundled_include}/." "${prefix}/include/"
  fi
  if [[ -f "${work}/uvw-build-${target}/_deps/libuv-src/LICENSE" ]]; then
    mkdir -p "${prefix}/share/licenses/a11"
    cp "${work}/uvw-build-${target}/_deps/libuv-src/LICENSE" \
      "${prefix}/share/licenses/a11/libuv.txt"
  fi
  finish_component uvw "${work}/uvw-3.4.0_libuv_v1.48/LICENSE"
fi

# --- whisper.cpp 1.9.2 (CPU backend) -----------------------------------------
if needs_component whisper; then
  download_and_extract \
    "https://github.com/ggml-org/whisper.cpp/archive/refs/tags/v1.9.2.tar.gz" \
    whisper-1.9.2.tar.gz
  cmake -S "${work}/whisper.cpp-1.9.2" -B "${work}/whisper-build-${target}" \
    -G Ninja -DBUILD_SHARED_LIBS=OFF -DWHISPER_BUILD_TESTS=OFF \
    -DWHISPER_BUILD_EXAMPLES=OFF -DWHISPER_BUILD_SERVER=OFF \
    -DWHISPER_CURL=OFF -DWHISPER_COREML=OFF -DWHISPER_OPENVINO=OFF \
    -DGGML_BUILD_TESTS=OFF -DGGML_BUILD_EXAMPLES=OFF -DGGML_NATIVE=OFF \
    -DGGML_OPENMP=OFF -DGGML_BACKEND_DL=OFF -DGGML_CCACHE=OFF \
    -DGGML_CPU=ON -DGGML_BLAS=OFF -DGGML_METAL=OFF -DGGML_ACCELERATE=OFF \
    -DCMAKE_POLICY_VERSION_MINIMUM=3.5 -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_POSITION_INDEPENDENT_CODE=ON \
    -DCMAKE_INSTALL_PREFIX="${prefix}" -DCMAKE_INSTALL_LIBDIR=lib \
    "${cmake_toolchain_args[@]}"
  cmake --build "${work}/whisper-build-${target}" --target install -j "${jobs}"
  finish_component whisper "${work}/whisper.cpp-1.9.2/LICENSE"
fi

cmake -DA11_RELOCATE_PREFIX="${prefix}" \
  -P "${script_dir}/relocate_cmake_prefix.cmake"
touch "${relocation_stamp}"
