# Windows disk cleanup, 19 December 2026

The validation working directory, `C:\whim-port-20261218`, contains 24.66 GiB
of logical file data after cleanup, compared with 58.01 GiB before cleanup.
The net reduction is 33.36 GiB. All three deletion passes complete without
errors; the final inventory also reports zero unreadable entries.

Six superseded A11 build trees and 132 other generated files or scratch
directories are removed. These include dependency compiler outputs, unpacked
dependency tools, old pytest fixtures, extracted SDK and wheel installations,
the WinFib comparison prefix, experimental benchmark binaries and symbols,
and a superseded LLVM installer and test installation. Small reproduction
sources remain in an archive restricted to Helena, Administrators and SYSTEM.

The retained builds are:

- `a11\cmake-build-windows-arm64-python-dev`
- `a11\cmake-build-windows-x64-python-dev`
- `a11\cmake-build-windows-arm64-release`

Source checkouts and existing edits, installed dependencies, verified source
archives, Python environments, audio fixtures and validation records remain.
The eight CPython 3.11–3.14 wheel archives and ARM64 C++ SDK archive match the
SHA-256 values of their local backups. Their previous validation scope remains
recorded in the [package report](packaging-2026-12-19.md).

## Retained-build checks

Both development builds report `ninja: no work to do.` after the main cleanup.
Eight selected CTest suites pass on each architecture: core, native process,
sandbox process, I/O/search, Flow actions, Flow CLI, Windows context lifecycle
and fiber introspection. Execution uses the visible desktop with normal CPU
and memory priority. The x64 binaries execute through Windows ARM64 emulation.

| Configuration | Incremental build | Selected CTest suites | CTest wall time |
| --- | ---: | ---: | ---: |
| ARM64 Python development | 1.299 s | 8/8 pass | 20.12 s |
| x64 Python development | 1.533 s | 8/8 pass | 23.84 s |

Verification exposes a runner defect when executable discovery returns multiple
CTest candidates. `test-native.ps1` selects the first `ctest.exe` and records its
path. The runner regression adds a conflicting `ctest.cmd` and verifies the real
CTest exit code 8 reaches the supervisor. Visible success, deliberate exit 7
and timeout descendant cleanup also pass. The two failed verification attempts
remain recorded alongside the successful run.

These are the cleanup verification runs. Full runtime results remain in the
[Python](python-2026-12-19.md) and [stack](stacks-2026-12-19.md) reports.

## Volume accounting

Windows reports 23.48 GiB available at the final summary snapshot. Its normal
free-space API fluctuates between 4.8 and 25.5 GiB during the work, while NTFS
metadata reports 188.9 GiB of free clusters after cleanup. The large virtual
`C:\Mac\Mac disk` entry and this discrepancy match reports of Parallels'
[Sync free space with Mac setting](https://forum.parallels.com/threads/version-26-0-0-57238-creates-mac-disk-file-on-windows-11-drive-d.368254/).
The host configuration and actual host free space remain unmeasured.

`Optimize-Volume -DriveLetter C -ReTrim` succeeds in 4.36 seconds and reports
170.36 GiB of unused extents trimmed. This includes previously unused space;
it is not a measurement of newly recovered physical host storage.

[Deletion manifests, retained archive hashes, invocation records, JUnit files
and volume measurements](evidence/disk-cleanup-2026-12-19/) retain the actual
results and the scripts used for this cleanup.
