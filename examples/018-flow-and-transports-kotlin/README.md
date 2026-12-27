# Flow, HTTP/SSE, WebRTC, SQLite, and tracing in Kotlin

Run a native Flow program alongside HTTP/SSE, WebRTC, SQLite-backed nodes, and
in-memory OpenTelemetry tracing from Kotlin coroutines.

The executable configures `A11Obs` with `ObsExporter.IN_MEMORY`, persists and
reads chunks through `NodeMap.sqlite`, registers a streaming `echo` action,
calls it over `HttpSseServer` / `WireStream.connectHttpSse` and `WebRtcServer` /
`WireStream.connectWebRtc` (via an in-process `SignallingService`), checks and
executes a Flow program with `A11Flow.serviceRequest` and `A11Flow.run`, and
prints the recorded span count before shutting down.

## Prerequisites

Use JDK 21 and the native build prerequisites in [BUILDING.md](../../BUILDING.md).
The Gradle composite builds this checkout's Kotlin library and packages its
native library.

## Run

```sh
kotlin/gradlew -p examples/018-flow-and-transports-kotlin run --console=plain
```

## Build a distribution

```sh
kotlin/gradlew -p examples/018-flow-and-transports-kotlin installDist
examples/018-flow-and-transports-kotlin/build/install/a11-flow-and-transports-kotlin/bin/a11-flow-and-transports-kotlin
```
