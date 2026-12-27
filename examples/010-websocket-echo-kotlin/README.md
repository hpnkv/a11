# WebSocket echo in Kotlin

Run a local native A11 WebSocket server and a Kotlin coroutine client. The
executable registers a streaming `echo` action, starts `WebSocketServer`,
connects to `/a11` over `WireStream.connectWebSocket`, sends a text chunk,
prints the echoed reply, and closes the session.

Use JDK 21 and the native build prerequisites in [BUILDING.md](../../BUILDING.md).
The Gradle composite builds this checkout's Kotlin library and packages its
native library.

```sh
kotlin/gradlew -p examples/010-websocket-echo-kotlin run --console=plain
```

Pass an optional TCP port argument to bind a fixed port; the default `0` binds
an ephemeral local port.

To build an executable distribution:

```sh
kotlin/gradlew -p examples/010-websocket-echo-kotlin installDist
examples/010-websocket-echo-kotlin/build/install/a11-websocket-echo-kotlin/bin/a11-websocket-echo-kotlin
```

Kotlin formatting follows the repository's `.editorconfig` and Google's Kotlin
style guide. Run `kotlin/gradlew -p kotlin kotlinFormatCheck` to check the
library and this example together.
