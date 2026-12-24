#!/usr/bin/env python3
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

"""Check HTTP/3 interoperability with aioquic, including loss and reordering.

Run in an environment containing A11 and aioquic. The script uses the repository
TLS test certificates and binds only ephemeral loopback UDP ports.
"""

import asyncio
from pathlib import Path

from aioquic.asyncio import QuicConnectionProtocol, connect, serve
from aioquic.h3.connection import H3_ALPN, H3Connection
from aioquic.h3.events import DataReceived, HeadersReceived
from aioquic.quic.configuration import QuicConfiguration

from a11.net.http import HttpClient, HttpServer, HttpOptions
from a11.net.http2 import HttpProtocolPreference
from a11.timing import Duration


def options(server=False):
    result = HttpOptions()
    result.enable_h3 = True
    result.client_preference = HttpProtocolPreference.HTTP3
    result.http3_connect_timeout = Duration.seconds(3)
    result.tls.enabled = True
    certificates = Path(__file__).resolve().parents[1] / "cpp/tests/testdata"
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


class HttpProtocol(QuicConnectionProtocol):
    def __init__(self, *args, responder=False, **kwargs):
        super().__init__(*args, **kwargs)
        self.http = H3Connection(self._quic)
        self.responder = responder
        self.bodies = {}
        self.pending = {}

    def quic_event_received(self, event):
        for item in self.http.handle_event(event):
            if not isinstance(item, (HeadersReceived, DataReceived)):
                continue
            body = self.bodies.setdefault(item.stream_id, bytearray())
            if isinstance(item, DataReceived):
                body.extend(item.data)
            if item.stream_ended:
                if self.responder:
                    self.http.send_headers(
                        item.stream_id, [(b":status", b"200")]
                    )
                    self.http.send_data(
                        item.stream_id, bytes(body), end_stream=True
                    )
                    self.transmit()
                else:
                    self.pending.pop(item.stream_id).set_result(bytes(body))
                del self.bodies[item.stream_id]

    async def request(self, payload):
        stream = self._quic.get_next_available_stream_id()
        result = asyncio.get_running_loop().create_future()
        self.pending[stream] = result
        self.http.send_headers(
            stream,
            [
                (b":method", b"POST"),
                (b":scheme", b"https"),
                (b":authority", b"localhost"),
                (b":path", b"/echo"),
            ],
        )
        self.http.send_data(stream, payload, end_stream=True)
        self.transmit()
        return await asyncio.wait_for(result, 15)


class LossyProxy(asyncio.DatagramProtocol):
    def __init__(self, server_port):
        self.server = ("127.0.0.1", server_port)
        self.client = None
        self.count = 0
        self.dropped = 0
        self.delayed = 0
        self.oversized = 0

    def connection_made(self, transport):
        self.transport = transport

    def datagram_received(self, data, address):
        if address == self.server:
            target = self.client
        else:
            self.client = address
            target = self.server
        self.count += 1
        if len(data) > 1452:
            self.oversized += 1
        elif self.count % 11 == 0:
            self.dropped += 1
        elif self.count % 13 == 0:
            self.delayed += 1
            asyncio.get_running_loop().call_later(
                0.005, self.transport.sendto, data, target
            )
        else:
            self.transport.sendto(data, target)


async def main():
    async def handler(request, response):
        response.send_response(200, {}, request.body)

    payload = bytes(range(256)) * 4096
    native = HttpServer.create(handler=handler, options=options(True))
    (
        transport,
        proxy,
    ) = await asyncio.get_running_loop().create_datagram_endpoint(
        lambda: LossyProxy(native.port), local_addr=("127.0.0.1", 0)
    )
    configuration = QuicConfiguration(is_client=True, alpn_protocols=H3_ALPN)
    certificates = Path(__file__).resolve().parents[1] / "cpp/tests/testdata"
    configuration.load_verify_locations(
        str(certificates / "localhost-cert.pem")
    )
    try:
        async with connect(
            "127.0.0.1",
            transport.get_extra_info("sockname")[1],
            configuration=configuration,
            create_protocol=HttpProtocol,
        ) as client:
            replies = await asyncio.gather(
                *(client.request(payload) for _ in range(4))
            )
            assert all(reply == payload for reply in replies)
            assert proxy.dropped > 0 and proxy.delayed > 0
            assert proxy.oversized > 0
        print(
            f"aioquic client to A11 passed, {proxy.dropped} packets dropped and"
            f" {proxy.delayed} delayed, {proxy.oversized} oversized probes"
            " dropped"
        )
    finally:
        transport.close()
        native.stop()

    configuration = QuicConfiguration(is_client=False, alpn_protocols=H3_ALPN)
    configuration.load_cert_chain(
        certificates / "localhost-cert.pem", certificates / "localhost-key.pem"
    )
    independent = await serve(
        "127.0.0.1",
        0,
        configuration=configuration,
        create_protocol=lambda *args, **kwargs: HttpProtocol(
            *args, responder=True, **kwargs
        ),
    )
    client = None
    try:
        port = independent._transport.get_extra_info("sockname")[1]
        client = await asyncio.wait_for(
            HttpClient.connect("127.0.0.1", port, options()), 5
        )
        replies = await asyncio.wait_for(
            asyncio.gather(
                *(
                    client.request("POST", "/echo", body=payload)
                    for _ in range(4)
                )
            ),
            15,
        )
        assert all(reply.body == payload for reply in replies)
        print("A11 client to aioquic passed with four concurrent 1 MiB bodies")
    finally:
        if client is not None:
            client.close()
        independent.close()


if __name__ == "__main__":
    asyncio.run(main())
