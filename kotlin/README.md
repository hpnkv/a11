# A11 for Kotlin (Desktop JVM and Android)

Coroutine Kotlin SDK for A11 targeting JDK 21 on desktop and Android API 28+
(4 KiB and 16 KiB page-size devices). Both platforms share one Kotlin API backed
by the native C11 boundary (`a11::c_api`) through a minimal JNI library
(`liba11_jvm`).

## Modules

- `kotlin/` (`:a11-kotlin`): shared Kotlin sources (`a11.*`, `a11.flow.*`,
  `a11.internal.*`), desktop JVM JAR packaging, and JVM test suite.
- `android/`: Android Library (AAR) bundling the shared Kotlin sources,
  `A11Android` lifecycle/trust integration, `AndroidTrustBridge`
  (`X509TrustManagerExtensions` verification callback), ProGuard consumer rules,
  and per-ABI 16 KiB-aligned `liba11_jvm.so` (`arm64-v8a`, `x86_64`).
- `examples/010-websocket-echo-kotlin`: runnable WebSocket echo client/server
  example.

## Surface

- **Core** (`a11`): `A11AbiInfo`, `A11Status`, `A11Exception`, `StatusCode`,
  `A11Buffer`, `A11BufferBuilder`, `A11Attachment`, `SerialTags`.
- **Data & nodes**: `Chunk`, `AsyncNode`, `NodeMap` (in-memory and SQLite
  persistent stores), concatenated-MessagePack and status-chunk helpers.
- **Actions, sessions, and transport**: `ActionRegistry`, `Action`,
  `WireStream` (in-process, WebSocket, TCP, UDP, and Zstd/Gzip compression),
  `Session`, `WebSocketServer`.
- **Flow** (`a11.flow`): `A11Flow.serviceRequest` and `A11Flow.run` backed by
  the native Flow language service and interpreter.
- **Android** (`a11.android`): `A11Android.install(context)` installs the system
  certificate verifier callback and trims caches on memory pressure.

## Ownership and concurrency

- Every native wrapper implements `AutoCloseable`. Prefer `use { ... }` for
  deterministic release; a `ReferenceQueue` cleaner reclaims handles if a caller
  drops an owner without closing it (compatible down to Android API 28).
- Asynchronous operations suspend on an `A11Attachment` event pump without
  blocking JVM or Android main threads. Cancelling a coroutine cancels the
  underlying native operation handle.
- `liba11_jvm` links `a11::c_api` and static `libc++` privately, exporting only
  `Java_a11_*`, `JNI_OnLoad`, and `JNI_OnUnload` via `cpp/jvm/exports.map`.

## Build and test

```sh
# Desktop JVM formatting, compilation, and tests
./gradlew check assemble

# Format Kotlin sources
./gradlew kotlinFormat

# Run example 010
./gradlew :a11-websocket-echo-kotlin:run --console=plain

# Build Android release AAR and run instrumentation tests on an emulator/device
./gradlew -p android assembleRelease connectedDebugAndroidTest
```

Android builds expect `ANDROID_HOME` and staged native libraries under
`android/build/staged-jniLibs/<abi>/liba11_jvm.so`. See
[BUILDING.md](../BUILDING.md) for cross-compilation commands.
