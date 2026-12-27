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

# Builds A11C.xcframework from installed iOS device and simulator SDK prefixes.
set -euo pipefail

repo_root=$(cd "$(dirname "$0")/.." && pwd)
sim_prefix=""
dev_prefix=""
out_xcfw=""

if [[ $# -gt 0 && "$1" == --* ]]; then
  while [[ $# -gt 0 ]]; do
    case "$1" in
      --sim-prefix) sim_prefix="$2"; shift 2 ;;
      --dev-prefix|--ios-prefix) dev_prefix="$2"; shift 2 ;;
      --output) out_xcfw="$2"; shift 2 ;;
      *) echo "Unknown option: $1" >&2; exit 2 ;;
    esac
  done
else
  sim_prefix=${1:-"${repo_root}/install/ios-sim-arm64-release"}
  dev_prefix=${2:-"${repo_root}/install/ios-arm64-release"}
  out_xcfw=${3:-"${repo_root}/swift/Artifacts/A11C.xcframework"}
fi

sim_prefix=${sim_prefix:-"${repo_root}/install/ios-sim-arm64-release"}
dev_prefix=${dev_prefix:-"${repo_root}/install/ios-arm64-release"}
out_xcfw=${out_xcfw:-"${repo_root}/swift/Artifacts/A11C.xcframework"}

stage=$(mktemp -d "${TMPDIR:-/tmp}/a11-xcfw.XXXXXX")
trap 'rm -rf "${stage}"' EXIT

bundle_slice() {
  local name=$1
  local prefix=$2
  local slice_dir="${stage}/${name}"
  mkdir -p "${slice_dir}/lib" "${slice_dir}/headers/a11/c_api"

  local archives=()
  while IFS= read -r -d '' lib; do
    case "$(basename "${lib}")" in
      libgtest*|libgmock*|libhwy_test*|liba11_header_canary*|libmimalloc*) continue ;;
    esac
    archives+=("${lib}")
  done < <(find "${prefix}/lib" -name '*.a' -print0 | sort -z)

  if [[ "${#archives[@]}" -eq 0 ]]; then
    echo "No static archives found under ${prefix}/lib" >&2
    exit 1
  fi

  xcrun libtool -static -o "${slice_dir}/lib/libA11C.a" "${archives[@]}"
  for hdr in "${prefix}"/include/a11/c_api/*.h; do
    case "$(basename "${hdr}")" in
      internal.h|future_bridge.h) continue ;;
    esac
    cp "${hdr}" "${slice_dir}/headers/a11/c_api/"
  done
  cp "${repo_root}/swift/Sources/A11C/include/A11C.h" "${slice_dir}/headers/"
  cp "${repo_root}/swift/Sources/A11C/include/module.modulemap" "${slice_dir}/headers/"
}

args=()
if [[ -d "${sim_prefix}/lib" ]]; then
  bundle_slice "ios-sim-arm64" "${sim_prefix}"
  args+=(-library "${stage}/ios-sim-arm64/lib/libA11C.a"
         -headers "${stage}/ios-sim-arm64/headers")
fi
if [[ -d "${dev_prefix}/lib" ]]; then
  bundle_slice "ios-arm64" "${dev_prefix}"
  args+=(-library "${stage}/ios-arm64/lib/libA11C.a"
         -headers "${stage}/ios-arm64/headers")
fi

if [[ "${#args[@]}" -eq 0 ]]; then
  echo "Provide at least one installed iOS prefix" >&2
  exit 2
fi

rm -rf "${out_xcfw}"
mkdir -p "$(dirname "${out_xcfw}")"
xcodebuild -create-xcframework "${args[@]}" -output "${out_xcfw}"

privacy_manifest="${repo_root}/swift/Sources/A11/PrivacyInfo.xcprivacy"
if [[ -f "${privacy_manifest}" ]]; then
  for slice in "${out_xcfw}"/ios-*; do
    if [[ -d "${slice}" ]]; then
      cp "${privacy_manifest}" "${slice}/PrivacyInfo.xcprivacy"
    fi
  done
fi

echo "Created ${out_xcfw}"
