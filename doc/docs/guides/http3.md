# HTTP transport selection

Pass an `http`, `https`, `ws`, or `wss` URL to
`await HttpClient.connect_url(url, options)` in Python or
`HttpClient::ConnectUrl(url, options)` in C++. The URL determines TLS and the
HTTP layer selects the connection implementation. Python exports the classes
from `a11.net.http`. C++ exposes them through `a11/net/http.h`. The existing
`Http2*` names refer to the same native classes.

`fetch`, downloads, connection-pool leases, WebSocket clients, SSE clients,
and WebSocket signalling use this selection facility. Each connection exposes
its negotiated `protocol` as `h3`, `h2`, or `http/1.1`.

## Automatic clients

An ordinary `https` or `wss` connection negotiates HTTP/2 or HTTP/1.1 over TCP.
A secure response's same-host HTTP/3 `Alt-Svc` advertisement enables QUIC on
subsequent connections. The cache respects expiry, response age, `clear`, and
TLS trust settings. It keeps the original HTTP authority when an alternative
uses a different UDP port and sends `Alt-Used` for that alternative.

A failed alternative enters a retry backoff and the client reconnects over TCP
before submitting an application request. When an unknown secure endpoint
refuses TCP, automatic selection also tries QUIC. Established connections keep
their transport. Requests and WireStream handshakes are never replayed after
application work begins.

Set `client_preference` to `HttpProtocolPreference.HTTP3`, `HTTP2`, or `HTTP11`
to require a particular version. HTTP/3 also requires `enable_h3 = True`.
Set `discover_http3 = False` to disable URL
service discovery while retaining ordinary TCP negotiation. Setting
`enable_h3 = True` explicitly probes QUIC first in automatic mode.
`http3_connect_timeout` bounds the QUIC attempt. `deadline` bounds the whole
connection lifetime. `client_allow_downgrade = False` disables fallback.

WebSockets additionally require the peer's extended CONNECT capability. SSE
uses concurrent request streams on a multiplexed connection and a separate
connection when HTTP/1.1 requires it.

Discovery supports same-host Alt-Svc alternatives. It does not query DNS HTTPS
records or follow alternative hostnames. A first successful TCP connection can
therefore use HTTP/2 before learning that the server also offers HTTP/3.

## Offer HTTP/3 from a server

Set `enable_h3 = True` and configure TLS on `HttpServer` to offer QUIC alongside
TCP. A11 binds both transports on the same numerical port and advertises the
HTTP/3 listener in TCP response headers. An application's explicit `Alt-Svc`
header takes precedence.

The WebSocket, SSE, and WebSocket signalling servers use this HTTP server.
Configure their existing `http2_options` field with the same HTTP options to
offer HTTP/3. WebSocket framing, SSE records, A11 message serialization, and
channel chunking retain their shared implementations.

Set `enable_h2`, `enable_h2c`, and `enable_http1` to false for a QUIC-only server.
Port zero selects an ephemeral port, exposed through the server's `port`.
HTTP/3 always uses TLS 1.3. Clients validate the origin's certificate and
hostname, including when a discovered alternative uses another port.

## Buffering and scheduling

A11 uses nghttp3 for HTTP/3, ngtcp2 for QUIC, and OpenSSL 3.5 or newer for TLS.
The event loop drives bounded packet batches, pacing, and expiry timers.
Established sessions retain no fiber per connection or HTTP stream.
Application handlers and blocking-looking calls use A11's existing fiber APIs.

Small inbound fragments reach readers immediately. Bulk fragments coalesce
before a reader handoff. Receive windows advance as applications consume
stream data. Connection credit advances independently so slow readers can
coexist with active streams. Finished streams do not post redundant credit
updates.

Outgoing bodies move into acknowledgement-retained storage. nghttp3 and ngtcp2
use views into those buffers. Small header descriptor lists use Abseil inline
storage. A11's monotonic arena retains reusable packet scratch space for a UDP
endpoint. Bounded asynchronous writes preserve per-connection ordering and
return transport errors through connection completion.

Path MTU discovery uses ngtcp2's probes and socket fragmentation controls.
Linux uses native multi-message UDP sends and libuv's multi-message receive
support. On macOS, `A11_HTTP3_APPLE_BATCH_IO=1` enables optional `sendmsg_x` and
`recvmsg_x` batching. These Apple APIs are private and the option is disabled
by default. Applications requiring public Apple APIs leave it unset. Missing
symbols and unsupported batch operations use the ordinary UDP path.

`http3_max_pending_write_bytes` bounds unacknowledged outgoing body data per
stream. A writer exceeding that bound receives `RESOURCE_EXHAUSTED`. Connection
migration, 0-RTT, HTTP/3 server push, and HTTP datagrams are unavailable. A11
leaves the QUIC idle timeout disabled and enforces the caller's connection
deadline. A peer can negotiate its own idle timeout.

## Verify and benchmark

`cpp/tests/http3_test.cc` covers TLS, automatic discovery, alternative ports,
cache policy, multiplexing, streaming, trailers, cancellation, slow readers,
WebSockets, and SSE. Python callback coverage lives in
`a11/net/tests/test_http3.py`.

`scripts/test_http3_interop.py` checks against aioquic in both directions with
packet loss and reordering. Run it in an environment containing A11 and aioquic.

Build with `A11_BUILD_BENCH=ON`. From the repository root, run
`a11_http3_bench cpp/tests/testdata` for request/response workloads and
`a11_http3_wire_bench cpp/tests/testdata` for WebSocket and SSE echoes. Both
programs accept an optional final `h2` or `h3` argument to select one version.
They check received data, warm the connection, and write CSV to stdout.
The drivers run in joined Thread fibers.
Redirect output to a location outside the repository, such as
`/tmp/a11-http3.csv`. Run with and without the optional macOS batching flag
when comparing that capability.

The workloads use 64-byte, 64-KiB, and 1-MiB payloads at concurrency one and
sixteen. HTTP measures response bodies. WireStream measures echoed logical
messages and counts each message's payload once when reporting throughput.
Connection establishment stays outside the measured interval. Both HTTP
versions use certificate verification and the same application buffer limits.
Repeat paired runs with alternating protocol order and compare their medians.
