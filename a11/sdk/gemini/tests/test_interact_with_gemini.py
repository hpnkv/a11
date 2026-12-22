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
from types import SimpleNamespace

import pytest
from google.genai import errors as genai_errors

import a11
from a11.sdk.gemini import client as gemini_client
from a11.sdk.gemini import interact_with_gemini as mod
from a11.sdk.gemini.interact_with_gemini_schema import (
    INTERACT_WITH_GEMINI_SCHEMA,
    CreateInteractionConfig,
    GeminiAllowedTools,
    GeminiComputerUseConfig,
    GeminiFileSearchConfig,
    GeminiGoogleMapsConfig,
    GeminiGoogleSearchConfig,
    GeminiImageConfig,
    GeminiMcpServerConfig,
    GeminiSafetySetting,
    GeminiSpeechConfig,
    GeminiToolChoiceConfig,
)
from a11.sdk.llm import Interaction, LlmHeaders, NormalizedContentType, Role
from a11.status import StatusCode, StatusException


class _FakeEvent:
    def __init__(self, event_type, **fields):
        self.event_type = event_type
        for key, value in fields.items():
            setattr(self, key, value)

    def model_dump(self, mode=None):
        return {"event_type": self.event_type}


class _FakeInteractionSnapshot:
    def __init__(
        self,
        *,
        id="inter-1",
        status="completed",
        model="gemini-3.8-flash",
        usage=None,
        service_tier="standard",
    ):
        self.id = id
        self.status = status
        self.model = model
        self.usage = usage
        self.service_tier = service_tier
        self.object = "interaction"

    def model_dump(self, exclude_none=True, mode=None):
        data = {
            "id": self.id,
            "status": self.status,
            "model": self.model,
            "service_tier": self.service_tier,
            "object": self.object,
        }
        return {k: v for k, v in data.items() if not exclude_none or v}


class _FakeUsage:
    def __init__(
        self,
        *,
        total_input_tokens=100,
        total_cached_tokens=20,
        total_output_tokens=30,
        total_thought_tokens=10,
        total_tokens=140,
    ):
        self.total_input_tokens = total_input_tokens
        self.total_cached_tokens = total_cached_tokens
        self.total_output_tokens = total_output_tokens
        self.total_thought_tokens = total_thought_tokens
        self.total_tokens = total_tokens

    def model_dump(self, exclude_none=True, mode=None):
        return {
            "total_input_tokens": self.total_input_tokens,
            "total_cached_tokens": self.total_cached_tokens,
            "total_output_tokens": self.total_output_tokens,
            "total_thought_tokens": self.total_thought_tokens,
            "total_tokens": self.total_tokens,
        }


class _FakeStream:
    def __init__(self, events):
        self._events = list(events)
        self.closed = False

    def __aiter__(self):
        return self

    async def __anext__(self):
        if not self._events:
            raise StopAsyncIteration
        return self._events.pop(0)

    async def aclose(self):
        self.closed = True


def _fake_client(calls, events_factory):
    async def create(**kwargs):
        calls.append(kwargs)
        return _FakeStream(events_factory(kwargs))

    return SimpleNamespace(
        aio=SimpleNamespace(interactions=SimpleNamespace(create=create))
    )


async def _run_gemini(
    monkeypatch,
    events_factory,
    *,
    config=None,
    headers=None,
    interactions=None,
):
    calls = []
    monkeypatch.setattr(
        mod,
        "get_gemini_client",
        lambda *args, **kwargs: _fake_client(calls, events_factory),
    )

    action = (
        a11.Action(INTERACT_WITH_GEMINI_SCHEMA)
        .bind_handler(mod.interact_with_gemini)
        .set_header(LlmHeaders.API_KEY.value, b"test-key")
        .set_header(LlmHeaders.MODEL.value, b"gemini-3.8-flash")
    )
    for key, value in (headers or {}).items():
        action = action.set_header(key, value)
    action = action.run()

    text_chunks = []

    async def pump_text():
        async for piece in action["text_output"]:
            text_chunks.append(piece)

    reader = asyncio.create_task(pump_text())

    if interactions is None:
        interactions = [
            Interaction(
                role=Role.USER,
                content=[
                    a11.to_chunk(
                        {
                            "role": "user",
                            "content": [{"type": "text", "text": "hello"}],
                        }
                    )
                ],
            )
        ]
    for item in interactions[:-1]:
        await action["interactions"].put(item)
    await action["interactions"].finalize(interactions[-1])
    if config is None:
        await action["config"].finalize()
    else:
        await action["config"].finalize(config)
    await action["tools"].finalize()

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

    return calls, "".join(text_chunks), new_interactions


def test_raw_image_chunks_become_gemini_input_parts():
    conversation = mod.Conversation()
    conversation.feed_next_interaction(
        Interaction(
            role=Role.USER,
            content=[
                a11.to_chunk("what is this?"),
                a11.to_chunk(b"ABC", "image/png"),
            ],
        )
    )

    assert conversation.incremental_input == [
        {
            "type": "user_input",
            "content": [
                {"type": "text", "text": "what is this?"},
                {"type": "image", "data": "QUJD", "mime_type": "image/png"},
            ],
        }
    ]


def test_streamed_output_images_are_preserved_in_model_steps():
    accumulator = mod._StepAccumulator()
    accumulator.start(0, SimpleNamespace(type="model_output"))
    accumulator.delta(
        0,
        SimpleNamespace(type="image", data="QUJD", mime_type="image/png"),
    )

    assert accumulator.finalize() == [
        {
            "type": "model_output",
            "content": [
                {"type": "image", "data": "QUJD", "mime_type": "image/png"}
            ],
        }
    ]


def test_generation_config_supports_latest_interactions_fields():
    config = CreateInteractionConfig(
        max_output_tokens=2048,
        temperature=0.3,
        top_p=0.9,
        seed=42,
        stop_sequences=["END"],
        thinking_level="xhigh",
        thinking_summaries="auto",
        tool_choice=GeminiToolChoiceConfig(
            allowed_tools=GeminiAllowedTools(mode="any", tools=["search"])
        ),
        stream_function_call_arguments=True,
        image_config=GeminiImageConfig(aspect_ratio="16:9", image_size="2K"),
        speech_config=GeminiSpeechConfig(voice="Aoede", language="en-US"),
    )

    built = mod._build_generation_config(config)

    assert built == {
        "max_output_tokens": 2048,
        "temperature": 0.3,
        "top_p": 0.9,
        "seed": 42,
        "stop_sequences": ["END"],
        "thinking_level": "xhigh",
        "thinking_summaries": "auto",
        "tool_choice": {"allowed_tools": {"mode": "any", "tools": ["search"]}},
        "stream_function_call_arguments": True,
        "image_config": {"aspect_ratio": "16:9", "image_size": "2K"},
        "speech_config": {"voice": "Aoede", "language": "en-US"},
    }


def test_response_format_supports_json_shortcuts_and_polymorphic_override():
    assert mod._build_response_format(
        CreateInteractionConfig(json_output=True)
    ) == {"type": "text", "mime_type": "application/json"}

    schema = {"type": "object", "properties": {"ok": {"type": "boolean"}}}
    assert mod._build_response_format(
        CreateInteractionConfig(json_schema=schema)
    ) == {"type": "text", "mime_type": "application/json", "schema": schema}

    explicit = [{"type": "image", "aspect_ratio": "1:1"}]
    assert (
        mod._build_response_format(
            CreateInteractionConfig(response_format=explicit)
        )
        == explicit
    )


def test_build_tools_supports_latest_server_tools():
    config = CreateInteractionConfig(
        google_search=GeminiGoogleSearchConfig(
            search_types=["web_search", "image_search"]
        ),
        code_execution=True,
        url_context=True,
        google_maps=GeminiGoogleMapsConfig(
            latitude=37.77, longitude=-122.42, enable_widget=True
        ),
        file_search=GeminiFileSearchConfig(
            file_search_store_names=["stores/docs"], top_k=5
        ),
        mcp_servers=[
            GeminiMcpServerConfig(
                name="github",
                url="https://mcp.example.com",
                headers={"Authorization": "Bearer token"},
            )
        ],
        computer_use=GeminiComputerUseConfig(
            environment="browser", enable_prompt_injection_detection=True
        ),
    )

    tools = mod._build_tools(
        [
            {
                "name": "lookup",
                "description": "Look up item",
                "input_schema": {"type": "object"},
            }
        ],
        config,
    )

    assert [tool["type"] for tool in tools] == [
        "function",
        "google_search",
        "code_execution",
        "url_context",
        "google_maps",
        "file_search",
        "mcp_server",
        "computer_use",
    ]
    assert tools[1]["search_types"] == ["web_search", "image_search"]
    assert tools[4]["latitude"] == 37.77
    assert tools[5]["file_search_store_names"] == ["stores/docs"]
    assert tools[6]["name"] == "github"
    assert tools[7]["environment"] == "browser"


def test_multimodal_function_result_normalizes_inline_images():
    step = {
        "type": "function_result",
        "call_id": "call-1",
        "result": [
            {"type": "text", "text": "rendered"},
            {"type": "image", "data": "QUJD", "mime_type": "image/png"},
        ],
    }

    parts = mod._normalized_parts_from_step(step)

    assert parts[0].type == NormalizedContentType.TOOL_RESULT
    assert parts[0].content == "rendered"
    assert parts[1].type == NormalizedContentType.IMAGE
    assert parts[1].data == "QUJD"
    assert parts[1].mime_type == "image/png"


@pytest.mark.parametrize(
    ("http_code", "expected"),
    [
        (400, StatusCode.INVALID_ARGUMENT),
        (401, StatusCode.UNAUTHENTICATED),
        (403, StatusCode.PERMISSION_DENIED),
        (404, StatusCode.NOT_FOUND),
        (429, StatusCode.RESOURCE_EXHAUSTED),
        (503, StatusCode.UNAVAILABLE),
        (504, StatusCode.DEADLINE_EXCEEDED),
    ],
)
def test_api_status_maps_http_codes(http_code, expected):
    err = genai_errors.APIError(http_code, {"error": {"message": "boom"}})
    assert mod._api_status(err).code == expected


def test_continuation_interrupted_maps_to_deadline_exceeded():
    err = genai_errors.ContinuationInterruptedError("timed out")
    assert mod._api_status(err).code == StatusCode.DEADLINE_EXCEEDED


@pytest.mark.asyncio
async def test_multi_hop_continuation_accumulates_steps_and_usage(monkeypatch):
    hop1_usage = _FakeUsage(
        total_input_tokens=100,
        total_cached_tokens=20,
        total_output_tokens=30,
        total_thought_tokens=10,
        total_tokens=140,
    )
    hop2_usage = _FakeUsage(
        total_input_tokens=50,
        total_cached_tokens=40,
        total_output_tokens=20,
        total_thought_tokens=5,
        total_tokens=75,
    )

    def events_factory(_kwargs):
        return [
            _FakeEvent(
                "interaction.created",
                interaction=SimpleNamespace(id="hop-1"),
            ),
            _FakeEvent(
                "step.start",
                index=0,
                step=SimpleNamespace(type="model_output"),
            ),
            _FakeEvent(
                "step.delta",
                index=0,
                delta=SimpleNamespace(type="text", text="Part 1. "),
            ),
            _FakeEvent(
                "interaction.completed",
                interaction=_FakeInteractionSnapshot(
                    id="hop-1",
                    status="requires_continuation",
                    usage=hop1_usage,
                ),
            ),
            _FakeEvent(
                "interaction.created",
                interaction=SimpleNamespace(id="hop-2"),
            ),
            _FakeEvent(
                "step.start",
                index=0,
                step=SimpleNamespace(type="model_output"),
            ),
            _FakeEvent(
                "step.delta",
                index=0,
                delta=SimpleNamespace(type="text", text="Part 2."),
            ),
            _FakeEvent(
                "interaction.completed",
                interaction=_FakeInteractionSnapshot(
                    id="hop-2", status="completed", usage=hop2_usage
                ),
            ),
        ]

    calls, text, new_interactions = await _run_gemini(
        monkeypatch,
        events_factory,
        config=CreateInteractionConfig(
            store=True,
            automatic_continuation=True,
            service_tier="priority",
            cache_control="off",
            response_modalities=["text"],
            safety_settings=[
                GeminiSafetySetting(
                    type="hate_speech", threshold="block_only_high"
                )
            ],
            labels={"env": "test"},
            extra_body={"custom_flag": True},
        ),
    )

    assert text == "Part 1. Part 2."
    assert len(new_interactions) == 1
    interaction = new_interactions[0]
    content = a11.from_chunk(interaction.content[0])
    assert len(content["steps"]) == 2
    assert content["steps"][0]["content"][0]["text"] == "Part 1. "
    assert content["steps"][1]["content"][0]["text"] == "Part 2."
    assert (
        interaction.backend_specific_metadata["gemini_interaction_id"]
        == b"hop-2"
    )
    assert b"hop-1" in interaction.backend_specific_metadata["continuation_ids"]
    assert b"hop-2" in interaction.backend_specific_metadata["continuation_ids"]
    assert interaction.usage_metadata.total_tokens == 215
    assert interaction.usage_metadata.output_tokens == 65
    assert interaction.usage_metadata.reasoning_tokens == 15

    sent = calls[0]
    assert sent["store"] is True
    assert sent["automatic_continuation"] is True
    assert sent["service_tier"] == "priority"
    assert sent["cache_control"] == "off"
    assert sent["response_modalities"] == ["text"]
    assert sent["safety_settings"] == [
        {"type": "hate_speech", "threshold": "block_only_high"}
    ]
    assert sent["labels"] == {"env": "test"}
    assert sent["extra_body"] == {"custom_flag": True}


@pytest.mark.parametrize(
    ("terminal_status", "expected_code"),
    [
        ("cancelled", StatusCode.CANCELLED),
        ("budget_exceeded", StatusCode.RESOURCE_EXHAUSTED),
    ],
)
@pytest.mark.asyncio
async def test_terminal_error_statuses_map_cleanly(
    monkeypatch, terminal_status, expected_code
):
    def events_factory(_kwargs):
        return [
            _FakeEvent(
                "interaction.completed",
                interaction=_FakeInteractionSnapshot(status=terminal_status),
            )
        ]

    with pytest.raises(StatusException) as excinfo:
        await _run_gemini(monkeypatch, events_factory)
    assert excinfo.value.status.code == expected_code


def test_get_gemini_client_passes_http_options_and_vertex(monkeypatch):
    created = []

    def fake_ctor(**kwargs):
        created.append(kwargs)
        return SimpleNamespace(**kwargs)

    monkeypatch.setattr(gemini_client.genai, "Client", fake_ctor)
    if hasattr(gemini_client.get_gemini_client, "_clients"):
        gemini_client.get_gemini_client._clients.clear()

    gemini_client.get_gemini_client(
        "k1", base_url="https://proxy.example.com", api_version="v1beta"
    )
    gemini_client.get_gemini_client(
        None, vertexai=True, project="my-proj", location="us-central1"
    )

    assert created[0]["api_key"] == "k1"
    assert created[0]["http_options"].base_url == "https://proxy.example.com"
    assert created[0]["http_options"].api_version == "v1beta"
    assert created[1]["vertexai"] is True
    assert created[1]["project"] == "my-proj"
    assert created[1]["location"] == "us-central1"
