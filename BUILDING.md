# Building A11

This is the contributor build guide: the development environment, the editable
Python workflow, the native C++ build, how to test both layers, and the release
wheel matrix. If you just want to *use* A11, see the
[README](README.md) (`pip install "a11-kit[llm]"`) and the
[documentation](https://docs.a11.to/); the README also has a minimal,
self-contained recipe for building and linking the C++ runtime on its own.

A11 is a Python action and streaming runtime backed by a C++20 implementation.
The Python package in `a11/` is the public, language-native API; `cpp/a11/`
contains the native implementation, and `cpp/thread/` contains its cooperative
fiber runtime. The optional-at-build-time audio SDK lives in `cpp/sdk/audio/`;
it is enabled by default with `A11_BUILD_AUDIO=ON`.

For installed and local-source C++ consumers, see the
[C++ dependency guide](doc/docs/guides/cpp-dependencies.md). CMake manages pinned
dependencies in its build directory by default. The reusable prefix below
shares them across contributor builds and Python ABIs. Per-package
`A11_USE_SYSTEM_*` switches select standard discovery.

Run all commands from the repository root.

## Kotlin and IntelliJ IDEA

Install JDK 21 and the native prerequisites below, then open the **repository
root** in IDEA and load its Gradle build. The root composite imports the Kotlin
library and example 010 together. Existing projects can link the root
`build.gradle.kts` in the Gradle tool window and reload it.

Use the Gradle wrapper and delegate builds and tests to Gradle. The shared
`.run/` configurations build the Kotlin projects, run the library checks,
and launch the WebSocket echo. `Main.kt` in example 010 is also an
application entry point.

```sh
./gradlew projects
./gradlew :a11-kotlin:check
./gradlew :a11-websocket-echo-kotlin:installDist
./gradlew :a11-websocket-echo-kotlin:run --console=plain
```

The wrapper and JDK 21 daemon criteria are shared at the repository root.
Nested `gradlew` scripts forward to that wrapper for standalone workflows.
IDEA reads Kotlin formatting from `.editorconfig`; `./gradlew kotlinFormat`
applies it and `./gradlew kotlinFormatCheck` checks it.

The Kotlin jar includes the native library for the build machine. Gradle builds
it through CMake when processing resources. The dependency prefix defaults to
`~/.cache/a11-deps/<architecture>` (macOS Apple Silicon uses `arm64`); set
`A11_DEPS_PREFIX` when using another prefix. CMake is discovered on `PATH` and
standard Homebrew locations. `-Pa11.cmake=/absolute/path/to/cmake` selects a
custom installation. These settings also work when IDEA is launched from the
Dock without a terminal's environment.

## Python and native architecture

Runtime state lives in C++. Public classes such as `Status`, `Time`,
`Duration`, wire records, `ChunkStoreReader`, `ChunkStoreWriter`, `AsyncNode`,
`NodeMap`, `Action`, `ActionRegistry`, and `Session` are the bound native class
objects, not parallel Python implementations. Thin modules under `a11/` add
Python protocols: awaitables and async iteration, subclass-friendly callback
adaptation, object serialization, and Pydantic-compatible validation, JSON,
copy, and schema methods.

`LocalChunkStore` forwards to the native in-memory store through a virtual
Python boundary. Applications can subclass it for custom stores and fault
injection while storage and synchronization remain native. Python serializer
and deserializer callbacks live in `a11.data.serialization`; they consume and
produce native chunks.

Import from the ordinary public modules (`a11`, `a11.actions`,
`a11.data.types`, and so on). Synchronous and asynchronous native failures
cross the boundary as
`a11.status.StatusException` with structured details preserved.

## Prerequisites

A11 builds its C++ libraries into a dedicated dependency prefix. Use Homebrew
(or apt/dnf/...) to install the build tools:

- Python 3.11 or newer and [uv](https://docs.astral.sh/uv/);
- CMake 3.28 or newer, Ninja, a C++20 compiler, Git, `pkg-config`, `curl`, Make,
  and Perl;
- GoogleTest for the native test build;
- pybind11 if `A11_BUILD_PYTHON=ON` in a direct CMake build.

The C++ **libraries** — Boost.Context/Fiber/Thread, OpenSSL, libcurl, nghttp2,
hiredis, nlohmann-json, uvw, PortAudio, and whisper.cpp — are built from source by
`scripts/bootstrap_wheel_deps.sh` into a per-architecture prefix, and contributor
builds use `A11_DEPS_PREFIX` to share those artifacts. This is
required on Linux **and** macOS: managed discovery restricts Boost to that prefix and, on macOS, uses the
futex/memory-ordering patch the bootstrap applies to Boost.Fiber — a Homebrew
Boost uses the plain TTAS spinlock with `A11_USE_SYSTEM_BOOST=ON`. CMake additionally fetches pinned Abseil and RE2,
the pinned SQLite amalgamation (for `A11_BUILD_SQLITE`), and, for WebRTC,
libdatachannel. SQLite is never taken from the system: it is compiled into the
extension with hidden visibility so it cannot collide with the `libsqlite3`
that CPython's own `_sqlite3` module loads into the same process. Point
`A11_SQLITE_SOURCE_DIR` at an extracted amalgamation for an offline build.

On macOS, install the tools with Homebrew:

```sh
brew install cmake googletest ninja pkg-config pybind11 uv
```

Then build the libraries into the prefix (the tool package names vary by Linux
distribution, but this library step is identical on every platform):

```sh
export A11_WHEEL_ARCH="$(uname -m)"
# One persistent, per-architecture dependency prefix, shared by the editable
# build, the CMake presets, and (on macOS) the wheel build. Avoid /tmp, which is
# cleared on reboot.
export A11_DEPS_PREFIX="$HOME/.cache/a11-deps/${A11_WHEEL_ARCH}"
export CMAKE_PREFIX_PATH="${A11_DEPS_PREFIX}${CMAKE_PREFIX_PATH:+:${CMAKE_PREFIX_PATH}}"
export OPENSSL_ROOT_DIR="${A11_DEPS_PREFIX}"
export PKG_CONFIG_PATH="${A11_DEPS_PREFIX}/lib/pkgconfig${PKG_CONFIG_PATH:+:${PKG_CONFIG_PATH}}"

# Keep this set on macOS so the dependencies and extension have the same
# deployment target. 14.4 is the minimum for the Boost.Fiber futex spinlock
# (os_sync_wait_on_address); it must match between this bootstrap and the CMake
# build below.
export MACOSX_DEPLOYMENT_TARGET="${MACOSX_DEPLOYMENT_TARGET:-14.4}"

scripts/bootstrap_wheel_deps.sh
```

That script builds Boost, OpenSSL, libcurl, nghttp2, hiredis, nlohmann-json,
uvw, PortAudio, and whisper.cpp. On Linux it also builds a static ALSA library
for PortAudio; on macOS PortAudio uses the system Core Audio frameworks and
whisper.cpp enables the system Metal and Accelerate backends.
GoogleTest must still be installed separately for `BUILD_TESTING=ON`. Keep the
exported paths in the shell used for CMake, `uv sync`, and editable rebuilds.

On macOS the script also applies `scripts/patches/boost-fiber-macos-futex.patch`
to enable Boost.Fiber's futex spinlock, and builds Boost with
`BOOST_FIBERS_SPINLOCK_TTAS_ADAPTIVE_FUTEX`. `cpp/CMakeLists.txt` defines the
same macro for the isolated static-deps build (`A11_REQUIRE_STATIC_DEPS=ON`), so
the two agree — this is why the deployment target and `A11_FIBER_SPINLOCK` (see
below) must be identical in the bootstrap shell and the CMake build. Set
`A11_FIBER_SPINLOCK=BOOST_FIBERS_SPINLOCK_TTAS_FUTEX` in both to use the plain
(non-adaptive) futex spinlock instead of the default adaptive one.

## Editable Python build

Create an environment and install the project in editable mode:

```sh
uv venv --python 3.12

# Point the build at the bootstrapped static-deps prefix. The dependency
# discovery paths must go through CMAKE_ARGS, not the CMAKE_PREFIX_PATH /
# OPENSSL_ROOT_DIR environment variables the Prerequisites block exports:
# uv builds the extension in an isolated environment and overwrites
# CMAKE_PREFIX_PATH with its own build venv, so an exported value never reaches
# the static-deps configure and Boost is not found. Values passed as -D flags in
# CMAKE_ARGS land on the cmake command line and survive.
#
# CMAKE_OSX_DEPLOYMENT_TARGET travels the same way: pass it as a cache variable
# (not only the MACOSX_DEPLOYMENT_TARGET export, which CMake may not pick up) so
# the extension is compiled with the same >= 14.4 target the prefix's Boost.Fiber
# was built with. A lower target drops the futex spinlock and fails with
# "futex not supported on this platform". Ignored on Linux.
export CMAKE_ARGS="-DA11_REQUIRE_STATIC_DEPS=ON -DA11_FETCH_MISSING_DEPS=ON \
  -DA11_DEPS_PREFIX=${A11_DEPS_PREFIX} \
  -DCMAKE_PREFIX_PATH=${A11_DEPS_PREFIX} -DOPENSSL_ROOT_DIR=${A11_DEPS_PREFIX} \
  -DCMAKE_OSX_DEPLOYMENT_TARGET=14.4"
uv sync --locked --group dev
```

`A11_DEPS_PREFIX` selects the reusable managed prefix directly. Its explicit
`-D` value survives uv's isolated build environment. Package discovery for
managed libraries uses that prefix independently of system search paths.

Any supported Python from 3.11 onward can replace 3.12. `uv sync` maps the
Python modules directly to `a11/`, while scikit-build compiles and installs the
ABI-specific native modules into `.venv`. Consequently:

- edits to `.py` files are visible to the next Python process immediately;
- edits to C++ files are not visible until the editable extension is rebuilt.

For an ordinary C++ edit, rebuild and install the extension with the editable
loader hook:

```sh
.venv/bin/python -c \
  'import a11._native as native; native.__loader__.rebuild()'
```

Run tests in a **new process** after this command. The rebuild process imports
the old extension to reach its loader, and a loaded native module cannot be
replaced within that same process.

The hook only runs `cmake --build` and `cmake --install` against the build tree
that `uv sync` already configured under `build/editable/<wheel-tag>`; it does
not configure that tree. When the tree is absent — a fresh clone before the
first `uv sync`, or after `build/` was deleted — the rebuild fails with:

```
Error: not a CMake build directory (missing CMakeCache.txt)
```

Recreating the editable build tree fixes this. The same command is also required
after changing `pyproject.toml`, the CMake install layout, build options, or the
Python interpreter, since each invalidates the configured tree or the editable
metadata:

```sh
uv sync --locked --group dev --reinstall-package a11-kit
```

`--reinstall-package` takes the distribution name (`a11-kit`, from
`pyproject.toml`'s `[project] name`), not the import name (`a11`). Passing
`a11` matches nothing, so `uv sync` silently reports `Checked N packages` and
does **not** recreate the build tree — the next `native.__loader__.rebuild()`
still fails with the same `CMakeCache.txt` error. There is no warning when this
happens, so always double-check with:

```sh
ls build/editable/*/CMakeCache.txt
```

The active files can be checked without relying on shell activation:

```sh
.venv/bin/python - <<'PY'
from pathlib import Path
import a11
import a11._native

root = Path.cwd().resolve()
python_source = Path(a11.__file__).resolve()
native_module = Path(a11._native.__file__).resolve()

print("Python source:", python_source)
print("native module:", native_module)
assert python_source.is_relative_to(root)
PY
```

It is expected for the editable native module to live under `.venv`; the
explicit rebuild above installs the current C++ output there.

## Native C++ build

Build the native libraries and C++ tests through the CMake presets in
`CMakePresets.json`. A preset encodes every discovery setting the static-deps
build needs — the prefix on `CMAKE_PREFIX_PATH`/`OPENSSL_ROOT_DIR`,
`PKG_CONFIG_PATH` and the macOS deployment target — so the
command line, CLion, and VS Code share one configuration. The spinlock policy
uses the platform default unless `A11_FIBER_SPINLOCK` is supplied. The presets enable `A11_BUILD_PYTHON` and native tests. Direct native
configurations default Python bindings off; use `-DA11_BUILD_PYTHON=OFF` with a
preset when only the C++ targets are needed.

Export `A11_DEPS_PREFIX` first (see [Prerequisites](#prerequisites)); the presets
read it from the environment.

```sh
cmake --preset debug            # configures cmake-build-debug/
cmake --build --preset debug -j 8
ctest --preset debug
```

The `release` preset works the same way (`RelWithDebInfo`, into
`cmake-build-release/`). These two preset trees are the only hand-driven native
build directories; scikit-build keeps its own trees under `build/` (see
[Editable Python build](#editable-python-build)), so reconfiguring or deleting a
`cmake-build-*` tree never disturbs the editable extension.

Audio capture and local speech recognition are built by default. Configure
with `-DA11_BUILD_AUDIO=OFF` when a deployment does not need PortAudio or
whisper.cpp; this also omits the native Python audio bindings.

The native suite consists of `thread_test`, which exercises the cooperative
runtime, and `a11_core_test`, which aggregates the A11 component tests. A
focused test can be run directly with a GoogleTest filter, for example:

```sh
cmake-build-debug/cpp/thread/thread_test \
  --gtest_filter='ThreadSelectTest.*:ThreadFiberTest.*'
```

To verify that the installed CMake package can be consumed outside the source
tree, run (the script defaults to `cmake-build-debug`):

```sh
scripts/smoke_cmake_install.sh
```

When changing toolchains or dependency prefixes, reconfigure from scratch with
`cmake --preset debug --fresh`. A normal source edit only needs
`cmake --build --preset debug`.

## Developing in CLion (or another CMake IDE)

CLion, VS Code, and the command line all use the same presets (see
[Native C++ build](#native-c-build)), so the only extra step for an IDE is making
`A11_DEPS_PREFIX` visible — without it the static-deps configure fails with
`Boost_DIR-NOTFOUND` (the isolated build is pinned to the prefix) or, on macOS,
`"futex not supported"` (the deployment target is unset).

1. **Bootstrap the dependency prefix once** (see [Prerequisites](#prerequisites))
   and note the `A11_DEPS_PREFIX` you used.

2. **Let the IDE see `A11_DEPS_PREFIX`.** A GUI-launched CLion does *not* inherit
   your shell, so pick one:
   - launch it from a terminal that has `A11_DEPS_PREFIX` exported; or
   - add `A11_DEPS_PREFIX` to the CMake profile's *Environment* field
     (Settings → Build, Execution, Deployment → CMake); or
   - create a git-ignored `CMakeUserPresets.json` that hard-codes the absolute
     paths, for example:

     ```json
     {
       "version": 6,
       "configurePresets": [
         {
           "name": "debug-local",
           "inherits": "debug",
           "cacheVariables": {
             "CMAKE_PREFIX_PATH": "/Users/me/.cache/a11-deps/arm64",
             "OPENSSL_ROOT_DIR": "/Users/me/.cache/a11-deps/arm64"
           },
           "environment": {
             "PKG_CONFIG_PATH": "/Users/me/.cache/a11-deps/arm64/lib/pkgconfig"
           }
         }
       ]
     }
     ```

3. **Select a preset.** CLion detects `CMakePresets.json` and lists `debug` and
   `release` under Settings → CMake (enable them); the command-line equivalents
   are `cmake --preset debug`, `cmake --build --preset debug`, and
   `ctest --preset debug`.

The macOS deployment target in the presets is `14.4`. The spinlock defaults to
adaptive TTAS futex on macOS and plain TTAS on Linux; an explicit
`A11_FIBER_SPINLOCK` must match the dependency prefix. The presets enable native
tests and Python bindings, using installed GoogleTest and pybind11 packages.
`uv sync` maintains the separate editable extension build.

## Testing both layers

`pytest` alone does not rebuild C++. For a change that touches C++ or a
binding, use this sequence:

```sh
# 1. Compile and test the C++ implementation.
cmake --build --preset debug -j 8
ctest --preset debug

# 2. Compile and install that source revision for the editable Python package.
#    This command must finish before pytest starts in its separate process.
#    If it reports a missing CMakeCache.txt, the editable build tree is not
#    configured — recreate it with the reinstall command in "Editable Python
#    build", then rerun this step.
.venv/bin/python -c \
  'import a11._native as native; native.__loader__.rebuild()'

# 3. Exercise the cross-language boundary, then the complete Python contract.
.venv/bin/python -m pytest -q a11/tests/test_native_bindings.py
.venv/bin/python -m pytest -q

# 4. Check exported native targets when public headers or linkage changed.
scripts/smoke_cmake_install.sh
```

Use the following minimum checks for each kind of change:

| Changed files                     | Required checks                                                |
|-----------------------------------|----------------------------------------------------------------|
| `a11/**/*.py`                     | Full pytest suite                                              |
| `cpp/thread/**`                   | Rebuild; `thread_test`; editable native rebuild; full pytest   |
| `cpp/a11/**`                      | Rebuild; `a11_core_test`; editable native rebuild; full pytest |
| `cpp/python/**`                   | Editable native rebuild; native binding tests; full pytest     |
| Public headers or CMake linkage   | Native suites and install smoke test                           |
| `pyproject.toml` or wheel scripts | Editable reinstall and at least one wheel build/audit          |

Formatting and lock-file checks are:

Use clang-format 15 or newer. The root `.clang-format` inserts braces around
control-statement bodies. In IntelliJ IDEA with C/C++ support, enable
**Editor → Code Style → C/C++ → Clang-Format** and
**Tools → Actions on Save → Reformat code → Whole file**. Use the same
formatter version for command-line runs and IDE saves.

```sh
find cpp -type f \( -name '*.cc' -o -name '*.h' \) \
  -exec clang-format --dry-run --Werror {} +
.venv/bin/python -m black --check a11 scripts
uv lock --check
bash -n scripts/bootstrap_wheel_deps.sh scripts/smoke_cmake_install.sh
```

## Building wheels

The matrix is configured in `pyproject.toml` and orchestrated by
`scripts/build_wheels.py`:

- CPython 3.11, 3.12, 3.13, and 3.14;
- macOS x86_64 and arm64 (deployment target 14.4, required by the Boost.Fiber
  futex spinlock — see [Prerequisites](#prerequisites));
- manylinux x86_64 and aarch64.

The wheels are architecture-specific. Do not create `universal2` wheels:
Boost.Context includes architecture-specific assembly.

`build_wheels.py` needs no environment set up by hand. It exports the deps
prefix per platform/arch; `scripts/bootstrap_wheel_deps.sh` (run automatically
as cibuildwheel's `before-all`) builds the static dependencies (Boost, OpenSSL,
curl, nghttp2, hiredis, nlohmann-json, uvw, PortAudio, whisper.cpp, and ALSA on
Linux) into that prefix, and CMake discovers them from it. It also preflights
prerequisites and prints a clear message instead of failing deep in a build.

### Before you build

```sh
# Development tools (cibuildwheel, stub generators, linters).
uv sync --locked --group dev
```

- **Linux wheels** need Docker running. `build_wheels.py` checks this up front
  and stops with a clear message if it is not. Building a *non-native* Linux
  architecture (for example x86_64 on Apple silicon) additionally needs
  QEMU/binfmt and is slow; prefer building Linux wheels on a Linux/CI host.
- **macOS wheels** are built against the official python.org CPython framework
  builds under `/Library/Frameworks/Python.framework/Versions/` (the uv-managed
  interpreters in `.venv` cannot stand in for them). `build_wheels.py` skips any
  targeted version whose framework is missing and prints which — install the
  version from python.org for a complete matrix. Check what is present with:

  ```sh
  ls /Library/Frameworks/Python.framework/Versions/
  ```

### Commands

```sh
# Iterate: build only the host OS's wheels, native architecture first.
.venv/bin/python scripts/build_wheels.py

# One platform explicitly.
.venv/bin/python scripts/build_wheels.py --platform macos
.venv/bin/python scripts/build_wheels.py --platform linux

# Full release matrix (macOS + Linux). Linux needs Docker; run on a Linux/CI
# host to avoid QEMU. macOS wheels can only be built on macOS.
.venv/bin/python scripts/build_wheels.py --platform all

# Alternate output directory (default is dist/).
.venv/bin/python scripts/build_wheels.py --platform linux --output-dir dist/linux
```

List the builds without compiling them:

```sh
.venv/bin/python -m cibuildwheel --print-build-identifiers --platform macos
.venv/bin/python -m cibuildwheel --print-build-identifiers --platform linux
```

Each platform/architecture gets an isolated static dependency prefix and
ABI-specific `build/wheel/<wheel-tag>` directory, while editable builds use
`build/editable/<wheel-tag>`. A temporary wheel interpreter therefore cannot
invalidate the editable rebuild tree, and a native module from one interpreter
cannot leak into another wheel.

### Resume a release

The Release A11 workflow accepts a source commit and reuses tested artifacts
after a runner-capacity failure. Select the release tag, full source SHA and
an available native ARM image:

```sh
gh workflow run release.yml --ref main \
  -f release_tag=a11-vX.Y.Z -f source_ref=FULL_COMMIT_SHA \
  -f macos_runner=macos-26 \
  -f reuse_linux_run=RUN_ID -f reuse_windows_run=RUN_ID
```

Each reuse input is optional and requires an earlier release-workflow run at
the selected source commit. Linux reuse supplies eight wheels, the Linux SDK
and source distribution; Windows reuse supplies eight wheels and both Windows
SDKs. Publication requires all 20 wheels, one source distribution and four SDK
archives. The workflow binds the release tag to the validated source commit.

When hosted macOS runners cannot be acquired, build all four ARM64 wheels from
an isolated checkout of the selected commit and run the wheel audits above.
Build the macOS C++ SDK and run `scripts/smoke_cmake_install.sh` against its
build directory. Attach these five artifacts to a draft GitHub release whose
tag points to that commit, and pass `reuse_macos_release=a11-vX.Y.Z`. The
publishing job verifies the tag, downloads the macOS artifacts, checks the
complete matrix, uploads to PyPI and publishes the GitHub release.

### Audit

Every wheel is tested by `scripts/audit_wheel.py` inside cibuildwheel's clean
test environment. The audit:

- imports `a11._native` and the Abseil status caster;
- requires exactly one ABI-specific `a11/_native` module;
- rejects universal wheels;
- rejects non-system dynamic dependencies; and
- rejects absolute or otherwise non-relocatable RPATH/RUNPATH entries.

Failed release jobs retain the audited wheels as
`failed-wheel-audit-<platform>-<arch>` artifacts. Python's fault handler reports
the active Python frames when an audit crashes.

`build_wheels.py` audits every wheel it can execute on the build host: native
wheels always, and an x86_64 wheel cross-built on Apple silicon when Rosetta 2
is present. Only genuinely unrunnable wheels (an arm64 wheel on an x86_64 host)
have their audit skipped, and the script prints a notice naming them — run the
matrix on that architecture to audit those.

### Troubleshooting

| Symptom | Cause and fix |
|---|---|
| `Could NOT find Boost` (or another dep) at CMake configure | The deps prefix is missing or incomplete. Delete it (`rm -rf "$HOME/.cache/a11-deps/"*` for editable/macOS-wheel builds; Linux wheels rebuild `/opt/a11-deps-*` inside the container automatically) and rebuild; the bootstrap re-runs. Static builds are pinned to the prefix, so this fails loudly instead of silently using a system/Homebrew Boost. |
| `symbol not found in flat namespace '_jump_fcontext'` at import/audit | A Boost.Context prefix built before the assembly-ABI fix. Delete the prefix and rebuild. Per-package `.a11-dep-*` stamps record the architecture, deployment target, and Boost spinlock policy. |
| `"futex not supported on this platform"` at CMake/compile on macOS | The macOS deployment target is below 14.4. Keep `MACOSX_DEPLOYMENT_TARGET=14.4` in both the bootstrap shell and the CMake build. |
| Fiber crashes/corruption only in a hand-rolled build | The Boost.Fiber spinlock macro differs between the deps prefix and the A11 compile. Use the same `A11_FIBER_SPINLOCK` (adaptive TTAS futex on macOS, plain TTAS on Linux) for both, and rebuild the prefix if you change it. |
| Linux build stops immediately citing Docker | Start Docker (or Colima) and retry, or build Linux wheels on a Linux host. |
| A macOS CPython version is skipped with a notice | Its python.org framework is not installed; install that version from python.org. |

## Mobile builds (iOS and Android)

A11 builds static C++20 SDKs, the shared C11 boundary (`a11::c_api`), a Swift 6
package (`Package.swift`, `swift/`), a coroutine Kotlin JVM/Android library
(`kotlin/`, `android/`), and cross-built embedded Python 3.13/3.14 wheels for
four mobile targets:

- `ios-arm64` (iOS 17.4+, `iphoneos`)
- `ios-sim-arm64` (iOS 17.4+, `iphonesimulator`)
- `android-arm64-v8a` (API 28+, NDK r28+, 16 KiB page-aligned)
- `android-x86_64` (API 28+, NDK r28+, 16 KiB page-aligned)

### Bootstrap mobile dependencies

Build each target's static dependency prefix (Boost.Context/Fiber, OpenSSL,
zstd, libcurl, nlohmann-json, nghttp2, nghttp3, ngtcp2, hiredis, uvw/libuv,
and whisper.cpp/ggml-cpu) into `~/.cache/a11-deps/<target>`:

```sh
scripts/bootstrap_mobile_deps.sh ios-sim-arm64
scripts/bootstrap_mobile_deps.sh ios-arm64
scripts/bootstrap_mobile_deps.sh android-arm64-v8a
scripts/bootstrap_mobile_deps.sh android-x86_64
```

On iOS 17.4+, `scripts/bootstrap_mobile_deps.sh` applies the Apple futex patch
so Boost.Fiber waits with `os_sync_wait_on_address`. On Android, set
`ANDROID_NDK_HOME` to NDK r28c or later (`$ANDROID_HOME/ndk/28.2.13676358`).

### Configure, build, and install mobile C++ SDKs

Use the mobile presets in `CMakePresets.json` with `A11_DEPS_PREFIX` pointing
at each target's bootstrapped prefix:

```sh
A11_DEPS_PREFIX="$HOME/.cache/a11-deps/ios-sim-arm64" \
  cmake --preset ios-sim-arm64-release
A11_DEPS_PREFIX="$HOME/.cache/a11-deps/ios-sim-arm64" \
  cmake --build --preset ios-sim-arm64-release --parallel 8
cmake --install cmake-build-ios-sim-arm64-release --prefix dist/a11-cpp-ios-sim-arm64

A11_DEPS_PREFIX="$HOME/.cache/a11-deps/ios-arm64" \
  cmake --preset ios-arm64-release
A11_DEPS_PREFIX="$HOME/.cache/a11-deps/ios-arm64" \
  cmake --build --preset ios-arm64-release --parallel 8
cmake --install cmake-build-ios-arm64-release --prefix dist/a11-cpp-ios-arm64

A11_DEPS_PREFIX="$HOME/.cache/a11-deps/android-arm64-v8a" \
  cmake --preset android-arm64-v8a-release
A11_DEPS_PREFIX="$HOME/.cache/a11-deps/android-arm64-v8a" \
  cmake --build --preset android-arm64-v8a-release --parallel 8
cmake --install cmake-build-android-arm64-v8a-release --prefix dist/a11-cpp-android-arm64-v8a

A11_DEPS_PREFIX="$HOME/.cache/a11-deps/android-x86_64" \
  cmake --preset android-x86_64-release
A11_DEPS_PREFIX="$HOME/.cache/a11-deps/android-x86_64" \
  cmake --build --preset android-x86_64-release --parallel 8
cmake --install cmake-build-android-x86_64-release --prefix dist/a11-cpp-android-x86_64
```

### Run mobile simulator and emulator tests

Boot an iOS Simulator device and run native C++ test binaries with
`xcrun simctl spawn` (and Swift `A11Tests` with `xcodebuild test`):

```sh
SIM_UDID="$(xcrun simctl list devices available | grep -m1 'iPhone' | sed -E 's/.*\(([0-9A-F-]+)\).*/\1/')"
xcrun simctl boot "$SIM_UDID" || true
xcrun simctl bootstatus "$SIM_UDID" -b
SIMCTL_CHILD_A11_FIBER_WATCHDOG=30 xcrun simctl spawn "$SIM_UDID" \
  "$PWD/cmake-build-ios-sim-arm64-release/cpp/tests/a11_core_test.app/a11_core_test"
```

### Package Swift and Android AAR

Bundle `A11C.xcframework` from the installed iOS device and simulator builds:

```sh
scripts/package_ios_xcframework.sh \
  --sim-prefix dist/a11-cpp-ios-sim-arm64 \
  --dev-prefix dist/a11-cpp-ios-arm64 \
  --output dist/xcframework/A11C.xcframework
```

Stage both Android JNI shared libraries and assemble the Android AAR:

```sh
mkdir -p android/build/staged-jniLibs/arm64-v8a android/build/staged-jniLibs/x86_64
cp cmake-build-android-arm64-v8a-release/cpp/liba11_jvm.so android/build/staged-jniLibs/arm64-v8a/
cp cmake-build-android-x86_64-release/cpp/liba11_jvm.so android/build/staged-jniLibs/x86_64/
./gradlew -p android assembleRelease connectedDebugAndroidTest
zipalign -c -P 16 -v 4 android/build/outputs/apk/androidTest/debug/a11-android-debug-androidTest.apk
```

### Cross-build embedded Python mobile wheels

Mobile wheels target GIL-enabled CPython 3.13 and 3.14 as build inputs for
applications embedding their own Python runtime (PEP 730 / PEP 738). Point
`--target-python-root` (or `A11_IOS_PYTHON_ROOT` / `A11_ANDROID_PYTHON_ROOT`)
at the matching target CPython SDK:

```sh
.venv/bin/python scripts/build_wheels.py --platform ios --target-python-root /path/to/ios-cpython
.venv/bin/python scripts/build_wheels.py --platform android --target-python-root /path/to/android-cpython
```

See [doc/mobile/README.md](doc/mobile/README.md) and
[doc/mobile/validation-report.md](doc/mobile/validation-report.md) for
permissions, capability coverage, simulator/emulator test runs, and unresolved
third-party Python wheel dependencies (`msgpack`, `ormsgpack`, `pydantic-core`).
