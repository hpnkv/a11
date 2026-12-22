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

"""Offline unit tests for the reusable `a11.sdk.acp` layer."""

import asyncio
import base64

import httpx
import pytest

import a11
from a11.sdk import llm
from a11.sdk.acp import (
    ACP_MCP_SERVER_NAME,
    ACP_SESSION_ID_METADATA_KEY,
    AcpRpcError,
    AcpTurnOptions,
    acp_error_to_status,
    acp_usage_to_metadata,
    prompt_blocks_from_messages,
    run_acp_turn,
    serve_action_mcp,
)
from a11.sdk.acp.turn import _select_permission_option
from a11.sdk.interact_with_llm_schema import INTERACT_WITH_LLM_SCHEMA
from a11.status import Status, StatusCode


@pytest.mark.parametrize(
    ("code", "expected"),
    [
        (-32000, StatusCode.UNAUTHENTICATED),
        (-32002, StatusCode.NOT_FOUND),
        (-32601, StatusCode.UNIMPLEMENTED),
        (-32602, StatusCode.INVALID_ARGUMENT),
        (-32603, StatusCode.INTERNAL),
    ],
)
def test_acp_error_codes_map_to_a11_status(code, expected):
    status = acp_error_to_status(AcpRpcError(code, "boom"))
    assert status.code == expected


def test_acp_usage_handles_disjoint_and_inclusive_input_tokens():
    # Disjoint inputTokens (as emitted by `agy acp`):
    # 2289 + 15683 + 24 == 17996.
    disjoint = acp_usage_to_metadata(
        {
            "inputTokens": 2289,
            "outputTokens": 24,
            "cachedReadTokens": 15683,
            "cachedWriteTokens": 0,
            "thoughtTokens": 22,
            "totalTokens": 17996,
        },
        context_tokens=17996,
    )
    assert disjoint is not None
    assert disjoint.input_tokens == 2289
    assert disjoint.cached_input_tokens == 15683
    assert disjoint.cache_write_tokens == 0
    assert disjoint.output_tokens == 24
    assert disjoint.reasoning_tokens == 22
    assert disjoint.total_tokens == 17996
    assert disjoint.context_tokens == 17996
    assert disjoint.context_source == "reported"

    # Inclusive inputTokens: 1000 includes 700 cachedRead + 100 cachedWrite.
    inclusive = acp_usage_to_metadata(
        {
            "inputTokens": 1000,
            "outputTokens": 50,
            "cachedReadTokens": 700,
            "cachedWriteTokens": 100,
            "thoughtTokens": 20,
            "totalTokens": 1050,
        }
    )
    assert inclusive is not None
    assert inclusive.input_tokens == 200
    assert inclusive.cached_input_tokens == 700
    assert inclusive.cache_write_tokens == 100
    assert inclusive.output_tokens == 50

    # Output excluding thoughtTokens: 100 + 30 + 20 == 150.
    split_output = acp_usage_to_metadata(
        {
            "inputTokens": 100,
            "outputTokens": 30,
            "thoughtTokens": 20,
            "totalTokens": 150,
        }
    )
    assert split_output is not None
    assert split_output.output_tokens == 50
    assert split_output.reasoning_tokens == 20


def test_prompt_blocks_preserve_images_and_multi_turn_history():
    blocks = prompt_blocks_from_messages(
        [
            {"role": "user", "content": "first"},
            {"role": "assistant", "content": "reply"},
            {
                "role": "user",
                "content": [
                    {"type": "text", "text": "look"},
                    {
                        "type": "image",
                        "data": "QUJD",
                        "mime_type": "image/png",
                    },
                ],
            },
        ]
    )

    assert blocks[0]["type"] == "text"
    assert "User: first" in blocks[0]["text"]
    assert "Assistant: reply" in blocks[0]["text"]
    assert blocks[0]["text"].endswith("look")
    assert blocks[1] == {
        "type": "image",
        "data": "QUJD",
        "mimeType": "image/png",
    }


def test_permission_selection_respects_a11_mcp_and_denylist():
    base_choices = [
        {"optionId": "allow_once", "kind": "allow_once"},
        {"optionId": "reject_once", "kind": "reject_once"},
    ]
    opts = AcpTurnOptions(
        provider="antigravity",
        backend=llm.Backend.ANTIGRAVITY,
        command=["agy", "acp"],
        cwd="/tmp",
        permission_mode="deny_all",
        disallowed_tools=["danger"],
    )

    # A11 MCP tool call is allowed under deny_all.
    allow_mcp = _select_permission_option(
        {
            "toolCall": {
                "name": "call_mcp_tool",
                "rawInput": {
                    "ServerName": ACP_MCP_SERVER_NAME,
                    "ToolName": "safe_tool",
                },
            },
            "options": base_choices,
        },
        opts,
    )
    assert allow_mcp == {
        "outcome": {"outcome": "selected", "optionId": "allow_once"}
    }

    # Built-in shell command is denied under deny_all.
    deny_shell = _select_permission_option(
        {
            "toolCall": {"name": "run_command", "rawInput": {}},
            "options": base_choices,
        },
        opts,
    )
    assert deny_shell == {
        "outcome": {"outcome": "selected", "optionId": "reject_once"}
    }

    # Explicit denylist overrides A11 MCP approval.
    deny_listed = _select_permission_option(
        {
            "toolCall": {
                "name": "call_mcp_tool",
                "rawInput": {
                    "ServerName": ACP_MCP_SERVER_NAME,
                    "ToolName": "danger",
                },
            },
            "options": base_choices,
        },
        opts,
    )
    assert deny_listed == {
        "outcome": {"outcome": "selected", "optionId": "reject_once"}
    }


@pytest.mark.asyncio
async def test_serve_action_mcp_executes_a11_action_with_bearer_auth():
    registry = a11.ActionRegistry()
    schema = a11.ActionSchema(
        name="echo_art",
        description="Return text and an image.",
        inputs={
            "label": a11.ActionPortSchema(
                "label", "text/plain", unary=True, required=True
            )
        },
        outputs={
            "note": a11.ActionPortSchema("note", "text/plain", unary=True),
            "pic": a11.ActionPortSchema("pic", "image/png", unary=True),
        },
    )
    png_bytes = b"\x89PNG\r\n\x1a\n\x00\x01"

    async def handler(action: a11.Action):
        label = await action["label"].consume(str)
        await action.logf("Drew %s", label)
        await action["note"].finalize(f"ok:{label}")
        await action["pic"].finalize(png_bytes, mimetype="image/png")

    registry.register("echo_art", schema, handler)

    parent = (
        a11.Action(INTERACT_WITH_LLM_SCHEMA)
        .bind_registry(registry)
        .set_header(llm.LlmHeaders.ALLOWED_LLM_ACTIONS.value, b"echo_art")
    )
    logs: dict[str, str] = {}
    statuses: dict[str, Status] = {}
    definitions = [
        {
            "name": "echo_art",
            "description": "Return text and an image.",
            "input_schema": {
                "type": "object",
                "properties": {"label": {"type": "string"}},
                "required": ["label"],
            },
        }
    ]

    async with serve_action_mcp(
        parent, registry, definitions, logs, statuses
    ) as entry:
        assert entry is not None
        url = entry["url"]
        auth = entry["headers"][0]["value"]

        async with httpx.AsyncClient() as http:
            unauth = await http.post(url, json={"jsonrpc": "2.0", "id": 1})
            assert unauth.status_code == 401

            call_resp = await http.post(
                url,
                headers={
                    "Authorization": auth,
                    "Accept": "application/json, text/event-stream",
                },
                json={
                    "jsonrpc": "2.0",
                    "id": 2,
                    "method": "tools/call",
                    "params": {
                        "name": "echo_art",
                        "arguments": {"label": "sun"},
                    },
                },
            )
            assert call_resp.status_code == 200
            payload = call_resp.json()["result"]
            assert not payload.get("isError")
            assert payload["content"][0] == {
                "type": "text",
                "text": '{"note":"ok:sun"}',
            }
            assert payload["content"][1]["type"] == "image"
            assert payload["content"][1]["mimeType"] == "image/png"
            assert base64.b64decode(payload["content"][1]["data"]) == png_bytes

    assert any("Drew sun" in log for log in logs.values())
    assert all(status.is_ok() for status in statuses.values())


class _FakeAcpClient:
    """In-memory ACP client driving scripted notifications and results."""

    last: "_FakeAcpClient | None" = None

    def __init__(
        self,
        command,
        *,
        cwd=None,
        env=None,
        on_notification=None,
        on_request=None,
        resume_not_found=False,
    ):
        self.command = list(command)
        self.cwd = cwd
        self.env = env
        self._on_notification = on_notification
        self._on_request = on_request
        self._resume_not_found = resume_not_found
        self.initialized = False
        self.resumed_id = None
        self.new_session_called = False
        self.config_options_set: list[tuple[str, str]] = []
        self.mode_set: str | None = None
        self.prompt_blocks: list[dict] = []
        _FakeAcpClient.last = self

    async def __aenter__(self):
        return self

    async def __aexit__(self, exc_type, exc, tb):
        return None

    async def initialize(self):
        self.initialized = True
        return {"protocolVersion": 1, "agentCapabilities": {}}

    async def resume_session(
        self, session_id, *, cwd, mcp_servers=(), meta=None
    ):
        self.resumed_id = session_id
        if self._resume_not_found:
            raise Status(
                code=StatusCode.NOT_FOUND, message="Session not found"
            ).to_exception()
        return {"sessionId": session_id}

    async def new_session(self, *, cwd, mcp_servers=(), meta=None):
        self.new_session_called = True
        self.session_meta = meta
        self.mcp_servers = list(mcp_servers)
        return {"sessionId": "acp-sess-1"}

    async def set_config_option(self, session_id, config_id, value):
        self.config_options_set.append((config_id, value))
        return {}

    async def set_mode(self, session_id, mode_id):
        self.mode_set = mode_id
        return {}

    async def prompt(self, session_id, prompt_blocks):
        self.prompt_blocks = list(prompt_blocks)
        await self._on_notification(
            "session/update",
            {
                "sessionId": session_id,
                "update": {
                    "sessionUpdate": "agent_thought_chunk",
                    "content": {"type": "text", "text": "planning"},
                },
            },
        )
        await self._on_notification(
            "session/update",
            {
                "sessionId": session_id,
                "update": {
                    "sessionUpdate": "tool_call",
                    "toolCallId": "tc-1",
                    "name": "call_mcp_tool",
                    "rawInput": {
                        "ServerName": ACP_MCP_SERVER_NAME,
                        "ToolName": "lookup",
                        "Arguments": {"id": 7},
                    },
                },
            },
        )
        await self._on_notification(
            "session/update",
            {
                "sessionId": session_id,
                "update": {
                    "sessionUpdate": "tool_call_update",
                    "toolCallId": "tc-1",
                    "status": "completed",
                    "rawOutput": '{"ok":true}',
                },
            },
        )
        await self._on_notification(
            "session/update",
            {
                "sessionId": session_id,
                "update": {
                    "sessionUpdate": "agent_message_chunk",
                    "content": {"type": "text", "text": "All done."},
                },
            },
        )
        await self._on_notification(
            "session/update",
            {
                "sessionId": session_id,
                "update": {
                    "sessionUpdate": "usage_update",
                    "used": 1200,
                    "size": 100000,
                },
            },
        )
        return {
            "stopReason": "end_turn",
            "usage": {
                "inputTokens": 300,
                "cachedReadTokens": 850,
                "cachedWriteTokens": 0,
                "outputTokens": 50,
                "thoughtTokens": 30,
                "totalTokens": 1200,
            },
        }


@pytest.mark.asyncio
async def test_run_acp_turn_streams_tools_usage_and_resume_fallback():
    async def handler(action: a11.Action):
        output = llm.OrderedOutputStreams(action)
        options = AcpTurnOptions(
            provider="antigravity",
            backend=llm.Backend.ANTIGRAVITY,
            command=["agy", "acp"],
            cwd="/tmp",
            model="gemini-4-neon",
            resume_session_id="missing-sess",
            config_options={"model": "gemini-4-neon", "thought_level": "high"},
            mode="auto",
        )
        await run_acp_turn(
            action,
            options,
            pending_messages=[{"role": "user", "content": "new"}],
            full_messages=[
                {"role": "user", "content": "old"},
                {"role": "assistant", "content": "prev"},
                {"role": "user", "content": "new"},
            ],
            previous_interaction_id="prev-id",
            definitions=[],
            registry=None,
            output=output,
            client_factory=lambda *a, **kw: _FakeAcpClient(
                *a, resume_not_found=True, **kw
            ),
        )
        for port in (
            "event_stream",
            "text_output",
            "thoughts",
            "new_interactions",
        ):
            await action[port].finalize()

    action = a11.Action(INTERACT_WITH_LLM_SCHEMA).bind_handler(handler).run()
    text_parts: list[str] = []
    thought_parts: list[str] = []

    async def read_text():
        async for chunk in action["text_output"]:
            text_parts.append(chunk)

    async def read_thoughts():
        async for chunk in action["thoughts"]:
            thought_parts.append(chunk)

    t1 = asyncio.create_task(read_text())
    t2 = asyncio.create_task(read_thoughts())
    for port in ("interactions", "config", "tools"):
        await action[port].finalize()

    interactions = [item async for item in action["new_interactions"]]
    await asyncio.gather(t1, t2)
    await action.wait()

    assert "".join(thought_parts) == "planning"
    assert "".join(text_parts) == "All done."
    # Fell back from missing session to new session with full history replay.
    assert _FakeAcpClient.last.resumed_id == "missing-sess"
    assert _FakeAcpClient.last.new_session_called is True
    assert "User: old" in _FakeAcpClient.last.prompt_blocks[0]["text"]
    assert _FakeAcpClient.last.config_options_set == [
        ("model", "gemini-4-neon"),
        ("thought_level", "high"),
    ]
    assert _FakeAcpClient.last.mode_set == "auto"

    assert len(interactions) == 3
    call_content = a11.from_chunk(interactions[0].content[0])
    assert call_content["content"][0]["name"] == "lookup"
    assert call_content["content"][0]["input"] == {"id": 7}

    result_content = a11.from_chunk(interactions[1].content[0])
    assert result_content["content"][0]["content"] == '{"ok":true}'

    final = interactions[2]
    assert final.usage_metadata.input_tokens == 300
    assert final.usage_metadata.cached_input_tokens == 850
    assert final.usage_metadata.output_tokens == 50
    assert final.usage_metadata.reasoning_tokens == 30
    assert final.usage_metadata.total_tokens == 1200
    assert final.usage_metadata.context_tokens == 1200
    assert (
        final.backend_specific_metadata[ACP_SESSION_ID_METADATA_KEY]
        == b"acp-sess-1"
    )
