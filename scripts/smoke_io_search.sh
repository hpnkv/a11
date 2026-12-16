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
root=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
work=$(mktemp -d "${TMPDIR:-/tmp}/a11-foundations-smoke.XXXXXX")
trap 'rm -rf "${work}"' EXIT
cmake -S "${root}/cpp" -B "${work}/build" -G Ninja \
  -DA11_BUILD_RUNTIME=OFF -DA11_BUILD_TESTING=OFF \
  -DA11_BUNDLE_DEPENDENCIES=OFF -DCMAKE_BUILD_TYPE=Release \
  -DA11_BUILD_SEARCH_EXAMPLE=OFF \
  -DCMAKE_DISABLE_FIND_PACKAGE_OpenSSL=TRUE \
  -DCMAKE_DISABLE_FIND_PACKAGE_nlohmann_json=TRUE \
  -DCMAKE_DISABLE_FIND_PACKAGE_uvw=TRUE \
  -DCMAKE_DISABLE_FIND_PACKAGE_opentelemetry-cpp=TRUE "$@"
cmake --build "${work}/build" --parallel 8
cmake --install "${work}/build" --prefix "${work}/stage" > "${work}/install.log"
mv "${work}/stage" "${work}/prefix"
for component in search io io_bytes headers; do
  lightweight=OFF
  [[ "${component}" == headers ]] && lightweight=ON
  bytes_only=OFF
  [[ "${component}" == io_bytes ]] && bytes_only=ON
  io_only=OFF
  [[ "${component}" == io ]] && io_only=ON
  cmake -S "${root}/cpp/tests/io_search_install_smoke" \
    -B "${work}/${component}" -G Ninja -DA11_IO_ONLY="${io_only}" \
    -DA11_IO_BYTES_ONLY="${bytes_only}" \
    -DA11_LIGHTWEIGHT_ONLY="${lightweight}" \
    -DCMAKE_PREFIX_PATH="${work}/prefix;${A11_DEPS_PREFIX:-}" \
    -DCMAKE_DISABLE_FIND_PACKAGE_OpenSSL=TRUE \
    -DCMAKE_DISABLE_FIND_PACKAGE_nlohmann_json=TRUE \
    -DCMAKE_DISABLE_FIND_PACKAGE_opentelemetry-cpp=TRUE \
    -DCMAKE_DISABLE_FIND_PACKAGE_uvw=TRUE
  cmake --build "${work}/${component}" --parallel 8
  ctest --test-dir "${work}/${component}" --output-on-failure
done

# Configure I/O independently so disabling RE2 tests build-time discovery too.
cmake -S "${root}/cpp" -B "${work}/io-build" -G Ninja "$@" \
  -DA11_BUILD_RUNTIME=OFF -DA11_BUILD_SEARCH=OFF -DA11_BUILD_TESTING=OFF \
  -DA11_BUILD_BENCH=OFF -DA11_BUNDLE_DEPENDENCIES=OFF \
  -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_DISABLE_FIND_PACKAGE_re2=TRUE \
  -DCMAKE_DISABLE_FIND_PACKAGE_OpenSSL=TRUE \
  -DCMAKE_DISABLE_FIND_PACKAGE_nlohmann_json=TRUE \
  -DCMAKE_DISABLE_FIND_PACKAGE_uvw=TRUE \
  -DCMAKE_DISABLE_FIND_PACKAGE_opentelemetry-cpp=TRUE
cmake --build "${work}/io-build" --parallel 8
