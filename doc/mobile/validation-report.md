# Mobile Validation Report

Date: 2026-12-27
Host: macOS arm64 (Apple Silicon)
Toolchains: Apple Clang 21 / Xcode iOS 26.5 SDK (`minos 17.4`), iOS 26.5 Simulator (`iPhone 17 Pro`, `23F77`), Android NDK r28c (`28.2.13676358`, Clang 19), JDK 21 (Temurin 21.0.11), AGP 8.7.3, CMake 3.28+, Swift 6, Rust (`rustc`/`cargo`), Go 1.24+

## Target matrix

| Target | Minimum OS / ABI | Page size tested | Dependency prefix | Build & install | Binary audit | Runtime tests |
| --- | --- | --- | --- | --- | --- | --- |
| `ios-sim-arm64` | iOS 17.4 (`iphonesimulator`, `arm64`) | 16 KiB (`iPhone 17 Pro`, iOS 26.5 Simulator) | 11 static libraries | Pass (`dist/a11-cpp-ios-sim-arm64`, `dist/xcframework/A11C.xcframework`) | Pass (`minos 17.4`, ABI 2.2 headers, `PrivacyInfo.xcprivacy` OK, zero `_sendmsg_x`/`_recvmsg_x`, Swift 6 strict typecheck) | Pass (all 25 C++ suites: 1,917 passed, 0 failed; Swift `A11Tests` 9/9 passed; relocated CMake smoke executed in Simulator) |
| `ios-arm64` | iOS 17.4 (`iphoneos`, `arm64`) | — | 11 static libraries | Pass (`dist/a11-cpp-ios-arm64`, `dist/xcframework/A11C.xcframework`) | Pass (`minos 17.4`, ABI 2.2 headers, `PrivacyInfo.xcprivacy` OK, zero `_sendmsg_x`/`_recvmsg_x`, Swift 6 strict typecheck) | Open (requires a physical signed iOS device) |
| `android-arm64-v8a` | Android API 28 (`arm64-v8a`) | 4 KiB & 16 KiB emulators (API 36) | 11 static libraries | Pass (`dist/a11-cpp-android-arm64-v8a`) | Pass (`PT_LOAD` `0x4000`, static `libc++`, NDK-only `DT_NEEDED`, `zipalign -P 16` OK) | Pass (C++ suites, ABI 2.2 C11 conformance, Android AAR instrumentation) |
| `android-x86_64` | Android API 28 (`x86_64`) | Host audit + AAR `zipalign -P 16` | 11 static libraries | Pass (`dist/a11-cpp-android-x86_64`) | Pass (`PT_LOAD` `0x4000`, static `libc++`, NDK-only `DT_NEEDED`, `zipalign -P 16` OK) | Open (requires an `x86_64` emulator host; covered in Linux `x86_64` CI) |

## Live iOS 26.5 Simulator test results (`iPhone 17 Pro`, `arm64`, 16 KiB page size)

Executed via `SIMCTL_CHILD_A11_FIBER_WATCHDOG=30 xcrun simctl spawn` on booted `iPhone 17 Pro` (`com.apple.CoreSimulator.SimRuntime.iOS-26-5`) and `xcodebuild test -scheme A11` against `dist/xcframework/A11C.xcframework`:

| Suite | Result | Duration | Notes |
| --- | --- | --- | --- |
| `thread_test` | 45/45 passed | 2906 ms | Boost.Context `fcontext` arm64 Mach-O, `os_sync_wait_on_address`, cancellation, `Select`, `SleepFor` |
| `fiber_introspect_test` | 11/11 passed | 2114 ms | Frame-pointer stack walking on parked fibers inside iOS Simulator |
| `thread_affinity_test` | 8/9 passed (1 skipped) | 0 ms | Apple platforms do not expose per-core CPU affinity |
| `a11_mobile_process_test` | 2/2 passed | 0 ms | Local child process and PTY factories return `UNIMPLEMENTED` |
| `a11_c_api_conformance_test` | Pass (0 leaked handles) | — | `ABI 2.2 os=ios-simulator arch=arm64 page=16384 features=0xc7ff`, batch 64 put+take 351 us |
| `a11_allocator_test` | 1/1 passed | 0 ms | System allocator active |
| `a11_factory_test` | 8/8 passed | 0 ms | Factory construction and lifecycle |
| `a11_future_teardown_test` | Pass (exit 0) | — | Future teardown ordering |
| `a11_uv_test` | 1/1 passed | 0 ms | libuv event loop lifecycle |
| `a11_concurrency_test` | 102/102 passed | 1439 ms | Futures, channels, WaitGroup, cancellation |
| `a11_sqlite_test` | 22/22 passed | 331 ms | Vendored SQLite chunk store persistence and WAL recovery |
| `a11_io_search_test` | 66/66 passed | 252 ms | I/O buffers, mmap, unlinked private shared memory, regex search |
| `a11_flow_test` | 509/509 passed | 230 ms | Lexer, parser, resolver, formatter, diagnostics, completion |
| `a11_flow_module_codec_test` | 4/4 passed | 10 ms | Flow module codec |
| `a11_flow_runtime_test` | 349/349 passed | 1087 ms | Concurrent Flow execution, draining, replay, status waits |
| `a11_flow_actions_test` | 69/70 passed (1 skipped) | 756 ms | Flow workspace actions (1 invalid-filename skip on APFS) |
| `a11_flow_interpreter_test` | 4/4 passed | 315 ms | Flow interpreter |
| `a11_http_actions_test` | 31/31 passed | 63 ms | HTTP fetch and render action contracts |
| `a11_audio_test` | 26/26 passed | 6 ms | Audio buffers, resampling, whisper/ggml-cpu |
| `a11_audio_actions_test` | 44/44 passed | 4277 ms | Audio and transcription actions |
| `a11_llm_context_test` | 4/4 passed | 0 ms | LLM context transforms |
| `a11_search_git_test` | 1/1 passed | 8 ms | libgit2 local repository tree search |
| `a11_search_actions_test` | 4/4 passed | 6 ms | Search actions |
| `a11_redis_test` | 1/15 passed (14 skipped) | 1 ms | URL parsing passed; 14 skipped without local Redis on `127.0.0.1:6379` |
| `a11_core_test` | 605/605 passed | 3475 ms | HTTP/1.1, HTTP/2, HTTP/3 QUIC, TLS (`SecTrustEvaluateWithError`), WebSocket, SSE, WebRTC, TCP, UDP, Zstd/Gzip |
| Swift `A11Tests` (`xcodebuild test`) | 9/9 passed | 120 ms | Linked against `A11C.xcframework` on iOS 26.5 Simulator (`** TEST SUCCEEDED **`) |
| Relocated CMake smoke binary | Pass (`exit 0`) | — | Built from `/tmp/a11 smoke δοκιμή.*` with host discovery disabled; executed in Simulator (`ABI 2.2 os=ios-simulator arch=arm64 page=16384 features=0xc7ff`) |

## Live Android emulator test results (API 36, `arm64-v8a`)

| Suite | 4 KiB (`a11_api36_4k`) | 16 KiB (`a11_api36_16k`) | Notes |
| --- | --- | --- | --- |
| `thread_test` | 45/45 passed | 45/45 passed | Boost.Context `fcontext` + fiber cancellation, `Select`, `SleepFor` |
| `fiber_introspect_test` | 11/11 passed | 11/11 passed | Frame-pointer stack walking on parked fibers |
| `thread_affinity_test` | 9/9 passed | — | Pinned worker affinity |
| `a11_io_search_test` | 66/66 passed | 66/66 passed | I/O buffers, mmap, regex search |
| `a11_c_api_conformance_test` | Pass (0 leaks, `page=4096`) | Pass (0 leaks, ABI 2.2, `page=16384`, `features=0xc7ff`) | C11 ABI 2.2, futures, callbacks, buffers, SQLite, Flow, WebSocket, TCP/UDP, OTel |
| `a11_mobile_process_test` | 2/2 passed | 2/2 passed | Verifies local process spawn returns `UNIMPLEMENTED` on mobile |
| `a11_concurrency_test` | 102/102 passed | 102/102 passed | Futures, channels, WaitGroup, cancellation |
| `a11_sqlite_test` | 22/22 passed | 22/22 passed | Vendored SQLite chunk store persistence |
| `a11_flow_runtime_test` | 349/349 passed | 349/349 passed | Native Flow language runtime |
| `a11_flow_actions_test` | 70/70 passed | — | Flow workspace actions |
| `a11_audio_test` | 26/26 passed | — | Audio buffers, resampling, whisper/ggml-cpu |
| `a11_http_actions_test` | 31/31 passed (1 skipped) | — | HTTP actions |
| `a11_core_test` | 605/605 passed | 605/605 passed | HTTP/1.1, HTTP/2, HTTP/3 QUIC, TLS, WebSocket, SSE, WebRTC, TCP, UDP, Zstd/Gzip |
| `A11AndroidInstrumentedTest` | — | 1/1 passed (0 leaks) | AAR JNI load, `A11Android.install`, `X509TrustManagerExtensions`, `AudioManager`, WebView rendering, `A11Obs`, SQLite, live WS echo, Flow |

AAR 16 KiB page alignment verified with:

```text
zipalign -c -P 16 -v 4 android/build/outputs/aar/a11-android-release.aar
jni/arm64-v8a/liba11_jvm.so (OK)
jni/x86_64/liba11_jvm.so (OK)
Verification successful
```

## Host-executed SDK, language, and consumer checks (ABI 2.2)

- **C11 ABI (`cpp/a11/c_api/`)**:
  - Debug & Release `a11_c_api_conformance_test` + `a11_header_canary`: passed (ABI 2.2, 0 warnings, 0 leaked handles).
- **Swift 6 package (`Package.swift`, `swift/`, `dist/xcframework/A11C.xcframework`)**:
  - `scripts/package_ios_xcframework.sh`: builds `dist/xcframework/A11C.xcframework` with `ios-arm64` and `ios-arm64-simulator` slices, ABI 2.2 headers, and `PrivacyInfo.xcprivacy` (`plutil -lint` OK).
  - `xcrun --sdk iphoneos swiftc -typecheck -swift-version 6 -strict-concurrency=complete -target arm64-apple-ios17.4` against XCFramework headers: passed (0 errors, 0 warnings).
  - `xcrun --sdk iphonesimulator swiftc -typecheck -swift-version 6 -strict-concurrency=complete -target arm64-apple-ios17.4-simulator` against XCFramework headers: passed (0 errors, 0 warnings).
  - `swift test` on macOS arm64 against live `a11::c_api`: 9/9 passed (including ABI 2.2 callbacks, 0 leaked handles).
  - `xcodebuild test -scheme A11` on iOS 26.5 Simulator (`iPhone 17 Pro`) against `A11C.xcframework`: 9/9 passed.
- **Kotlin JVM & Android (`cpp/jvm/`, `kotlin/`, `android/`)**:
  - Debug & Release `a11_jvm`: 0 compiler warnings, 0 JNI calls on A11 fibers.
  - `./gradlew check assemble --rerun-tasks` (Debug and `-Pa11.nativePreset=release`): 20/20 passed (`A11Abi21Test`, `A11Abi22Test`, `A11SdkTest`, `SerialTagsTest`, `kotlinFormatCheck`, 0 leaked handles).
- **Rust (`rust/a11-sys`, `rust/a11`)**:
  - `cargo fmt --check`, `cargo clippy --all-targets -- -D warnings`, `cargo test --release`: 20/20 passed (`#![forbid(unsafe_code)]` tests, 0 leaked handles).
- **Go (`go/`, module `github.com/hpnkv/a11/go`)**:
  - `gofmt`, `go vet`, `go test -v` (26/26 passed), `go test -race`, `GOEXPERIMENT=cgocheck2`: passed (0 `//export`, 0 `C`/`unsafe` in `go/a11/`, 0 leaked handles).
- **Examples**:
  - `examples/017-websocket-echo-swift/`, `examples/018-flow-and-transports-kotlin/`, `examples/019-websocket-echo-go/`, `examples/020-websocket-echo-rust/`, and `examples/010-websocket-echo-kotlin/` all build and execute cleanly.
- **Relocated CMake consumer smoke tests** (executed from `/tmp/a11 smoke δοκιμή.*` with `CMAKE_FIND_USE_SYSTEM_ENVIRONMENT_PATH=OFF`, `CMAKE_FIND_USE_PACKAGE_REGISTRY=OFF`, and `CMAKE_FIND_USE_SYSTEM_PACKAGE_REGISTRY=OFF`):
  - `dist/a11-cpp-android-arm64-v8a` (`COMPONENTS core c_api`): configure and link passed; absent component (`COMPONENTS unavailable`) failed with `A11 component is unavailable: unavailable`.
  - `dist/a11-cpp-ios-sim-arm64` (`COMPONENTS core c_api`): configure, link, and live iOS 26.5 Simulator execution passed.
- **Python mobile adaptations & release checks**:
  - `scripts/generate_stubs.py --check`: passed.
  - `pytest a11/tests/test_mobile_support.py`: passed.

## Capability matrix on mobile

| Capability | iOS 17.4+ | Android API 28+ | Notes |
| --- | --- | --- | --- |
| Fibers (`Thread`), cancellation, `Select`, `thread/introspect.h` | Local (`os_sync_wait_on_address`) | Local (`futex`) | Boost.Context `fcontext` assembly |
| HTTP/1.1, HTTP/2, HTTP/3 QUIC, WebSocket, SSE, WebRTC, TCP, UDP, Zstd/Gzip | Local | Local | TCP TLS offloads platform trust via `uv_queue_work`; QUIC currently uses synchronous platform trust fallback |
| SQLite & Redis chunk stores, Flow language & interpreter, OTLP HTTP | Local | Local | Vendored SQLite with hidden symbol visibility |
| Speech recognition (`whisper.cpp` / `ggml-cpu`) | Local | Local | CPU backend; CoreML/GPU acceleration optional |
| Audio capture | Local (`AVAudioEngine`, requires `NSMicrophoneUsageDescription`) | Local (`AAudio`, requires `RECORD_AUDIO`) | Independent of file-based speech recognition |
| Embedded HTML renderer | Local (`WKWebView` via `web_render_ios.mm`) | Local (`AndroidWebRenderer` over `WebView`) | Main-thread bridge with lifecycle hooks |
| Local child processes, shell tools, desktop Chromium renderer | Unsupported (`UNIMPLEMENTED`) | Unsupported (`UNIMPLEMENTED`) | Execute on a remote A11 peer |
| POSIX shared-memory wire stream (`a11::shm`) | Unsupported (`UNIMPLEMENTED`) | Unsupported (`UNIMPLEMENTED`) | Use in-process, TCP, UDP, or WebSocket |
| Allocator preload (`LD_PRELOAD` / `DYLD_INSERT_LIBRARIES`) | Disabled (`None`) | Disabled (`None`) | System allocator used |

## Open items and host prerequisites

1. **Physical hardware testing**: No physical iOS or Android devices are connected to this host; signed hardware execution, live microphone capture, thermal/energy profiles, and on-device benchmarks remain open for device-equipped runners.
2. **Third-party Python native wheels**: `uv.lock` lists no upstream iOS or Android wheels for `msgpack` 1.2.1, `ormsgpack` 1.12.2, or `pydantic-core` 2.46.4. Cross-building those native extensions and running embedded CPython 3.13/3.14 test apps remain open once target CPython SDKs and third-party mobile wheels are provisioned.
3. **Android `x86_64` runtime execution**: Built, installed, audited for 16 KiB alignment, and packaged in `a11-android-release.aar`; live execution requires an `x86_64` Android emulator host (covered in Linux `x86_64` CI).
4. **QUIC asynchronous trust verification**: TCP connections offload Apple `SecTrustEvaluateWithError` and Android `X509TrustManagerExtensions` verification to `uv_queue_work` with `SSL_set_retry_verify`; QUIC (`http3_connection.cc`) currently invokes the synchronous fallback on the libuv thread.
5. **Android `WebView` main-document status/redirect parity**: `AndroidWebRenderer` loads via `WebView.loadUrl`; HTTP 3xx/status/header parity with desktop `RenderWebPage` through A11 HTTP pre-fetch remains open for fixture verification.
