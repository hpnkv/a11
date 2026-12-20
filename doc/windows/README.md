# Windows development and validation

Use native Windows 11 ARM64 or x64, Visual Studio 2022 C++ Build Tools with
Windows SDK 26100, Git, CMake 3.28 or newer, Ninja and LLVM 21.1.8. ARM64 hosts
also run the x64 binaries through Windows emulation; that run does not establish
performance on an x64 processor.

Provision the pinned compiler components and a private LLVM installation from
an administrator PowerShell:

```powershell
.\scripts\bootstrap_windows_msvc.ps1 -Architecture arm64
.\scripts\bootstrap_windows_llvm.ps1 -Prefix C:\tools\llvm-21.1.8
```

The component provisioner selects MSVC 14.44.35207 and SDK 10.0.26100.0,
including when a newer Visual Studio installation supplies those components.
LLVM provisioning verifies the architecture-specific archive SHA-256 and records
the installed executable hashes. Its pinned LLDB imports Python 3.11; the
provisioner includes the matching official CPython 3.11.9 embeddable runtime
inside the tool prefix, with its own checksum and license. The debugger's DLL
and module paths are local to that prefix and do not select A11's Python.
`-NoDownload ON` validates an existing local installation. Both provisioners
pass that offline path on the validation host; adding missing Visual Studio
components remains untested on that host.

Fresh ARM64 LLVM provisioning also passes from a directory containing U+96EA.
Clang compiles a source file with that character in its path. LLDB executes its
Python interpreter with only the LLVM bin and Windows system directories on
PATH. Extraction opens the verified archive through a Unicode API and streams
it to tar, whose narrow `-C` argument loses that character. The archive omits a
top-level license, so provisioning supplies the pinned upstream license from
`scripts/windows/llvm-LICENSE.TXT`. The original extraction and missing-debugger
runtime failures remain recorded in the validation history.

The `Windows` workflow builds and tests native ARM64 and x64 independently.
`scripts/windows/ci.ps1` runs the full native and Python suites, retains their
JUnit and invocation records, and gates packaging on their success. Hosted
runners exercise ASR/VAD fixtures; real audio devices and external Redis/Ollama
services require the separate host checks. Inspect skip reasons in each run.
The release workflow also requires all eight CPython 3.11–3.14 Windows wheels
and both relocated C++ SDK archives before its existing PyPI publication step.
Hosted GitHub Actions execution (`windows.yml`, `package=true`) passed on both
`windows-11-arm` and `windows-2025` (see
[hosted CI validation](hosted-ci-validation-2026-12-20.md)); actual tag-based
PyPI upload remains gated on creating a release tag (`a11-v*`).

In PowerShell, select a target and a dependency prefix before configuring:

```powershell
$env:A11_LLVM_ROOT = 'C:\tools\llvm-21.1.8'
. .\scripts\enter_windows_toolchain.ps1 -Architecture arm64
$env:A11_DEPS_PREFIX = 'C:\deps\a11-arm64'
cmake --preset windows-arm64-foundations
cmake --build --preset windows-arm64-foundations
ctest --preset windows-arm64-foundations
```

The x64 equivalents use `-Architecture x64`, a separate dependency prefix, and
`windows-x64-foundations`. The foundation presets build Thread, native I/O,
search and their tests. They do not build the application runtime or Python.
The runtime development presets are `windows-arm64-debug` and
`windows-x64-debug`; their current feature selections are explicit in
`CMakePresets.json`.

Managed provisioning verifies Boost 1.90.0 against its SHA-256, builds static
libraries against the release dynamic CRT, and uses the pinned vcpkg baseline
in `scripts/windows/vcpkg.json` for runtime dependencies. Set
`A11_ARCHIVE_CACHE` to share verified source archives between architectures.
Keep dependency prefixes separate by architecture and context backend. CMake
tracks changes to provisioning scripts, patches, triplets and the manifest.
`A11_FETCH_MISSING_DEPS=OFF` requires cached sources and dependencies.
Whisper uses its separately pinned 1.9.2 source and LLVM build with a static
CPU backend; the vcpkg ARM64/MSVC selection omits that backend. The native
configuration checks its presence. Provisioning and real ASR/VAD execution
are recorded in the [audio validation report](audio-2026-12-19.md).

## Context backend

`A11_WINDOWS_CONTEXT_BACKEND=fcontext` selects Boost.Context assembly.
It is the default on ARM64 and x64. `winfib` is available for comparison.
No Boost types enter A11 public headers.

The ARM64 build applies
`scripts/patches/boost-context-windows-arm64-fcontext.patch` to the pinned source:

- Remove Boost.Build's unconditional Windows ARM64 WinFib selection so the
  explicit backend option controls the build.
- Restore the entire `0xd0`-byte context record in `ontop_fcontext`.
  The original `0xc0` adjustment leaves SP 16 bytes below the caller's frame;
  subsequent returns can read a data pointer as the return address.

The patch changes no public Boost header or symbol linkage. Boost 1.90's
`fcontext.cpp` supplies its C++ wrappers around the C assembly symbols.
`ThreadFiberTest.ContextTransfersPreserveStackAndFinishCleanly`, the existing
cancellation/lifetime tests, and the parallel search integration cover actual
context transitions. The standard foundation suites exercise these paths on
both Windows architectures.

Windows ARM64 frame records can be eight-byte aligned. Windows x64 parked-stack
reports use PE unwind metadata through `RtlVirtualUnwind`; the SysV frame-record
walker does not describe Windows x64 stack allocations. The runtime watchdog
and explicit fiber report work without a POSIX signal. The optional dump signal
defaults to `SIGBREAK` on Windows and `SIGUSR2` on POSIX. The Windows regression
delivers it twice and rejects an invalid signal number.

Run the same release workloads against both ARM64 backends with:

```powershell
.\scripts\windows\compare_contexts.ps1 -EvidenceDirectory C:\evidence\contexts
```

This provisions a separate WinFib prefix, builds both presets, runs CTest and
records three trials of the existing lock, channel, create/join and snapshot
benchmark. JSON records test/benchmark exit codes, wall time and the kernel's
peak working-set and committed-memory counters, read after an exit notification.
The harness uses no periodic resource sampling. Benchmark logs retain
per-operation timings. A failing suite is not support evidence.

The [notification audit](notifications-2026-12-18.md) records the Windows wait
mechanisms and their native-host checks.
The [native wait measurements](native-waits-2026-12-19.md) separate kernel timer
lateness from readiness-to-return delay using integer QPC samples and ETW.
The [gateway lifecycle checks](daemon-2026-12-19.md) cover native console
signals, process identity, job cleanup and atomic readiness publication.
The [Windows Python validation](python-2026-12-19.md) records the complete
source-tree suite, live audio, resolved defects and the scope of its skips.
The [native action checks](native-actions-2026-12-19.md) record opaque filename
round trips, confined process environments and the remaining timer failure.
The [package checks](packaging-2026-12-19.md) record Windows wheel provisioning,
PE dependency audits, artifact regressions and measured package-size fixes.
The [disk cleanup](disk-cleanup-2026-12-19.md) records removed build scratch,
retained artifacts, build checks and the Parallels free-space discrepancy.
The [directory-link checks](directory-links-2026-12-19.md) cover standard-user
junctions, bounded Git fallback results and the Linux sandbox controls.
The [release candidate validation](release-candidate-2026-12-19.md) records the
WebRTC signalling gate, Windows `a11::io_shm`, complete ARM64/x64 Python suites,
refreshed eight-wheel and two-SDK artifact hashes, relocated standard-account
checks, and full ARM64/x64 Python benchmarks.
The [hosted CI validation](hosted-ci-validation-2026-12-20.md) records the green
hosted `windows.yml` (`package=true`) run on `windows-11-arm` and
`windows-2025`, `twine check` across all eight hosted wheels, and clean
standard-user relocated verification of both hosted CP314 wheels.
The test runner uses normal application CPU, I/O and memory priority, records
the actual process class and rejects a different class. Earlier runs used Task
Scheduler's background default. Normal priority does not eliminate the observed
native timer failures; the scheduler and regression bound remain unchanged.

## Visible standard-user validation

`scripts/windows/run-test.ps1` accepts an owned account created by
`provision-test-account.ps1`. Add `-InteractiveAccount` to launch its standard
token on the current user's visible desktop, with the target user's profile
and environment. The caller must have an interactive logon. The child verifies
its SID, non-administrator token, session and normal CPU/memory priority.

```powershell
.\scripts\windows\run-test.ps1 -Script C:\tests\validate.ps1 `
  -OutputDirectory C:\evidence\standard-desktop `
  -AccountStateDirectory C:\tests\owned-account `
  -InteractiveAccount -CaptureScreen -TimeoutSeconds 300
```

The account launcher uses `CreateProcessWithLogonW`, adopts the suspended child
into its owned kill-on-close job, then resumes it. Credentials remain in the
existing protected account state and memory; command lines carry no password.
The generated owner launcher has an owner-only ACL. Result publication uses an
atomic rename and a directory notification. Process completion uses kernel
waits. `test-runner.ps1` exercises visible success, exit-code failure and forced
timeout with descendant cleanup; it also accepts `-AccountStateDirectory`.

Actual clean-account runs pass the confined Bash action round trip and runner
regressions in session 1. The timeout regression observes the descendant's exit
notification after about 208 ms. These runs do not establish confined Bash
support in session 0; the separate headless initialization failure remains
under investigation.

### Measured ARM64 comparison, 18 December 2026

Windows 11 Pro build 26300 in an ARM64 Parallels VM, four virtual CPUs,
approximately 12 GiB RAM, LLVM 21.1.8, Boost 1.90.0, release static dependencies,
RelWithDebInfo A11, owner tracking enabled. Medians of three process runs:

| Workload | fcontext | WinFib |
| --- | ---: | ---: |
| Full benchmark process | 1.050 s | 3.041 s |
| Uncontended lock/unlock | 10.3 ns | 10.0 ns |
| Channel round trip | 2.342 µs | 2.690 µs |
| Fiber create/join | 0.975 µs | 10.771 µs |
| Raw continuation switch, separate five-trial run | 12.565 ns | 24.250 ns |
| Snapshot of 65 fibers, no unwind | 4.101 µs | 4.709 µs |
| Snapshot of 65 fibers, with unwind | 7.575 µs | 8.220 µs |
| Sampled peak private memory | 35.80 MiB | 70.04 MiB |

Both backends passed the four foundation executables: 105 cases passed and one
Linux CPU-pinning case skipped. A later native Windows affinity run passed all
nine cases, including inspection of the thread's actual processor-group mask.
[Raw measurements and CTest output](evidence/contexts-2026-12-18/) retain the
actual process runs. This VM comparison does not measure native x64 hardware or
Whim startup/UI throughput.

The raw benchmark warms a pair of continuations, pins its thread to the first
allowed Windows CPU and times five million round trips per trial. Each round
trip has two switches. Setup, allocation and teardown are excluded; clock-call
overhead is subtracted. The median is over five trials. This matches the shape
of [Boost's continuation benchmark](https://www.boost.org/doc/libs/latest/libs/context/doc/html/context/performance.html),
whose published 9 ns/49 ns numbers use a different x86-64 machine/toolchain.
The measured 1.9× switch advantage and 11× create/join advantage describe
different operations. Raw timings are in `fcontext-raw.txt` and `winfib-raw.txt`.

The workload also exposed dispatcher starvation in A11's scheduling policy.
Pinned contexts now receive a turn after a bounded number of worker handoffs,
allowing Boost's dispatcher to release terminated stacks under continuous
create/join traffic. Before that fix, the same workload sampled multi-GiB
private memory. `ContinuousCreateJoinBoundsCommittedStackMemory` checks the
native Windows process commit remains bounded while 8,192 children finish.

## Complete suite runners

`scripts/windows/test-native.ps1 -Preset windows-arm64-python-dev -GitRoot
C:\tools\git -OutputDirectory C:\evidence\native` uses the checked-in CTest
preset, including its test-only Unix-tool path. Select `windows-x64-python-dev`
for emulated x64 execution. The other development and Release presets remain
available. The timer regression keeps its 25 ms limit and currently fails in
the supplied VM.

`scripts/windows/test-python.ps1` requires `-Python`, `-OutputDirectory`,
`-GitRoot` and `-AudioAssetsDirectory`. Assets must already pass the fixture
provisioner's offline integrity checks. Optional `-RedisUrlFile` supplies the
authenticated test service without putting its secret in the command line;
`-OllamaModel` selects the real local model. `-LiveAudio` enables microphone
checks. `-MachineTrust` requires an administrator token for temporary public
test roots, which the tests remove. Ordinary standard-account package checks
use `test-wheel-install.ps1` and the isolated account supervisor.

Run either suite through `run-test.ps1` for visible desktop execution, bounded
duration and owned process-tree cleanup. Both helpers require an actual child
exit code and retain integer timing metadata. They do not turn a missing exit
code into success. `test-runner.ps1` accepts `-NativePreset` and `-GitRoot` to
exercise actual CTest failure propagation alongside its success, exit-7 and
timeout/descendant checks.

