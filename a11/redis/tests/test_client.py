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

import asyncio
import copy
import os
import shutil
import socket
import ssl
import subprocess
import threading
import time
import uuid

import pytest
import pytest_asyncio

from a11 import timing
from a11.redis import (
    DistributedLease,
    DistributedSemaphore,
    GcraRateLimiter,
    IdempotencyStatus,
    IdempotencyStore,
    RedisApprovedScriptRegistry,
    RedisClient,
    RedisClientOptions,
    RedisDispatchState,
    RedisHashTag,
    RedisNamespace,
    RedisPipeline,
    RedisReply,
    RedisReplyType,
    RedisTrustedScript,
    TypedCache,
    key_slot,
    redis_dispatch_state,
    set_default_client,
)
from a11.status import Status, StatusCode, StatusException


def _configured_options() -> RedisClientOptions:
    configured_url = os.environ.get("A11_TEST_REDIS_URL")
    options = (
        RedisClientOptions.from_url(configured_url)
        if configured_url
        else RedisClientOptions()
    )
    options.connect_timeout = timing.Duration.milliseconds(500)
    options.command_timeout = timing.Duration.seconds(2)
    return options


@pytest_asyncio.fixture
async def redis_client():
    configured_url = os.environ.get("A11_TEST_REDIS_URL")
    options = _configured_options()
    client = RedisClient(options)
    try:
        await client.ready()
    except StatusException as error:
        client.close()
        if configured_url:
            raise
        pytest.skip(f"Redis is unavailable: {error}")
    try:
        yield client
    finally:
        client.close()


# ---- Defect 1: Expired writes must not execute ----


@pytest.mark.asyncio
async def test_expired_write_deadline_fails_and_does_not_write(redis_client):
    key = f"a11:test:python-client:expired:{uuid.uuid4().hex}"
    past = timing.now() - timing.Duration.milliseconds(50)

    with pytest.raises(StatusException) as raised:
        await redis_client.set(key, b"must-not-be-written", deadline=past)
    assert raised.value.status.code is StatusCode.DEADLINE_EXCEEDED
    assert (
        redis_dispatch_state(raised.value) == RedisDispatchState.NOT_SUBMITTED
    )

    with pytest.raises(StatusException) as raised_cmd:
        await redis_client.command(["SET", key, b"also-must-not"], past)
    assert raised_cmd.value.status.code is StatusCode.DEADLINE_EXCEEDED
    assert (
        redis_dispatch_state(raised_cmd.value)
        == RedisDispatchState.NOT_SUBMITTED
    )

    # Wait briefly to prove nothing slipped onto the wire asynchronously.
    await asyncio.sleep(0.05)
    assert await redis_client.get(key) is None


# ---- Defect 2: Secret redaction & copy preservation ----


def test_secret_redaction_and_copy_preservation():
    secret = "PY_SECRET_PW_424242"
    opts = RedisClientOptions(
        host="redis.internal",
        port=6380,
        username="svc",
        password=secret,
        database=3,
    )

    assert secret not in repr(opts)
    assert secret not in str(opts)
    assert secret not in opts.debug_string()
    dumped = opts.model_dump()
    assert dumped["password"] == "***"
    assert secret not in str(dumped)
    assert "***" in repr(opts)
    assert "***" in str(opts)

    # Empty password must not become "***".
    no_pw = RedisClientOptions(host="localhost")
    assert no_pw.model_dump()["password"] == ""

    # URL parse errors must never leak credentials.
    with pytest.raises(StatusException) as raised:
        RedisClientOptions.from_url(f"redis://alice:{secret}@127.0.0.1:99999/0")
    assert raised.value.status.code is StatusCode.INVALID_ARGUMENT
    assert secret not in str(raised.value)
    assert secret not in repr(raised.value)
    assert secret not in raised.value.status.message

    # model_copy / copy / deepcopy MUST preserve raw password and equality.
    copied_model = opts.model_copy()
    assert copied_model.password == secret
    assert copied_model == opts

    copied_shallow = copy.copy(opts)
    assert copied_shallow.password == secret
    assert copied_shallow == opts

    copied_deep = copy.deepcopy(opts)
    assert copied_deep.password == secret
    assert copied_deep == opts

    updated = opts.model_copy(update={"port": 6381})
    assert updated.password == secret
    assert updated.port == 6381
    assert updated != opts

    diff_pw = opts.model_copy(update={"password": "DIFFERENT_PW"})
    assert diff_pw != opts


# ---- Defect 3: rediss:// URL parsing, custom CA, and negative TLS verify ----


def test_rediss_url_parsing_and_tls_options():
    opts = RedisClientOptions.from_url(
        "rediss://alice:secret@redis.example.com:6380/2"
    )
    assert opts.tls is True
    assert opts.tls_verify_peer is True
    assert opts.host == "redis.example.com"
    assert opts.port == 6380
    assert opts.username == "alice"
    assert opts.password == "secret"
    assert opts.database == 2
    assert "secret" not in repr(opts)
    assert "secret" not in opts.debug_string()

    custom = RedisClientOptions.model_validate(
        {
            "host": "127.0.0.1",
            "port": 6380,
            "tls": True,
            "tls_verify_peer": True,
            "tls_ca_file": "/tmp/ca.pem",
            "tls_server_name": "redis.internal",
            "pool_size": 2,
            "io_threads": 2,
            "enable_cluster": False,
            "max_redirects": 3,
        }
    )
    assert custom.tls is True
    assert custom.tls_ca_file == "/tmp/ca.pem"
    assert custom.tls_server_name == "redis.internal"
    assert custom.pool_size == 2
    assert custom.io_threads == 2


@pytest.mark.asyncio
async def test_tls_verification_rejects_untrusted_self_signed_server(tmp_path):
    openssl = shutil.which("openssl")
    if not openssl:
        pytest.skip("openssl CLI not available to generate self-signed cert")

    cert_path = tmp_path / "server.crt"
    key_path = tmp_path / "server.key"
    subprocess.run(
        [
            openssl,
            "req",
            "-x509",
            "-newkey",
            "rsa:2048",
            "-nodes",
            "-keyout",
            str(key_path),
            "-out",
            str(cert_path),
            "-days",
            "1",
            "-subj",
            "/CN=untrusted.local",
        ],
        check=True,
        capture_output=True,
    )

    server_ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    server_ctx.load_cert_chain(certfile=str(cert_path), keyfile=str(key_path))

    listener = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    listener.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    listener.bind(("127.0.0.1", 0))
    listener.listen(5)
    listener.settimeout(0.2)
    port = listener.getsockname()[1]

    stop = threading.Event()

    def serve() -> None:
        while not stop.is_set():
            try:
                raw_conn, _ = listener.accept()
            except socket.timeout:
                continue
            except OSError:
                break
            try:
                with server_ctx.wrap_socket(
                    raw_conn, server_side=True
                ) as tls_conn:
                    tls_conn.settimeout(0.5)
                    tls_conn.recv(1024)
            except OSError:
                pass

    thread = threading.Thread(target=serve, daemon=True)
    thread.start()
    try:
        opts = RedisClientOptions(
            host="127.0.0.1",
            port=port,
            tls=True,
            tls_verify_peer=True,
            auto_reconnect=False,
            connect_timeout=timing.Duration.seconds(2),
            command_timeout=timing.Duration.seconds(2),
        )
        client = RedisClient(opts)
        try:
            with pytest.raises(StatusException) as raised:
                await client.ready()
            assert raised.value.status.code in (
                StatusCode.UNAVAILABLE,
                StatusCode.UNAUTHENTICATED,
                StatusCode.FAILED_PRECONDITION,
                StatusCode.PERMISSION_DENIED,
                StatusCode.DEADLINE_EXCEEDED,
            )
        finally:
            client.close()
    finally:
        stop.set()
        listener.close()
        thread.join(timeout=2.0)


# ---- Defect 4: Shared connection isolation, tx & blocking leases ----


@pytest.mark.asyncio
async def test_shared_connection_rejects_unsafe_and_blocking_commands(
    redis_client,
):
    before = redis_client.metrics().rejected_policy
    for forbidden in (
        ["MULTI"],
        ["BLPOP", "a11:test:nonexistent", "1"],
        ["SELECT", "1"],
        ["AUTH", "dummy"],
    ):
        with pytest.raises(StatusException) as raised:
            await redis_client.command(forbidden)
        assert raised.value.status.code in (
            StatusCode.INVALID_ARGUMENT,
            StatusCode.FAILED_PRECONDITION,
            StatusCode.PERMISSION_DENIED,
        )
        assert (
            redis_dispatch_state(raised.value)
            == RedisDispatchState.NOT_SUBMITTED
        )
    after = redis_client.metrics().rejected_policy
    assert after >= before + 4


@pytest.mark.asyncio
async def test_transaction_isolation_watch_conflict_and_nested_exec_error(
    redis_client,
):
    prefix = f"a11:test:python-tx:{uuid.uuid4().hex}"
    k_watched = f"{prefix}:watched"
    k_other = f"{prefix}:other"
    k_str = f"{prefix}:str"

    await redis_client.set(k_watched, b"v0")
    await redis_client.set(k_str, b"not-an-int")

    try:
        # 1. Transaction stays isolated from concurrent shared-client traffic.
        async with redis_client.transaction() as tx:
            await tx.watch(k_watched)
            val = (await tx.command(["GET", k_watched])).as_bytes()
            assert val == b"v0"
            await tx.multi()
            await tx.queue(["SET", k_watched, b"v1"])
            # Concurrent shared command runs outside the transaction!
            await redis_client.set(k_other, b"outside")
            assert await redis_client.get(k_other) == b"outside"
            res = await tx.exec()
            assert res.aborted is False
            assert res.ok is True
            assert len(res.results) == 1
            assert isinstance(res.results[0], RedisReply)
            assert res.results[0].as_bytes() == b"OK"
        assert await redis_client.get(k_watched) == b"v1"

        # 2. WATCH conflict aborts EXEC cleanly.
        async with redis_client.transaction() as tx:
            await tx.watch(k_watched)
            await tx.multi()
            await tx.queue(["SET", k_watched, b"stale-write"])
            # Mutate watched key on shared connection before EXEC.
            await redis_client.set(k_watched, b"concurrent-winner")
            aborted = await tx.exec()
            assert aborted.aborted is True
            assert aborted.ok is False
            assert aborted.results == []
        assert await redis_client.get(k_watched) == b"concurrent-winner"

        # 3. Nested EXEC error preserved at exact element index as Status.
        async with redis_client.transaction() as tx:
            await tx.multi()
            await tx.queue(["SET", k_other, b"after-nested"])
            await tx.queue(["INCR", k_str])  # Fails on non-integer string.
            await tx.queue(["GET", k_other])
            nested = await tx.exec()
            assert nested.aborted is False
            assert nested.ok is False
            assert len(nested.results) == 3
            assert isinstance(nested.results[0], RedisReply)
            assert nested.results[0].as_bytes() == b"OK"
            assert isinstance(nested.results[1], Status)
            assert not nested.results[1].is_ok()
            assert isinstance(nested.results[2], RedisReply)
            assert nested.results[2].as_bytes() == b"after-nested"
    finally:
        await redis_client.delete([k_watched, k_other, k_str])


@pytest.mark.asyncio
async def test_blocking_lease_does_not_block_shared_commands(redis_client):
    list_key = f"a11:test:python-block:{uuid.uuid4().hex}"
    ping_key = f"{list_key}:other"

    try:
        async with redis_client.blocking_lease() as lease:
            blocking_task = asyncio.create_task(
                lease.command(
                    ["BLPOP", list_key, "2"],
                    deadline=timing.now() + timing.Duration.seconds(3),
                )
            )
            await asyncio.sleep(0.05)

            # Shared client commands must complete promptly while BLPOP blocks.
            t0 = time.monotonic()
            assert await redis_client.ping() == "PONG"
            await redis_client.set(ping_key, b"fast")
            assert await redis_client.get(ping_key) == b"fast"
            assert time.monotonic() - t0 < 0.5

            # Unblock BLPOP by pushing an element.
            await redis_client.rpush(list_key, b"woke-up")
            reply = await blocking_task
            elems = reply.as_elements()
            assert [e.as_bytes() for e in elems] == [
                list_key.encode(),
                b"woke-up",
            ]
    finally:
        await redis_client.delete([list_key, ping_key])


# ---- Defect 5: Pub/Sub > command_timeout + on_message + psubscribe ----


@pytest.mark.asyncio
async def test_subscription_survives_past_command_timeout_with_callbacks():
    configured_url = os.environ.get("A11_TEST_REDIS_URL")
    opts = _configured_options()
    opts.command_timeout = timing.Duration.milliseconds(300)
    client = RedisClient(opts)
    try:
        await client.ready()
    except StatusException as error:
        client.close()
        if configured_url:
            raise
        pytest.skip(f"Redis is unavailable: {error}")

    try:
        token = uuid.uuid4().hex
        channel = f"a11:test:python-pubsub:{token}"
        received: list[bytes] = []

        sub = await client.subscribe(channel, on_message=received.append)
        assert sub.channel == channel
        assert sub.is_pattern is False
        assert isinstance(sub.reconnect_epoch, int)
        assert sub.reconnect_epoch >= 0

        g0 = sub.generation
        assert await client.publish(channel, b"first\x00msg") >= 1
        g1 = await sub.wait(g0, timing.now() + timing.Duration.seconds(2))
        assert g1 > g0

        # Sleep well beyond command_timeout (0.3s) to prove Pub/Sub is NOT
        # killed or timed out by command_timeout.
        await asyncio.sleep(0.65)

        assert await client.publish(channel, b"second-after-timeout") >= 1
        g2 = await sub.wait(g1, timing.now() + timing.Duration.seconds(2))
        assert g2 > g1

        # Wait briefly for async fiber callback delivery.
        deadline = time.monotonic() + 2.0
        while len(received) < 2 and time.monotonic() < deadline:
            await asyncio.sleep(0.01)
        assert received == [b"first\x00msg", b"second-after-timeout"]

        # Test PSUBSCRIBE pattern subscription with on_message.
        pattern_prefix = f"a11:test:python-psub:{token}:"
        pattern_msgs: list[bytes] = []
        psub = await client.psubscribe(
            f"{pattern_prefix}*", on_message=pattern_msgs.append
        )
        assert psub.is_pattern is True
        pg0 = psub.generation
        assert await client.publish(f"{pattern_prefix}orders", b"evt-1") >= 1
        pg1 = await psub.wait(pg0, timing.now() + timing.Duration.seconds(2))
        assert pg1 > pg0
        deadline = time.monotonic() + 2.0
        while not pattern_msgs and time.monotonic() < deadline:
            await asyncio.sleep(0.01)
        assert pattern_msgs == [b"evt-1"]

        # Throwing inside on_message must never crash C++ or break waits.
        import sys

        captured_unraisable: list[BaseException | None] = []
        prev_hook = sys.unraisablehook
        sys.unraisablehook = lambda args: captured_unraisable.append(
            args.exc_value
        )
        try:

            def bad_cb(_payload: bytes) -> None:
                raise RuntimeError("user callback boom")

            err_ch = f"a11:test:python-pubsub-err:{token}"
            err_sub = await client.subscribe(err_ch, on_message=bad_cb)
            eg0 = err_sub.generation
            await client.publish(err_ch, b"trigger")
            assert (
                await err_sub.wait(
                    eg0, timing.now() + timing.Duration.seconds(2)
                )
                > eg0
            )
            deadline = time.monotonic() + 2.0
            while not captured_unraisable and time.monotonic() < deadline:
                await asyncio.sleep(0.01)
            assert any(
                isinstance(e, RuntimeError) for e in captured_unraisable
            )
            assert await client.ping() == "PONG"
        finally:
            sys.unraisablehook = prev_hook
    finally:
        client.close()


# ---- Defect 7: Binary safety (NUL, CRLF, non-UTF-8, empty bytes vs None) ----


@pytest.mark.asyncio
async def test_binary_safety_and_empty_vs_missing(redis_client):
    prefix = f"a11:test:python-bin:{uuid.uuid4().hex}"
    cases = {
        f"{prefix}:nul": b"before\x00middle\x00after",
        f"{prefix}:crlf": b"line1\r\nline2\r\n*3\r\n$3\r\nSET\r\n",
        f"{prefix}:nonutf8": b"\x80\xff\xfe\xfd\x00\x01\x7f",
        f"{prefix}:empty": b"",
    }
    missing_key = f"{prefix}:missing"

    try:
        for k, payload in cases.items():
            res = await redis_client.set(k, payload)
            assert res.applied is True
            assert bool(res) is True
            got = await redis_client.get(k)
            assert got == payload
            assert isinstance(got, bytes)

        assert await redis_client.get(f"{prefix}:empty") == b""
        assert await redis_client.get(missing_key) is None

        # Verify raw Reply also distinguishes null vs empty string.
        raw_missing = await redis_client.command(["GET", missing_key])
        assert raw_missing.is_null is True
        assert raw_missing.type == RedisReplyType.NULL
        raw_empty = await redis_client.command(["GET", f"{prefix}:empty"])
        assert raw_empty.is_null is False
        assert raw_empty.as_bytes() == b""
    finally:
        await redis_client.delete(list(cases.keys()))


# ---- Defect 8: Pipeline, TrustedScript + NOSCRIPT, Namespace, key_slot ----


@pytest.mark.asyncio
async def test_pipeline_typed_commands_and_per_item_errors(redis_client):
    prefix = f"a11:test:python-pipe:{uuid.uuid4().hex}"
    k1, k2 = f"{prefix}:1", f"{prefix}:2"
    try:
        pipe = RedisPipeline()
        assert pipe.empty is True
        assert len(pipe) == 0
        (
            pipe.add_set(k1, b"hello")
            .add_set(k2, b"not-int")
            .add_get(k1)
            .add_command(["INCR", k2])
            .add_del([k1, k2])
        )
        assert pipe.empty is False
        assert pipe.size == 5
        assert len(pipe) == 5

        outcomes = await redis_client.execute_pipeline(pipe)
        assert len(outcomes) == 5
        assert isinstance(outcomes[0], RedisReply)
        assert outcomes[0].as_bytes() == b"OK"
        assert isinstance(outcomes[1], RedisReply)
        assert outcomes[1].as_bytes() == b"OK"
        assert isinstance(outcomes[2], RedisReply)
        assert outcomes[2].as_bytes() == b"hello"
        assert isinstance(outcomes[3], Status)
        assert not outcomes[3].is_ok()
        assert isinstance(outcomes[4], RedisReply)
        assert outcomes[4].as_integer() == 2
    finally:
        await redis_client.delete([k1, k2])


@pytest.mark.asyncio
async def test_trusted_script_registry_and_noscript_fallback(redis_client):
    unique_comment = uuid.uuid4().hex
    lua = (
        f"-- {unique_comment}\n"
        "local v = redis.call('GET', KEYS[1])\n"
        "if not v then\n"
        "  redis.call('SET', KEYS[1], ARGV[1])\n"
        "  return ARGV[1]\n"
        "end\n"
        "return v\n"
    )
    registry = RedisApprovedScriptRegistry()
    assert registry.sealed is False
    registry.register("get_or_init", lua, expected_key_count=1)
    registry.seal()
    assert registry.sealed is True

    with pytest.raises(StatusException) as raised:
        registry.register("late_script", "return 1")
    assert raised.value.status.code is StatusCode.PERMISSION_DENIED

    script = registry.lookup("get_or_init")
    assert script.name == "get_or_init"
    assert len(script.sha1) == 40
    assert script.source == lua
    assert script.expected_key_count == 1

    key = f"a11:test:python-script:{uuid.uuid4().hex}"
    try:
        # First execution has never been loaded -> NOSCRIPT -> EVAL fallback.
        r1 = await redis_client.execute_script(script, [key], [b"initial"])
        assert r1.as_bytes() == b"initial"

        # Second execution uses cached EVALSHA directly.
        r2 = await redis_client.execute_script(script, [key], [b"ignored"])
        assert r2.as_bytes() == b"initial"

        # eval_sha_with_fallback also works with TrustedScript and raw source.
        raw_lua = (
            f"-- fallback-{unique_comment}\nreturn redis.call('GET', KEYS[1])"
        )
        r3 = await redis_client.eval_sha_with_fallback(raw_lua, [key])
        assert r3.as_bytes() == b"initial"

        # RedisTrustedScript.from_source works directly.
        direct = RedisTrustedScript.from_source(raw_lua)
        r4 = await redis_client.execute_script(direct, [key])
        assert r4.as_bytes() == b"initial"
    finally:
        await redis_client.delete(key)


def test_namespace_hash_tag_and_key_slot():
    ns = RedisNamespace("myapp:")
    child = ns.child("orders")
    assert child.prefix == "myapp:orders:"
    assert child.make_key(["123", "items"]) == "myapp:orders:123:items"

    tag = RedisHashTag("acct-99")
    assert tag.value == "acct-99"
    assert tag.bracketed() == "{acct-99}"
    k1 = child.make_tagged_key(tag, "balance")
    k2 = child.make_tagged_key("acct-99", "ledger")
    assert k1 == "myapp:orders:{acct-99}:balance"
    assert k2 == "myapp:orders:{acct-99}:ledger"
    assert key_slot(k1) == key_slot(k2)
    assert 0 <= key_slot(k1) < 16384
    assert key_slot(b"{acct-99}") == key_slot(k1)

    # Braces in prefixes, segments, or tags must be rejected.
    with pytest.raises(StatusException) as raised:
        RedisNamespace("bad{prefix}:")
    assert raised.value.status.code is StatusCode.INVALID_ARGUMENT
    with pytest.raises(StatusException) as raised:
        ns.make_key(["bad{seg}"])
    assert raised.value.status.code is StatusCode.INVALID_ARGUMENT
    with pytest.raises(StatusException) as raised:
        RedisHashTag("a}b")
    assert raised.value.status.code is StatusCode.INVALID_ARGUMENT


@pytest.mark.asyncio
async def test_typed_data_structure_helpers_and_primitives(redis_client):
    token = uuid.uuid4().hex
    ns = RedisNamespace(f"a11:test:python-prim:{token}:")
    k_str = ns.make_key("str")
    k_cnt = ns.make_key("cnt")
    k_hash = ns.make_key("hash")
    k_set = ns.make_key("set")
    k_zset = ns.make_key("zset")
    k_stream = ns.make_key("stream")
    k_list = ns.make_key("list")
    tag = RedisHashTag(f"lease:{token}")
    k_lock = ns.make_tagged_key(tag, "lock")
    k_fence = ns.make_tagged_key(tag, "fence")
    k_sem = ns.make_key("sem")
    k_rl = ns.make_key("rl")

    try:
        # Typed commands
        assert await redis_client.ping() == "PONG"
        assert (await redis_client.set(k_str, b"v1", nx=True)).applied is True
        assert (await redis_client.set(k_str, b"v2", nx=True)).applied is False
        old = await redis_client.set(k_str, b"v2", xx=True, get_old=True)
        assert old.applied is True
        assert old.previous_value == b"v1"

        assert await redis_client.increment(k_cnt, 5) == 5
        assert await redis_client.incr(k_cnt, -2) == 3

        assert await redis_client.hset(k_hash, "f1", b"hv1") == 1
        assert await redis_client.hget(k_hash, "f1") == b"hv1"
        assert await redis_client.hget(k_hash, "missing") is None

        assert await redis_client.sadd(k_set, ["m1", "m2"]) == 2
        assert set(await redis_client.smembers(k_set)) == {b"m1", b"m2"}

        assert await redis_client.zadd(k_zset, 2.0, "b") == 1
        assert await redis_client.zadd(k_zset, 1.0, "a") == 1
        assert await redis_client.zrange(k_zset, 0, -1) == [b"a", b"b"]

        entry_id = await redis_client.xadd(k_stream, {"k": b"v"})
        assert "-" in entry_id

        assert await redis_client.lpush(k_list, b"head") == 1
        assert await redis_client.rpush(k_list, b"tail") == 2

        # DistributedLease
        lease = DistributedLease(redis_client, k_lock, k_fence)
        tok1 = await lease.try_acquire("owner-1", timing.Duration.seconds(5))
        assert tok1 is not None
        assert tok1.owner_id == "owner-1"
        assert tok1.fencing_token >= 1
        assert (
            await lease.try_acquire("owner-2", timing.Duration.seconds(5))
            is None
        )
        assert await lease.renew(tok1, timing.Duration.seconds(10)) is True
        assert await lease.release(tok1) is True
        tok2 = await lease.try_acquire("owner-2", timing.Duration.seconds(5))
        assert tok2 is not None
        assert tok2.fencing_token > tok1.fencing_token
        assert await lease.release(tok2) is True

        # DistributedSemaphore
        sem = DistributedSemaphore(redis_client, k_sem, capacity=1)
        assert await sem.try_acquire("p1", timing.Duration.seconds(5)) is True
        assert await sem.try_acquire("p2", timing.Duration.seconds(5)) is False
        assert await sem.renew("p1", timing.Duration.seconds(5)) is True
        assert await sem.release("p1") is True
        assert await sem.try_acquire("p2", timing.Duration.seconds(5)) is True
        assert await sem.release("p2") is True

        # GcraRateLimiter
        rl = GcraRateLimiter(redis_client)
        d1 = await rl.check(k_rl, rate_per_sec=1.0, burst=1)
        assert d1.allowed is True
        d2 = await rl.check(k_rl, rate_per_sec=1.0, burst=1)
        assert d2.allowed is False
        assert d2.retry_after > timing.zero_duration()

        # IdempotencyStore
        idem = IdempotencyStore(redis_client, ns.child("idem"))
        c1 = await idem.try_claim("op-1", b"fp-a", timing.Duration.seconds(10))
        assert c1.status == IdempotencyStatus.CLAIMED
        c2 = await idem.try_claim("op-1", b"fp-a", timing.Duration.seconds(10))
        assert c2.status == IdempotencyStatus.IN_PROGRESS
        c3 = await idem.try_claim("op-1", b"fp-b", timing.Duration.seconds(10))
        assert c3.status == IdempotencyStatus.CONFLICT
        assert (
            await idem.complete(
                "op-1", b"fp-a", b"done-bytes", timing.Duration.seconds(10)
            )
            is True
        )
        c4 = await idem.try_claim("op-1", b"fp-a", timing.Duration.seconds(10))
        assert c4.status == IdempotencyStatus.COMPLETED
        assert c4.result_payload == b"done-bytes"

        # TypedCache with single-flight coalescing
        cache = TypedCache(
            redis_client,
            ns.child("cache"),
            default_ttl=timing.Duration.seconds(30),
        )
        load_calls = 0

        async def slow_loader() -> bytes:
            nonlocal load_calls
            load_calls += 1
            await asyncio.sleep(0.05)
            return b"computed-once"

        results = await asyncio.gather(
            cache.get_or_load("item-1", slow_loader),
            cache.get_or_load("item-1", slow_loader),
            cache.get_or_load("item-1", slow_loader),
        )
        assert results == [b"computed-once"] * 3
        assert load_calls == 1
        assert await cache.get("item-1") == b"computed-once"
        assert await cache.invalidate("item-1") == 1
        assert await cache.get("item-1") is None
    finally:
        await redis_client.delete(
            [
                k_str,
                k_cnt,
                k_hash,
                k_set,
                k_zset,
                k_stream,
                k_list,
                k_lock,
                k_fence,
                k_sem,
                k_rl,
                ns.child("idem").make_key("op-1"),
                ns.child("cache").make_key("item-1"),
            ]
        )


# ---- Legacy regression tests preserved ----


@pytest.mark.asyncio
async def test_binary_commands_and_broadcast_subscription(redis_client):
    key = f"a11:test:python-client:{uuid.uuid4().hex}"
    channel = f"{key}:events"
    payload = b"a\x00b\xff"

    set_reply = await redis_client.command(["SET", key, payload])
    assert set_reply.type == RedisReplyType.STRING
    assert bytes(set_reply) == b"OK"
    assert (await redis_client.command(["GET", key])).as_bytes() == payload

    subscription = await redis_client.subscribe(channel)
    generation = subscription.generation
    published = await redis_client.command(["PUBLISH", channel, payload])
    assert published.as_integer() >= 1
    assert (
        await subscription.wait(
            generation, timing.now() + timing.Duration.seconds(2)
        )
        > generation
    )

    await redis_client.command(["DEL", key])


@pytest.mark.asyncio
async def test_invalid_command_parts_raise_a11_status(redis_client):
    with pytest.raises(StatusException):
        await redis_client.command(["GET", object()])


def test_options_accept_mappings_and_invalid_values_use_status_boundary():
    options = RedisClientOptions.model_validate(
        {"host": "localhost", "client_name": "mapping-test"}
    )
    assert options.host == "localhost"
    assert options.client_name == "mapping-test"
    assert options.model_json_schema()["properties"]["host"]["type"] == "string"

    with pytest.raises(StatusException) as raised:
        RedisClientOptions.model_validate({"port": 0})
    assert raised.value.status.code is StatusCode.INVALID_ARGUMENT
    with pytest.raises(StatusException) as raised:
        RedisClientOptions.model_validate({"unknown_option": True})
    assert raised.value.status.code is StatusCode.INVALID_ARGUMENT
    with pytest.raises(StatusException) as raised:
        RedisClient(object())
    assert raised.value.status.code is StatusCode.INVALID_ARGUMENT
    with pytest.raises(StatusException) as raised:
        set_default_client(object())
    assert raised.value.status.code is StatusCode.INVALID_ARGUMENT


@pytest.mark.asyncio
async def test_subscription_cancellation_does_not_break_later_waits(
    redis_client,
):
    channel = f"a11:test:python-client:cancel:{uuid.uuid4().hex}"
    subscription = await redis_client.subscribe(channel)
    generation = subscription.generation
    with pytest.raises(StatusException) as raised:
        await subscription.wait(-1)
    assert raised.value.status.code is StatusCode.INVALID_ARGUMENT
    waiting = asyncio.create_task(subscription.wait(generation))
    await asyncio.sleep(0)
    waiting.cancel()
    with pytest.raises(asyncio.CancelledError):
        await waiting

    later = asyncio.create_task(subscription.wait(generation))
    await redis_client.command(["PUBLISH", channel, "wake"])
    assert await later > generation


@pytest.mark.asyncio
async def test_invalid_subscription_channel_raises_a11_status(redis_client):
    with pytest.raises(StatusException) as raised:
        await redis_client.subscribe(object())
    assert raised.value.status.code is StatusCode.INVALID_ARGUMENT
