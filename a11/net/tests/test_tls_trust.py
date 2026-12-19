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

"""Exercise native TLS verification against disposable local certificates."""

from __future__ import annotations

import asyncio
import contextlib
import ctypes
from datetime import datetime, timedelta, timezone
import ipaddress
import os
from pathlib import Path
import sys

from cryptography import x509
from cryptography.hazmat.primitives import hashes, serialization
from cryptography.hazmat.primitives.asymmetric import ec
from cryptography.x509.oid import ExtendedKeyUsageOID, NameOID
import pytest

from a11 import net, timing
from a11.net import http
from a11.status import StatusException


class _Authority:
    def __init__(self):
        self.key = ec.generate_private_key(ec.SECP256R1())
        self.name = x509.Name(
            [x509.NameAttribute(NameOID.COMMON_NAME, "A11 disposable TLS test")]
        )
        self.certificate = (
            self.builder(self.name, self.key.public_key())
            .add_extension(x509.BasicConstraints(ca=True, path_length=1), True)
            .sign(self.key, hashes.SHA256())
        )

    def builder(self, name, key, *, expired=False):
        now = datetime.now(timezone.utc)
        return (
            x509.CertificateBuilder()
            .subject_name(name)
            .issuer_name(self.name)
            .public_key(key)
            .serial_number(x509.random_serial_number())
            .not_valid_before(now - timedelta(days=2))
            .not_valid_after(now + timedelta(days=-1 if expired else 1))
        )

    def issue(self, directory: Path, kind="valid"):
        directory.mkdir()
        key = ec.generate_private_key(ec.SECP256R1())
        certificate = (
            self.builder(
                x509.Name(
                    [x509.NameAttribute(NameOID.COMMON_NAME, "localhost")]
                ),
                key.public_key(),
                expired=kind == "expired",
            )
            .add_extension(
                x509.BasicConstraints(ca=False, path_length=None), True
            )
            .add_extension(
                x509.SubjectAlternativeName(
                    [
                        x509.DNSName(
                            "wrong.invalid"
                            if kind == "hostname"
                            else "localhost"
                        ),
                        x509.IPAddress(
                            ipaddress.ip_address(
                                "192.0.2.1"
                                if kind == "hostname"
                                else "127.0.0.1"
                            )
                        ),
                    ]
                ),
                False,
            )
            .add_extension(
                x509.ExtendedKeyUsage(
                    [
                        (
                            ExtendedKeyUsageOID.CLIENT_AUTH
                            if kind == "usage"
                            else ExtendedKeyUsageOID.SERVER_AUTH
                        )
                    ]
                ),
                False,
            )
            .sign(self.key, hashes.SHA256())
        )
        certificate_path = directory / "certificate.pem"
        key_path = directory / "private-key.pem"
        certificate_path.write_bytes(
            certificate.public_bytes(serialization.Encoding.PEM)
        )
        key_path.write_bytes(
            key.private_bytes(
                serialization.Encoding.PEM,
                serialization.PrivateFormat.PKCS8,
                serialization.NoEncryption(),
            )
        )
        return certificate, certificate_path, key_path


@contextlib.contextmanager
def _server(certificate: Path, key: Path):
    async def handle(request, response):
        response.send_response(200, [("content-length", "3")], b"tls")

    options = net.Http2Options()
    options.enable_h2 = False
    options.tls.enabled = True
    options.tls.certificate_pem_file = str(certificate)
    options.tls.key_pem_file = str(key)
    server = net.Http2Server.create("127.0.0.1", 0, handle, options)
    try:
        yield f"https://127.0.0.1:{server.port}/"
    finally:
        server.stop()


def _options(ca: Path | None = None):
    options = http.FetchOptions()
    options.timeout = timing.Duration.seconds(5)
    options.transport.client_preference = net.HttpProtocolPreference.HTTP11
    options.transport.tls.enabled = True
    if ca is not None:
        options.transport.tls.ca_certificate_pem_file = str(ca)
    return options


@pytest.mark.asyncio
async def test_custom_ca_and_server_keys_accept_unicode_paths(tmp_path):
    authority = _Authority()
    _, certificate, key = authority.issue(tmp_path / "证书 café #")
    ca = tmp_path / "根 café.pem"
    ca.write_bytes(
        authority.certificate.public_bytes(serialization.Encoding.PEM)
    )
    with _server(certificate, key) as url:
        response = await asyncio.wait_for(http.fetch(url, _options(ca)), 6)
    assert response.head.status == 200
    assert response.body == b"tls"


@contextlib.contextmanager
def _windows_certificate(certificate, store_name):
    # CertOpenSystemStoreW accesses only the current user's certificate stores:
    # https://learn.microsoft.com/windows/win32/api/wincrypt/nf-wincrypt-certopensystemstorew
    api = ctypes.WinDLL("crypt32", use_last_error=True)
    api.CertOpenSystemStoreW.argtypes = [ctypes.c_void_p, ctypes.c_wchar_p]
    api.CertOpenSystemStoreW.restype = ctypes.c_void_p
    api.CertOpenStore.argtypes = [
        ctypes.c_void_p,
        ctypes.c_uint32,
        ctypes.c_void_p,
        ctypes.c_uint32,
        ctypes.c_void_p,
    ]
    api.CertOpenStore.restype = ctypes.c_void_p
    api.CertAddEncodedCertificateToStore.argtypes = [
        ctypes.c_void_p,
        ctypes.c_uint32,
        ctypes.c_void_p,
        ctypes.c_uint32,
        ctypes.c_uint32,
        ctypes.POINTER(ctypes.c_void_p),
    ]
    api.CertAddEncodedCertificateToStore.restype = ctypes.c_int
    api.CertDeleteCertificateFromStore.argtypes = [ctypes.c_void_p]
    api.CertDeleteCertificateFromStore.restype = ctypes.c_int
    api.CertCloseStore.argtypes = [ctypes.c_void_p, ctypes.c_uint32]
    api.CertCloseStore.restype = ctypes.c_int
    if (
        store_name == "ROOT"
        and os.environ.get("A11_TEST_TLS_MACHINE_TRUST") == "1"
    ):
        # A noninteractive Windows logon cannot answer current-user root
        # enrollment's consent UI. Explicit administrator CI runs instead add
        # this fresh public test root to LocalMachine and remove it below.
        store = api.CertOpenStore(
            10, 0, None, 0x20000, ctypes.c_wchar_p(store_name)
        )
    else:
        store = api.CertOpenSystemStoreW(None, store_name)
    if not store:
        raise ctypes.WinError(ctypes.get_last_error())
    inserted = ctypes.c_void_p()
    try:
        encoded = certificate.public_bytes(serialization.Encoding.DER)
        # ADD_NEW: never replace an existing user's certificate. A random serial
        # and fresh key make every test certificate distinct.
        if not api.CertAddEncodedCertificateToStore(
            store, 1, encoded, len(encoded), 1, ctypes.byref(inserted)
        ):
            raise ctypes.WinError(ctypes.get_last_error())
        yield
    finally:
        try:
            if inserted and not api.CertDeleteCertificateFromStore(inserted):
                raise ctypes.WinError(ctypes.get_last_error())
        finally:
            if not api.CertCloseStore(store, 0):
                raise ctypes.WinError(ctypes.get_last_error())


@pytest.mark.skipif(
    sys.platform != "win32", reason="Native Windows trust store"
)
@pytest.mark.parametrize(
    "kind", ["valid", "untrusted", "hostname", "expired", "usage", "distrusted"]
)
@pytest.mark.asyncio
async def test_windows_system_trust_preserves_certificate_checks(
    tmp_path, monkeypatch, kind
):
    # Explicit CA overrides are a separate contract, exercised above.
    monkeypatch.delenv("SSL_CERT_FILE", raising=False)
    monkeypatch.delenv("CURL_CA_BUNDLE", raising=False)
    monkeypatch.delenv("REQUESTS_CA_BUNDLE", raising=False)
    authority = _Authority()
    leaf, certificate, key = authority.issue(tmp_path / "server", kind)
    with contextlib.ExitStack() as cleanup:
        if kind != "untrusted":
            cleanup.enter_context(
                _windows_certificate(authority.certificate, "ROOT")
            )
        if kind == "distrusted":
            cleanup.enter_context(_windows_certificate(leaf, "Disallowed"))
        url = cleanup.enter_context(_server(certificate, key))
        if kind == "valid":
            response = await asyncio.wait_for(http.fetch(url, _options()), 6)
            assert response.head.status == 200
            assert response.body == b"tls"
        else:
            with pytest.raises(StatusException):
                await asyncio.wait_for(http.fetch(url, _options()), 6)
