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

"""JSON-RPC 2.0 stdio transport for Agent Client Protocol (ACP) v1 servers."""

from __future__ import annotations

import asyncio
import contextlib
import inspect
from collections.abc import Awaitable, Callable, Mapping, Sequence
from typing import Any

from absl import logging
from pydantic_core import from_json, to_json

from a11.status import Status, StatusCode, StatusException

NotificationHandler = Callable[[str, dict[str, Any]], Awaitable[None] | None]
ServerRequestHandler = Callable[
    [str, dict[str, Any]], Awaitable[dict[str, Any]]
]


class AcpRpcError(Exception):
    """JSON-RPC error returned by an ACP server."""

    def __init__(self, code: int, message: str, data: Any = None) -> None:
        super().__init__(message)
        self.code = code
        self.message = message
        self.data = data


def acp_error_to_status(error: AcpRpcError) -> Status:
    """Map ACP JSON-RPC error codes onto A11 `Status` values."""
    mapping = {
        -32000: StatusCode.UNAUTHENTICATED,
        -32002: StatusCode.NOT_FOUND,
        -32601: StatusCode.UNIMPLEMENTED,
        -32602: StatusCode.INVALID_ARGUMENT,
    }
    details = (
        [{"rpc_code": error.code, "data": error.data}]
        if error.data is not None
        else [{"rpc_code": error.code}]
    )
    return Status(
        code=mapping.get(error.code, StatusCode.INTERNAL),
        message=error.message,
        details=details,
    )


async def _read_jsonl_line(stream: asyncio.StreamReader) -> bytes:
    """Read one JSON-RPC line without asyncio's 64 KiB readline cap."""
    chunks: list[bytes] = []
    while True:
        try:
            chunks.append(await stream.readuntil(b"\n"))
            return b"".join(chunks)
        except asyncio.LimitOverrunError as error:
            chunks.append(await stream.readexactly(error.consumed))
        except asyncio.IncompleteReadError as error:
            chunks.append(error.partial)
            return b"".join(chunks)


async def _drain_stderr(stream: asyncio.StreamReader) -> str:
    return (await stream.read()).decode(errors="replace")


class AcpClient:
    """Async JSON-RPC 2.0 client over an ACP v1 stdio subprocess."""

    def __init__(
        self,
        command: Sequence[str],
        *,
        cwd: str | None = None,
        env: Mapping[str, str] | None = None,
        on_notification: NotificationHandler | None = None,
        on_request: ServerRequestHandler | None = None,
    ) -> None:
        self._command = list(command)
        self._cwd = cwd
        self._env = dict(env) if env is not None else None
        self._on_notification = on_notification
        self._on_request = on_request
        self._process: asyncio.subprocess.Process | None = None
        self._write_lock = asyncio.Lock()
        self._reader_task: asyncio.Task[None] | None = None
        self._stderr_task: asyncio.Task[str] | None = None
        self._pending: dict[int, asyncio.Future[dict[str, Any]]] = {}
        self._server_tasks: set[asyncio.Task[None]] = set()
        self._next_id = 1
        self.agent_capabilities: dict[str, Any] = {}
        self.agent_info: dict[str, Any] = {}
        self.auth_methods: list[dict[str, Any]] = []

    def set_handlers(
        self,
        *,
        on_notification: NotificationHandler | None = None,
        on_request: ServerRequestHandler | None = None,
    ) -> None:
        """Replace notification and server-request callbacks."""
        if on_notification is not None:
            self._on_notification = on_notification
        if on_request is not None:
            self._on_request = on_request

    async def __aenter__(self) -> AcpClient:
        await self.start()
        return self

    async def __aexit__(self, exc_type: Any, exc: Any, tb: Any) -> None:
        await self.close()

    async def start(self) -> None:
        """Spawn the ACP subprocess and begin reading its JSON-RPC stream."""
        try:
            self._process = await asyncio.create_subprocess_exec(
                *self._command,
                stdin=asyncio.subprocess.PIPE,
                stdout=asyncio.subprocess.PIPE,
                stderr=asyncio.subprocess.PIPE,
                cwd=self._cwd,
                env=self._env,
            )
        except FileNotFoundError as exc:
            executable = self._command[0] if self._command else ""
            raise Status(
                code=StatusCode.FAILED_PRECONDITION,
                message=f"ACP executable {executable!r} was not found on PATH.",
            ).to_exception() from exc
        assert self._process.stdout is not None
        assert self._process.stderr is not None
        self._stderr_task = asyncio.create_task(
            _drain_stderr(self._process.stderr)
        )
        self._reader_task = asyncio.create_task(self._read_loop())

    async def close(self) -> None:
        """Cancel pending requests and terminate the ACP subprocess."""
        for task in list(self._server_tasks):
            task.cancel()
        if self._server_tasks:
            await asyncio.gather(*self._server_tasks, return_exceptions=True)
            self._server_tasks.clear()

        if self._reader_task is not None and not self._reader_task.done():
            self._reader_task.cancel()
            with contextlib.suppress(asyncio.CancelledError, Exception):
                await self._reader_task

        if self._process is not None:
            if self._process.stdin is not None:
                with contextlib.suppress(Exception):
                    self._process.stdin.close()
            if self._process.returncode is None:
                with contextlib.suppress(ProcessLookupError):
                    self._process.terminate()
                try:
                    await asyncio.wait_for(self._process.wait(), timeout=3.0)
                except TimeoutError:
                    with contextlib.suppress(ProcessLookupError):
                        self._process.kill()
                    await self._process.wait()
            self._process = None

        if self._stderr_task is not None:
            if not self._stderr_task.done():
                self._stderr_task.cancel()
            with contextlib.suppress(asyncio.CancelledError, Exception):
                await self._stderr_task

    async def _send(self, payload: dict[str, Any]) -> None:
        if self._process is None or self._process.stdin is None:
            raise Status(
                code=StatusCode.FAILED_PRECONDITION,
                message="ACP client is not running.",
            ).to_exception()
        async with self._write_lock:
            self._process.stdin.write(to_json(payload) + b"\n")
            await self._process.stdin.drain()

    async def notify(
        self, method: str, params: dict[str, Any] | None = None
    ) -> None:
        """Send a JSON-RPC notification without expecting a response."""
        message: dict[str, Any] = {"jsonrpc": "2.0", "method": method}
        if params is not None:
            message["params"] = params
        await self._send(message)

    async def request(
        self,
        method: str,
        params: dict[str, Any] | None = None,
        *,
        timeout: float | None = None,
    ) -> dict[str, Any]:
        """Send a JSON-RPC request and await its decoded result."""
        request_id = self._next_id
        self._next_id += 1
        loop = asyncio.get_running_loop()
        future: asyncio.Future[dict[str, Any]] = loop.create_future()
        self._pending[request_id] = future
        message: dict[str, Any] = {
            "jsonrpc": "2.0",
            "id": request_id,
            "method": method,
        }
        if params is not None:
            message["params"] = params
        try:
            await self._send(message)
            if timeout is not None:
                return await asyncio.wait_for(future, timeout=timeout)
            return await future
        except AcpRpcError as exc:
            raise acp_error_to_status(exc).to_exception() from exc
        except TimeoutError as exc:
            raise Status(
                code=StatusCode.DEADLINE_EXCEEDED,
                message=f"ACP request {method!r} timed out.",
            ).to_exception() from exc
        finally:
            self._pending.pop(request_id, None)

    async def _read_loop(self) -> None:
        assert self._process is not None and self._process.stdout is not None
        try:
            while True:
                line = await _read_jsonl_line(self._process.stdout)
                if not line:
                    break
                stripped = line.strip()
                if not stripped:
                    continue
                try:
                    message = from_json(stripped)
                except ValueError:
                    logging.debug("ignoring non-JSON ACP stdout line")
                    continue
                if not isinstance(message, dict):
                    continue
                await self._dispatch(message)
        except asyncio.CancelledError:
            raise
        except Exception as exc:
            self._fail_pending(
                Status(
                    code=StatusCode.INTERNAL,
                    message=f"ACP reader failed: {exc}",
                ).to_exception()
            )
            return
        stderr = ""
        if self._stderr_task is not None and self._stderr_task.done():
            with contextlib.suppress(Exception):
                stderr = self._stderr_task.result().strip()
        detail = f": {stderr}" if stderr else ""
        self._fail_pending(
            Status(
                code=StatusCode.UNAVAILABLE,
                message=f"ACP server exited before answering{detail}",
            ).to_exception()
        )

    def _fail_pending(self, error: BaseException) -> None:
        for future in list(self._pending.values()):
            if not future.done():
                future.set_exception(error)
        self._pending.clear()

    async def _dispatch(self, message: dict[str, Any]) -> None:
        has_id = "id" in message
        method = message.get("method")

        if has_id and method is None:
            future = self._pending.get(message["id"])
            if future is None or future.done():
                return
            if "error" in message and message["error"] is not None:
                err = message["error"]
                future.set_exception(
                    AcpRpcError(
                        int(err.get("code", -32603)),
                        str(err.get("message") or "ACP request failed."),
                        err.get("data"),
                    )
                )
            else:
                result = message.get("result")
                future.set_result(result if isinstance(result, dict) else {})
            return

        if method is not None and not has_id:
            if self._on_notification is not None:
                result = self._on_notification(
                    str(method), message.get("params") or {}
                )
                if inspect.isawaitable(result):
                    await result
            return

        if method is not None and has_id:
            task = asyncio.create_task(
                self._handle_server_request(
                    message["id"], str(method), message.get("params") or {}
                )
            )
            self._server_tasks.add(task)
            task.add_done_callback(self._server_tasks.discard)

    async def _handle_server_request(
        self, request_id: Any, method: str, params: dict[str, Any]
    ) -> None:
        if self._on_request is None:
            await self._send(
                {
                    "jsonrpc": "2.0",
                    "id": request_id,
                    "error": {
                        "code": -32601,
                        "message": f"Client does not handle {method!r}.",
                    },
                }
            )
            return
        try:
            result = await self._on_request(method, params)
            await self._send(
                {"jsonrpc": "2.0", "id": request_id, "result": result}
            )
        except Exception as exc:
            await self._send(
                {
                    "jsonrpc": "2.0",
                    "id": request_id,
                    "error": {"code": -32603, "message": str(exc)},
                }
            )

    # --- ACP v1 protocol methods --------------------------------------------

    async def initialize(
        self,
        *,
        client_name: str = "a11",
        client_version: str = "0.1",
        client_capabilities: dict[str, Any] | None = None,
        timeout: float | None = None,
    ) -> dict[str, Any]:
        result = await self.request(
            "initialize",
            {
                "protocolVersion": 1,
                "clientCapabilities": client_capabilities or {},
                "clientInfo": {
                    "name": client_name,
                    "version": client_version,
                },
            },
            timeout=timeout,
        )
        self.agent_capabilities = result.get("agentCapabilities") or {}
        self.agent_info = result.get("agentInfo") or {}
        self.auth_methods = list(result.get("authMethods") or [])
        return result

    async def new_session(
        self,
        *,
        cwd: str,
        mcp_servers: Sequence[dict[str, Any]] = (),
        meta: dict[str, Any] | None = None,
        timeout: float | None = None,
    ) -> dict[str, Any]:
        params: dict[str, Any] = {
            "cwd": cwd,
            "mcpServers": list(mcp_servers),
        }
        if meta:
            params["_meta"] = meta
        return await self.request("session/new", params, timeout=timeout)

    async def resume_session(
        self,
        session_id: str,
        *,
        cwd: str,
        mcp_servers: Sequence[dict[str, Any]] = (),
        meta: dict[str, Any] | None = None,
        timeout: float | None = None,
    ) -> dict[str, Any]:
        """Reopen an existing session via `session/resume` or `session/load`."""
        params: dict[str, Any] = {
            "sessionId": session_id,
            "cwd": cwd,
            "mcpServers": list(mcp_servers),
        }
        if meta:
            params["_meta"] = meta
        session_caps = self.agent_capabilities.get("sessionCapabilities") or {}
        method = (
            "session/resume" if "resume" in session_caps else "session/load"
        )
        return await self.request(method, params, timeout=timeout)

    async def set_mode(
        self, session_id: str, mode_id: str, *, timeout: float | None = None
    ) -> dict[str, Any]:
        return await self.request(
            "session/set_mode",
            {"sessionId": session_id, "modeId": mode_id},
            timeout=timeout,
        )

    async def set_config_option(
        self,
        session_id: str,
        config_id: str,
        value: str,
        *,
        timeout: float | None = None,
    ) -> dict[str, Any]:
        return await self.request(
            "session/set_config_option",
            {"sessionId": session_id, "configId": config_id, "value": value},
            timeout=timeout,
        )

    async def prompt(
        self,
        session_id: str,
        prompt_blocks: Sequence[dict[str, Any]],
        *,
        timeout: float | None = None,
    ) -> dict[str, Any]:
        return await self.request(
            "session/prompt",
            {"sessionId": session_id, "prompt": list(prompt_blocks)},
            timeout=timeout,
        )

    async def cancel(self, session_id: str) -> None:
        await self.notify("session/cancel", {"sessionId": session_id})

    async def close_session(
        self, session_id: str, *, timeout: float | None = None
    ) -> None:
        session_caps = self.agent_capabilities.get("sessionCapabilities") or {}
        if "close" not in session_caps:
            return
        with contextlib.suppress(StatusException, Exception):
            await self.request(
                "session/close", {"sessionId": session_id}, timeout=timeout
            )
