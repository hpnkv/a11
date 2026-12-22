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

"""Run one A11 conversational turn over any ACP v1 CLI harness.

Reuses A11's existing `runner`, `llm`, `usage`, `llm_context.adapters`, and
MCP SDK primitives so concrete providers (such as `interact_with_antigravity`
in ACP mode or future ACP harnesses) supply only CLI command and option mapping.
"""

from __future__ import annotations

import asyncio
import contextlib
import dataclasses
import os
import secrets
import socket
import uuid
from collections.abc import AsyncIterator, Callable, Mapping, Sequence
from typing import Any

from absl import logging
from pydantic_core import to_json

import a11
from a11.sdk import llm
from a11.sdk.acp.client import AcpClient
from a11.sdk.llm_context.adapters import (
    compact_acp_session,
    project_acp_prompt,
)
from a11.sdk.llm_context.config import config_for
from a11.sdk.llm_tools import runner
from a11.sdk.mcp.client import load_mcp
from a11.sdk.usage import UsageReporter, UsageScope
from a11.status import Status, StatusCode, StatusException

#: Interaction metadata key storing the resumable ACP session id.
ACP_SESSION_ID_METADATA_KEY = "session_id"

#: MCP server name under which A11 registry actions are served to ACP harnesses.
ACP_MCP_SERVER_NAME = "a11"


@dataclasses.dataclass(frozen=True)
class AcpTurnOptions:
    """Provider-specific settings for one ACP turn."""

    provider: str
    backend: llm.Backend
    command: Sequence[str]
    cwd: str
    model: str = ""
    env: Mapping[str, str] | None = None
    resume_session_id: str | None = None
    session_meta: dict[str, Any] | None = None
    extra_mcp_servers: Sequence[dict[str, Any]] = ()
    config_options: Mapping[str, str] = dataclasses.field(default_factory=dict)
    mode: str | None = None
    permission_mode: str = "deny_all"
    allowed_tools: Sequence[str] = ()
    disallowed_tools: Sequence[str] = ()
    extra_metadata_keys: Mapping[str, Any] = dataclasses.field(
        default_factory=dict
    )


@dataclasses.dataclass
class AcpTurnResult:
    """Outcome of one completed ACP turn."""

    session_id: str
    stop_reason: str
    text: str
    usage: llm.UsageMetadata | None
    last_interaction_id: str


def _as_mcp_result(
    call_id: str,
    content: str,
    failure: str | None,
    images: list[llm.NormalizedPart],
) -> dict[str, Any]:
    """Encode one A11 action result in MCP `CallToolResult` shape."""
    blocks: list[dict[str, Any]] = []
    if content or not images:
        blocks.append({"type": "text", "text": content})
    for image in images:
        blocks.append(
            {
                "type": "image",
                "data": image.data or "",
                "mimeType": image.mime_type or "application/octet-stream",
            }
        )
    result: dict[str, Any] = {"content": blocks}
    if failure is not None:
        result["isError"] = True
    return result


@contextlib.asynccontextmanager
async def serve_action_mcp(
    action: a11.Action,
    registry: a11.ActionRegistry,
    definitions: list[dict[str, Any]],
    logs: dict[str, str],
    statuses: dict[str, Status],
    *,
    server_name: str = ACP_MCP_SERVER_NAME,
) -> AsyncIterator[dict[str, Any] | None]:
    """Serve A11 actions over authenticated loopback HTTP MCP for one ACP turn.

    Yields an ACP v1 HTTP `mcpServers` entry, or `None` when no tools are
    offered.
    """
    if not definitions:
        yield None
        return

    load_mcp()
    from mcp.server.lowlevel import Server
    from mcp.shared.exceptions import MCPError
    from mcp_types import CallToolResult, ListToolsResult, Tool
    from starlette.responses import Response
    import uvicorn

    declared = {
        definition["name"]: Tool.model_validate(
            {
                "name": definition["name"],
                "description": definition.get("description") or "",
                "inputSchema": (
                    definition.get("input_schema")
                    or {"type": "object", "properties": {}}
                ),
            }
        )
        for definition in definitions
    }
    in_flight: set[asyncio.Task[Any]] = set()

    async def list_tools(ctx: Any, params: Any) -> ListToolsResult:
        return ListToolsResult(tools=list(declared.values()))

    async def call_tool(ctx: Any, params: Any) -> CallToolResult:
        if params.name not in declared:
            raise MCPError(-32602, f"Unknown A11 tool: {params.name}")
        task = asyncio.current_task()
        assert task is not None
        in_flight.add(task)
        try:
            call_id = f"toolu_{uuid.uuid4().hex}"
            call = llm.ToolCall(
                name=params.name,
                id=call_id,
                params=dict(params.arguments or {}),
            )
            holder = llm.Interaction(
                role=llm.Role.ASSISTANT,
                created_at_millis=a11.now().nanoseconds_since_epoch // 1000000,
            )
            rejected = await llm.add_tool_calls_to_interaction(
                [call], holder, registry
            )
            executed = await runner.execute_actions_from_interaction(
                holder, action, registry, rejected=rejected
            )
            logs.update(executed.logs)
            for cid in executed.outputs:
                statuses[cid] = executed.errors.get(cid, Status())
            results = await llm.build_tool_results(
                executed, _as_mcp_result, action=action
            )
            payload = results[0] if results else {"content": []}
            return CallToolResult.model_validate(payload)
        except Exception as exc:
            return CallToolResult(
                content=[{"type": "text", "text": str(exc)}], isError=True
            )
        finally:
            in_flight.discard(task)

    sdk_server = Server(
        server_name,
        version="1",
        on_list_tools=list_tools,
        on_call_tool=call_tool,
    )
    app = sdk_server.streamable_http_app(
        host="127.0.0.1", stateless_http=True, json_response=True
    )
    token = secrets.token_hex(32)
    expected_auth = f"Bearer {token}".encode()

    async def authenticated(scope: Any, receive: Any, send: Any) -> None:
        if scope["type"] == "http":
            provided = dict(scope.get("headers") or []).get(
                b"authorization", b""
            )
            if not secrets.compare_digest(provided, expected_auth):
                await Response(status_code=401)(scope, receive, send)
                return
        await app(scope, receive, send)

    ready = asyncio.Event()

    class _LoopbackServer(uvicorn.Server):
        @contextlib.contextmanager
        def capture_signals(self):
            yield

        async def startup(self, sockets=None):
            await super().startup(sockets=sockets)
            ready.set()

    server = _LoopbackServer(
        uvicorn.Config(
            authenticated,
            host="127.0.0.1",
            log_config=None,
            access_log=False,
            lifespan="on",
            timeout_graceful_shutdown=1,
        )
    )
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as listener:
        listener.bind(("127.0.0.1", 0))
        listener.setblocking(False)
        port = listener.getsockname()[1]
        serving = asyncio.create_task(server.serve(sockets=[listener]))
        started = asyncio.create_task(ready.wait())
        try:
            await asyncio.wait(
                {serving, started}, return_when=asyncio.FIRST_COMPLETED
            )
            if serving.done():
                serving.result()
                raise Status(
                    code=StatusCode.INTERNAL,
                    message="ACP loopback MCP server exited during startup.",
                ).to_exception()
            yield {
                "type": "http",
                "name": server_name,
                "url": f"http://127.0.0.1:{port}/mcp",
                "headers": [
                    {"name": "Authorization", "value": f"Bearer {token}"}
                ],
            }
        finally:
            started.cancel()
            for task in in_flight:
                task.cancel()
            await asyncio.gather(started, *in_flight, return_exceptions=True)
            server.should_exit = True
            await serving


def _message_text(message: dict[str, Any]) -> str:
    content = message.get("content")
    if isinstance(content, str):
        return content
    parts: list[str] = []
    for block in content or []:
        if isinstance(block, str):
            parts.append(block)
            continue
        if not isinstance(block, dict):
            continue
        if block.get("type") == "text":
            parts.append(block.get("text", ""))
        elif block.get("type") == "tool_use":
            parts.append(f"[called {block.get('name', '')}]")
        elif block.get("type") == "tool_result":
            parts.append(
                f"[result] {llm.stringify_content(block.get('content'))}"
            )
    return "\n".join(part for part in parts if part)


def prompt_blocks_from_messages(
    messages: Sequence[dict[str, Any]],
) -> list[dict[str, Any]]:
    """Build ACP v1 `session/prompt` content blocks from pending messages."""
    if not messages:
        return []
    images: list[dict[str, Any]] = []
    for message in messages:
        content = message.get("content")
        if not isinstance(content, list):
            continue
        for part in llm.normalized_parts_by_shape(content):
            if part.type == llm.NormalizedContentType.IMAGE and part.data:
                images.append(
                    {
                        "type": "image",
                        "data": part.data,
                        "mimeType": part.mime_type or "image/png",
                    }
                )

    if len(messages) == 1 and messages[0].get("role") == "user":
        text = _message_text(messages[0])
    else:
        lines = ["<conversation>"]
        for message in messages[:-1]:
            role = "Assistant" if message.get("role") == "assistant" else "User"
            lines.append(f"{role}: {_message_text(message)}")
        lines.append("</conversation>")
        lines.append(_message_text(messages[-1]))
        text = "\n".join(lines)

    blocks: list[dict[str, Any]] = []
    if text:
        blocks.append({"type": "text", "text": text})
    blocks.extend(images)
    return blocks


def acp_usage_to_metadata(
    usage: Mapping[str, Any] | None,
    *,
    context_tokens: int | None = None,
) -> llm.UsageMetadata | None:
    """Map ACP `usage` fields onto A11's provider-independent `UsageMetadata`.

    Handles both disjoint `inputTokens` (as emitted by `agy acp`, where
    `inputTokens + cachedReadTokens + cachedWriteTokens + outputTokens ==
    totalTokens`) and inclusive `inputTokens` (where `inputTokens +
    outputTokens == totalTokens`).
    """
    if not usage and context_tokens is None:
        return None
    usage = usage or {}
    raw_input = usage.get("inputTokens")
    cached_read = usage.get("cachedReadTokens")
    cached_write = usage.get("cachedWriteTokens")
    output = usage.get("outputTokens")
    thought = usage.get("thoughtTokens")
    total = usage.get("totalTokens")

    input_tokens = raw_input
    if (
        raw_input is not None
        and total is not None
        and output is not None
        and (cached_read or cached_write)
    ):
        cache_sum = (cached_read or 0) + (cached_write or 0)
        # Subtract cache tokens only when provider reported inclusive input.
        if (
            raw_input + output == total
            and raw_input + cache_sum + output != total
            and raw_input >= cache_sum
        ):
            input_tokens = raw_input - cache_sum

    if (
        output is not None
        and thought is not None
        and total is not None
        and input_tokens is not None
    ):
        cache_sum = (cached_read or 0) + (cached_write or 0)
        # Combine output + thought only if the harness excluded thoughts.
        if (
            input_tokens + cache_sum + output + thought == total
            and input_tokens + cache_sum + output != total
        ):
            output = output + thought

    return llm.UsageMetadata(
        input_tokens=input_tokens,
        cached_input_tokens=cached_read,
        cache_write_tokens=cached_write,
        output_tokens=output,
        reasoning_tokens=thought,
        total_tokens=total,
        usage_scope="turn",
        context_tokens=context_tokens,
        context_source="reported" if context_tokens is not None else None,
    )


def _select_permission_option(
    params: dict[str, Any], options: AcpTurnOptions
) -> dict[str, Any]:
    """Choose an unattended answer to `session/request_permission`."""
    tool_call = params.get("toolCall") or {}
    raw_input = tool_call.get("rawInput") or {}
    tool_name = str(tool_call.get("name") or "")
    # Unwrap Antigravity's `call_mcp_tool` wrapper to check server/tool names.
    is_a11_mcp = (
        tool_name == "call_mcp_tool"
        and raw_input.get("ServerName") == ACP_MCP_SERVER_NAME
    )
    effective_name = (
        str(raw_input.get("ToolName") or "") if is_a11_mcp else tool_name
    )

    denied_set = set(options.disallowed_tools)
    allowed_set = set(options.allowed_tools)
    if effective_name in denied_set or tool_name in denied_set:
        allow = False
    elif (
        is_a11_mcp or effective_name in allowed_set or tool_name in allowed_set
    ):
        allow = True
    elif options.permission_mode in ("allow_all", "auto", "workspace_only"):
        allow = True
    else:
        allow = False

    choices = list(params.get("options") or [])
    if allow:
        for preferred in ("allow_always", "allow_once"):
            for choice in choices:
                if choice.get("kind") == preferred:
                    return {
                        "outcome": {
                            "outcome": "selected",
                            "optionId": choice["optionId"],
                        }
                    }
        if choices:
            return {
                "outcome": {
                    "outcome": "selected",
                    "optionId": choices[0]["optionId"],
                }
            }
    else:
        for preferred in ("reject_once", "reject_always"):
            for choice in choices:
                if choice.get("kind") == preferred:
                    return {
                        "outcome": {
                            "outcome": "selected",
                            "optionId": choice["optionId"],
                        }
                    }
    return {"outcome": {"outcome": "cancelled"}}


def _unwrap_tool_call(update: dict[str, Any]) -> tuple[str, dict[str, Any]]:
    """Extract canonical `(name, arguments)` from an ACP tool update."""
    name = str(update.get("name") or update.get("title") or "tool")
    raw_input = update.get("rawInput") or update.get("args") or {}
    if not isinstance(raw_input, dict):
        raw_input = {}
    if (
        name == "call_mcp_tool"
        and raw_input.get("ServerName") == ACP_MCP_SERVER_NAME
    ):
        return (
            str(raw_input.get("ToolName") or name),
            dict(raw_input.get("Arguments") or {}),
        )
    return name, dict(raw_input)


def _tool_log_metadata(
    logs: dict[str, str], statuses: dict[str, Status]
) -> dict[str, bytes]:
    metadata: dict[str, bytes] = {}
    if logs:
        metadata[llm.TOOL_LOGS_METADATA_KEY] = to_json(logs)
    if statuses:
        metadata[llm.TOOL_STATUSES_METADATA_KEY] = to_json(
            {
                call_id: status.model_dump(mode="json")
                for call_id, status in statuses.items()
            }
        )
    return metadata


async def run_acp_turn(
    action: a11.Action,
    options: AcpTurnOptions,
    *,
    pending_messages: list[dict[str, Any]],
    full_messages: list[dict[str, Any]],
    previous_interaction_id: str,
    definitions: list[dict[str, Any]],
    registry: a11.ActionRegistry | None,
    output: llm.OrderedOutputStreams,
    client_factory: Callable[..., AcpClient] = AcpClient,
) -> AcpTurnResult:
    """Execute one A11 turn through an ACP v1 server and emit interactions."""
    logs: dict[str, str] = {}
    statuses: dict[str, Status] = {}

    async with serve_action_mcp(
        action,
        registry,  # type: ignore[arg-type]
        definitions,
        logs,
        statuses,
    ) as a11_mcp:
        mcp_servers: list[dict[str, Any]] = list(options.extra_mcp_servers)
        if a11_mcp is not None:
            mcp_servers.insert(0, a11_mcp)

        reporter = UsageReporter(action, options.provider, options.model)
        available_commands: list[dict[str, Any]] = []
        text_parts: list[str] = []
        thought_parts: list[str] = []
        tool_calls: dict[str, dict[str, Any]] = {}
        tool_results: dict[str, dict[str, Any]] = {}
        latest_context_tokens: int | None = None
        latest_turn_usage: dict[str, Any] | None = None
        session_id = options.resume_session_id or ""

        async def on_notification(method: str, params: dict[str, Any]) -> None:
            nonlocal latest_context_tokens, latest_turn_usage
            await action["event_stream"].put(
                {"method": method, "params": params}
            )
            if method != "session/update":
                return
            update = params.get("update") or {}
            kind = update.get("sessionUpdate")
            if kind == "available_commands_update":
                available_commands[:] = list(
                    update.get("availableCommands") or []
                )
            elif kind == "agent_thought_chunk":
                content = update.get("content") or {}
                if content.get("type") == "text" and content.get("text"):
                    thought_parts.append(content["text"])
                    await output.put(thought=content["text"])
            elif kind == "agent_message_chunk":
                content = update.get("content") or {}
                if content.get("type") == "text" and content.get("text"):
                    text_parts.append(content["text"])
                    await output.put(text=content["text"])
            elif kind == "tool_call":
                call_id = str(
                    update.get("toolCallId") or f"toolu_{len(tool_calls)}"
                )
                name, args = _unwrap_tool_call(update)
                tool_calls[call_id] = {
                    "type": "tool_use",
                    "id": call_id,
                    "name": name,
                    "input": args,
                }
            elif kind == "tool_call_update":
                call_id = str(update.get("toolCallId") or "")
                if call_id and call_id not in tool_calls:
                    name, args = _unwrap_tool_call(update)
                    tool_calls[call_id] = {
                        "type": "tool_use",
                        "id": call_id,
                        "name": name,
                        "input": args,
                    }
                status = update.get("status")
                if call_id and status in ("completed", "failed"):
                    raw_out = update.get("rawOutput")
                    block: dict[str, Any] = {
                        "type": "tool_result",
                        "tool_use_id": call_id,
                        "content": llm.stringify_content(raw_out),
                    }
                    if status == "failed":
                        block["is_error"] = True
                    tool_results[call_id] = block
            elif kind == "usage_update":
                used = update.get("used")
                if isinstance(used, int) and used > 0:
                    latest_context_tokens = used
                meta = (update.get("_meta") or {}).get("antigravity") or {}
                turn_usage = meta.get("turnUsage")
                if isinstance(turn_usage, dict):
                    latest_turn_usage = turn_usage
                    await reporter.report(
                        acp_usage_to_metadata(
                            turn_usage, context_tokens=latest_context_tokens
                        ),
                        turn_usage,
                        complete=False,
                        source_id=session_id or None,
                        coverage="acp_turn_update",
                    )

        async def on_request(
            method: str, params: dict[str, Any]
        ) -> dict[str, Any]:
            await action["event_stream"].put(
                {"method": method, "params": params}
            )
            if method == "session/request_permission":
                return _select_permission_option(params, options)
            raise Status(
                code=StatusCode.UNIMPLEMENTED,
                message=f"Unsupported ACP client request: {method}",
            ).to_exception()

        env = dict(os.environ)
        if options.env:
            env.update(options.env)

        async with client_factory(
            options.command,
            cwd=options.cwd,
            env=env,
            on_notification=on_notification,
            on_request=on_request,
        ) as client:
            await client.initialize()

            messages_to_send = pending_messages
            resumed = False
            if options.resume_session_id:
                try:
                    resp = await client.resume_session(
                        options.resume_session_id,
                        cwd=options.cwd,
                        mcp_servers=mcp_servers,
                        meta=options.session_meta,
                    )
                    session_id = (
                        str(resp.get("sessionId") or "")
                        or options.resume_session_id
                    )
                    resumed = True
                except StatusException as exc:
                    if exc.status.code != StatusCode.NOT_FOUND:
                        raise
                    logging.warning(
                        "ACP session %s not found; starting a new session"
                        " with full history.",
                        options.resume_session_id,
                    )
                    messages_to_send = full_messages

            if not resumed:
                resp = await client.new_session(
                    cwd=options.cwd,
                    mcp_servers=mcp_servers,
                    meta=options.session_meta,
                )
                session_id = str(resp.get("sessionId") or "")

            reporter.scope = UsageScope(
                session_id=session_id or None,
                agent_id=session_id or None,
                turn_id=action.id,
            )

            for config_id, value in options.config_options.items():
                await client.set_config_option(session_id, config_id, value)
            if options.mode:
                await client.set_mode(session_id, options.mode)

            policy = config_for(action)
            if (
                resumed
                and policy.enabled
                and policy.compaction == "native"
                and policy.measurement.mode != "shadow"
                and any(
                    c.get("name") in ("compress", "/compress")
                    for c in available_commands
                )
            ):
                await compact_acp_session(
                    client.request, session_id, available_commands
                )

            blocks = prompt_blocks_from_messages(messages_to_send)
            if not blocks:
                raise Status(
                    code=StatusCode.INVALID_ARGUMENT,
                    message=(
                        "The turn carries no message the session has not seen."
                    ),
                ).to_exception()
            prompt_params = await project_acp_prompt(
                {"sessionId": session_id, "prompt": blocks}, policy
            )

            await reporter.report(
                llm.UsageMetadata(usage_scope="turn"),
                complete=False,
                coverage="awaiting_harness_result",
            )
            prompt_result = await client.prompt(
                session_id, prompt_params["prompt"]
            )
            stop_reason = str(prompt_result.get("stopReason") or "end_turn")
            raw_usage = prompt_result.get("usage") or latest_turn_usage
            usage = await reporter.report(
                acp_usage_to_metadata(
                    raw_usage, context_tokens=latest_context_tokens
                ),
                raw_usage,
                source_id=session_id or None,
                coverage="acp_turn_usage",
            )

            def build_meta(
                extra: dict[str, Any] | None = None,
            ) -> dict[str, bytes]:
                meta: dict[str, bytes] = {
                    llm.BACKEND_METADATA_KEY: str(options.backend).encode()
                }
                if session_id:
                    meta[ACP_SESSION_ID_METADATA_KEY] = session_id.encode()
                for key, val in options.extra_metadata_keys.items():
                    if val is not None:
                        meta[key] = llm.encode_backend_value(val)
                for key, val in (extra or {}).items():
                    if val is not None:
                        meta[key] = llm.encode_backend_value(val)
                return meta

            last_id = previous_interaction_id
            if tool_calls:
                call_interaction = llm.Interaction(
                    previous_interaction_id=last_id,
                    role=llm.Role.ASSISTANT,
                    created_at_millis=(
                        a11.now().nanoseconds_since_epoch // 1000000
                    ),
                    model=options.model,
                    content=[
                        a11.to_chunk(
                            {
                                "role": "assistant",
                                "content": list(tool_calls.values()),
                            }
                        )
                    ],
                    backend_specific_metadata=build_meta(),
                )
                last_id = call_interaction.id
                await action["new_interactions"].put(call_interaction)

                if tool_results:
                    result_interaction = llm.Interaction(
                        previous_interaction_id=last_id,
                        role=llm.Role.USER,
                        created_at_millis=(
                            a11.now().nanoseconds_since_epoch // 1000000
                        ),
                        content=[
                            a11.to_chunk(
                                {
                                    "role": "user",
                                    "content": list(tool_results.values()),
                                }
                            )
                        ],
                        backend_specific_metadata=build_meta()
                        | _tool_log_metadata(logs, statuses),
                    )
                    last_id = result_interaction.id
                    await action["new_interactions"].put(result_interaction)

            final_blocks: list[dict[str, Any]] = []
            if thought_parts:
                final_blocks.append(
                    {"type": "thinking", "thinking": "".join(thought_parts)}
                )
            answer_text = "".join(text_parts)
            if answer_text:
                final_blocks.append({"type": "text", "text": answer_text})

            assistant_interaction = llm.Interaction(
                previous_interaction_id=last_id,
                role=llm.Role.ASSISTANT,
                created_at_millis=a11.now().nanoseconds_since_epoch // 1000000,
                model=options.model,
                content=[
                    a11.to_chunk({"role": "assistant", "content": final_blocks})
                ],
                backend_specific_metadata=build_meta(
                    {
                        "stop_reason": stop_reason,
                        "provider_usage": raw_usage,
                    }
                ),
                usage_metadata=usage,
            )
            last_id = assistant_interaction.id
            await action["new_interactions"].put(assistant_interaction)

            if action.trace_id:
                try:
                    action.set_span_output(
                        {"role": "assistant", "content": final_blocks}
                    )
                except Exception:
                    logging.debug(
                        "failed to record LLM span output", exc_info=True
                    )

            return AcpTurnResult(
                session_id=session_id,
                stop_reason=stop_reason,
                text=answer_text,
                usage=usage,
                last_interaction_id=last_id,
            )
