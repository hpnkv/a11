# WebSocket echo and Flow in Go

Run a local native A11 WebSocket server and Go client, check and execute a
native Flow program against the same action registry, and verify zero leaked
native handles on exit.

The executable uses `github.com/hpnkv/a11/go/a11` without `import "C"` or
`unsafe`. It registers a streaming `echo` action, starts `WebSocketServer`,
connects over `DialWebSocket`, streams text chunks with `PutBytes`, `Finalize`,
and `Next`, calls `FlowServiceHandle` and `FlowRun`, and checks
`HandleCounters().Total() == 0`.

## Prerequisites

- Go 1.24 or later with cgo enabled.
- Native A11 C API headers (`cpp/`) and static archive (`libA11C_macos.a` on
  macOS or `libA11C.a` from an installed SDK). See [go/README.md](../../go/README.md)
  and [BUILDING.md](../../BUILDING.md).

## Run with `CGO_CPPFLAGS` and `CGO_LDFLAGS`

From the repository root, point cgo at the headers and bundled static archive:

```sh
CGO_CPPFLAGS="-I$PWD/cpp" \
CGO_LDFLAGS="$PWD/cmake-build-release/libA11C_macos.a" \
  go -C examples/019-websocket-echo-go run .
```

Pass an optional TCP port argument after `.` to bind a fixed port; the default
`0` binds an ephemeral local port.

## Run with `pkg-config`

Generate `a11.pc` from [go/a11.pc.in](../../go/a11.pc.in) under
`${A11_SDK_PREFIX}/lib/pkgconfig` and run with the `a11_pkgconfig` build tag:

```sh
PKG_CONFIG_PATH="${A11_SDK_PREFIX}/lib/pkgconfig" \
  go -C examples/019-websocket-echo-go run -tags a11_pkgconfig .
```
