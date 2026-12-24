# Copyright 2026 The A11 Authors
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.

"""Native HTTP clients, servers, and streaming protocols.

These are A11's HTTP/2 building blocks -- an `Http2Client`,
`Http2Server`, and the request/response body streams -- that underpin the
WebSocket and HTTP SSE wire-stream transports. Most agents use them only
indirectly through
[a11.net.websocket_wire_stream][a11.net.websocket_wire_stream] or
[a11.net.http_sse_wire_stream][a11.net.http_sse_wire_stream].
"""

from __future__ import annotations

from collections.abc import Awaitable, Callable, Mapping, Sequence
from typing import TypeAlias

from a11 import _native
from a11._native_protocol import attach_protocol

HttpHeaders: TypeAlias = Mapping[str, str] | Sequence[tuple[str, str]]
HttpRequestHandler: TypeAlias = Callable[
    ["HttpRequest", "Http2ResponseWriter"], Awaitable[None]
]

from a11._native import HttpRequest
from a11._native import HttpResponseHead
from a11._native import HttpResponse
from a11._native import HttpProtocolPreference
from a11._native import Http2TlsOptions
from a11._native import Http2Options
from a11._native import Http2RequestBodyStream
from a11._native import Http2ResponseStream
from a11._native import Http2DuplexStream
from a11._native import Http2ResponseWriter
from a11._native import Http2Server
from a11._native import Http2Client

get_http_header = _native.get_http_header
validate_http_headers = _native.validate_http_headers


class _Http2ServerProtocol:
    """Context-manager protocol for the server (``stop`` on exit)."""

    def __enter__(self) -> "Http2Server":
        return self

    def __exit__(self, exc_type, exc, traceback) -> None:
        del exc_type, exc, traceback
        self.stop()


class _Http2ClientProtocol:
    """Async context-manager protocol for the client (``close`` on exit)."""

    async def __aenter__(self) -> "Http2Client":
        return self

    async def __aexit__(self, exc_type, exc, traceback) -> None:
        del exc_type, exc, traceback
        self.close()


class _Http2ByteStreamProtocol:
    """Async-iteration protocol yielding body bytes until the stream ends."""

    def __aiter__(self):
        return self

    async def __anext__(self) -> bytes:
        data = await self.read()
        if data is None:
            raise StopAsyncIteration
        return data


attach_protocol(Http2Server, _Http2ServerProtocol)
attach_protocol(Http2Client, _Http2ClientProtocol)
for _stream_type in (
    Http2RequestBodyStream,
    Http2ResponseStream,
    Http2DuplexStream,
):
    attach_protocol(_stream_type, _Http2ByteStreamProtocol)

for _class in (
    HttpRequest,
    HttpResponseHead,
    HttpResponse,
    HttpProtocolPreference,
    Http2TlsOptions,
    Http2Options,
    Http2RequestBodyStream,
    Http2ResponseStream,
    Http2DuplexStream,
    Http2ResponseWriter,
    Http2Server,
    Http2Client,
):
    _class.__module__ = __name__


__all__ = [
    "Http2Client",
    "Http2DuplexStream",
    "Http2Options",
    "Http2RequestBodyStream",
    "Http2ResponseStream",
    "Http2ResponseWriter",
    "Http2Server",
    "Http2TlsOptions",
    "HttpHeaders",
    "HttpProtocolPreference",
    "HttpRequest",
    "HttpRequestHandler",
    "HttpResponse",
    "HttpResponseHead",
    "get_http_header",
    "validate_http_headers",
]

from a11._native import HttpClient as HttpClient
from a11._native import HttpServer as HttpServer
from a11._native import HttpOptions as HttpOptions
from a11._native import HttpTlsOptions as HttpTlsOptions
from a11._native import HttpRequestBodyStream as HttpRequestBodyStream
from a11._native import HttpResponseStream as HttpResponseStream
from a11._native import HttpDuplexStream as HttpDuplexStream
from a11._native import HttpResponseWriter as HttpResponseWriter

__all__ += [
    "HttpClient",
    "HttpServer",
    "HttpOptions",
    "HttpTlsOptions",
    "HttpRequestBodyStream",
    "HttpResponseStream",
    "HttpDuplexStream",
    "HttpResponseWriter",
]
