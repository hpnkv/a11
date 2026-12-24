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

set -euo pipefail

script_dir=$(cd "$(dirname "$0")" && pwd)
prefix=${A11_DEPS_PREFIX:?A11_DEPS_PREFIX must name an installation prefix}
if [[ "${A11_DEPS_LOCKED:-}" != 1 ]]; then
  exec cmake -DA11_DEPS_PREFIX="${prefix}" \
    -P "${script_dir}/bootstrap_deps.cmake"
fi
arch=${A11_WHEEL_ARCH:-$(uname -m)}
host_os=$(uname -s)
deployment_tag=
if [[ "${host_os}" == Darwin ]]; then
  # 14.4 is the minimum for os_sync_wait_on_address, which the Boost.Fiber futex
  # spinlock (selected below) relies on. Lowering it disables futex on macOS.
  export MACOSX_DEPLOYMENT_TARGET=${MACOSX_DEPLOYMENT_TARGET:-14.4}
  deployment_tag="-macos-${MACOSX_DEPLOYMENT_TARGET}"
fi

# Boost.Fiber spinlock policy. The default is per-platform and must match
# cpp/CMakeLists.txt's, which picks the same way: the adaptive TTAS futex spinlock
# on macOS, and the plain TTAS one on Linux, where never sleeping measures better
# by 3-8% on the server benchmark (bench/PERF_PLAN.md). BOOST_FIBERS_SPINLOCK_TTAS
# is not a macro Boost knows -- plain TTAS is its `else` branch -- so passing it
# selects nothing on either side, which is the point: both sides pass the same
# unrecognised macro and land on the same type.
#
# The same value MUST be used when compiling A11, because Boost.Fiber selects the
# spinlock in headers -- a mismatch changes boost::fibers::mutex's layout across
# the deps library and the extension.
if [[ "${host_os}" == Darwin ]]; then
  fiber_spinlock=${A11_FIBER_SPINLOCK:-BOOST_FIBERS_SPINLOCK_TTAS_ADAPTIVE_FUTEX}
else
  fiber_spinlock=${A11_FIBER_SPINLOCK:-BOOST_FIBERS_SPINLOCK_TTAS}
fi
case "${fiber_spinlock}" in
  BOOST_FIBERS_SPINLOCK_TTAS_ADAPTIVE_FUTEX | BOOST_FIBERS_SPINLOCK_TTAS_FUTEX \
    | BOOST_FIBERS_SPINLOCK_TTAS) ;;
  *)
    echo "A11_FIBER_SPINLOCK must be BOOST_FIBERS_SPINLOCK_TTAS_ADAPTIVE_FUTEX," \
         "BOOST_FIBERS_SPINLOCK_TTAS_FUTEX or BOOST_FIBERS_SPINLOCK_TTAS" \
         "(got '${fiber_spinlock}')" >&2
    exit 2
    ;;
esac

# The spinlock macro changes the build on every platform (cpp/CMakeLists.txt
# applies it unconditionally), so it is part of the cache key everywhere.
# Folding it into the stamp -- like the deployment target -- means switching
# A11_FIBER_SPINLOCK rebuilds Boost against the new spinlock instead of
# silently reusing a prefix whose boost::fibers::mutex layout no longer matches
# the extension. It was previously keyed on macOS only, which is why the Linux
# prefixes that predate this need one forced rebuild.
spinlock_tag="-${fiber_spinlock}"

sanitize_tag=
if [[ -n "${A11_DEPS_SANITIZE:-}" ]]; then
  sanitize_tag="-sanitize-${A11_DEPS_SANITIZE//[^a-zA-Z0-9]/}"
fi
# v12 adds mimalloc to the prefix; v13 pins its libdir to lib, which the Linux
# prefixes that predate it need a rebuild for -- they carry mimalloc under lib64,
# where its package config cannot find its own object file.
stamp="${prefix}/.a11-wheel-deps-v13-${arch}${deployment_tag}${spinlock_tag}${sanitize_tag}"
legacy_prefix=false
if [[ -f "${stamp}" && ! -f "${prefix}/.a11-dep-stamps-v1" ]]; then
  legacy_prefix=true
fi

components=" ${A11_DEPS_COMPONENTS:-openssl curl boost mimalloc json nghttp2 nghttp3 ngtcp2 hiredis uvw alsa portaudio whisper} "
component_stamp() {
  local component=$1
  local version
  local extra=
  case "${component}" in
    openssl) version=3.5.2 ;;
    curl) version=8.11.0 ;;
    boost) version=1.90.0; extra="${spinlock_tag}${sanitize_tag}" ;;
    mimalloc) version=2.1.7 ;;
    json) version=3.12.0 ;;
    nghttp2) version=1.69.0 ;;
    nghttp3) version=1.20.0 ;;
    ngtcp2) version=1.27.0 ;;
    hiredis) version=1.3.0 ;;
    uvw) version=3.4.0-libuv-1.48 ;;
    alsa) version=1.2.14 ;;
    portaudio) version=19.7.0 ;;
    whisper) version=1.9.2 ;;
    *) echo "Unknown managed dependency: ${component}" >&2; return 2 ;;
  esac
  printf '%s' "${prefix}/.a11-dep-${component}-${version}-${arch}${deployment_tag}${extra}"
}
needs_component() {
  [[ "${legacy_prefix}" == false && "${components}" == *" $1 "* \
     && ! -f "$(component_stamp "$1")" ]]
}
finish_component() {
  rm -f "${prefix}"/.a11-relocated-*
  mkdir -p "${prefix}/share/licenses/a11"
  cp "$2" "${prefix}/share/licenses/a11/$1.txt"
  touch "$(component_stamp "$1")"
}
if [[ "${legacy_prefix}" == true ]]; then
  for component in openssl curl boost mimalloc json nghttp2 hiredis uvw \
      alsa portaudio whisper; do
    touch "$(component_stamp "${component}")"
  done
  touch "${prefix}/.a11-dep-stamps-v1"
  legacy_prefix=false
fi
read -r relocation_checksum _ < <(cksum "${script_dir}/relocate_cmake_prefix.cmake")
relocation_stamp="${prefix}/.a11-relocated-${relocation_checksum}"
ready=true
for component in ${components}; do
  component_stamp "${component}" > /dev/null
  if [[ "${component}" == alsa && "${host_os}" != Linux ]]; then
    continue
  fi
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
  echo "Missing managed dependencies or licences in ${prefix}." >&2
  echo "Prepopulate A11_DEPS_PREFIX or enable A11_FETCH_MISSING_DEPS." >&2
  exit 2
fi

jobs=${A11_DEPS_JOBS:-${CMAKE_BUILD_PARALLEL_LEVEL:-8}}
work=${A11_DEPS_BUILD_DIR:-"${prefix}/.a11-build"}
mkdir -p "${prefix}" "${work}"

download_and_extract() {
  local url=$1
  local archive=$2
  local attempt
  local cached_url=
  if [[ -f "${work}/${archive}.url" ]]; then
    cached_url=$(cat "${work}/${archive}.url")
  fi
  if [[ "${cached_url}" == "${url}" && -f "${work}/${archive}.extracted" ]]; then
    return 0
  fi
  for attempt in 1 2 3 4 5; do
    if curl --fail --location --retry 3 --connect-timeout 30 \
        --output "${work}/${archive}.tmp" "${url}"; then
      mv "${work}/${archive}.tmp" "${work}/${archive}"
      tar -xf "${work}/${archive}" -C "${work}"
      printf '%s' "${url}" > "${work}/${archive}.url"
      touch "${work}/${archive}.extracted"
      return 0
    fi
    if [[ "${attempt}" -lt 5 ]]; then
      echo "download of ${url} failed; retrying in $((attempt * 5))s" >&2
      sleep "$((attempt * 5))"
    fi
  done
  echo "giving up on ${url} after 5 attempts" >&2
  return 1
}

# These arrays stay empty on some hosts (no arch flags on Linux, no ALSA on
# macOS). Expand them as ${arr[@]+"${arr[@]}"} rather than "${arr[@]}": the
# bash 3.2 that macOS ships treats an empty array as unbound under `set -u`.
cmake_arch_args=()
boost_arch_args=()
openssl_target=
case "${host_os}:${arch}" in
  Darwin:x86_64|Darwin:amd64)
    cmake_arch_args=(-DCMAKE_OSX_ARCHITECTURES=x86_64
                     -DCMAKE_OSX_DEPLOYMENT_TARGET="${MACOSX_DEPLOYMENT_TARGET}")
    # Pin every property Boost.Context keys its assembly sources on
    # (architecture/address-model/abi/binary-format). Passing only
    # architecture=x86 lets b2 inherit the host's abi -- aapcs on an Apple
    # silicon runner -- and the impossible x86+aapcs pair makes Boost.Context
    # silently skip its jump/make/ontop_fcontext assembly, yielding a
    # libboost_context.a that link-fails at dlopen (missing _jump_fcontext).
    boost_arch_args=(toolset=clang target-os=darwin
                     architecture=x86 address-model=64 abi=sysv
                     binary-format=mach-o
                     "define=${fiber_spinlock}"
                     'cxxflags=-arch x86_64' 'linkflags=-arch x86_64')
    openssl_target=darwin64-x86_64-cc
    ;;
  Darwin:arm64|Darwin:aarch64)
    cmake_arch_args=(-DCMAKE_OSX_ARCHITECTURES=arm64
                     -DCMAKE_OSX_DEPLOYMENT_TARGET="${MACOSX_DEPLOYMENT_TARGET}")
    boost_arch_args=(toolset=clang target-os=darwin
                     architecture=arm address-model=64 abi=aapcs
                     binary-format=mach-o
                     "define=${fiber_spinlock}"
                     'cxxflags=-arch arm64' 'linkflags=-arch arm64')
    openssl_target=darwin64-arm64-cc
    ;;
  Linux:x86_64|Linux:amd64)
    boost_arch_args=(toolset=gcc target-os=linux
                     architecture=x86 address-model=64 abi=sysv
                     binary-format=elf
                     "define=${fiber_spinlock}"
                     cxxflags=-fPIC cflags=-fPIC)
    openssl_target=linux-x86_64
    ;;
  Linux:aarch64|Linux:arm64)
    boost_arch_args=(toolset=gcc target-os=linux
                     architecture=arm address-model=64 abi=aapcs
                     binary-format=elf
                     "define=${fiber_spinlock}"
                     cxxflags=-fPIC cflags=-fPIC)
    openssl_target=linux-aarch64
    ;;
  *)
    echo "Unsupported wheel dependency target: ${host_os} ${arch}" >&2
    exit 2
    ;;
esac

cmake_arch_args+=(-DFETCHCONTENT_UPDATES_DISCONNECTED=ON)

# Opt-in sanitizer support for the prefix's Boost. Set A11_DEPS_SANITIZE=address
# (into a *separate* A11_DEPS_PREFIX from your normal one) to build Boost.Context
# with BOOST_USE_ASAN, which emits __sanitizer_start/finish_switch_fiber around
# fiber stack switches. Without it, ASan treats every write to a boost.context
# fiber stack (a malloc'd block) as a heap-buffer-overflow and nested-aborts its
# own report, making ASan useless on A11's fiber-heavy paths. The switch symbols
# resolve from the ASan runtime the extension is preloaded with, so Boost itself
# need not be compiled with -fsanitize=address.
case "${A11_DEPS_SANITIZE:-}" in
  *address*|*undefined*)
    echo "A11_DEPS_SANITIZE=${A11_DEPS_SANITIZE}: building Boost with BOOST_USE_ASAN" >&2
    boost_arch_args+=(define=BOOST_USE_ASAN)
    ;;
esac

install_linux_package() {
  local package=$1
  if command -v dnf >/dev/null 2>&1; then
    dnf install -y "${package}"
  elif command -v yum >/dev/null 2>&1; then
    yum install -y "${package}"
  else
    echo "${package} is missing and no dnf/yum is available to install it" >&2
    exit 1
  fi
}

if [[ "${host_os}" == Linux && "${ready}" == false ]]; then
  # manylinux_2_28's perl-interpreter package omits core modules like
  # IPC::Cmd that OpenSSL's Configure requires; the full "perl" metapackage
  # isn't installed by default the way it was on older manylinux images.
  if ! perl -MIPC::Cmd -e 1 >/dev/null 2>&1; then
    install_linux_package perl-IPC-Cmd
  fi
  # The nlohmann-json, nghttp2, and uvw builds below select Ninja explicitly,
  # but manylinux_2_28 doesn't ship it by default.
  if ! command -v ninja >/dev/null 2>&1; then
    install_linux_package ninja-build
  fi
fi

if needs_component openssl; then
download_and_extract \
  "https://github.com/openssl/openssl/releases/download/openssl-3.5.2/openssl-3.5.2.tar.gz" \
  openssl.tar.gz
(
  cd "${work}/openssl-3.5.2"
  ./Configure "${openssl_target}" no-shared no-tests no-module \
    --prefix="${prefix}" --libdir=lib
  make -j "${jobs}"
  make install_sw
)
finish_component openssl "${work}/openssl-3.5.2/LICENSE.txt"
fi

if needs_component curl; then
# libcurl backs the native OTLP/HTTP span exporter. Built static against the
# OpenSSL above, with optional protocols disabled, so the wheel gains no new
# dynamic dependency (verified by scripts/audit_wheel.py). HTTP/1.1 is
# sufficient for OTLP-compatible endpoints such as Langfuse.
download_and_extract \
  "https://github.com/curl/curl/releases/download/curl-8_11_0/curl-8.11.0.tar.gz" \
  curl.tar.gz
cmake -S "${work}/curl-8.11.0" -B "${work}/curl-build" \
  -G Ninja -DBUILD_SHARED_LIBS=OFF -DBUILD_CURL_EXE=OFF \
  -DBUILD_TESTING=OFF -DCURL_USE_OPENSSL=ON \
  -DOPENSSL_ROOT_DIR="${prefix}" \
  ${A11_DEPS_OPENSSL_INCLUDE:+-DOPENSSL_INCLUDE_DIR="${A11_DEPS_OPENSSL_INCLUDE}"} \
  ${A11_DEPS_OPENSSL_SSL:+-DOPENSSL_SSL_LIBRARY="${A11_DEPS_OPENSSL_SSL}"} \
  ${A11_DEPS_OPENSSL_CRYPTO:+-DOPENSSL_CRYPTO_LIBRARY="${A11_DEPS_OPENSSL_CRYPTO}"} \
  -DCURL_ZLIB=OFF -DCURL_BROTLI=OFF \
  -DCURL_ZSTD=OFF -DUSE_NGHTTP2=OFF -DUSE_LIBIDN2=OFF \
  -DCURL_USE_LIBPSL=OFF -DCURL_USE_LIBSSH2=OFF -DCURL_DISABLE_LDAP=ON \
  -DCURL_DISABLE_LDAPS=ON -DBUILD_LIBCURL_DOCS=OFF -DBUILD_MISC_DOCS=OFF \
  -DENABLE_CURL_MANUAL=OFF -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_POSITION_INDEPENDENT_CODE=ON \
  -DCMAKE_INSTALL_PREFIX="${prefix}" -DCMAKE_INSTALL_LIBDIR=lib \
  ${cmake_arch_args[@]+"${cmake_arch_args[@]}"}
cmake --build "${work}/curl-build" --target install -j "${jobs}"
finish_component curl "${work}/curl-8.11.0/COPYING"
fi

if needs_component boost; then
download_and_extract \
  "https://archives.boost.io/release/1.90.0/source/boost_1_90_0.tar.bz2" \
  boost.tar.bz2
(
  cd "${work}/boost_1_90_0"
  # Backport Boost.Fiber's macOS futex fast path (os_sync_wait_on_address). The
  # added code is guarded by BOOST_OS_MACOS and a >=14.4 deployment target, so
  # applying it on every platform is harmless. Fail loudly if it no longer
  # applies (e.g. after a Boost bump) rather than silently building without it.
  patch -f -R -p1 --dry-run \
    < "${script_dir}/patches/boost-fiber-macos-futex.patch" > /dev/null 2>&1 \
    || patch -f -p1 < "${script_dir}/patches/boost-fiber-macos-futex.patch"
  ./bootstrap.sh --prefix="${prefix}" \
    --with-libraries=atomic,chrono,container,context,date_time,fiber,filesystem,thread
  ./b2 -j "${jobs}" "${boost_arch_args[@]}" cxxstd=20 variant=release \
    link=static runtime-link=shared threading=multi install
)
finish_component boost "${work}/boost_1_90_0/LICENSE_1_0.txt"
fi

if needs_component mimalloc; then
# mimalloc replaces the C library's malloc in A11's native executables, which is
# worth ~+25% throughput on the server benchmark (bench/PERF_PLAN.md).
#
# Three builds, for three jobs. cpp/CMakeLists.txt links the standalone
# **object** into the executables -- an archive member is only pulled in to
# satisfy an undefined symbol and `malloc` never is, so linking the archive
# would leave the override quietly switched off. The **archive** is what
# a11_require_static_target checks. The **shared** library is what the wheel
# carries for preloading into a Python process, which is the only safe way to
# give the extension the same win; see a11/allocator.py.
#
# MI_OVERRIDE stays on (its default) as that is what makes any of them define
# malloc/free at all.
download_and_extract \
  "https://github.com/microsoft/mimalloc/archive/refs/tags/v2.1.7.tar.gz" \
  mimalloc.tar.gz
# CMAKE_INSTALL_LIBDIR=lib like every other dep here, and for one extra reason:
# mimalloc's own package config derives MIMALLOC_OBJECT_DIR by string-replacing
# the literal "/lib/cmake/" in its install location. On a non-Debian 64-bit Linux
# -- which manylinux_2_28 is -- GNUInstallDirs would default the libdir to lib64,
# that replace would not match, and MIMALLOC_OBJECT_DIR would come out as the
# cmake directory itself, so cpp/CMakeLists.txt would look for mimalloc.o beside
# the config instead of in lib64/mimalloc-2.1 and fail configure.
cmake -S "${work}/mimalloc-2.1.7" -B "${work}/mimalloc-build" \
  -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_INSTALL_PREFIX="${prefix}" -DCMAKE_INSTALL_LIBDIR=lib \
  -DMI_BUILD_TESTS=OFF -DMI_BUILD_SHARED=ON \
  -DMI_BUILD_STATIC=ON -DMI_BUILD_OBJECT=ON \
  ${cmake_arch_args[@]+"${cmake_arch_args[@]}"}
cmake --build "${work}/mimalloc-build" --target install -j "${jobs}"
finish_component mimalloc "${work}/mimalloc-2.1.7/LICENSE"
fi

if needs_component json; then
download_and_extract \
  "https://github.com/nlohmann/json/archive/refs/tags/v3.12.0.tar.gz" \
  nlohmann-json.tar.gz
cmake -S "${work}/json-3.12.0" -B "${work}/json-build" \
  -G Ninja -DJSON_BuildTests=OFF -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_INSTALL_PREFIX="${prefix}" ${cmake_arch_args[@]+"${cmake_arch_args[@]}"}
cmake --build "${work}/json-build" --target install -j "${jobs}"
finish_component json "${work}/json-3.12.0/LICENSE.MIT"
fi

if needs_component nghttp2; then
download_and_extract \
  "https://github.com/nghttp2/nghttp2/archive/refs/tags/v1.69.0.tar.gz" \
  nghttp2.tar.gz
cmake -S "${work}/nghttp2-1.69.0" -B "${work}/nghttp2-build" \
  -G Ninja -DENABLE_LIB_ONLY=ON -DBUILD_SHARED_LIBS=OFF \
  -DBUILD_STATIC_LIBS=ON -DBUILD_TESTING=OFF -DENABLE_WERROR=OFF \
  -DCMAKE_BUILD_TYPE=Release -DCMAKE_POSITION_INDEPENDENT_CODE=ON \
  -DCMAKE_INSTALL_PREFIX="${prefix}" -DCMAKE_INSTALL_LIBDIR=lib \
  ${cmake_arch_args[@]+"${cmake_arch_args[@]}"}
cmake --build "${work}/nghttp2-build" --target install -j "${jobs}"
finish_component nghttp2 "${work}/nghttp2-1.69.0/COPYING"
fi

if needs_component nghttp3; then
download_and_extract \
  "https://github.com/ngtcp2/nghttp3/releases/download/v1.20.0/nghttp3-1.20.0.tar.xz" \
  nghttp3.tar.xz
cmake -S "${work}/nghttp3-1.20.0" -B "${work}/nghttp3-build" \
  -G Ninja -DENABLE_LIB_ONLY=ON -DENABLE_STATIC_LIB=ON \
  -DENABLE_SHARED_LIB=OFF -DBUILD_TESTING=OFF  \
  -DCMAKE_BUILD_TYPE=Release -DCMAKE_POSITION_INDEPENDENT_CODE=ON \
  -DCMAKE_INSTALL_PREFIX="${prefix}" -DCMAKE_INSTALL_LIBDIR=lib \
  ${cmake_arch_args[@]+"${cmake_arch_args[@]}"}
cmake --build "${work}/nghttp3-build" --target install -j "${jobs}"
finish_component nghttp3 "${work}/nghttp3-1.20.0/COPYING"
fi

if needs_component ngtcp2; then
download_and_extract \
  "https://github.com/ngtcp2/ngtcp2/releases/download/v1.27.0/ngtcp2-1.27.0.tar.xz" \
  ngtcp2.tar.xz
cmake -S "${work}/ngtcp2-1.27.0" -B "${work}/ngtcp2-build" \
  -G Ninja -DENABLE_LIB_ONLY=ON -DENABLE_STATIC_LIB=ON \
  -DENABLE_SHARED_LIB=OFF -DBUILD_TESTING=OFF -DENABLE_OPENSSL=ON \
  -DOPENSSL_USE_STATIC_LIBS=ON -DOPENSSL_ROOT_DIR="${prefix}" \
  ${A11_DEPS_OPENSSL_INCLUDE:+-DOPENSSL_INCLUDE_DIR="${A11_DEPS_OPENSSL_INCLUDE}"} \
  ${A11_DEPS_OPENSSL_SSL:+-DOPENSSL_SSL_LIBRARY="${A11_DEPS_OPENSSL_SSL}"} \
  ${A11_DEPS_OPENSSL_CRYPTO:+-DOPENSSL_CRYPTO_LIBRARY="${A11_DEPS_OPENSSL_CRYPTO}"} \
  -DCMAKE_BUILD_TYPE=Release -DCMAKE_POSITION_INDEPENDENT_CODE=ON \
  -DCMAKE_INSTALL_PREFIX="${prefix}" -DCMAKE_INSTALL_LIBDIR=lib \
  ${cmake_arch_args[@]+"${cmake_arch_args[@]}"}
cmake --build "${work}/ngtcp2-build" --target install -j "${jobs}"
finish_component ngtcp2 "${work}/ngtcp2-1.27.0/COPYING"
fi

if needs_component hiredis; then
download_and_extract \
  "https://github.com/redis/hiredis/archive/refs/tags/v1.3.0.tar.gz" \
  hiredis.tar.gz
cmake -S "${work}/hiredis-1.3.0" -B "${work}/hiredis-build" \
  -G Ninja -DBUILD_SHARED_LIBS=OFF -DDISABLE_TESTS=ON \
  -DENABLE_SSL=OFF -DENABLE_SSL_TESTS=OFF -DENABLE_ASYNC_TESTS=OFF \
  -DENABLE_EXAMPLES=OFF -DENABLE_NUGET=OFF \
  -DCMAKE_BUILD_TYPE=Release -DCMAKE_POSITION_INDEPENDENT_CODE=ON \
  -DCMAKE_INSTALL_PREFIX="${prefix}" -DCMAKE_INSTALL_LIBDIR=lib \
  ${cmake_arch_args[@]+"${cmake_arch_args[@]}"}
cmake --build "${work}/hiredis-build" --target install -j "${jobs}"
finish_component hiredis "${work}/hiredis-1.3.0/COPYING"
fi

if needs_component uvw; then
download_and_extract \
  "https://github.com/skypjack/uvw/archive/refs/tags/v3.4.0_libuv_v1.48.tar.gz" \
  uvw.tar.gz
cmake -S "${work}/uvw-3.4.0_libuv_v1.48" -B "${work}/uvw-build" \
  -G Ninja -DBUILD_UVW_LIBS=ON -DBUILD_UVW_SHARED_LIB=OFF \
  -DFETCH_LIBUV=ON -DUSE_LIBCPP=OFF -DBUILD_TESTING=OFF \
  -DCMAKE_BUILD_TYPE=Release -DCMAKE_POSITION_INDEPENDENT_CODE=ON \
  -DCMAKE_INSTALL_PREFIX="${prefix}" -DCMAKE_INSTALL_LIBDIR=lib \
  ${cmake_arch_args[@]+"${cmake_arch_args[@]}"}
cmake --build "${work}/uvw-build" --target install -j "${jobs}"

# uvw's FETCH_LIBUV install copies libuv's public headers to
# include/uvw/uv/include, but the generated uvw CMake package declares the
# libuv (uvw::uv_a) include directory as ${prefix}/include. Flatten the bundled
# libuv headers into the include root so <uv.h> resolves as the package config
# promises. (The pinned uvw tag makes this nested layout stable.)
uv_bundled_include="${prefix}/include/uvw/uv/include"
if [[ -f "${uv_bundled_include}/uv.h" ]]; then
  cp -R "${uv_bundled_include}/." "${prefix}/include/"
fi
finish_component uvw "${work}/uvw-3.4.0_libuv_v1.48/LICENSE"
fi

# PortAudio's Linux backend uses ALSA. Build that system-facing library as a
# static archive so the Python extension does not acquire a libasound.so loader
# dependency (scripts/audit_wheel.py intentionally rejects it). macOS uses the
# built-in Core Audio frameworks and needs no corresponding dependency.
alsa_cmake_args=()
if [[ "${host_os}" == Linux ]]; then
  if needs_component alsa; then
  download_and_extract \
    "https://www.alsa-project.org/files/pub/lib/alsa-lib-1.2.14.tar.bz2" \
    alsa-lib.tar.bz2
  (
    cd "${work}/alsa-lib-1.2.14"
    # A statically linked libasound asks glibc for the main program's $ORIGIN to
    # find its plugin directory, and glibc answers that with a strcpy() from a
    # null pointer: listing audio devices segfaults instead of returning a
    # status. Fail loudly if the patch stops applying rather than shipping a
    # build that crashes on the first Pa_Initialize().
    patch -f -R -p1 --dry-run \
      < "${script_dir}/patches/alsa-lib-static-dlorigin.patch" > /dev/null 2>&1 \
      || patch -f -p1 < "${script_dir}/patches/alsa-lib-static-dlorigin.patch"
    CFLAGS="-fPIC ${CFLAGS:-}" ./configure \
      --prefix="${prefix}" --libdir="${prefix}/lib" \
      --disable-shared --enable-static --disable-python
    make -j "${jobs}"
    make install
  )
  finish_component alsa "${work}/alsa-lib-1.2.14/COPYING"
  fi
  alsa_cmake_args=(
    -DALSA_LIBRARY="${prefix}/lib/libasound.a"
    -DALSA_INCLUDE_DIR="${prefix}/include")
fi

if needs_component portaudio; then
# Capture and ASR are default SDK components, so build their native libraries
# once per wheel architecture in the shared prefix instead of recompiling them
# independently for CPython 3.11 through 3.14.
download_and_extract \
  "https://github.com/PortAudio/portaudio/archive/refs/tags/v19.7.0.tar.gz" \
  portaudio.tar.gz
cmake -S "${work}/portaudio-19.7.0" -B "${work}/portaudio-build" \
  -G Ninja -DPA_BUILD_SHARED=OFF -DPA_BUILD_STATIC=ON \
  -DPA_BUILD_TESTS=OFF -DPA_BUILD_EXAMPLES=OFF \
  -DPA_ENABLE_DEBUG_OUTPUT=OFF -DCMAKE_POLICY_VERSION_MINIMUM=3.5 \
  -DCMAKE_BUILD_TYPE=Release -DCMAKE_POSITION_INDEPENDENT_CODE=ON \
  -DCMAKE_INSTALL_PREFIX="${prefix}" -DCMAKE_INSTALL_LIBDIR=lib \
  ${alsa_cmake_args[@]+"${alsa_cmake_args[@]}"} ${cmake_arch_args[@]+"${cmake_arch_args[@]}"}
cmake --build "${work}/portaudio-build" --target install -j "${jobs}"
finish_component portaudio "${work}/portaudio-19.7.0/LICENSE.txt"
fi

if needs_component whisper; then
whisper_platform_args=(-DGGML_BLAS=OFF -DGGML_METAL=OFF)
if [[ "${host_os}" == Darwin ]]; then
  whisper_platform_args=(
    -DGGML_ACCELERATE=ON -DGGML_BLAS=ON -DGGML_BLAS_VENDOR=Apple
    -DGGML_METAL=ON -DGGML_METAL_EMBED_LIBRARY=ON
    -DGGML_METAL_NDEBUG=ON)
fi
download_and_extract \
  "https://github.com/ggml-org/whisper.cpp/archive/refs/tags/v1.9.2.tar.gz" \
  whisper.tar.gz
cmake -S "${work}/whisper.cpp-1.9.2" -B "${work}/whisper-build" \
  -G Ninja -DBUILD_SHARED_LIBS=OFF -DWHISPER_BUILD_TESTS=OFF \
  -DWHISPER_BUILD_EXAMPLES=OFF -DWHISPER_BUILD_SERVER=OFF \
  -DWHISPER_CURL=OFF -DWHISPER_COREML=OFF -DWHISPER_OPENVINO=OFF \
  -DGGML_BUILD_TESTS=OFF -DGGML_BUILD_EXAMPLES=OFF -DGGML_NATIVE=OFF \
  -DGGML_OPENMP=OFF -DGGML_BACKEND_DL=OFF -DGGML_CCACHE=OFF \
  -DCMAKE_POLICY_VERSION_MINIMUM=3.5 -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_POSITION_INDEPENDENT_CODE=ON \
  -DCMAKE_INSTALL_PREFIX="${prefix}" -DCMAKE_INSTALL_LIBDIR=lib \
  "${whisper_platform_args[@]}" ${cmake_arch_args[@]+"${cmake_arch_args[@]}"}
cmake --build "${work}/whisper-build" --target install -j "${jobs}"
finish_component whisper "${work}/whisper.cpp-1.9.2/LICENSE"
fi


mkdir -p "${prefix}/share/licenses/a11"
for entry in \
  'openssl|openssl/openssl/openssl-3.5.2/LICENSE.txt' \
  'curl|curl/curl/curl-8_11_0/COPYING' \
  'boost|boostorg/boost/boost-1.90.0/LICENSE_1_0.txt' \
  'mimalloc|microsoft/mimalloc/v2.1.7/LICENSE' \
  'json|nlohmann/json/v3.12.0/LICENSE.MIT' \
  'nghttp2|nghttp2/nghttp2/v1.69.0/COPYING' \
  'nghttp3|ngtcp2/nghttp3/v1.20.0/COPYING' \
  'ngtcp2|ngtcp2/ngtcp2/v1.27.0/COPYING' \
  'hiredis|redis/hiredis/v1.3.0/COPYING' \
  'uvw|skypjack/uvw/v3.4.0_libuv_v1.48/LICENSE' \
  'alsa|alsa-project/alsa-lib/v1.2.14/COPYING' \
  'portaudio|PortAudio/portaudio/v19.7.0/LICENSE.txt' \
  'whisper|ggml-org/whisper.cpp/v1.9.2/LICENSE'; do
  component=${entry%%|*}
  license="${prefix}/share/licenses/a11/${component}.txt"
  if [[ "${components}" == *" ${component} "* && ! -f "${license}" ]]; then
    curl --fail --location --retry 3 \
      "https://raw.githubusercontent.com/${entry#*|}" --output "${license}.tmp"
    mv "${license}.tmp" "${license}"
  fi
done
if [[ "${components}" == *" uvw "* \
      && ! -f "${prefix}/share/licenses/a11/libuv.txt" ]]; then
  curl --fail --location --retry 3 \
    https://raw.githubusercontent.com/libuv/libuv/v1.48.0/LICENSE \
    --output "${prefix}/share/licenses/a11/libuv.txt.tmp"
  mv "${prefix}/share/licenses/a11/libuv.txt.tmp" \
    "${prefix}/share/licenses/a11/libuv.txt"
fi
cmake -DA11_RELOCATE_PREFIX="${prefix}" \
  -P "${script_dir}/relocate_cmake_prefix.cmake"
touch "${relocation_stamp}"
if [[ -z "${A11_DEPS_COMPONENTS:-}" ]]; then
  touch "${stamp}"
fi
