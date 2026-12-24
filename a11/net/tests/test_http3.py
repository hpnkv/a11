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

"""HTTP/3 uses the native HTTP protocols and Python callback boundary."""

import asyncio
from pathlib import Path

import pytest

import a11
from a11 import _native
from a11.net.http2 import HttpClient, HttpOptions, HttpServer
from a11.status import StatusException
from a11.timing import Duration


def options(server=False):
    result = HttpOptions()
    result.enable_h3 = True
    result.client_preference = a11.HttpProtocolPreference.HTTP3
    result.http3_connect_timeout = Duration.seconds(3)
    result.tls.enabled = True
    certificates = Path(__file__).resolve().parents[3] / "cpp/tests/testdata"
    if server:
        result.tls.certificate_pem_file = str(
            certificates / "localhost-cert.pem"
        )
        result.tls.key_pem_file = str(certificates / "localhost-key.pem")
    else:
        result.tls.ca_certificate_pem_file = str(
            certificates / "localhost-cert.pem"
        )
    return result


def test_http_aliases_reuse_native_classes():
    assert HttpClient is _native.Http2Client
    assert HttpServer is _native.Http2Server
    assert HttpOptions is _native.Http2Options
    configured = options()
    configured.validate()
    assert configured.http3_connect_timeout == Duration.seconds(3)
    configured.tls.enabled = False
    with pytest.raises(StatusException):
        configured.validate()


@pytest.mark.asyncio
async def test_http3_multiplexes_python_callbacks():
    async def handler(request, response):
        await asyncio.sleep(0)
        response.send_response(201, {"x-protocol": "h3"}, request.body)

    server = HttpServer.create(handler=handler, options=options(True))
    client = None
    try:
        client = await asyncio.wait_for(
            HttpClient.connect("127.0.0.1", server.port, options()), 5
        )
        replies = await asyncio.wait_for(
            asyncio.gather(
                *(
                    client.request("POST", "/echo", body=f"body-{i}".encode())
                    for i in range(32)
                )
            ),
            10,
        )
        assert [reply.body for reply in replies] == [
            f"body-{i}".encode() for i in range(32)
        ]
        assert all(reply.head.status == 201 for reply in replies)
        assert client.multiplexed
        assert client.secure
    finally:
        if client is not None:
            client.close()
        server.stop()


@pytest.mark.asyncio
async def test_http3_extended_connect_and_cancellation():
    async def handler(request, response):
        assert request.protocol == "echo"
        response.send_headers(200)
        async for data in request.body_stream:
            response.write(data)
        response.finish()

    server = HttpServer.create(handler=handler, options=options(True))
    client = None
    try:
        client = await asyncio.wait_for(
            HttpClient.connect("127.0.0.1", server.port, options()), 5
        )
        stream = client.extended_connect("echo", "/duplex")
        assert (await asyncio.wait_for(stream.headers(), 5)).status == 200
        stream.write(b"echo")
        assert await asyncio.wait_for(stream.read(), 5) == b"echo"
        pending = stream.read()
        stream.abort()
        with pytest.raises(StatusException):
            await asyncio.wait_for(pending, 5)
    finally:
        if client is not None:
            client.close()
        server.stop()


@pytest.mark.asyncio
async def test_url_discovers_the_servers_http3_listener():
    async def handler(request, response):
        response.send_response(200, {}, request.body)

    server = HttpServer.create(handler=handler, options=options(True))
    configured = options()
    configured.enable_h3 = False
    configured.client_preference = a11.HttpProtocolPreference.AUTO
    address = f"127.0.0.1:{server.port}"
    client = None
    try:
        client = await asyncio.wait_for(
            HttpClient.connect_url(f"https://{address}", configured), 5
        )
        assert client.protocol == "h2"
        reply = await asyncio.wait_for(
            client.request("POST", "/", body=b"discover"), 5
        )
        assert reply.body == b"discover"
        client.close()
        client = await asyncio.wait_for(
            HttpClient.connect_url(f"wss://{address}/wire", configured), 5
        )
        assert client.protocol == "h3"
        assert (
            await asyncio.wait_for(
                client.request("POST", "/", body=b"automatic"), 5
            )
        ).body == b"automatic"
    finally:
        if client is not None:
            client.close()
        server.stop()
