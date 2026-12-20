# Windows hosted CI and release-artifact validation, 20 December 2026

This report records the hosted GitHub Actions validation of `.github/workflows/windows.yml`
(`package=true`) on both `windows-11-arm` (ARM64) and `windows-2025` (x64),
artifact-matrix verification against `.github/workflows/release.yml`, `twine check`
validation across all eight wheels, and clean standard-user relocated installation
verification on Windows 11. No release tag (`a11-v*`) or PyPI upload has been
triggered.

## Commits validated

Hosted run [`50577842629`](https://github.com/hpnkv/a11/actions/runs/50577842629)
ran at commit `c8eb09c` on `main`, incorporating:

- `1661adb`..`696ac11`: portable ConPTY/PTY terminal capability (`cpp/a11/process/terminal.{h,cc}`,
  `terminal_windows.cc`, `terminal_posix.cc`), Flow/Python bindings (`_Terminal`),
  and hosted CI bootstrap fixes.
- `dbd8b69`: fixed `StatusException` attribute access (`error.status.code`) in
  `a11/cli/coding_agent/tools.py` and `a11/cli/tests/test_coding_agent.py`; added
  `a11/tests/test_terminal.py` to `scripts/windows/installed_wheel_probe.py`.
- `050bf41`: removed redundant `--platform`/`--archs` flags with `cibuildwheel --only`;
  added `-BaseTemp` / `--basetemp` so CI pytest places temp directories on
  `$env:SystemDrive\a11-ci-tmp-<guid>` (outside `%TEMP%`), preserving PSEC
  parent-directory denial while avoiding Windows 11 25H2 (NT 10.0.26200) PSEC
  `GetFinalPathNameByHandleW` denial on secondary volumes (`D:\`).
- `8527b70`: cleared `PYTHONPATH` and removed in-tree editable-build binaries
  before `build-wheels.ps1`, with a fail-fast check in `build-wheels.ps1`.
- `d501b6d`: moved `installed_wheel_probe.py` execution cwd outside the source
  checkout so subprocess tests resolve `a11` strictly from the relocated package.
- `c8eb09c`: prevented Clang 21 `-O2` tail-recursion elimination in
  `DeepWindowsStack` (`cpp/thread/tests/thread_test.cc`); patched `whisper.cpp`
  v1.9.2 (`scripts/patches/whisper-vad-threads.patch`) to run internal Silero VAD
  with `vad_ctx_params.n_threads = 1`, eliminating `ggml_barrier` spin starvation
  on `windows-11-arm`.

## Hosted GitHub Actions results

| Workflow | Run ID | Commit | Result | Details |
| --- | --- | --- | --- | --- |
| Windows (`windows.yml`, `package=true`) | `50577842629` | `c8eb09c` | `success` | Both `windows-11-arm` (83m 42s) and `windows-2025` (86m 46s) passed |
| Documentation (`wasm / native-wasm`, MkDocs `--strict`, TypeDoc, Doxygen) | `50577843770` | `c8eb09c` | `success` | Full docs and WASM build green |
| Stub freshness (`ubuntu-24.04`) | `50522753190` | `49df676` | `success` | Type stubs match bindings |

### Per-runner breakdown (run `50577842629`)

| Gate | `windows-11-arm` (ARM64) | `windows-2025` (x64) |
| --- | --- | --- |
| Debug native CTest | 24/24 passed, 0 failed (125 s) | 24/24 passed, 0 failed (92 s) |
| Full Python suite | 2,190 passed, 64 skipped, 0 failed (152.852 s) | 2,170 passed, 84 skipped, 0 failed (153.190 s; +20 Windows Server PSEC-absent fail-closed skips) |
| CP311–314 wheels (`audit_wheel.py` + `test_windows_wheel_audit.py` 4/4 each) | 4/4 `win_arm64` passed | 4/4 `win_amd64` passed |
| Relocated installed wheel contracts (`relocated A11 雪`) | 142 passed, 0 skipped, 0 failed (27.877 s) | 123 passed, 19 skipped, 0 failed (43.019 s) |
| Release native CTest (`A11_BUILD_IO_SHM=ON`) | 25/25 passed, 0 failed (99 s) | 25/25 passed, 0 failed (78 s) |
| Release C++ SDK ZIP + relocated CMake consumer smoke + `audit-sdk.py` | Passed | Passed |

## Hosted release-artifact matrix (`0.10.1`)

All ten artifacts downloaded from run `50577842629` match the exact filenames and
layout enforced by `.github/workflows/release.yml`. Every wheel passed `RECORD`
SHA-256 verification, zero `.pdb` / zero `testdata/` checks, and `twine check`
(8/8 `PASSED`). Both SDK ZIPs contain `lib/a11_core.lib`, `lib/a11_io_shm.lib`,
`bin/a11-shm-manager.exe`, and `include/a11/process/terminal.h`.

| Artifact | Bytes | SHA-256 | Entries |
| --- | ---: | --- | ---: |
| `a11_kit-0.10.1-cp311-cp311-win_arm64.whl` | 13,054,910 | `98022be5e5690cb4dfc18017645b6e82b67c925205991e5a1129823990474091` | 254 (3 `.pyd`) |
| `a11_kit-0.10.1-cp312-cp312-win_arm64.whl` | 13,067,658 | `0c0946f91d6f23c73be6e21e73a4456c5f031f5509101849dd9b0d243e713d41` | 254 (3 `.pyd`) |
| `a11_kit-0.10.1-cp313-cp313-win_arm64.whl` | 13,067,973 | `bc2085e1d65cfe50bf99ca2b423f44efefb2bde283966a3b377c44eed183d374` | 254 (3 `.pyd`) |
| `a11_kit-0.10.1-cp314-cp314-win_arm64.whl` | 13,614,712 | `7ea6d00ce6d48c160c9e4fc13ae621b7d8af093e156bc7e14ef6cf2726060567` | 254 (3 `.pyd`) |
| `a11_kit-0.10.1-cp311-cp311-win_amd64.whl` | 12,934,143 | `8ccf46b09cdf633d6c46e59189aa0cf8e65329d250f7cb764cb2ed69ed466a43` | 256 (3 `.pyd`) |
| `a11_kit-0.10.1-cp312-cp312-win_amd64.whl` | 12,974,074 | `1035f94fd8bbf47a7c39050315823faa38782e38acab8461df740ad7764348c` | 256 (3 `.pyd`) |
| `a11_kit-0.10.1-cp313-cp313-win_amd64.whl` | 12,973,771 | `b69771f2c3ba4d167b2ce5dc3ce3ad93d69dd78ef2e057073f4ead5f89e4aff6` | 256 (3 `.pyd`) |
| `a11_kit-0.10.1-cp314-cp314-win_amd64.whl` | 13,453,835 | `e903f27ad75541c66f0e7648ec36aa2deaeefca322e06d432d4dc3c3de4c85d8` | 256 (3 `.pyd`) |
| `a11-cpp-0.10.1-windows-arm64.zip` | 256,397,490 | `30c743bf1bf174451f1d6dcad411957cb70c8c3ab70dc0f12570868d79bf1e0d` | 19,486 |
| `a11-cpp-0.10.1-windows-x64.zip` | 263,943,632 | `0e1e835544d5c40a227c8b21b8f40759f4eedfad28789fe45d15cb13b2b36af8` | 19,487 |

## Clean standard-user relocated verification (Windows 11 Pro build 26300)

Both hosted CP314 wheels were installed and verified through
`scripts/windows/test-wheel-install.ps1` under the unprivileged account
`HELENAPANKO5AA4\A11PortTest` (Session 1 desktop, normal CPU priority, memory
priority 5, relocated package directory `relocated A11 日本語`, outside checkout):

- **ARM64 (`7ea6d00c...`)**: **142 passed, 0 skipped, 0 failed in 15.66 s**
  (`wallTicks=390361893`, `freq=24000000`, `exitCode=0`, `modules=144`,
  `escaped=0`; interpreter peak WS `300,482,560` B, peak commit `889,782,272` B;
  launcher peak WS `7,004,160` B, commit `1,081,344` B). Note: attempt 1 hit one
  transient MSYS2 `bash.exe` `0xC0000005` (`141 passed, 1 failed`); rerun passed
  `142/142`.
- **x64 emulated (`e903f27a...`)**: **142 passed, 0 skipped, 0 failed in 40.27 s**
  (`wallTicks=989086089`, `freq=24000000`, `exitCode=0`, `modules=144`,
  `escaped=0`; interpreter peak WS `365,023,232` B, peak commit `934,563,840` B;
  launcher peak WS `11,923,456` B, commit `9,113,600` B).

## Remaining non-blocking notes before release tagging

- Actual PyPI upload (`pypa/gh-action-pypi-publish@release/v1` with OIDC Trusted
  Publishing under `environment: release`) and GitHub Release asset attachment
  require pushing a version tag `a11-v*` (or `workflow_dispatch` on an existing
  tag) and approving the `release` environment.
- `process::WorkingDirectory` handle-pinned launch remains intentionally
  `Unimplemented` on Windows (Windows user-space relative lookup resolves through
  `CurrentDirectory.DosPath`, not the inherited directory handle).
- Session-0 / headless MXC sandbox startup remains unresolved; Session-1 desktop
  standard-account and hosted Windows 11 ARM64 CI PSEC checks pass, while Windows
  Server (`windows-2025`) lacks PSEC and fails closed.
- VM timer-lateness (`TimersRegisteredInDecreasingOrderRunOnTime` on Parallels)
  is not reproduced on hosted runners (both `windows-11-arm` and `windows-2025`
  passed 24/24 Debug and 25/25 Release CTest suites).
