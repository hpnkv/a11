# WebSocket echo and Flow in Swift 6

Run a local native A11 WebSocket server and a Swift 6 async client, then check
and execute a native Flow program against the same action registry.

The executable registers a streaming `echo` action in `A11ActionRegistry`,
starts `A11WebSocketServer`, connects over `A11WireStream.websocket`, streams
text chunks through `A11Node.put` and `output.chunks()`, and calls
`A11Flow.serviceRequest` and `A11Flow.run`.

## Prerequisites

- Swift 6.0 or later on macOS 14+.
- Native A11 static libraries built with `-DA11_BUILD_C_API=ON`, packaged either
  as `swift/Artifacts/A11C.xcframework` or as a macOS static archive
  (`libA11C.a`). See [BUILDING.md](../../BUILDING.md).

## Run with `A11C.xcframework`

When `swift/Artifacts/A11C.xcframework` is present with a macOS slice, SwiftPM
links the binary target directly:

```sh
swift run --package-path examples/017-websocket-echo-swift
```

## Run with a macOS static archive

From an installed native build of this checkout (for example
`cmake --install cmake-build-debug --prefix "$PWD/install"`), combine the static
archives into `libA11C.a` and pass the C API headers, archive directory, and
macOS system frameworks to SwiftPM:

```sh
mkdir -p build/swift-macos
xcrun libtool -static -o build/swift-macos/libA11C.a \
  $(find install/lib -name '*.a' ! -name 'libgtest*' ! -name 'libgmock*' \
    ! -name 'libhwy_test*' ! -name 'liba11_header_canary*' ! -name 'libmimalloc*')

swift run --package-path examples/017-websocket-echo-swift \
  -Xcc -I"$PWD/cpp" \
  -Xlinker -L"$PWD/build/swift-macos" \
  -Xlinker -lA11C \
  -Xlinker -framework -Xlinker Accelerate \
  -Xlinker -framework -Xlinker Metal \
  -Xlinker -framework -Xlinker SystemConfiguration
```

If `libzstd` was built outside the install prefix (for example via Homebrew),
also pass `-Xlinker -L/opt/homebrew/lib -Xlinker -lzstd`.

Pass an optional TCP port argument after the command to bind a fixed port; the
default `0` binds an ephemeral local port.
