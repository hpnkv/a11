# Mobile development and validation (iOS and Android)

Build, test, and package A11 for iOS 17.4+ (`iphoneos` and `iphonesimulator`,
`arm64`) and Android API 28+ (`arm64-v8a` and `x86_64`, 16 KiB page-aligned).
See [validation-report.md](validation-report.md) for recorded test results and
open items.

## Support matrix

| Target | Minimum OS / ABI | Native C++ SDK | App host SDK |
| --- | --- | --- | --- |
| `ios-arm64` | iOS 17.4 (`iphoneos`, `arm64`) | `a11-cpp-<version>-ios-arm64.tar.gz` | `A11C.xcframework` + Swift 6 `A11` (`Package.swift`) |
| `ios-sim-arm64` | iOS 17.4 (`iphonesimulator`, `arm64`) | `a11-cpp-<version>-ios-sim-arm64.tar.gz` | `A11C.xcframework` + Swift 6 `A11` (`Package.swift`) |
| `android-arm64-v8a` | Android API 28 (`arm64-v8a`, NDK r28c+) | `a11-cpp-<version>-android-arm64-v8a.tar.gz` | `a11-android-<version>.aar` (Kotlin coroutines + JNI) |
| `android-x86_64` | Android API 28 (`x86_64`, NDK r28c+) | `a11-cpp-<version>-android-x86_64.tar.gz` | `a11-android-<version>.aar` (Kotlin coroutines + JNI) |

## Bootstrap and build

Provision each static dependency prefix into `~/.cache/a11-deps/<target>`:

```sh
scripts/bootstrap_mobile_deps.sh ios-sim-arm64
scripts/bootstrap_mobile_deps.sh ios-arm64
scripts/bootstrap_mobile_deps.sh android-arm64-v8a
scripts/bootstrap_mobile_deps.sh android-x86_64
```

Set `A11_DEPS_PREFIX` to match the preset being configured:

```sh
A11_DEPS_PREFIX="$HOME/.cache/a11-deps/ios-sim-arm64" \
  cmake --preset ios-sim-arm64-release
A11_DEPS_PREFIX="$HOME/.cache/a11-deps/ios-sim-arm64" \
  cmake --build --preset ios-sim-arm64-release --parallel 8
cmake --install cmake-build-ios-sim-arm64-release \
  --prefix dist/a11-cpp-ios-sim-arm64
```

Use `ios-sim-arm64-foundations`, `ios-arm64-foundations`,
`android-arm64-v8a-foundations`, and `android-x86_64-foundations` to build
Thread, I/O, search, and `a11::c_api` without the full network/audio runtime.

## Run tests on iOS Simulator

Boot an available iOS Simulator device and run native C++ suites with
`xcrun simctl spawn`:

```sh
SIM_UDID="$(xcrun simctl list devices available | grep -m1 'iPhone' | sed -E 's/.*\(([0-9A-F-]+)\).*/\1/')"
xcrun simctl boot "$SIM_UDID" || true
xcrun simctl bootstatus "$SIM_UDID" -b

SIMCTL_CHILD_A11_FIBER_WATCHDOG=30 \
  xcrun simctl spawn "$SIM_UDID" \
  "$PWD/cmake-build-ios-sim-arm64-release/cpp/thread/thread_test.app/thread_test"
SIMCTL_CHILD_A11_FIBER_WATCHDOG=30 \
  xcrun simctl spawn "$SIM_UDID" \
  "$PWD/cmake-build-ios-sim-arm64-release/cpp/tests/a11_core_test.app/a11_core_test"
```

Package `A11C.xcframework` into `swift/Artifacts/A11C.xcframework` and run the
Swift 6 suite on the booted simulator:

```sh
scripts/package_ios_xcframework.sh \
  --sim-prefix dist/a11-cpp-ios-sim-arm64 \
  --dev-prefix dist/a11-cpp-ios-arm64 \
  --output swift/Artifacts/A11C.xcframework

xcodebuild test -scheme A11 \
  -destination "platform=iOS Simulator,id=${SIM_UDID}"
```

## Run tests on Android emulator

Stage both JNI libraries and run Gradle instrumentation tests:

```sh
mkdir -p android/build/staged-jniLibs/arm64-v8a android/build/staged-jniLibs/x86_64
cp cmake-build-android-arm64-v8a-release/cpp/liba11_jvm.so android/build/staged-jniLibs/arm64-v8a/
cp cmake-build-android-x86_64-release/cpp/liba11_jvm.so android/build/staged-jniLibs/x86_64/
./gradlew -p android assembleRelease connectedDebugAndroidTest
```

Verify 16 KiB ELF segment alignment and archive alignment:

```sh
zipalign -c -P 16 -v 4 android/build/outputs/aar/a11-android-release.aar
zipalign -c -P 16 -v 4 android/build/outputs/apk/androidTest/debug/a11-android-debug-androidTest.apk
```

## Platform permissions

Apps embedding A11 declare permissions for the capabilities they enable:

| Capability | iOS `Info.plist` / entitlement | Android manifest / runtime permission |
| --- | --- | --- |
| Outbound HTTP/WebSocket/WebRTC | App Transport Security (HTTPS by default) | `android.permission.INTERNET`, `ACCESS_NETWORK_STATE` |
| Local network peers / listeners | `NSLocalNetworkUsageDescription` (plus `NSBonjourServices` if browsing) | `android.permission.ACCESS_LOCAL_NETWORK` (required on Android 17 / API 37+) |
| Live microphone capture | `NSMicrophoneUsageDescription` | `android.permission.RECORD_AUDIO` (plus microphone foreground service type for background capture) |
| Offline file transcription | None (file access only) | None (file access only) |

## Capability and execution locations

- **Local on device**: fibers (`Thread`), `thread/introspect.h`, I/O, regex
  search, local libgit2 tree access, local/SQLite/Redis stores, HTTP/1.1–3,
  WebSocket, SSE, WebRTC, TCP, UDP, zstd/gzip compression, native Flow language
  service and interpreter, Whisper CPU transcription, microphone capture
  (`AVAudioEngine` / `AAudio`), and app-hosted WebView rendering (`WKWebView` /
  `AndroidWebRenderer`).
- **Unsupported locally (`UNIMPLEMENTED`)**: local child processes
  (`a11::process::Process`), local pseudoterminals (`a11::process::Terminal`),
  named shared-memory lease administration (`a11::io_shm`), and POSIX
  shared-memory wire streams (`ShmWireStream`). Execute shell, coding-command,
  and terminal actions on an authorized remote A11 peer.

## Embedded Python status

A11 disables allocator preload (`a11.allocator.preload_variable() -> None`),
disables automatic shell and microphone capture registration in
`GatewayConfig` on `ios` and `android`, provides
`GatewayConfig.mobile_defaults(workspace_root)` for scoped workspaces, and
routes `conversations.default_root()` to durable app storage outside purgeable
caches. Cross-building `a11-kit` mobile wheels (`scripts/build_wheels.py
--platform ios|android --target-python-root ...`) targets GIL-enabled CPython
3.13 and 3.14; third-party native extensions (`msgpack`, `ormsgpack`,
`pydantic-core`) are supplied separately by the embedding app.

## Debugging hangs on mobile

Enable `A11_FIBER_WATCHDOG=<seconds>` (via `SIMCTL_CHILD_A11_FIBER_WATCHDOG`
on iOS Simulator or process environment on Android) or call
`thread::FormatFiberReport()` / `a11_fiber_report()` from Swift or Kotlin.
Mobile builds retain frame pointers (`A11_FRAME_POINTERS=ON`) so parked fiber
stacks unwind on iOS and Android. See
[debugging-concurrency.md](../docs/guides/debugging-concurrency.md).
