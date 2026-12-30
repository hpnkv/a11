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

"""Keep a hosted A11 identity reachable through the exchange.

`HostedEndpoint` renews its claim, reconnects signalling, rebinds the WebRTC
listener and checks exchange registration. It reports current reachability.
"""

from __future__ import annotations

import asyncio
import contextlib
import datetime
import socket
import time
from typing import Any

from absl import logging

from a11 import net, timing
from a11.client.exchange import Claim, ExchangeClient
from a11.status import Status, StatusCode, StatusException

#: How long the signalling handshake is given.
CONNECT_TIMEOUT = timing.Duration.seconds(20)
#: How soon after a lost connection to try again, and how far to back off.
MIN_RECONNECT_BACKOFF = 1.0
MAX_RECONNECT_BACKOFF = 30.0
#: Time for a closed signalling socket's departure to reach the exchange.
DISCONNECT_SETTLE_SECONDS = 1.0
#: How often the maintenance loop checks whether the signalling socket is still
#: connected while waiting for the next renewal/health pass. Keeps reconnect
#: latency near one second after a relay or proxy restart without increasing
#: HTTP traffic to the exchange.
CONNECTION_POLL_SECONDS = 1.0
#: Renewal is scheduled from the claim's own `renew_after`; this bounds how
#: long the loop sleeps between checks so a clock change cannot strand it.
RENEW_POLL_SECONDS = 30.0
#: How often the exchange is asked whether it still considers this identity
#: hosted. One HTTP call at this interval, against a claim that lasts an hour.
HEALTH_CHECK_SECONDS = 60.0
#: How long before the bound relay credentials lapse to rebuild the listener.
#: Comfortably more than one poll interval, so the rebind never races the
#: expiry it exists to stay ahead of.
REBIND_MARGIN_SECONDS = 120.0

#: Credential failures a retry cannot mend: a revoked or narrowed key answers
#: the same way forever, so hosting stops instead of looping.
_FATAL_CREDENTIALS = frozenset({
    StatusCode.UNAUTHENTICATED,
    StatusCode.PERMISSION_DENIED,
})

#: Failures a retry cannot mend, so hosting stops instead of looping.
#:
#: `FAILED_PRECONDITION` is the claim: superseded or released means another
#: host or owner ended this claim; an *expired* claim (for example after a
#: transient exchange outage or host sleep) can be re-acquired transparently.
#: `UNAUTHENTICATED` and `PERMISSION_DENIED` are the credential itself.
_HOPELESS = _FATAL_CREDENTIALS | frozenset({
    StatusCode.FAILED_PRECONDITION,
})

#: Exchange errors worth retrying during initial start-up when `retry_transient`
#: is enabled (for example, when a daemon boots mid-rollout).
_TRANSIENT_STARTUP = frozenset({
    StatusCode.UNAVAILABLE,
    StatusCode.DEADLINE_EXCEEDED,
    StatusCode.RESOURCE_EXHAUSTED,
    StatusCode.ABORTED,
    StatusCode.INTERNAL,
})


def _claim_state(status: Status) -> str:
    """Return the exchange's claim state ('expired', 'superseded', 'released')."""
    for detail in status.details or ():
        if isinstance(detail, dict):
            state = detail.get("state")
            if isinstance(state, str) and state:
                return state.lower()
    lowered = status.message.lower()
    for state in ("superseded", "released", "expired"):
        if state in lowered:
            return state
    return ""


def _turn_server(url: str, username: str, password: str) -> "net.TurnServer":
    """One `turn:`/`turns:` URL as A11 wants it -- parts, not a URL."""
    scheme, _, rest = url.partition(":")
    rest, _, query = rest.partition("?")
    host, separator, port = rest.rpartition(":")
    if not separator:  # no port given
        host, port = rest, ""
    transport = ""
    if query.startswith("transport="):
        transport = query[len("transport=") :].lower()
    if not transport:
        transport = "tls" if scheme == "turns" else "udp"

    server = net.TurnServer()
    server.hostname = host
    server.port = int(port) if port else (5349 if scheme == "turns" else 3478)
    server.username = username
    server.password = password
    server.relay_type = {
        "udp": net.TurnRelayType.UDP,
        "tcp": net.TurnRelayType.TCP,
        "tls": net.TurnRelayType.TLS,
    }.get(transport, net.TurnRelayType.UDP)
    return server


def hosted_configuration(
    ice_servers: "list[dict] | None" = None,
    *,
    multiplex_ice: bool = False,
    discover_path_mtu: bool = False,
) -> "net.WebRtcConfiguration":
    """How a hosted agent should negotiate with peers that dial it.

    `ice_servers` is the `RTCIceServer` list included with the exchange claim.
    It supplies relay addresses needed when hosts are behind NAT. Prefer
    `HostedEndpoint.webrtc_configuration()`, which reads the live claim.

    `discover_path_mtu` is disabled here, overriding the transport default.
    Discovery raises the association MTU after acknowledging a burst of padded
    heartbeats. Intermittent probe success can select a size that later packets
    cannot carry, delaying fallback until black-hole detection completes.
    Hosted agents commonly use internet paths through TURN relays, whose MTU
    cannot be characterised reliably, so they keep the configured value. Pass
    True only when both endpoints use a controlled network.
    """
    configuration = net.WebRtcConfiguration()
    configuration.enable_ice_udp_mux = multiplex_ice
    configuration.path_mtu_discovery = discover_path_mtu
    if not discover_path_mtu:
        # Belt and braces: with the search off the ceiling is unused, and
        # bringing it down to the floor means even a build that ignored the
        # flag could not raise above what was configured.
        configuration.max_discovered_mtu = configuration.mtu or 1280

    stun: list[str] = []
    turn: list[net.TurnServer] = []
    for entry in ice_servers or ():
        username = entry.get("username", "")
        password = entry.get("credential", "")
        for url in entry.get("urls", ()):
            if url.startswith("stun:"):
                stun.append(url)
            elif url.startswith(("turn:", "turns:")):
                turn.append(_turn_server(url, username, password))
    configuration.stun_servers = stun
    configuration.turn_servers = turn
    return configuration


def default_holder() -> str:
    """A description of this process, for whoever is looking at two of them."""
    import os

    return f"{socket.gethostname()}/{os.getpid()}"


def _parse_time(value: str) -> datetime.datetime | None:
    if not value:
        return None
    try:
        return datetime.datetime.fromisoformat(value)
    except ValueError:
        return None


class HostedEndpoint:
    """One identity, hosted through an exchange, kept reachable.

    Use it as an async context manager; the signalling transport it exposes is
    what `a11.service.serving.webrtc` binds a service to.
    """

    def __init__(
        self,
        client: ExchangeClient,
        identity: str | None,
        *,
        holder: str = "",
        ttl_seconds: int | None = None,
        signalling_url: str = "",
        organization: str = "",
    ) -> None:
        self._client = client
        #: Empty until `start` when no identity was asked for: the exchange
        #: picks a scoped one and this becomes whatever it granted. Everything
        #: after the claim -- renewing, rebinding, releasing -- is keyed on this
        #: name, so it has to be settled before anything connects.
        self.identity = identity or ""
        self._organization = organization
        self._holder = holder or default_holder()
        self._ttl = ttl_seconds
        self._signalling_url = signalling_url

        self.claim: Claim | None = None
        self._transport: Any | None = None
        self._tunnel: Any | None = None
        self._tunnel_url = ""
        self._maintainer: asyncio.Task | None = None
        self._stopped = asyncio.Event()
        #: Raised by `wait_connected` when the endpoint gives up entirely.
        self._fatal: Status | None = None
        self._connected = asyncio.Event()
        #: Called with the new transport whenever one is established, so a
        #: service can rebind its listener.
        self.on_transport: Any = None
        #: Optional async callback (`service.accept`) for incoming relayed
        #: streams delivered over the QUIC reverse tunnel alongside WebRTC.
        self.on_tunnel_stream: Any = None
        #: Awaited, with no arguments, before the current transport is dropped:
        #: stop the listener bound to it. Pairs with `on_transport`, which
        #: builds the replacement. A host that sets neither stops being
        #: reachable an hour in -- see `_rebind_if_lapsing`.
        self.on_drop_listener: Any = None
        #: The credential expiry the live listener was built with, so staleness
        #: is judged against what is *bound* rather than what is merely known.
        self._bound_expiry: float | None = None
        #: When the exchange last confirmed this identity is registered.
        self._checked_at = 0.0

    @property
    def transport(self):
        """The live signalling transport, or None while reconnecting."""
        return self._transport

    @property
    def connected(self) -> bool:
        """Whether this endpoint is currently registered for signalling."""
        return self._transport is not None and self._transport.connected()

    @property
    def tunnel_connected(self) -> bool:
        """Whether the optional QUIC reverse tunnel is currently connected."""
        tunnel = getattr(self, "_tunnel", None)
        return tunnel is not None and tunnel.connected()

    async def ensure_tunnel(self) -> None:
        """Connect the optional QUIC reverse tunnel if advertised by the claim.

        Best-effort: if the host's network blocks outbound UDP or the native
        build lacks QUIC tunnel support, WebRTC hosting continues unaffected.
        """
        if self._stopped.is_set() or self.claim is None:
            return
        on_stream = getattr(self, "on_tunnel_stream", None)
        if on_stream is None or not hasattr(net, "QuicTunnelClient"):
            return
        url = getattr(self, "_tunnel_url", "") or getattr(
            self.claim, "tunnel_url", ""
        )
        if not url:
            return
        if self.tunnel_connected:
            return
        self._close_tunnel()
        options = net.QuicTunnelClientOptions()
        options.connect_timeout = timing.Duration.seconds(5)
        options.headers = {
            "authorization": f"Bearer {self._client.api_key}",
            "x-a11-claim": self.claim.token,
        }
        try:
            self._tunnel = await net.QuicTunnelClient.connect(
                url, self.identity, on_stream, options
            )
            logging.info("QUIC reverse tunnel active for %s via %s", self.identity, url)
        except Exception as exc:  # noqa: BLE001 - fallback to WebRTC cleanly
            self._tunnel = None
            logging.warning(
                "QUIC reverse tunnel unavailable for %s (%s); continuing over"
                " WebRTC",
                self.identity,
                exc,
            )

    def _close_tunnel(self) -> None:
        tunnel = getattr(self, "_tunnel", None)
        self._tunnel = None
        if tunnel is not None:
            with contextlib.suppress(Exception):
                tunnel.close()

    def credentials_expire_at(self) -> float | None:
        """When the claim's relay credentials lapse, or None without any.

        The earliest expiry across the ICE servers, because one lapsed entry is
        enough to lose the candidate that was carrying the traffic.
        """
        if self.claim is None:
            return None
        expiries = [
            float(entry["expires_at"])
            for entry in self.claim.ice_servers
            if entry.get("expires_at")
        ]
        return min(expiries) if expiries else None

    def webrtc_configuration(self) -> "net.WebRtcConfiguration":
        """How to negotiate, using the ICE servers this claim came with.

        Records the expiry it was built with, so `on_rebind` can fire before
        the listener holding it goes quietly unreachable.
        """
        ice_servers = self.claim.ice_servers if self.claim is not None else []
        self._bound_expiry = self.credentials_expire_at()
        return hosted_configuration(ice_servers)

    async def __aenter__(self) -> "HostedEndpoint":
        await self.start()
        return self

    async def __aexit__(self, exc_type, exc, traceback) -> None:
        await self.aclose()

    async def start(self, *, retry_transient: bool = False) -> None:
        """Take the claim, connect, and keep both alive.

        With no identity asked for, the claim is taken on a scoped one the
        exchange assigns -- and the name it granted is adopted here before
        anything else uses it.

        When ``retry_transient`` is True, transient exchange or signalling
        outages (such as ``UNAVAILABLE`` or ``DEADLINE_EXCEEDED`` during a
        deployment) are retried with exponential backoff until the endpoint
        connects or is stopped. Credential and configuration errors still fail
        immediately.

        Raises:
            StatusException: whatever the exchange said, when the first claim
                or the first connection fails (or immediately on non-transient
                errors when ``retry_transient`` is True).
        """
        backoff = MIN_RECONNECT_BACKOFF
        while True:
            try:
                await self._start_once()
                return
            except StatusException as exc:
                if (
                    not retry_transient
                    or exc.status.code not in _TRANSIENT_STARTUP
                    or self._stopped.is_set()
                ):
                    raise
                logging.warning(
                    "exchange unavailable while starting %s (%s); retrying in"
                    " %.0fs",
                    self.identity or "hosted endpoint",
                    exc.status.message,
                    backoff,
                )
                await self._relinquish()
                await self._wait(backoff)
                if self._stopped.is_set():
                    raise
                backoff = min(backoff * 2, MAX_RECONNECT_BACKOFF)

    async def _start_once(self) -> None:
        """Acquire a claim if needed, connect signalling, and start maintenance."""
        if self.claim is None or self._claim_is_expired():
            if self.identity:
                self.claim = await self._client.claim(
                    self.identity, holder=self._holder, ttl_seconds=self._ttl
                )
            else:
                self.claim = await self._client.claim_scoped(
                    organization=self._organization,
                    holder=self._holder,
                    ttl_seconds=self._ttl,
                )
                self.identity = self.claim.identity
                if not self.identity:
                    raise Status(
                        code=StatusCode.INTERNAL,
                        message=(
                            "The exchange granted a claim without naming the"
                            " identity it is on, so there is nothing to host."
                        ),
                    ).to_exception()
                logging.info(
                    "the exchange assigned the identity %s", self.identity
                )
        await self._connect()
        self._maintainer = asyncio.create_task(self._maintain())

    async def aclose(self) -> None:
        """Stop hosting: drop the listener, release the claim, disconnect.

        Releasing is what makes a clean shutdown different from a crash --
        the identity becomes free immediately rather than at expiry, so a
        replacement does not have to supersede anything.

        The listener goes with it, through the same `_relinquish` a reconnect
        uses. A WebRTC server left running holds the peer connections it is
        carrying, and this process is not going to answer on them.
        """
        self._stopped.set()
        maintainer, self._maintainer = self._maintainer, None
        if maintainer is not None:
            maintainer.cancel()
            with contextlib.suppress(asyncio.CancelledError):
                await maintainer

        await self._relinquish()

        if self.claim is not None:
            with contextlib.suppress(Exception):
                await self._client.release(self.identity, self.claim.token)
            self.claim = None

    async def wait_connected(self, timeout: float = 30.0) -> None:
        """Wait until registered, or raise what stopped it."""
        try:
            await asyncio.wait_for(self._connected.wait(), timeout=timeout)
        except asyncio.TimeoutError as exc:
            if self._fatal is not None:
                raise self._fatal.to_exception() from exc
            raise Status(
                code=StatusCode.DEADLINE_EXCEEDED,
                message=f"{self.identity} did not become reachable in time.",
            ).to_exception() from exc

    # --- the three things it keeps alive --------------------------------

    async def _connect(self) -> None:
        """Open the signalling connection this claim entitles us to."""
        if self.claim is None:
            raise Status(
                code=StatusCode.FAILED_PRECONDITION,
                message="A hosting claim must be taken before connecting.",
            ).to_exception()

        url = self._signalling_url or self.claim.signalling_url
        if not url:
            raise Status(
                code=StatusCode.FAILED_PRECONDITION,
                message=(
                    "The exchange did not say where to signal, and no"
                    " --signalling-url was given."
                ),
            ).to_exception()

        options = net.signalling.client_options()
        options.deadline = timing.now() + CONNECT_TIMEOUT
        # Send credentials in headers, outside the URL.
        options.headers = {
            "authorization": f"Bearer {self._client.api_key}",
            "x-a11-claim": self.claim.token,
        }

        transport = await net.WebSocketSignallingClient.connect(
            url, self.identity, None, options
        )
        self._transport = transport
        self._connected.set()
        # Schedule the next health check one interval after registration.
        self._checked_at = time.time()
        logging.info("hosting %s through %s", self.identity, url)
        if self.on_transport is not None:
            await self.on_transport(transport)
        await self.ensure_tunnel()

    async def _maintain(self) -> None:
        """Renew the claim before it lapses; reconnect when the socket goes."""
        backoff = MIN_RECONNECT_BACKOFF
        while not self._stopped.is_set():
            # `_stopped` wakes shutdown promptly; connected sockets check
            # liveness every CONNECTION_POLL_SECONDS so relay/proxy restarts
            # reconnect quickly instead of waiting out the renewal interval.
            if self.connected:
                await self._wait_connected(RENEW_POLL_SECONDS)
            else:
                await self._wait(backoff)
            if self._stopped.is_set():
                return

            need_reconnect = False
            try:
                await self._renew_if_due()
            except StatusException as exc:
                code = exc.status.code
                if code in _FATAL_CREDENTIALS:
                    # UNAUTHENTICATED and PERMISSION_DENIED are the credential
                    # itself: retrying a revoked key produces the same 401
                    # forever while presence, listener and logs say "hosting".
                    await self._give_up(exc.status)
                    return
                if code == StatusCode.FAILED_PRECONDITION:
                    if _claim_state(exc.status) == "expired":
                        # The claim elapsed (for example during an exchange
                        # outage or host sleep) without anyone superseding it.
                        # Take a fresh claim and reconnect with the new token.
                        logging.warning(
                            "the claim on %s expired; taking a fresh claim",
                            self.identity,
                        )
                        try:
                            await self._reclaim()
                            need_reconnect = True
                        except StatusException as reclaim_exc:
                            if reclaim_exc.status.code in _FATAL_CREDENTIALS:
                                await self._give_up(reclaim_exc.status)
                                return
                            logging.warning(
                                "could not re-acquire the claim on %s: %s",
                                self.identity,
                                reclaim_exc.status.message,
                            )
                    else:
                        # Superseded or released: somebody else owns this
                        # identity now; do not fight them for it.
                        await self._give_up(exc.status)
                        return
                else:
                    logging.warning(
                        "could not renew the claim on %s: %s",
                        self.identity,
                        exc.status.message,
                    )

            try:
                await self._rebind_if_lapsing()
            except Exception:  # noqa: BLE001 - a hook may raise anything
                logging.exception("could not rebind %s", self.identity)

            if (
                not need_reconnect
                and self.connected
                and await self._registration_holds()
            ):
                if (
                    getattr(self, "on_tunnel_stream", None) is not None
                    and self.claim is not None
                    and getattr(self.claim, "tunnel_url", "")
                    and not self.tunnel_connected
                ):
                    await self.ensure_tunnel()
                backoff = MIN_RECONNECT_BACKOFF
                continue

            self._connected.clear()
            logging.info(
                "signalling for %s %s; reconnecting",
                self.identity,
                "needs fresh claim" if need_reconnect else "dropped",
            )
            try:
                if self.claim is not None and self._claim_is_expired():
                    await self._reclaim()
                if not await self._replace_transport():
                    return
                backoff = MIN_RECONNECT_BACKOFF
            except StatusException as exc:
                code = exc.status.code
                if code == StatusCode.UNAUTHENTICATED:
                    await self._give_up(exc.status)
                    return
                if code == StatusCode.FAILED_PRECONDITION:
                    if _claim_state(exc.status) != "expired":
                        await self._give_up(exc.status)
                        return
                    try:
                        await self._reclaim()
                    except StatusException as reclaim_exc:
                        if reclaim_exc.status.code in _FATAL_CREDENTIALS:
                            await self._give_up(reclaim_exc.status)
                            return
                        logging.warning(
                            "could not re-acquire the claim on %s: %s",
                            self.identity,
                            reclaim_exc.status.message,
                        )
                elif code == StatusCode.PERMISSION_DENIED and self.claim is not None:
                    # Signalling rejects unknown/stale claim tokens with 403.
                    # Re-acquiring distinguishes a stale claim (recovers) from
                    # a revoked or unauthorized API key (fails immediately).
                    try:
                        await self._reclaim()
                    except StatusException as reclaim_exc:
                        if reclaim_exc.status.code in _FATAL_CREDENTIALS:
                            await self._give_up(reclaim_exc.status)
                            return
                        logging.warning(
                            "could not re-acquire the claim on %s: %s",
                            self.identity,
                            reclaim_exc.status.message,
                        )
                else:
                    logging.warning(
                        "could not re-register %s: %s",
                        self.identity,
                        exc.status.message,
                    )
                backoff = min(backoff * 2, MAX_RECONNECT_BACKOFF)
            except Exception as exc:  # noqa: BLE001 - a transport may raise anything
                logging.warning(
                    "could not re-register %s: %s", self.identity, exc
                )
                backoff = min(backoff * 2, MAX_RECONNECT_BACKOFF)

    async def _wait(self, seconds: float) -> None:
        """Sleep, unless hosting stops first."""
        with contextlib.suppress(asyncio.TimeoutError):
            await asyncio.wait_for(self._stopped.wait(), timeout=seconds)

    async def _wait_connected(self, seconds: float) -> None:
        """Sleep up to ``seconds`` while connected, waking fast on drop."""
        deadline = time.monotonic() + seconds
        while not self._stopped.is_set() and self.connected:
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                return
            await self._wait(min(remaining, CONNECTION_POLL_SECONDS))

    def _claim_is_expired(self) -> bool:
        """Whether the held claim has passed its own expiry timestamp."""
        if self.claim is None:
            return True
        expires = _parse_time(getattr(self.claim, "expires_at", ""))
        if expires is None:
            return False
        now = datetime.datetime.now(expires.tzinfo)
        return now >= expires

    async def _reclaim(self) -> Claim:
        """Take a fresh claim on the current identity."""
        self.claim = await self._client.claim(
            self.identity, holder=self._holder, ttl_seconds=self._ttl
        )
        logging.info(
            "re-acquired the claim on %s until %s",
            self.identity,
            self.claim.expires_at,
        )
        return self.claim

    async def _registration_holds(self) -> bool:
        """Check whether the exchange still lists this identity as hosted.

        Reconnection can leave an open socket without an active registration.
        A negative answer triggers re-registration. Check failures leave the
        current connection in place.
        """
        now = time.time()
        if now - self._checked_at < HEALTH_CHECK_SECONDS:
            return True
        self._checked_at = now
        try:
            identity = await self._client.get_identity(self.identity)
        except StatusException as exc:
            logging.debug(
                "could not check whether %s is still registered: %s",
                self.identity,
                exc.status.message,
            )
            return True
        except Exception:  # noqa: BLE001 - an HTTP client may raise anything
            logging.debug(
                "could not check whether %s is still registered",
                self.identity,
                exc_info=True,
            )
            return True

        if identity.get("online", True):
            return True
        logging.warning(
            "%s holds an open signalling socket that the exchange does not"
            " count as hosting it; re-registering",
            self.identity,
        )
        return False

    async def _rebind_if_lapsing(self) -> None:
        """Rebind the listener before its TURN credentials expire.

        A renewed claim does not update credentials held by an existing
        listener. Rebinding drops the listener, reconnects signalling, then
        lets ``on_transport`` build a listener with the current claim. It runs
        near expiry because the replacement interrupts existing peers.
        """
        if self.on_drop_listener is None or self._bound_expiry is None:
            return
        if self._bound_expiry - time.time() > REBIND_MARGIN_SECONDS:
            return
        fresh = self.credentials_expire_at()
        if fresh is None or fresh <= self._bound_expiry:
            # A renewal has not yet produced newer credentials; rebinding to
            # the same expiry would drop connections and fix nothing.
            return

        logging.info(
            "rebinding %s: relay credentials lapse in %.0fs",
            self.identity,
            self._bound_expiry - time.time(),
        )
        if await self._replace_transport():
            self._bound_expiry = fresh

    async def _replace_transport(self) -> bool:
        """Close one signalling socket before registering its replacement.

        Departure reaches the exchange asynchronously. Waiting after a live
        transport closes prevents its departure from removing or refusing the
        replacement registration. When the server already closed the socket,
        reconnection proceeds without the extra settle delay.
        """
        was_connected = self.connected
        had_transport = await self._relinquish()
        if had_transport and was_connected:
            await self._wait(DISCONNECT_SETTLE_SECONDS)
        if self._stopped.is_set():
            return False
        await self._connect()
        return True

    async def _relinquish(self) -> bool:
        """Let go of the listener and the transport it is bound to.

        Always both, and in that order: a WebRTC server closes its transport
        when it stops, so a listener kept across a reconnect holds a dead
        socket, and a transport kept across a failed reconnect makes
        `connected` lie.
        """
        if self.on_drop_listener is not None:
            try:
                await self.on_drop_listener()
            except Exception:  # noqa: BLE001 - a hook may raise anything
                logging.exception(
                    "could not drop the listener for %s", self.identity
                )
        transport, self._transport = self._transport, None
        if transport is not None:
            with contextlib.suppress(Exception):
                transport.close()
        self._close_tunnel()
        self._connected.clear()
        return transport is not None

    async def _renew_if_due(self) -> None:
        """Renew when the claim says it is time, and not before."""
        if self.claim is None:
            return
        due = _parse_time(self.claim.renew_after)
        if due is not None:
            now = datetime.datetime.now(due.tzinfo)
            if now < due:
                return
        self.claim = await self._client.renew(
            self.identity, self.claim.token, ttl_seconds=self._ttl
        )
        logging.info(
            "renewed the claim on %s until %s",
            self.identity,
            self.claim.expires_at,
        )

    async def _give_up(self, status: Status) -> None:
        """Stop hosting for good, and say why in terms of what to do next."""
        if status.code in (
            StatusCode.UNAUTHENTICATED,
            StatusCode.PERMISSION_DENIED,
        ):
            # Worth spelling out, because the cause is somewhere else entirely:
            # `POST /v1/auth/login` revokes every live key of the same
            # `client_name`, so a *personal* key given to a long-running host
            # dies at its owner's next login. A host wants a key of its own.
            logging.error(
                "stopped hosting %s: %s. The credential this host holds is no"
                " longer accepted -- a key is revoked when another login"
                " supersedes it, so a long-running host wants a key of its own"
                " rather than a person's. Issue one and restart.",
                self.identity,
                status.message,
            )
        else:
            logging.error(
                "no longer hosting %s: %s", self.identity, status.message
            )
        self._fatal = status
        self._stopped.set()
        # The listener as well as the transport: hosting has ended, and a
        # WebRTC server still bound would go on accepting peers this process
        # can no longer be reached as.
        await self._relinquish()

    # --- what a host that has stopped tells its caller -------------------

    @property
    def fatal(self) -> Status | None:
        """Why hosting stopped for good, or `None` while it has not."""
        return self._fatal

    async def wait_stopped(self) -> Status | None:
        """Wait until hosting has stopped for good, and say why.

        For a caller whose whole job is to serve this endpoint: without it a
        process goes on running -- its other listeners still up, its exit code
        still zero -- while the hosted half of it is dead. See
        [`a11 serve`][a11.cli.commands.serve.serve], which races this against
        its signal handler so that a revoked credential ends the command
        instead of being one warning in a log nobody is reading.
        """
        await self._stopped.wait()
        return self._fatal


__all__ = [
    "CONNECTION_POLL_SECONDS",
    "CONNECT_TIMEOUT",
    "DISCONNECT_SETTLE_SECONDS",
    "HEALTH_CHECK_SECONDS",
    "REBIND_MARGIN_SECONDS",
    "MAX_RECONNECT_BACKOFF",
    "MIN_RECONNECT_BACKOFF",
    "HostedEndpoint",
    "default_holder",
]
