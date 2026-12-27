# WebSocket echo and Flow in Rust

Run a local native A11 WebSocket server and safe Rust async client without
external crates, check and execute a native Flow program against the same
action registry, and verify zero leaked native handles on exit.

The binary enforces `#![forbid(unsafe_code)]`. It registers a streaming `echo`
action in `ActionRegistry`, starts `WebSocketServer`, connects over
`WireStream::connect_websocket`, awaits `Action::call`, `wait_for_dispatch`,
`next_chunk`, `wait`, and `wait_for_cleanup`, calls `flow::service_handle` and
`flow::run`, and checks `handle_counters()?.total() == 0`.

## Prerequisites

- Rust 1.80 or later (`cargo`).
- Native A11 C API static archive (`libA11C_macos.a` on macOS or an installed
  SDK prefix containing `lib/liba11_c_api.a`). See [BUILDING.md](../../BUILDING.md).

## Run with `A11_C_API_LIB_DIR`

From the repository root, point `a11-sys` at `cmake-build-release/libA11C_macos.a`:

```sh
A11_C_API_LIB_DIR="$PWD/cmake-build-release" \
A11_C_API_LIB_NAME="A11C_macos" \
  cargo run --manifest-path examples/020-websocket-echo-rust/Cargo.toml
```

Pass an optional TCP port argument after `--` to bind a fixed port; the default
`0` binds an ephemeral local port.

## Run with `A11_SDK_PREFIX`

Against an installed A11 SDK prefix exposing `lib/liba11_c_api.a`:

```sh
A11_SDK_PREFIX=/path/to/a11/install \
  cargo run --manifest-path examples/020-websocket-echo-rust/Cargo.toml
```
