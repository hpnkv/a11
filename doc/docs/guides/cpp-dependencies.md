# Link A11 from a C++ project

Use `a11::service` for the action and streaming runtime, or select a smaller
component such as `a11::core`, `a11::data`, `a11::flow_lang`, or
`a11::flow_runtime`. Each target supplies its include directories, C++20
requirement, and transitive link dependencies.

## Build and install the SDK

Install a C++20 compiler, CMake 3.28 or newer, Ninja, Git, curl, Make, and Perl.
On macOS, the minimum deployment target is 14.4. The supported managed builds
use one target architecture per build directory.

```sh
cmake -S /path/to/a11/cpp -B build/a11 -G Ninja \
  -DCMAKE_BUILD_TYPE=Release \
  -DBUILD_TESTING=OFF \
  -DCMAKE_INSTALL_PREFIX="$PWD/install/a11"
cmake --build build/a11 --parallel 8
cmake --install build/a11
```

Pinned dependencies are downloaded and compiled during the first configure or
build. Dependencies built by the bootstrap occupy
`<a11-binary-directory>/_deps/a11-prefix`; FetchContent sources and targets
occupy that build's `_deps` directory. Subsequent configurations reuse them.
`A11_DEPS_JOBS` controls bootstrap parallelism and defaults to 8. Per-package
stamps skip completed builds; a per-prefix lock coordinates concurrent
configurations. Bootstrap downloads, sources, and build files persist under
`<prefix>/.a11-build`, so interrupted package builds retain their compilation
outputs. `A11_DEPS_BUILD_DIR` selects another work directory. Each architecture and
dependency prefix uses a separate work directory. These build files are
excluded from the installed SDK.

Pinned FetchContent checkouts default to disconnected updates. Set
`FETCHCONTENT_UPDATES_DISCONNECTED=OFF` when a changed pin requires fetching a
revision absent from the local checkout.

The standalone installation bundles the managed prefix under `lib/a11/deps`
(or the configured `CMAKE_INSTALL_LIBDIR`), including static archives, public
headers, CMake metadata, and licences. A11's package discovers that prefix
relative to its installation. The installed SDK can be moved without retaining
the producer's source directory, build directory, or dependency prefix.
`A11_BUNDLE_DEPENDENCIES=OFF` produces an installation whose consumers supply
the external dependency packages themselves.

## Consume an installed SDK

```cmake
cmake_minimum_required(VERSION 3.28)
project(my_agent LANGUAGES CXX)
find_package(a11 CONFIG REQUIRED)
add_executable(my_agent main.cc)
target_link_libraries(my_agent PRIVATE a11::service)
```

```sh
cmake -S . -B build -G Ninja -DCMAKE_PREFIX_PATH=/path/to/a11/install
cmake --build build
```

Select components to discover only their dependency closure:

```cmake
find_package(a11 CONFIG REQUIRED COMPONENTS core flow_lang)
target_link_libraries(my_agent PRIVATE a11::core a11::flow_lang)
```

Without `COMPONENTS`, discovery includes every installed library component.
Component names match target suffixes: `core`, `data`, `concurrency`, `thread`,
`stores`, `net`, `nodes`, `actions`, `service`, `obs`, `regex`, `uv`, `flow_lang`,
`flow_runtime`, and `llm_context`. Optional features add `redis`, `sqlite3`,
`audio`, `audio_actions`, `http_actions`, `nghttp2`, `flow_actions`, and
`flow_interpreter_lib`. An unavailable required component makes discovery fail.

A11's libraries compile with exceptions disabled. Consumer translation units
can enable or disable exceptions independently.

## Develop against a checkout

Use a consumer-defined source path to switch between an installed package and
a checkout while keeping the same link targets:

```cmake
set(A11_SOURCE_DIR "" CACHE PATH "Optional A11 checkout")
if(A11_SOURCE_DIR)
  add_subdirectory("${A11_SOURCE_DIR}"
                   "${CMAKE_CURRENT_BINARY_DIR}/a11" EXCLUDE_FROM_ALL)
else()
  find_package(a11 CONFIG REQUIRED)
endif()
add_executable(my_agent main.cc)
target_link_libraries(my_agent PRIVATE a11::service)
```

```sh
cmake -S . -B build -G Ninja -DA11_SOURCE_DIR=/path/to/a11
cmake --build build --target my_agent
```

Both the repository root and its `cpp/` directory support `add_subdirectory`.
A11 objects belong to the downstream build directory, and edits to A11 sources
participate in its incremental build. The checkout's standalone preset builds
remain independent.

FetchContent also supports a local checkout:

```cmake
include(FetchContent)
FetchContent_Declare(a11 SOURCE_DIR /path/to/a11 OVERRIDE_FIND_PACKAGE)
FetchContent_MakeAvailable(a11)
find_package(a11 CONFIG REQUIRED)
target_link_libraries(my_agent PRIVATE a11::service)
```

An installed package imports compiled artifacts. Automatic source rebuilding
uses the shared build graph provided by `add_subdirectory` or FetchContent.
A11 does not publish a package for importing its standalone build directory.

## Choose dependency discovery

Every switch below defaults to `OFF`. Managed mode guarantees the pinned
sources or a managed prefix; system mode calls `find_package` with its normal
search paths, including `CMAKE_PREFIX_PATH`, package-specific `*_DIR` hints,
and dependency providers. A missing system package produces a configuration
error. The static-library checks apply in both modes.

| Switch | Discovered package |
| --- | --- |
| `A11_USE_SYSTEM_ABSEIL` | `absl`, exactly 20260526 |
| `A11_USE_SYSTEM_RE2` | `re2` |
| `A11_USE_SYSTEM_OPENTELEMETRY` | `opentelemetry-cpp`, exactly 1.16.1 |
| `A11_USE_SYSTEM_BOOST` | `Boost` 1.82+, Context, Fiber, Thread |
| `A11_USE_SYSTEM_NLOHMANN_JSON` | `nlohmann_json`, exactly 3.12.0 |
| `A11_USE_SYSTEM_OPENSSL` | `OpenSSL` |
| `A11_USE_SYSTEM_CURL` | `CURL` |
| `A11_USE_SYSTEM_UVW` | `uvw`, including static libuv |
| `A11_USE_SYSTEM_NGHTTP2` | `nghttp2`, static target |
| `A11_USE_SYSTEM_HIREDIS` | `hiredis` 1.3+ |
| `A11_USE_SYSTEM_PORTAUDIO` | `portaudio` |
| `A11_USE_SYSTEM_WHISPER` | `whisper`, including static GGML |
| `A11_USE_SYSTEM_LIBDATACHANNEL` | `LibDataChannel` |
| `A11_USE_SYSTEM_MIMALLOC` | `mimalloc` 2.1+ |
| `A11_USE_SYSTEM_PYBIND11` | `pybind11` 3.0+ when bindings are enabled |
| `A11_USE_SYSTEM_GTEST` | `GTest` when tests are enabled |

OpenSSL supplies action authorization crypto in every runtime build. Only
enabled features discover their optional packages. SQLite uses the pinned,
hidden amalgamation; `A11_SQLITE_SOURCE_DIR` supplies its source for offline
builds. Managed libdatachannel includes A11's transport patches; a system build
supplies its own libdatachannel. On macOS, system Boost defaults to the plain
TTAS spinlock; managed Boost includes the futex patch and defaults to adaptive
TTAS futex. An explicit `A11_FIBER_SPINLOCK` must match the Boost build.

When a parent project owns dependency targets, enable the corresponding
`A11_USE_SYSTEM_*` switches. Managed mode checks that imported archives and
headers resolve inside its managed prefix.

For example, discover an existing uvw package while managing other dependencies:

```sh
cmake -S /path/to/a11/cpp -B build/a11 -G Ninja \
  -DA11_USE_SYSTEM_UVW=ON -DCMAKE_PREFIX_PATH=/path/to/uvw
```

Automatic allocator selection can fall back to the system allocator when a
system allocator package is absent.

System packages remain external to the installed SDK. Its consumers need
compatible package installations. The package checks the Abseil, JSON,
OpenTelemetry, and Boost versions used by A11.

Set the cache variable or environment variable `A11_DEPS_PREFIX` to reuse a
managed prefix, including one produced by `scripts/bootstrap_wheel_deps.sh`.
This explicitly shares dependency artifacts across build directories:

```sh
export A11_DEPS_PREFIX="$HOME/.cache/a11-deps/$(uname -m)"
cmake -S /path/to/a11/cpp -B build/a11 -G Ninja
```

For an offline configure, set `A11_FETCH_MISSING_DEPS=OFF`, provide the managed
prefix or select installed system packages, and supply cached FetchContent
sources with their standard `FETCHCONTENT_SOURCE_DIR_<NAME>` variables. The
source names are `ABSEIL-CPP`, `RE2`, `OPENTELEMETRY-CPP`, `SQLITE3`, and
`LIBDATACHANNEL`, plus `GOOGLETEST`, `PYBIND11`, and `PYBIND11_ABSEIL`
when the corresponding tests or bindings are enabled.

## Select build features

The runtime's optional HTTP, WebRTC, Redis, SQLite, audio, and Flow action
libraries retain their `A11_BUILD_*` switches. WebRTC and audio require HTTP.
A minimal runtime configuration is:

```sh
cmake -S /path/to/a11/cpp -B build/a11 -G Ninja \
  -DBUILD_TESTING=OFF -DA11_BUILD_HTTP=OFF -DA11_BUILD_WEBRTC=OFF \
  -DA11_BUILD_REDIS=OFF -DA11_BUILD_SQLITE=OFF -DA11_BUILD_AUDIO=OFF \
  -DA11_BUILD_FLOW_ACTIONS=OFF -DA11_WITH_OTLP_HTTP=OFF
```

`A11_BUILD_PYTHON` defaults to `OFF`; wheel and editable Python builds enable
it explicitly. `A11_BUILD_TESTING` follows `BUILD_TESTING` in a standalone
build and defaults to `OFF` when embedded. `A11_BUILD_FLOW_TOOL` and
`A11_BUILD_FLOW_INTERPRETER` default on for standalone native builds and off
for embedded and wheel builds. The interpreter library remains available with
`A11_BUILD_FLOW_ACTIONS=ON` independently of its executable.

## Verify consumer configurations

```sh
scripts/smoke_cmake_install.sh cmake-build-debug
scripts/smoke_cmake_source.sh
```

The installed test moves the SDK, builds component consumers, and checks core
discovery with unrelated packages disabled. The source test checks parent
settings, shared-library linkage, source-change rebuilding, and unchanged
builds. Additional `-D` arguments to the source script select feature switches
or dependency discovery settings.


OpenTelemetry's trace, in-memory and ostream targets use its pinned source tree
without fetching vendored Git submodules. Optional exporter, example and test
submodules are not part of A11's telemetry dependency graph. This also avoids
cloning a second JSON library during a fresh IDE configuration. The dependency
fetch regression test runs against a local Git fixture with an unavailable JSON
submodule: `python3 -m unittest scripts.tests.test_dependency_fetch`.

## Build I/O and search without the runtime

`-DA11_BUILD_RUNTIME=OFF` configures `a11::io`, `a11::search` and their low-level
dependencies. It omits discovery and configuration of application transports,
telemetry, JSON, Actions and language bindings. `-DA11_BUILD_SEARCH=OFF` also
omits RE2. Highway acceleration is enabled by default on supported toolchains;
`-DA11_IO_HIGHWAY=OFF` selects the portable path. See
[Search and process native byte sources](io-search.md) for source adapters,
indexes, shared execution resources and optional shared-memory administration.

HTTP/3 adds static nghttp3 1.20.0 and ngtcp2 1.27.0 archives, including
ngtcp2’s OpenSSL crypto adapter. The managed dependency scripts build these
against A11’s OpenSSL 3.5 prefix.
