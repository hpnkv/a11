# Windows release candidate validation, 19 December 2026

This checkpoint records the Windows 11 ARM64 and emulated x64 validation runs,
audited CPython 3.11–3.14 wheel matrix, relocated C++ SDK archives, and full
Python benchmarks after the WebRTC signalling startup gate and Windows
shared-memory manager changes. No hosted GitHub Actions run, Git tag, or PyPI
upload has been performed.

## Source changes included in this checkpoint

- `cpp/a11/net/websocket_signalling.cc`: `WebSocketSignallingServer::Register`
  guards outbound forwarding on an owner-scoped `open_ready` promise awaited on
  `SignallingService::Pump`, resolved after `BinaryChannel::Open()` succeeds
  for the active connection serial and failed on every error, displacement,
  `Remove()`, and `Stop()` path.
- `cpp/a11/net/internal/http2_websocket_channel.cc`: `Open()` checks `closed_`
  after `OpenClient()`/`OpenServer()` so concurrent `Close()`/`Fail()` is not
  overridden.
- `cpp/a11/net/webrtc_wire_stream.cc`: `WebRtcWireServer::Create(identity,
  SignallingService, ...)` validates inputs before registration and installs
  the real `OnSignal` callback atomically under `state->mu`. Client
  replenishment checks `ClientStatus` before opening replacement data channels.
- `cpp/a11/io/shm/manager_windows.cc`, `cpp/a11/io/shm/CMakeLists.txt`,
  `cpp/CMakeLists.txt`: native Windows `a11::io_shm` and `a11-shm-manager.exe`
  using IOCP (`CreateIoCompletionPort` / `GetQueuedCompletionStatus`),
  `CancellationWake`, owner-only named pipes (`CreationSecurity(0600)`,
  `PIPE_REJECT_REMOTE_CLIENTS`, mutual same-user SID verification), and
  manager-owned `Local\a11-*` section handles.
- `CMakePresets.json`: enables `A11_BUILD_IO_SHM=ON` in `windows-arm64-release`
  and `windows-x64-release`.
- `scripts/windows/build-whisper.ps1`, `scripts/windows/build-wheels.ps1`,
  `scripts/windows/benchmark-python.ps1`: PowerShell 5.1 fixes for `clang
  --version` pipeline exit status, `cibuildwheel` stderr handling, and plain
  string serialization of benchmark skip entries.

## Test results

| Suite | Result | Timing / Notes |
| --- | --- | --- |
| Windows ARM64 complete Python (`windows-arm64-python-dev`, desktop elevated) | 2,204 passed, 46 skipped, 0 failed | 108.04 s (`wallTicks=2622461254`, `freq=24000000`); all 6 WebRTC cases pass (`test_serving_over_webrtc_through_a_signalling_server` 0.084 s) |
| Windows x64 complete Python (`windows-x64-python-dev`, desktop elevated, emulated) | 2,204 passed, 46 skipped, 0 failed | 156.71 s (`wallTicks=3803206028`, `freq=24000000`) |
| Windows ARM64 focused WebRTC/signalling native (`a11_core_test`, 10 repeats) | 130/130 passed | Includes early-delivery, `Stop()`, `replace_existing`, open-failure, and immediate-offer regressions |
| Windows x64 focused WebRTC/signalling native (`a11_core_test`, 10 repeats) | 130/130 passed | Emulated x64 |
| Windows ARM64 `a11_io_shm_test` | 52/52 passed (10x + 3x repeats) | `clang-tidy.exe` on `manager_windows.cc`: exit 0, 0 warnings |
| Windows x64 `a11_io_shm_test` | 52/52 passed (10x + 3x repeats) | Emulated x64 |
| Windows ARM64 full native CTest (desktop Session 1, non-elevated) | 22/24 executables passed | Failures: `thread_test` (`TimersRegisteredInDecreasingOrderRunOnTime`, known VM timer lateness) and `a11_flow_test` (`ApprovedImportsRejectSymlinksAndEnforceFileSize`, non-elevated `create_symlink` privilege) |
| Windows x64 full native CTest (desktop Session 1, non-elevated, emulated) | 22/24 executables passed | Same two failures as ARM64 |
| macOS native WebRTC/signalling + `a11_io_shm_test` | 130/130 (10x) + 4/4 passed | Plus 23/23 runtime CTest suites (25.18 s) and 187/187 focused Python controls including `test_serve_command.py` (6.38 s) |
| Linux native control (`build-linux-runtime`) | 24/24 CTest suites + 20/20 `a11_io_shm_test` (5x) | Focused 114-case Python control: run 1 hit sporadic 500 ms `test_anonymous_stdin_pipeline_shuts_down_promptly[tty]` (113/114); run 2 passed 114/114 (3.62 s) |

### Skip classification (46 Windows Python skips)

- 23 `a11.flow.tests.test_clang_tidy`: optional local `clang_tidy.flow` not installed.
- 19 `a11.flow.tests.test_cpp_contract_review`: optional local `cpp_contract_review.flow` not installed.
- 1 collection skip: `uvloop` (POSIX-only).
- 1 `a11.sdk.http.tests.test_actions`: `WKWebView is macOS-only` (authorized native web rendering deferral).
- 2 `a11.tests.test_allocator`: no bundled preloadable allocator on Windows (`A11_ALLOCATOR=auto` uses system allocator).

## Audited release artifacts (`0.10.1`)

All eight wheels pass `scripts/audit_wheel.py` and the four PE deployment
mutation regressions in `scripts/tests/test_windows_wheel_audit.py`. Both C++
SDK archives pass `scripts/windows/smoke-cmake-install.ps1` (relocated consumer,
isolated core consumer, unavailable component check) and
`scripts/windows/audit-sdk.py`.

| Artifact | Bytes | SHA-256 |
| --- | ---: | --- |
| `a11_kit-0.10.1-cp311-cp311-win_arm64.whl` | 12,825,265 | `b41be1e132da52ed688bcd02939190943ce333af5c7e3a02c1a1eb131f405347` |
| `a11_kit-0.10.1-cp312-cp312-win_arm64.whl` | 12,843,418 | `68af11fcfce45f208ce9af02839700953c725989195848347db22606e7c8f828` |
| `a11_kit-0.10.1-cp313-cp313-win_arm64.whl` | 12,843,484 | `0a5858bacfeb3b95800f7c00c1e48cdc0c446e2df436db0aefc6467f5ff1c2b8` |
| `a11_kit-0.10.1-cp314-cp314-win_arm64.whl` | 13,374,777 | `2623c3ec63c09c091099731f6f7e38ed8b696da803572ccc592a9acfcc646c91` |
| `a11_kit-0.10.1-cp311-cp311-win_amd64.whl` | 12,783,399 | `e1ef7d10c737706263320db6c16c1244c567560a9595cf38cfafed9e04be96c6` |
| `a11_kit-0.10.1-cp312-cp312-win_amd64.whl` | 12,819,812 | `f1c263c3671904b526131589ad4c313e8b4ae0f37b9afb2bf896c6debc479435` |
| `a11_kit-0.10.1-cp313-cp313-win_amd64.whl` | 12,819,590 | `45c87a96be143a8a104def1aa2c172c97f2d9ff5d926a306c1d8a6823120f46b` |
| `a11_kit-0.10.1-cp314-cp314-win_amd64.whl` | 13,294,459 | `c4645b9ef156500c7fe1d0f18655f35dd424a7bbb56937d9e3526e184e794e02` |
| `a11-cpp-0.10.1-windows-arm64.zip` | 255,248,835 | `e75fc529516164073a93ac564fa0303a8890c9d7e9be5cb064cab7755d8c7ee7` |
| `a11-cpp-0.10.1-windows-x64.zip` | 263,060,623 | `7db5ea6428056f92ebcd4bea188206c79c73f5ba354c2eae64d008f51999e175` |

Both SDK archives include `bin/a11-shm-manager.exe`, `lib/a11_io_shm.lib`, and
`lib/cmake/a11/a11-io_shmTargets.cmake` (6 PE images audited on ARM64; 7 PE
images audited on x64).

## Installed-package and standard-user validation

- **CP314 visible desktop standard account (`A11PortTest`, Session 1, relocated
  to `relocated A11 日本語`)**:
  - ARM64: **138 passed in 15.28 s** (`wallTicks=382902969`, `freq=24000000`,
    `exitCode=0`, launcher peak working set 7,008,256 B, commit 1,093,632 B).
  - x64 (emulated): **138 passed in 40.69 s** (`wallTicks=999517955`,
    `freq=24000000`, `exitCode=0`, launcher peak working set 11,927,552 B,
    commit 9,113,600 B).
- **CP311–313 relocated installed-package functional checks (paths with U+96EA,
  outside checkout)**:
  - All 6 wheels (`arm64` and `x64` × CPython `3.11.9`, `3.12.10`, `3.13.14`)
    verified 55 loaded `a11` modules strictly inside the relocated package with
    zero checkout imports, `ActionRegistry`, `flow.loads`, and end-to-end
    `WebSocketSignallingServer` + `WebSocketSignallingClient` +
    `WebRtcWireServer` + `WebRtcWireStream` + `Session` handshake.

## Full Python benchmarks (`Scale=1`, Session 1 desktop)

Executed through `scripts/windows/benchmark-python.ps1` across all nine local
suites (`runtime`, `data`, `stores`, `nodes`, `wire`, `actions`, `service`,
`flow`, `workload`). Skips are `workload/bash_tool` (bash not on PATH) and 11
remote-peer `link/*` and `server/*` benchmarks (no `A11_BENCH_PEER`).

| Architecture | Native extension SHA-256 | Rows | Failures | Wall ticks (24 MHz) | Wall seconds | Launcher peak WS / commit |
| --- | --- | ---: | ---: | ---: | ---: | --- |
| ARM64 (native VM) | `0f38271e04e1e0f57754a3e8d0383a6263c577b0be4aef78349fa0b8bef6c15b` | 225 | 0 | 3,953,324,194 | 164.72 s | 7,016,448 B / 1,097,728 B |
| x64 (emulated on ARM64 VM) | `dfdd466b3db3379027eb25e4fc12a346414bfa645ddf87362480dc111340d75f` | 225 | 0 | 7,543,688,321 | 314.32 s | 12,533,760 B / 9,891,840 B |

## Refreshed Release native benchmark (`Scale=1`, Session 1 desktop, ARM64)

Executed through `scripts/windows/benchmark-native.ps1 -Trials 1` against
`cmake-build-windows-arm64-release\cpp\bench\a11_bench.exe` (`A11_BUILD_IO_SHM=ON`,
binary SHA-256 `734b30a2b750c82c6ff49456ba4d8f22c03f8e47078859407619df40fbfaea82`):

- Rows: 337 across 13 suites (`io`, `consumers`, `adoption`, `search`,
  `search_scan`, `data`, `stores`, `nodes`, `actions`, `scheduling`, `flow`,
  `wire`, `server`), exit code 0.
- Wall time: `5,463,967,165` ticks at `24,000,000` Hz (derived `227.665 s`,
  prior baseline `226.800 s`).
- Process peak working set / commit: `449,454,080` B / `1,325,395,968` B
  (prior baseline `438,996,992` B / `1,317,003,264` B).
- Selected rows: `scheduling/fiber_local_spawn` mean `0.505 us` (`1,979,961 ops/s`,
  p99 `0.584 us`), `scheduling/a11_fiber_create_join` mean `1.277 us`
  (`783,167 ops/s`, p99 `10.541 us`), `server/native_echo` (`clients=1024`)
  `10,288.85 ops/s` (prior baseline `~10,141 ops/s`).

Redacted invocation metadata and benchmark JSON files are retained under
[evidence/release-candidate-2026-12-19/](evidence/release-candidate-2026-12-19/)
(including `native-bench-arm64/`).

## Remaining scope before release and Whim Windows bring-up

- **A11 native gaps**:
  - `process::WorkingDirectory` handle-pinned launch remains `Unimplemented` on
    Windows (`cpp/a11/process/process_windows.cc`). Re-verified against
    `cwd-broker-probe-1.json` (`a11_windows_cwd_broker_probe.py`): even with an
    inherited directory handle retaining the original object identity, Windows
    user-space relative lookup resolves through the `CurrentDirectory.DosPath`
    string and sees a POSIX-renamed replacement directory. Returning
    `Unimplemented` is therefore required rather than path-string fallback.
  - ConPTY / portable PTY capability is not yet designed or implemented.
  - Session-0 / headless MXC sandbox startup remains unresolved (Session-1
    desktop standard-account checks pass).
  - VM timer-lateness regression (`TimersRegisteredInDecreasingOrderRunOnTime`)
    remains separate from scheduler changes.
  - `FlowModule.ApprovedImportsRejectSymlinksAndEnforceFileSize` requires
    `SeCreateSymbolicLinkPrivilege` or Developer Mode when run non-elevated on
    Windows.
  - Decide whether to retain/document or remove the opt-in `A11_WEBRTC_TRACE=1`
    diagnostic switch in `cpp/a11/net/webrtc_wire_stream.cc`.
  - Sporadic 500 ms stdin cleanup timeout (`test_anonymous_stdin_pipeline_shuts_down_promptly[tty]`)
    remains unaddressed on Linux/Windows.
- **CI / release**:
  - `.github/workflows/windows.yml` and `.github/workflows/release.yml` match
    the 8-wheel + 2-SDK matrix without hardcoded local paths, but no hosted
    GitHub Actions run or PyPI upload has been executed.
  - Local audited artifacts (`0.10.1`, 8 wheels + 2 C++ SDK ZIPs) are retained
    outside Git in `dist/windows-20261219-final/`.
- **Whim Windows port (paused while LAN host `192.168.1.153` is offline)**:
  - Pre-build audit completed across Whim's CMake modules and 34 product TUs
    under `whim/` referencing POSIX headers (`whim/filesystem/native.cc`
    Windows stubs, `whim/filesystem/internal/native_observation.cc`,
    `whim/text/backends/system_font.h` missing Windows DirectWrite backend,
    `whim/host_bridge/` Winsock2 + ConPTY/JobObject backend, `cmake/GhosttyVt.cmake`
    Windows Zig 0.17.1 host-arch/MSVC archive handling, `cmake/Dependencies.cmake`
    `file(CREATE_LINK ... SYMBOLIC)` fallback, and `whim/localisation/bundled_native.cc`
    + `whim/text/fonts.cc` `GetModuleFileNameW`/file-mapping support).
  - Resume directly with Windows ARM64 Whim provisioning/configure/build and
    visible Session-1 GPU desktop verification once `192.168.1.153` returns.
