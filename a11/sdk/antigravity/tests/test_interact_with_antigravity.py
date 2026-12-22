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

"""Offline tests for the Google Antigravity SDK handler."""

import asyncio
import base64
from types import SimpleNamespace

import pytest

import a11
from a11.sdk.llm import Interaction, LlmHeaders, Role
from a11.status import StatusCode, StatusException

ag = pytest.importorskip("google.antigravity")
ag_types = ag.types

from a11.sdk.antigravity import interact_with_antigravity as mod
from a11.sdk.antigravity.interact_with_antigravity_schema import (
    ANTIGRAVITY_CUSTOM_PRESET,
    ANTIGRAVITY_TEMPLATED_PRESET,
    CONVERSATION_ID_METADATA_KEY,
    INTERACT_WITH_ANTIGRAVITY_SCHEMA,
    SAVE_DIR_METADATA_KEY,
    AntigravityBudgetConfig,
    AntigravityHeaders,
    AntigravityMcpServer,
    AntigravityRetryConfig,
    AntigravityRunCommandConfig,
    AntigravitySubagent,
    CreateAntigravitySessionConfig,
)

# -- trivial registry tools ---------------------------------------------------

_GET_INFO = a11.ActionSchema(
    name="get_info",
    inputs={"path": a11.ActionPortSchema("path", "text/plain", required=True)},
    outputs={"result": a11.ActionPortSchema("result", "text/plain")},
)


async def _get_info(action: a11.Action):
    path = ""
    async for value in action["path"]:
        path = value
    await action.logf("Inspecting %s", path)
    await action["result"].finalize(f"listing of {path}")


_DRAW_FRAME = b"\x89PNG\r\n\x1a\n\x00\x01\x02\xff"
_DRAW_SCHEMA = a11.ActionSchema(
    name="draw_chart",
    inputs={},
    outputs={
        "picture": a11.ActionPortSchema(
            "picture", "image/png", unary=True, required=True
        ),
        "title": a11.ActionPortSchema("title", "text/plain", unary=True),
    },
)


async def _draw_chart(action: a11.Action):
    await action["picture"].finalize(_DRAW_FRAME, mimetype="image/png")
    await action["title"].finalize("Q4")


_TOOL_DEF = {
    "name": "get_info",
    "description": "Get info about a path.",
    "input_schema": {
        "type": "object",
        "properties": {"path": {"type": "string"}},
        "required": ["path"],
    },
}

_DRAW_DEF = {
    "name": "draw_chart",
    "description": "Draw a chart.",
    "input_schema": {"type": "object", "properties": {}},
}

_CONV_ID = "12345678-1234-4123-8123-123456789abc"


# -- fake Agent & ChatResponse ------------------------------------------------


class _FakeResponse:
    def __init__(
        self,
        chunks,
        *,
        usage=None,
        stop_reason=ag_types.StopReason.UNSPECIFIED,
        structured=None,
        stream_error=None,
    ):
        self._chunks = list(chunks)
        self.usage_metadata = usage
        self.stop_reason = stop_reason
        self._structured = structured
        self._stream_error = stream_error

    @property
    def chunks(self):
        async def _gen():
            for chunk in self._chunks:
                yield chunk
            if self._stream_error is not None:
                raise self._stream_error

        return _gen()

    async def structured_output(self):
        return self._structured


class _FakeAgent:
    last: "_FakeAgent | None" = None

    def __init__(
        self,
        config,
        script,
        *,
        conversation_id=_CONV_ID,
        sandbox_status=None,
        trajectory_usages=None,
        enter_error=None,
    ):
        self.config = config
        self._script = script
        self.conversation_id = conversation_id
        self.sandbox_status = sandbox_status
        self.conversation = SimpleNamespace(
            trajectory_usages=trajectory_usages or {}
        )
        self._enter_error = enter_error
        self.prompt = None
        self.exited = False
        _FakeAgent.last = self

    async def __aenter__(self):
        if self._enter_error is not None:
            raise self._enter_error
        return self

    async def __aexit__(self, exc_type, exc, tb):
        self.exited = True

    async def chat(self, prompt):
        self.prompt = prompt
        return await self._script(self)


async def _run(
    script,
    monkeypatch,
    *,
    read="text_output",
    interactions=None,
    config=None,
    headers=None,
    tools=None,
    enter_error=None,
    trajectory_usages=None,
    sandbox_status=None,
):
    monkeypatch.setattr(
        mod,
        "_new_agent",
        lambda agent_config: _FakeAgent(
            agent_config,
            script,
            enter_error=enter_error,
            trajectory_usages=trajectory_usages,
            sandbox_status=sandbox_status,
        ),
    )

    registry = a11.ActionRegistry()
    registry.register("get_info", _GET_INFO, _get_info)
    registry.register("draw_chart", _DRAW_SCHEMA, _draw_chart)

    action = (
        a11.Action(INTERACT_WITH_ANTIGRAVITY_SCHEMA)
        .bind_handler(mod.interact_with_antigravity)
        .bind_registry(registry)
        .set_header(LlmHeaders.API_KEY.value, b"test-key")
        .set_header(LlmHeaders.MODEL.value, b"gemini-4-hydrogen")
        .set_header(
            LlmHeaders.ALLOWED_LLM_ACTIONS.value, b"get_info,draw_chart"
        )
    )
    for key, value in (headers or {}).items():
        action = action.set_header(key, value)
    action = action.run()

    collected: list = []

    async def pump():
        async for value in action[read]:
            collected.append(value)

    reader = asyncio.create_task(pump())

    if interactions is None:
        interactions = [
            Interaction(
                role=Role.USER,
                content=[a11.to_chunk({"role": "user", "content": "hi"})],
            )
        ]
    for item in interactions[:-1]:
        await action["interactions"].put(item)
    await action["interactions"].finalize(interactions[-1])

    if config is None:
        await action["config"].finalize()
    else:
        await action["config"].finalize(config)

    tool_port = action["tools"]
    for definition in [_TOOL_DEF] if tools is None else tools:
        await tool_port.put(definition)
    await tool_port.finalize()

    new_interactions = []
    try:
        async for item in action["new_interactions"]:
            new_interactions.append(item)
        await reader
        await action.wait()
    finally:
        if not reader.done():
            reader.cancel()
        await asyncio.gather(reader, return_exceptions=True)

    return collected, new_interactions


# -- streaming & usage --------------------------------------------------------


@pytest.mark.asyncio
async def test_streams_thoughts_text_and_usage(monkeypatch):
    usage = ag.UsageMetadata(
        prompt_token_count=200,
        cached_content_token_count=50,
        candidates_token_count=40,
        thoughts_token_count=25,
        total_token_count=265,
        service_tier=ag.ServiceTier.PRIORITY,
    )

    async def script(_agent):
        return _FakeResponse(
            [
                ag_types.Thought(step_index=0, text="thinking..."),
                ag_types.Text(step_index=1, text="Hel"),
                ag_types.Text(step_index=1, text="lo!"),
            ],
            usage=usage,
        )

    text, new_interactions = await _run(
        script,
        monkeypatch,
        trajectory_usages={"root": usage},
        sandbox_status=ag.SandboxStatus(available=True),
    )

    assert "".join(text) == "Hello!"
    assert len(new_interactions) == 1
    interaction = new_interactions[0]
    assert interaction.model == "gemini-4-hydrogen"
    content = a11.from_chunk(interaction.content[0])
    assert content == {
        "role": "assistant",
        "content": [
            {"type": "thinking", "thinking": "thinking..."},
            {"type": "text", "text": "Hello!"},
        ],
    }

    assert interaction.usage_metadata.input_tokens == 150
    assert interaction.usage_metadata.cached_input_tokens == 50
    assert interaction.usage_metadata.output_tokens == 65
    assert interaction.usage_metadata.reasoning_tokens == 25
    assert interaction.usage_metadata.total_tokens == 265
    assert interaction.usage_metadata.usage_scope == "turn"

    meta = interaction.backend_specific_metadata
    assert meta["backend"] == b"antigravity"
    assert meta[CONVERSATION_ID_METADATA_KEY] == _CONV_ID.encode()
    assert meta["service_tier"] == b"priority"
    assert b"root" in meta["trajectory_usages"]
    assert b"true" in meta["sandbox_status"]
    assert _FakeAgent.last.exited is True


@pytest.mark.asyncio
async def test_thoughts_stream_to_thoughts_port(monkeypatch):
    async def script(_agent):
        return _FakeResponse(
            [
                ag_types.Thought(step_index=0, text="weighing options"),
                ag_types.Text(step_index=1, text="Done."),
            ]
        )

    thoughts, _ = await _run(script, monkeypatch, read="thoughts")
    assert "".join(thoughts) == "weighing options"


# -- A11 tool bridge ----------------------------------------------------------


@pytest.mark.asyncio
async def test_tool_bridge_runs_registry_action_and_records_logs(monkeypatch):
    async def script(agent):
        by_name = {tool.__name__: tool for tool in agent.config.tools}
        assert set(by_name) == {"get_info", "draw_chart"}
        output = await by_name["get_info"](path="/tmp")
        assert output == '{"result":"listing of /tmp"}'

        # Simulate Antigravity invoking the registered post_tool_call hook.
        post_hook = agent.config.hooks[0]
        await post_hook.run(
            None,
            ag_types.ToolResult(id="call-1", name="get_info", result=output),
        )

        return _FakeResponse(
            [
                ag_types.ToolCall(
                    id="call-1", name="get_info", args={"path": "/tmp"}
                ),
                ag_types.Text(step_index=2, text="Listed /tmp."),
            ]
        )

    text, new_interactions = await _run(
        script, monkeypatch, tools=[_TOOL_DEF, _DRAW_DEF]
    )

    assert "".join(text) == "Listed /tmp."
    assert len(new_interactions) == 3

    call_msg = a11.from_chunk(new_interactions[0].content[0])
    assert call_msg == {
        "role": "assistant",
        "content": [
            {
                "type": "tool_use",
                "id": "call-1",
                "name": "get_info",
                "input": {"path": "/tmp"},
            }
        ],
    }

    result_msg = a11.from_chunk(new_interactions[1].content[0])
    assert result_msg == {
        "role": "user",
        "content": [
            {
                "type": "tool_result",
                "tool_use_id": "call-1",
                "content": '{"result":"listing of /tmp"}',
            }
        ],
    }
    assert (
        b"Inspecting /tmp"
        in new_interactions[1].backend_specific_metadata["tool_logs"]
    )


@pytest.mark.asyncio
async def test_tool_bridge_returns_native_antigravity_image(monkeypatch):
    captured = {}

    async def script(agent):
        by_name = {tool.__name__: tool for tool in agent.config.tools}
        captured["result"] = await by_name["draw_chart"]()
        return _FakeResponse([ag_types.Text(step_index=0, text="Rendered.")])

    await _run(script, monkeypatch, tools=[_DRAW_DEF])

    result = captured["result"]
    assert isinstance(result, list)
    assert result[0] == '{"title":"Q4"}'
    assert isinstance(result[1], ag.Image)
    assert result[1].mime_type == "image/png"
    assert result[1].data == _DRAW_FRAME


@pytest.mark.asyncio
async def test_tool_bridge_raises_on_action_failure(monkeypatch):
    async def script(agent):
        by_name = {tool.__name__: tool for tool in agent.config.tools}
        with pytest.raises(RuntimeError, match="missing input path"):
            await by_name["get_info"]()
        return _FakeResponse([ag_types.Text(step_index=0, text="Recovered.")])

    text, _ = await _run(script, monkeypatch)
    assert "".join(text) == "Recovered."


# -- compaction hook & structured output --------------------------------------


@pytest.mark.asyncio
async def test_compaction_hook_emits_context_invalidation(monkeypatch):
    async def script(agent):
        compaction_hook = agent.config.hooks[1]
        await compaction_hook.run(
            None,
            ag_types.Step(
                id="s1",
                type=ag_types.StepType.COMPACTION,
                status=ag_types.StepStatus.DONE,
            ),
        )
        return _FakeResponse([ag_types.Text(step_index=1, text="Compacted.")])

    events, _ = await _run(script, monkeypatch, read="event_stream")
    usage_events = [e for e in events if e.get("type") == "a11.usage"]
    assert any(
        e.get("operation") == "compaction"
        and e["usage"].get("context_invalidated") is True
        for e in usage_events
    )


@pytest.mark.asyncio
async def test_structured_output_enables_finish_tool_and_records_payload(
    monkeypatch,
):
    schema = {"type": "object", "properties": {"answer": {"type": "integer"}}}

    async def script(_agent):
        return _FakeResponse([], structured={"answer": 42})

    text, new_interactions = await _run(
        script,
        monkeypatch,
        config=CreateAntigravitySessionConfig(response_schema=schema),
    )

    assert "".join(text) == '{"answer":42}'
    assert _FakeAgent.last.config.capabilities.enabled_tools == [
        ag.BuiltinTools.FINISH
    ]
    assert (
        new_interactions[0].backend_specific_metadata["structured_output"]
        == b'{"answer":42}'
    )


# -- config, tools, policies, runtimes ----------------------------------------


@pytest.mark.asyncio
async def test_builtin_tools_and_policies_default_safe(monkeypatch):
    async def script(_agent):
        return _FakeResponse([ag_types.Text(step_index=0, text="ok")])

    await _run(script, monkeypatch)

    cfg = _FakeAgent.last.config
    assert cfg.capabilities.enabled_tools == []
    assert cfg.capabilities.enable_subagents is False
    # Policy denies everything except registered A11 tools.
    decisions = {(p.tool, p.decision) for p in cfg.policies}
    assert ("*", ag.policy.Decision.DENY) in decisions
    assert ("get_info", ag.policy.Decision.APPROVE) in decisions


@pytest.mark.asyncio
async def test_rich_config_maps_capabilities_mcp_subagents_budget_retry(
    monkeypatch,
):
    async def script(_agent):
        return _FakeResponse([ag_types.Text(step_index=0, text="ok")])

    config = CreateAntigravitySessionConfig(
        thinking_level="xhigh",
        service_tier="flex",
        max_output_tokens=4096,
        image_model="gemini-3.1-flash-lite-image",
        builtin_tools="read_only",
        disabled_tools=["schedule"],
        permission_mode="allow_all",
        disallowed_tools=["run_command"],
        enable_subagents=True,
        max_subagent_depth=2,
        run_command=AntigravityRunCommandConfig(
            enable_daemons=True, timeout_seconds=30.0, enable_sandbox=True
        ),
        tool_output_max_tokens=2000,
        mcp_max_output_bytes=8192,
        compaction_token_threshold=50000,
        budget=AntigravityBudgetConfig(
            max_model_calls=10, max_total_tokens=100000, scope="FORWARD_LOOKING"
        ),
        retry=AntigravityRetryConfig(api_max_retries=3, output_max_retries=2),
        mcp_servers=[
            AntigravityMcpServer(
                type="http", name="docs", url="https://mcp.example.com"
            )
        ],
        subagents=[
            AntigravitySubagent(
                name="researcher",
                description="Reads code",
                enabled_tools=["view_file"],
            )
        ],
    )
    await _run(script, monkeypatch, config=config)

    cfg = _FakeAgent.last.config
    assert isinstance(cfg, ag.LocalAgentConfig)
    assert len(cfg.models) == 2
    assert cfg.models[0].endpoint.options.thinking_level == (
        ag.ThinkingLevel.EXTRA_HIGH
    )
    assert cfg.models[0].endpoint.options.service_tier == ag.ServiceTier.FLEX
    assert cfg.models[0].endpoint.options.max_output_tokens == 4096
    assert ag.BuiltinTools.SCHEDULE not in cfg.capabilities.enabled_tools
    assert ag.BuiltinTools.VIEW_FILE in cfg.capabilities.enabled_tools
    assert cfg.capabilities.run_command_config.enable_sandbox is True
    assert cfg.compaction_config.token_threshold == 50000
    assert cfg.budget_config.max_model_calls == 10
    assert cfg.retry_config.api_retry.max_retries == 3
    assert cfg.mcp_servers[0].name == "docs"
    assert cfg.subagents[0].name == "researcher"
    assert any(
        p.tool == "run_command" and p.decision == ag.policy.Decision.DENY
        for p in cfg.policies
    )


@pytest.mark.asyncio
async def test_system_instruction_presets(monkeypatch):
    async def script(_agent):
        return _FakeResponse([ag_types.Text(step_index=0, text="ok")])

    interactions = [
        Interaction(
            role=Role.USER,
            content=[a11.to_chunk({"role": "user", "content": "hi"})],
            system_instructions=[a11.to_chunk("Be concise.")],
        )
    ]

    await _run(
        script,
        monkeypatch,
        interactions=interactions,
        headers={
            AntigravityHeaders.SYSTEM_PRESET.value: (
                ANTIGRAVITY_TEMPLATED_PRESET.encode()
            )
        },
    )
    assert isinstance(
        _FakeAgent.last.config.system_instructions,
        ag.TemplatedSystemInstructions,
    )

    await _run(
        script,
        monkeypatch,
        interactions=interactions,
        headers={
            AntigravityHeaders.SYSTEM_PRESET.value: (
                ANTIGRAVITY_CUSTOM_PRESET.encode()
            )
        },
    )
    assert isinstance(
        _FakeAgent.last.config.system_instructions, ag.CustomSystemInstructions
    )
    assert _FakeAgent.last.config.system_instructions.text == "Be concise."


@pytest.mark.asyncio
async def test_vertex_litert_and_openai_runtimes(monkeypatch):
    async def script(_agent):
        return _FakeResponse([ag_types.Text(step_index=0, text="ok")])

    await _run(
        script,
        monkeypatch,
        config=CreateAntigravitySessionConfig(
            runtime="vertex", project="p1", location="us-central1"
        ),
        headers={LlmHeaders.API_KEY.value: b""},
    )
    assert isinstance(_FakeAgent.last.config, ag.LocalAgentConfig)
    assert _FakeAgent.last.config.vertex is True

    await _run(
        script,
        monkeypatch,
        config=CreateAntigravitySessionConfig(
            runtime="openai", preset="lightweight"
        ),
        headers={LlmHeaders.BASE_URL.value: b"http://localhost:11434/v1"},
    )
    assert isinstance(_FakeAgent.last.config, ag.LocalOpenAIAgentConfig)
    assert _FakeAgent.last.config.base_url == "http://localhost:11434/v1"

    await _run(
        script,
        monkeypatch,
        config=CreateAntigravitySessionConfig(
            runtime="litert",
            litert_model_path="/models/gemma.litertlm",
            litert_backend="cpu",
        ),
    )
    assert isinstance(_FakeAgent.last.config, ag.LiteRTAgentConfig)
    assert _FakeAgent.last.config.model_path == "/models/gemma.litertlm"


# -- session resume & multimodal prompts --------------------------------------


@pytest.mark.asyncio
async def test_history_resumes_persisted_session_with_save_dir(monkeypatch):
    async def script(_agent):
        return _FakeResponse([ag_types.Text(step_index=0, text="Continuing.")])

    first = Interaction(
        role=Role.USER,
        content=[a11.to_chunk({"role": "user", "content": "hello"})],
    )
    answered = Interaction(
        previous_interaction_id=first.id,
        role=Role.ASSISTANT,
        content=[
            a11.to_chunk(
                {
                    "role": "assistant",
                    "content": [{"type": "text", "text": "hi there"}],
                }
            )
        ],
        backend_specific_metadata={
            "backend": b"antigravity",
            CONVERSATION_ID_METADATA_KEY: _CONV_ID.encode(),
            SAVE_DIR_METADATA_KEY: b"/tmp/ag-sessions",
        },
    )
    follow_up = Interaction(
        previous_interaction_id=answered.id,
        role=Role.USER,
        content=[a11.to_chunk({"role": "user", "content": "next?"})],
    )

    await _run(script, monkeypatch, interactions=[first, answered, follow_up])

    assert _FakeAgent.last.config.conversation_id == _CONV_ID
    assert _FakeAgent.last.config.save_dir == "/tmp/ag-sessions"
    assert _FakeAgent.last.prompt == "next?"


@pytest.mark.asyncio
async def test_multimodal_user_prompt_converts_images(monkeypatch):
    async def script(_agent):
        return _FakeResponse([ag_types.Text(step_index=0, text="A square.")])

    image_b64 = base64.b64encode(_DRAW_FRAME).decode("ascii")
    interactions = [
        Interaction(
            role=Role.USER,
            content=[
                a11.to_chunk(
                    {
                        "role": "user",
                        "content": [
                            {"type": "text", "text": "Describe this"},
                            {
                                "type": "image",
                                "data": image_b64,
                                "mime_type": "image/png",
                            },
                        ],
                    }
                )
            ],
        )
    ]

    await _run(script, monkeypatch, interactions=interactions)

    assert isinstance(_FakeAgent.last.prompt, list)
    assert _FakeAgent.last.prompt[0] == "Describe this"
    assert isinstance(_FakeAgent.last.prompt[1], ag.Image)
    assert _FakeAgent.last.prompt[1].data == _DRAW_FRAME


# -- error mapping ------------------------------------------------------------


@pytest.mark.parametrize(
    ("exc", "expected_code"),
    [
        (
            ag_types.AntigravityValidationError("bad"),
            StatusCode.INVALID_ARGUMENT,
        ),
        (ag_types.AntigravityConnectionError("down"), StatusCode.UNAVAILABLE),
        (ag_types.AntigravityCancelledError("stop"), StatusCode.CANCELLED),
        (ag_types.AntigravityExecutionError("fail"), StatusCode.INTERNAL),
    ],
)
@pytest.mark.asyncio
async def test_sdk_exceptions_map_to_a11_statuses(
    monkeypatch, exc, expected_code
):
    async def script(_agent):
        return _FakeResponse([])

    with pytest.raises(StatusException) as excinfo:
        await _run(script, monkeypatch, enter_error=exc)
    assert excinfo.value.status.code == expected_code


@pytest.mark.asyncio
async def test_quota_exhausted_stop_reason_raises_resource_exhausted(
    monkeypatch,
):
    async def script(_agent):
        return _FakeResponse(
            [ag_types.Text(step_index=0, text="partial")],
            stop_reason=ag_types.StopReason.QUOTA_EXHAUSTED,
        )

    with pytest.raises(StatusException) as excinfo:
        await _run(script, monkeypatch)
    assert excinfo.value.status.code == StatusCode.RESOURCE_EXHAUSTED


@pytest.mark.asyncio
async def test_auto_runtime_uses_acp_when_no_api_key_is_set(monkeypatch):
    monkeypatch.delenv("GEMINI_API_KEY", raising=False)
    monkeypatch.delenv("GOOGLE_API_KEY", raising=False)

    captured = {}

    class _StubAcpClient:
        def __init__(
            self,
            command,
            *,
            cwd=None,
            env=None,
            on_notification=None,
            on_request=None,
        ):
            captured["command"] = list(command)
            captured["cwd"] = cwd
            self._on_notification = on_notification

        async def __aenter__(self):
            return self

        async def __aexit__(self, exc_type, exc, tb):
            return None

        async def initialize(self):
            return {"protocolVersion": 1, "agentCapabilities": {}}

        async def new_session(self, *, cwd, mcp_servers=(), meta=None):
            captured["meta"] = meta
            return {"sessionId": "acp-auto-1"}

        async def set_config_option(self, session_id, config_id, value):
            captured.setdefault("config_options", []).append((config_id, value))
            return {}

        async def set_mode(self, session_id, mode_id):
            captured["mode"] = mode_id
            return {}

        async def prompt(self, session_id, prompt_blocks):
            captured["prompt"] = list(prompt_blocks)
            await self._on_notification(
                "session/update",
                {
                    "sessionId": session_id,
                    "update": {
                        "sessionUpdate": "agent_message_chunk",
                        "content": {"type": "text", "text": "Hello via ACP."},
                    },
                },
            )
            return {
                "stopReason": "end_turn",
                "usage": {
                    "inputTokens": 120,
                    "cachedReadTokens": 80,
                    "outputTokens": 15,
                    "thoughtTokens": 5,
                    "totalTokens": 215,
                },
            }

    monkeypatch.setattr(mod, "_new_acp_client", _StubAcpClient)

    action = (
        a11.Action(INTERACT_WITH_ANTIGRAVITY_SCHEMA)
        .bind_handler(mod.interact_with_antigravity)
        .set_header(LlmHeaders.MODEL.value, b"gemini-4-hydrogen")
        .run()
    )

    text_chunks = []

    async def pump():
        async for piece in action["text_output"]:
            text_chunks.append(piece)

    reader = asyncio.create_task(pump())
    await action["interactions"].finalize(
        Interaction(
            role=Role.USER,
            content=[a11.to_chunk({"role": "user", "content": "hi"})],
            system_instructions=[a11.to_chunk("Be concise.")],
        )
    )
    await action["config"].finalize(
        CreateAntigravitySessionConfig(
            thinking_level="high",
            acp_mode="auto",
            sandbox=True,
            add_dirs=["/extra"],
        )
    )
    await action["tools"].finalize()

    new_interactions = [item async for item in action["new_interactions"]]
    await reader
    await action.wait()

    assert "".join(text_chunks) == "Hello via ACP."
    assert captured["command"] == [
        "agy",
        "acp",
        "--sandbox",
        "--add-dir",
        "/extra",
    ]
    assert captured["meta"] == {
        "antigravity": {"systemPrompt": {"append": "Be concise."}}
    }
    assert captured["config_options"] == [
        ("model", "gemini-4-hydrogen"),
        ("thought_level", "high"),
    ]
    assert captured["mode"] == "auto"
    assert len(new_interactions) == 1
    assert new_interactions[0].usage_metadata.input_tokens == 120
    assert new_interactions[0].usage_metadata.cached_input_tokens == 80
    assert new_interactions[0].usage_metadata.output_tokens == 15
    assert (
        new_interactions[0].backend_specific_metadata["session_id"]
        == b"acp-auto-1"
    )
    assert (
        new_interactions[0].backend_specific_metadata["antigravity_runtime"]
        == b"acp"
    )
