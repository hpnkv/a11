# Windows package validation, 19 December 2026

The complete CPython 3.11–3.14 matrix builds for ARM64 and x64: eight wheels pass
their installed-package audits and four PE deployment regressions each. Sizes
are 12.8–13.4 MB. The second complete matrix includes the
[Git directory-link fix](directory-links-2026-12-19.md). Its CPython 3.14 wheels
each pass 138 relocated-package contracts under a standard account: 17.18 s
on ARM64 and 45.34 s under x64 emulation. Implementation-module checks find no
imports from the checkout. This checkpoint predates the subsequently discovered
[completion cleanup fix](cleanup-2026-12-19.md), so another artifact build is
required before shipping that fix. Nothing has been uploaded to PyPI.

## Provisioning and builds

Windows builds use Visual Studio 2022 Build Tools, MSVC 14.44.35207, Windows SDK
26100 and LLVM 21.1.8. Dependencies remain static; the Microsoft C++ runtime uses
its release DLL ABI. ARM64 and x64 use separate prefixes and ABI-specific wheel
build directories. The [development guide](README.md) describes the context
patch and native presets.

From a provisioned Windows checkout:

```powershell
$env:A11_LLVM_ROOT = 'C:\tools\llvm-21.1.8'
$env:A11_DEPS_PREFIX = 'C:\deps\a11-arm64'
$env:A11_WINDOWS_RUST_ROOT = 'C:\tools\a11-rust'
.\scripts\windows\build-wheels.ps1 `
  -Python C:\python\python.exe -Architecture arm64 -Jobs 4 `
  -OutputDirectory C:\artifacts\arm64
```

The interpreter needs the locked development dependencies, including
cibuildwheel 4.1.1. `scripts/build_wheels.py --platform windows --arch ARM64`
invokes the same helper. Select `AMD64` for x64 and use its separate prefix.
The ARM64 host executes x64 interpreters and binaries through Windows emulation;
those results do not measure a native x64 processor.

The provisioner caches its vcpkg state under the existing prefix mutex. Its key
contains the baseline, manifest, target architecture, MSVC/SDK versions,
triplet, adapter and provisioner hashes. Required libraries, headers and package
metadata must exist, and requested features must be present. Adding a feature
retains previously provisioned features. Whisper has its own version, compiler,
architecture and patch stamp.

Two actual x64 runs with `NoDownload=ON` take 8.38 s to record the state and
4.07 s to reuse it. Removing `hiredis.lib` invalidates that cache; the subsequent
run restores the library from cached inputs with the original SHA-256. Raw
integer stopwatch ticks and logs are retained in the evidence directory.

The Python bootstrap installs pinned uv under an architecture-specific tool
directory and locates its `bin\uv.exe`. The former `uv\uv.exe` assumption fails
on a fresh installation. The corrected x64 bootstrap provisions CPython 3.14.11
and the frozen development lock successfully.

## Defects found through actual artifacts

The first x64 speech link fails because its dependency build selects ARM source
files while Clang targets x64. The Whisper provisioner now supplies the target
system name and processor explicitly and configures a fresh cache. It reports
`AMD64` and `GGML_SYSTEM_ARCH: x86`. Both architecture presets and wheel arguments
state their target processors. All four x64 ASR/VAD inference cases pass in the
subsequent complete Python run.

A fresh static Whisper prefix also lacks the `bin` directory required by its
upstream package configuration. The provisioner creates that directory even
when no executable is built.

The Windows wheel contains the required Microsoft C++ runtime DLLs beside both
native Python packages. ARM64 uses `msvcp140.dll`,
`msvcp140_atomic_wait.dll` and `vcruntime140.dll`; x64 additionally needs
`vcruntime140_1.dll`. Copying the entire ARM64 redistributable directory also
copies an unused ARM64EC companion, which the architecture audit rejects.
The package now carries its actual import requirements. Microsoft's
[app-local deployment documentation](https://learn.microsoft.com/en-us/cpp/windows/redistributing-visual-cpp-files)
describes this deployment method.

An early wheel is 79.6 MB because source-tree package discovery copies a
367,226,880-byte `_native.pdb`, compressed to 66,362,817 bytes. Excluding debugging
symbols reduces the rebuilt wheel to 13.2 MB. The audit rejects PDB files, and
future direct-build Python PDB output stays in its architecture's build tree.

The 13.2 MB checkpoint wheel is
`a11_kit-0.10.1-cp314-cp314-win_arm64.whl`, SHA-256
`de03be612257cdfdb991c517d91d9a38c79746dfa7e3ebd40f80ac270155b66e`.
This checkpoint predates the shared expired-source deadline fix; the current
matrix rebuilds the package with that fix.

The C++ SDK relocation check also finds dependency build inputs in the installed
prefix: the whole `.build` directory, including the Boost source checkout, is
copied by the former prefix-wide installation rule. Bundling now selects the
installed `include`, `lib`, `share` and `bin` directories. The Windows relocation
check rejects build/cache/tool directories, preserves metadata timestamps on a
second installation, moves the prefix to a path containing a space, and builds
the independent installed-package consumers. The ARM64 Release SDK passes all
five consumers, the isolated core consumer and unavailable-component rejection.
Its installed CMake configuration supplies the bundled Windows OpenSSL and
zlib paths; generic GNU-driver discovery otherwise misses the `.lib` files.

The standalone Release build also exposes Boost header auto-linking in the
benchmark target. CMake supplies the MSVC-built libraries, while Clang's header
directive asks for a differently named archive. The benchmark now disables
auto-linking on Windows, as Thread already does. It links successfully.
The relocated ARM64 SDK passes its static-core machine check, all five PE image
dependency checks, and a metadata scan rejecting the original build and
dependency prefixes. Its five installed consumers, isolated core consumer and
unavailable-component rejection also pass. An SDK ZIP still needs to be rebuilt
with the latest runtime changes.

## Audit scope and evidence

`scripts/audit_wheel.py` checks every PE module, DLL and executable for its target
architecture and resolvable dependencies. It permits the matching CPython ABI
and Windows system libraries; other DLL imports require an adjacent packaged
DLL. It also rejects exported vendored SQLite symbols, multiple native A11
extensions, missing stubs, a missing console helper and debugging symbols.
Installed behavior exercises Flow resources, console entry-point discovery and
native asynchronous callbacks outside the checkout.

The four deployment regressions use the built wheel. They validate its actual
PE files, remove a required C++ runtime DLL, request the opposite architecture,
and request a different Python ABI. The complete artifact passes; each changed
requirement fails the audit.

The [evidence directory](evidence/packaging-2026-12-19/) retains the package logs,
provisioning measurements, failing and passing source-deadline regressions, and
macOS/Linux control results. The existing ARM64 and x86_64 macOS wheel binaries
also pass the unchanged Mach-O dependency and vendored-symbol checks. These are
artifact inspections, separate from the current source-tree test results.

Clean standard-account installation, relocation, the complete eight-wheel
matrix, C++ SDK archives and publishing remain active validation work. The
checkpoint's successful wheel audit does not establish those capabilities.
