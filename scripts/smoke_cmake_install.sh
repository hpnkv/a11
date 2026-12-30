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
# Defaults to the preset-configured native tree (see BUILDING.md); pass an
# explicit path to smoke-test a different build directory.
build_dir=${1:-"${root}/cmake-build-debug"}
work=$(mktemp -d "${TMPDIR:-/tmp}/a11-install-smoke.XXXXXX")
trap 'rm -rf "${work}"' EXIT

cmake --install "${build_dir}" --prefix "${work}/stage"
python3 - "${build_dir}" "${work}/stage" <<'PYTHON'
from pathlib import Path
import subprocess
import sys

prefix = Path(sys.argv[2])
metadata = list(prefix.rglob("*.cmake")) + list(prefix.rglob("*.pc"))
before = {path: path.stat().st_mtime_ns for path in metadata}
subprocess.run(
    ["cmake", "--install", sys.argv[1], "--prefix", str(prefix)],
    check=True, stdout=subprocess.DEVNULL,
)
assert {path: path.stat().st_mtime_ns for path in metadata} == before
PYTHON
mv "${work}/stage" "${work}/prefix"
configure_consumer() {
  env -u CMAKE_PREFIX_PATH -u OPENSSL_ROOT_DIR -u PKG_CONFIG_PATH \
    cmake -S "${root}/cpp/tests/install_smoke" -G Ninja \
      -DCMAKE_PREFIX_PATH="${work}/prefix" \
      -DCMAKE_IGNORE_PREFIX_PATH="${A11_DEPS_PREFIX:-}" \
      -DCMAKE_FIND_USE_PACKAGE_REGISTRY=OFF \
      -DCMAKE_FIND_USE_SYSTEM_PACKAGE_REGISTRY=OFF "$@"
}
configure_consumer -B "${work}/build"
# Installed A11 headers compile without RE2's implementation headers.
if [[ -d "${work}/prefix/include/re2" ]]; then
  mv "${work}/prefix/include/re2" "${work}/re2-headers"
fi
cmake --build "${work}/build" --parallel 8
ctest --test-dir "${work}/build" --output-on-failure
configure_consumer -B "${work}/core" -DA11_SMOKE_COMPONENTS=core \
  -DCMAKE_DISABLE_FIND_PACKAGE_Boost=TRUE \
  -DCMAKE_DISABLE_FIND_PACKAGE_re2=TRUE \
  -DCMAKE_DISABLE_FIND_PACKAGE_uvw=TRUE \
  -DCMAKE_DISABLE_FIND_PACKAGE_OpenSSL=TRUE \
  -DCMAKE_DISABLE_FIND_PACKAGE_CURL=TRUE \
  -DCMAKE_DISABLE_FIND_PACKAGE_opentelemetry-cpp=TRUE \
  -DCMAKE_DISABLE_FIND_PACKAGE_portaudio=TRUE \
  -DCMAKE_DISABLE_FIND_PACKAGE_whisper=TRUE \
  -DCMAKE_DISABLE_FIND_PACKAGE_LibDataChannel=TRUE
cmake --build "${work}/core"
ctest --test-dir "${work}/core" --output-on-failure
configure_consumer -B "${work}/sql-sqlite" -DA11_SMOKE_COMPONENTS=sql_sqlite \
  -DCMAKE_DISABLE_FIND_PACKAGE_Boost=TRUE \
  -DCMAKE_DISABLE_FIND_PACKAGE_re2=TRUE \
  -DCMAKE_DISABLE_FIND_PACKAGE_uvw=TRUE \
  -DCMAKE_DISABLE_FIND_PACKAGE_OpenSSL=TRUE \
  -DCMAKE_DISABLE_FIND_PACKAGE_CURL=TRUE \
  -DCMAKE_DISABLE_FIND_PACKAGE_opentelemetry-cpp=TRUE \
  -DCMAKE_DISABLE_FIND_PACKAGE_portaudio=TRUE \
  -DCMAKE_DISABLE_FIND_PACKAGE_whisper=TRUE \
  -DCMAKE_DISABLE_FIND_PACKAGE_LibDataChannel=TRUE
cmake --build "${work}/sql-sqlite"
ctest --test-dir "${work}/sql-sqlite" --output-on-failure
configure_consumer -B "${work}/sql-postgres" -DA11_SMOKE_COMPONENTS=sql_postgres \
  -DCMAKE_DISABLE_FIND_PACKAGE_re2=TRUE \
  -DCMAKE_DISABLE_FIND_PACKAGE_CURL=TRUE \
  -DCMAKE_DISABLE_FIND_PACKAGE_opentelemetry-cpp=TRUE \
  -DCMAKE_DISABLE_FIND_PACKAGE_portaudio=TRUE \
  -DCMAKE_DISABLE_FIND_PACKAGE_whisper=TRUE \
  -DCMAKE_DISABLE_FIND_PACKAGE_LibDataChannel=TRUE
cmake --build "${work}/sql-postgres"
ctest --test-dir "${work}/sql-postgres" --output-on-failure
if configure_consumer -B "${work}/missing" \
    -DA11_SMOKE_COMPONENTS=unavailable >"${work}/missing.log" 2>&1; then
  cat "${work}/missing.log"
  exit 1
fi
grep -q "A11 component is unavailable: unavailable" "${work}/missing.log"
