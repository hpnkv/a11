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

"""What the tool runner does besides running tools.

It keeps a tool's narration out of the result the model is shown and
hands it back as that call's log, it offers the model the actions registered
on this side that the caller's allowed-tool patterns match, it honours a
schema that nominates one output as the whole result, and it reports a call it
could not even record as that call's own failure.
"""

import asyncio
import json

import pytest

import a11
from a11.actions import ActionPortSchema, ActionRegistry, ActionSchema
from a11.sdk.interact_with_llm_schema import INTERACT_WITH_LLM_SCHEMA
from a11.sdk.llm import (
    ActionCallAdapter,
    add_tool_calls_to_interaction,
    FailedToolRounds,
    Interaction,
    LlmHeaders,
    Role,
    TOOL_LOGS_METADATA_KEY,
    TOOL_STATUSES_METADATA_KEY,
    ToolCall,
    decode_action_output_fragments,
)
from a11.status import Status, StatusCode, StatusException
from a11.sdk.llm_tools import runner

_ECHO_SCHEMA = ActionSchema(
    name="echo_tool",
    description="Echo a word back.",
    inputs={
        "word": ActionPortSchema(
            "word", "text/plain", typeinfo=str, unary=True, required=True
        )
    },
    outputs={"echoed": ActionPortSchema("echoed", "text/plain", required=True)},
)


async def _echo(action: a11.Action) -> None:
    word = await action["word"].consume(str)
    await action["echoed"].finalize(word)
    # Narration: no port declares it and nothing here closes it.
    await action.log(f"Echoed `{word}`.")
    # And one the runner must leave out, because it is A11's own bookkeeping
    # rather than something to show a person.
    await action.log("resolved the shell", internal=True)


def _registry() -> ActionRegistry:
    registry = ActionRegistry()
    registry.register(_ECHO_SCHEMA.name, _ECHO_SCHEMA, _echo)
    return registry


def _call(call_id: str, word: str) -> Interaction:
    """One interaction calling ``echo_tool``, as a backend would record it."""
    return Interaction(
        action_calls=[a11.ActionMessage(id=call_id, name=_ECHO_SCHEMA.name)],
        action_inputs={
            call_id: [
                a11.NodeFragment(id="word", data=a11.to_chunk(word), continued=False)
            ]
        },
    )


@pytest.mark.asyncio
async def test_cancelling_tool_wait_cancels_the_running_action():
    started = asyncio.Event()
    cancelled = asyncio.Event()
    finish = asyncio.Event()
    schema = ActionSchema(name="waiting_tool")

    async def handler(action):
        started.set()
        try:
            await finish.wait()
        finally:
            cancelled.set()

    child = a11.Action(schema).bind_handler(handler).run()
    parent = a11.Action(schema)
    waiting = asyncio.create_task(
        runner.wait_and_report_status(child, parent, schema.name, a11.infinite_future())
    )
    try:
        await asyncio.wait_for(started.wait(), 2)
        waiting.cancel()
        with pytest.raises(asyncio.CancelledError):
            await waiting
        await asyncio.wait_for(cancelled.wait(), 2)
        with pytest.raises(StatusException) as failure:
            await child.wait()
        assert failure.value.status.code == StatusCode.CANCELLED
    finally:
        child.cancel()


@pytest.mark.asyncio
async def test_narration_is_taken_out_of_the_tool_result():
    registry = _registry()
    executed: list[runner.ExecutedActions] = []

    # `interact_with_llm`'s schema stands in for a backend's turn here; the
    # runner only needs a live action to nest the calls under.
    async def host_handler(action: a11.Action) -> None:
        executed.append(
            await runner.execute_actions_from_interaction(
                _call("call-1", "hello"), action, registry
            )
        )

    registry.register(
        INTERACT_WITH_LLM_SCHEMA.name, INTERACT_WITH_LLM_SCHEMA, host_handler
    )
    host = registry.make_action(INTERACT_WITH_LLM_SCHEMA.name)
    host.set_header(LlmHeaders.ALLOWED_LLM_ACTIONS.value, b"echo_tool")
    host.run()
    await host.wait()
    executed = executed[0]

    assert executed.errors == {}
    # The user-facing entry, and only it: "user facing" is the absence of the
    # internal flag, so the bookkeeping line the handler also wrote is left out.
    assert executed.logs == {"call-1": "Echoed `hello`."}
    # The result the model is handed carries the tool's own output and nothing
    # from the log port.
    result = {
        fragment.id: a11.from_chunk(fragment.get_chunk())
        for fragment in executed.outputs["call-1"]
    }
    assert result == {"echoed": "hello"}

    metadata = executed.log_metadata()
    assert TOOL_LOGS_METADATA_KEY in metadata
    assert b"Echoed" in metadata[TOOL_LOGS_METADATA_KEY]
    statuses = json.loads(metadata[TOOL_STATUSES_METADATA_KEY])
    assert statuses["call-1"]["code"] == StatusCode.OK


@pytest.mark.asyncio
@pytest.mark.parametrize(
    "outcome",
    [
        Status(),
        Status(
            code=StatusCode.PERMISSION_DENIED,
            message="Access denied",
            details=[{"path": "private.txt"}],
        ),
    ],
)
async def test_structured_child_log_reaches_parent_before_child_finishes(
    outcome,
):
    import asyncio

    logged = asyncio.Event()
    release = asyncio.Event()
    schema = ActionSchema(
        name="slow_tool",
        outputs={
            "done": ActionPortSchema(
                "done", "application/json", typeinfo=dict, unary=True
            )
        },
    )

    async def slow(action: a11.Action) -> None:
        await action.log({"stage": "walking", "distance": 1.25})
        logged.set()
        await release.wait()
        await action["done"].finalize({"ok": True})
        if not outcome.is_ok():
            raise outcome.to_exception()

    registry = ActionRegistry()
    registry.register(schema.name, schema, slow)

    async def host_handler(action: a11.Action) -> None:
        interaction = Interaction(
            action_calls=[a11.ActionMessage(id="slow-1", name=schema.name)]
        )
        await runner.execute_actions_from_interaction(interaction, action, registry)

    registry.register(
        INTERACT_WITH_LLM_SCHEMA.name, INTERACT_WITH_LLM_SCHEMA, host_handler
    )
    host = registry.make_action(INTERACT_WITH_LLM_SCHEMA.name)
    host.set_header(LlmHeaders.ALLOWED_LLM_ACTIONS.value, schema.name)
    parent_log = host.get_log_node()
    host.run()

    started = await asyncio.wait_for(parent_log.next_chunk(), timeout=1)
    assert started is not None
    assert a11.from_chunk(started) == "started"
    assert started.metadata.get_attribute("a11-child-action") == b"slow_tool"
    assert started.metadata.get_attribute("a11-child-call-id") == b"slow-1"

    await logged.wait()
    chunk = await asyncio.wait_for(parent_log.next_chunk(), timeout=1)
    assert chunk is not None
    assert a11.from_chunk(chunk) == {"stage": "walking", "distance": 1.25}
    assert not host.is_done()

    release.set()
    completion = await asyncio.wait_for(parent_log.next_chunk(), timeout=1)
    assert completion is not None
    status = json.loads(completion.data)
    assert status == outcome.model_dump(mode="json")
    assert not a11._native.is_status_chunk(completion)
    assert a11._native.log_record_from_chunk(completion)["channel"] == "status"
    assert completion.metadata.get_attribute("a11-child-action") == b"slow_tool"
    assert completion.metadata.get_attribute("a11-child-call-id") == b"slow-1"
    await host.wait()


@pytest.mark.asyncio
async def test_log_metadata_is_empty_when_no_tool_narrated_its_run():
    assert runner.ExecutedActions(outputs={}, errors={}).log_metadata() == {}


@pytest.mark.asyncio
async def test_an_output_mapped_to_the_whole_result_is_not_wrapped():
    """`{"port": "$"}` exposes the port value without a one-key wrapper."""
    schema = ActionSchema(
        name="whole_tool",
        outputs={
            "payload": ActionPortSchema(
                "payload", "application/json", unary=True, required=True
            )
        },
        output_to_json_field={"payload": a11.ActionSchema.WHOLE_JSON},
    )

    async def handler(action: a11.Action) -> None:
        await action["payload"].finalize({"total": 7})

    registry = ActionRegistry()
    registry.register(schema.name, schema, handler)
    executed: list[runner.ExecutedActions] = []

    async def host_handler(action: a11.Action) -> None:
        interaction = Interaction(
            action_calls=[a11.ActionMessage(id="call-1", name=schema.name)]
        )
        executed.append(
            await runner.execute_actions_from_interaction(interaction, action, registry)
        )

    registry.register(
        INTERACT_WITH_LLM_SCHEMA.name, INTERACT_WITH_LLM_SCHEMA, host_handler
    )
    host = registry.make_action(INTERACT_WITH_LLM_SCHEMA.name)
    host.set_header(LlmHeaders.ALLOWED_LLM_ACTIONS.value, b"whole_tool")
    host.run()
    await host.wait()

    fragments = executed[0].outputs["call-1"]
    assert decode_action_output_fragments(fragments) == {"total": 7}


@pytest.mark.asyncio
async def test_an_oversized_tool_result_is_not_sent_to_the_model():
    schema = ActionSchema(
        name="large_tool",
        outputs={
            "text": ActionPortSchema("text", "text/plain", unary=True, required=True)
        },
    )

    async def handler(action: a11.Action) -> None:
        await action["text"].finalize("x" * (runner.MAX_MODEL_TOOL_OUTPUT_BYTES + 1))

    registry = ActionRegistry()
    registry.register(schema.name, schema, handler)
    executed: list[runner.ExecutedActions] = []

    async def host_handler(action: a11.Action) -> None:
        interaction = Interaction(
            action_calls=[a11.ActionMessage(id="call-1", name=schema.name)]
        )
        executed.append(
            await runner.execute_actions_from_interaction(interaction, action, registry)
        )

    registry.register(
        INTERACT_WITH_LLM_SCHEMA.name, INTERACT_WITH_LLM_SCHEMA, host_handler
    )
    host = registry.make_action(INTERACT_WITH_LLM_SCHEMA.name)
    host.set_header(LlmHeaders.ALLOWED_LLM_ACTIONS.value, b"large_tool")
    host.run()
    await host.wait()

    assert executed[0].outputs["call-1"] == []
    error = executed[0].errors["call-1"]
    assert error.code == StatusCode.RESOURCE_EXHAUSTED
    assert "narrower query, filter, or Flow projection" in error.message


@pytest.mark.asyncio
@pytest.mark.parametrize(
    "patterns,expected",
    [
        # The caller's own tool is offered; ours is not, nothing allows it.
        (b"caller_tool", ["caller_tool"]),
        # A pattern that matches ours adds it, without the caller having had to
        # describe a schema it does not own.
        (b"caller_tool,echo_.*", ["caller_tool", "echo_tool"]),
        # A tool the caller sent that no pattern matches is dropped.
        (b"echo_.*", ["echo_tool"]),
    ],
)
async def test_collect_tools_adds_the_registered_actions_the_caller_allows(
    patterns: bytes, expected: list[str]
):
    registry = _registry()
    collected: list[list[dict]] = []

    async def host_handler(action: a11.Action) -> None:
        collected.append(await runner.collect_tools(action))

    registry.register(
        INTERACT_WITH_LLM_SCHEMA.name, INTERACT_WITH_LLM_SCHEMA, host_handler
    )
    host = registry.make_action(INTERACT_WITH_LLM_SCHEMA.name)
    host.set_header(LlmHeaders.ALLOWED_LLM_ACTIONS.value, patterns)
    host.run()

    await host["tools"].finalize(
        {
            "name": "caller_tool",
            "description": "A tool the caller serves itself.",
            "input_schema": {"type": "object", "properties": {}},
        }
    )
    await host["interactions"].finalize()
    await host["config"].finalize()
    await host.wait()

    assert [tool["name"] for tool in collected[0]] == expected


@pytest.mark.asyncio
async def test_model_tool_filter_preserves_underlying_execution_permissions():
    registry = _registry()
    collected = []
    results = []

    async def host_handler(action: a11.Action) -> None:
        collected.extend(await runner.collect_tools(action))
        executed = await runner.execute_actions_from_interaction(
            _call("hidden-call", "reachable"), action, registry
        )
        results.extend(executed.outputs["hidden-call"])

    registry.register(
        INTERACT_WITH_LLM_SCHEMA.name, INTERACT_WITH_LLM_SCHEMA, host_handler
    )
    host = registry.make_action(INTERACT_WITH_LLM_SCHEMA.name)
    host.set_header(LlmHeaders.ALLOWED_LLM_ACTIONS, "echo_tool,caller_tool")
    host.set_header(LlmHeaders.MODEL_TOOL_ACTIONS, "caller_tool")
    host.run()
    await host["tools"].finalize(
        {
            "name": "caller_tool",
            "description": "Visible tool",
            "input_schema": {"type": "object", "properties": {}},
        }
    )
    await host["interactions"].finalize()
    await host["config"].finalize()
    await host.wait()
    assert [tool["name"] for tool in collected] == ["caller_tool"]
    assert a11.from_chunk(results[0].get_chunk()) == "reachable"


@pytest.mark.asyncio
async def test_collect_tools_has_a_stable_name_order():
    collected: list[list[dict]] = []

    async def host_handler(action: a11.Action) -> None:
        collected.append(await runner.collect_tools(action))

    registry = a11.ActionRegistry()
    registry.register(
        INTERACT_WITH_LLM_SCHEMA.name, INTERACT_WITH_LLM_SCHEMA, host_handler
    )
    host = registry.make_action(INTERACT_WITH_LLM_SCHEMA.name)
    host.set_header(LlmHeaders.ALLOWED_LLM_ACTIONS.value, b"alpha,middle,zebra")
    host.run()
    for name in ("zebra", "alpha", "middle"):
        await host["tools"].put(
            {
                "name": name,
                "description": name,
                "input_schema": {"type": "object"},
            }
        )
    await host["tools"].finalize()
    await host["interactions"].finalize()
    await host["config"].finalize()
    await host.wait()

    assert [tool["name"] for tool in collected[0]] == [
        "alpha",
        "middle",
        "zebra",
    ]


_QUIET_SCHEMA = ActionSchema(
    name="quiet_tool",
    description="Answers, narrates nothing, and leaves its log port open.",
    outputs={
        "listed": ActionPortSchema(
            "listed", "application/json", typeinfo=dict, required=True
        )
    },
)


@pytest.mark.asyncio
async def test_a_log_port_nobody_closes_is_drained_for_a_bounded_time():
    """The read that used to never return.

    `Action.log`'s contract is that nobody has to drain the log port and nobody
    has to close it. A handler in *this* process closes it by finishing, but a
    peer is under no such obligation -- the browser-tools guide's page left it
    open for every tool that answered without narrating -- and the runner read
    it against the turn's deadline alone. A turn carrying no `x-a11-deadline`
    header has `infinite_future()` for a deadline, so the read of a log that was
    never coming never returned: the tool ran, the page reported its result, and
    the model was never given it. From outside, a turn that stopped after its
    first tool call and never came back.

    Staged as the node itself, because that is the whole of the condition: a log
    port with no writer and no closer.
    """
    import asyncio
    import time

    node = a11.AsyncNode(a11.LocalChunkStore("a-log-nobody-closes"))
    started = time.monotonic()
    text = await asyncio.wait_for(
        runner.user_facing_log(node, runner._drain_timeout(a11.infinite_future())),
        timeout=runner.DRAIN_AFTER_COMPLETION.float_seconds() + 20,
    )
    elapsed = time.monotonic() - started
    # No log, and no exception either: a port that did not end is not a failure
    # of the tool that owned it.
    assert text == ""
    # It waited, and then it stopped waiting. Both halves matter: a read that
    # returned at once would drop a log still in flight.
    assert elapsed >= runner.DRAIN_AFTER_COMPLETION.float_seconds() * 0.5
    assert elapsed < runner.DRAIN_AFTER_COMPLETION.float_seconds() + 10


@pytest.mark.asyncio
async def test_a_call_that_narrated_nothing_still_yields_a_result():
    """The ordinary shape of a read-only tool: it answers and says nothing."""
    import asyncio

    async def quiet(action: a11.Action) -> None:
        await action["listed"].put({"id": 0})
        await action["listed"].close()

    registry = ActionRegistry()
    registry.register(_QUIET_SCHEMA.name, _QUIET_SCHEMA, quiet)

    holder = registry.make_action(_QUIET_SCHEMA.name)
    holder.set_header(LlmHeaders.ALLOWED_LLM_ACTIONS, _QUIET_SCHEMA.name)
    interaction = Interaction(
        action_calls=[a11.ActionMessage(id="c1", name=_QUIET_SCHEMA.name)]
    )

    # Bounded well above the drain window and well below "for ever": the point
    # is that the runner returns on its own.
    executed = await asyncio.wait_for(
        runner.execute_actions_from_interaction(interaction, holder, registry),
        timeout=runner.DRAIN_AFTER_COMPLETION.float_seconds() + 20,
    )

    assert executed.errors == {}
    assert "c1" in executed.outputs
    # Nothing narrated, so there is no log to show -- which is the case that
    # used to hang rather than a case that should fail.
    assert executed.logs == {}


@pytest.mark.asyncio
async def test_the_drain_window_is_bounded_whatever_the_turn_deadline_is():
    """State the bound, because the failure it prevents is a hang.

    A hang has no error message to assert on, so the regression test above can
    only prove that *this* handler finishes. This says why any handler does.
    """
    assert runner.DRAIN_AFTER_COMPLETION < a11.infinite_future() - a11.now()
    assert runner._drain_timeout(a11.infinite_future()) == (
        runner.DRAIN_AFTER_COMPLETION
    )
    # And the turn's deadline is still the ceiling when it is the tighter one.
    soon = a11.now() + a11.Duration.milliseconds(50)
    assert runner._drain_timeout(soon) < runner.DRAIN_AFTER_COMPLETION


@pytest.mark.asyncio
async def test_a_call_the_schema_refuses_is_reported_rather_than_raised():
    """A model that mis-shaped its arguments reads the reason and calls again.

    `add_tool_calls_to_interaction` used to raise, which ended the whole
    conversation on one malformed argument.
    """
    registry = _registry()
    interaction = Interaction(role=Role.ASSISTANT)
    rejected = await add_tool_calls_to_interaction(
        [
            ToolCall(name="echo_tool", id="good", params={"word": "hello"}),
            ToolCall(name="echo_tool", id="stray", params={"words": "hello"}),
            ToolCall(name="no_such_tool", id="absent", params={}),
        ],
        interaction,
        registry,
    )

    assert sorted(rejected) == ["absent", "stray"]
    assert "words" in rejected["stray"].message
    assert [call.id for call in interaction.action_calls] == ["good"]

    executed: list[runner.ExecutedActions] = []

    async def host_handler(action: a11.Action) -> None:
        executed.append(
            await runner.execute_actions_from_interaction(
                interaction, action, registry, rejected=rejected
            )
        )

    registry.register(
        INTERACT_WITH_LLM_SCHEMA.name, INTERACT_WITH_LLM_SCHEMA, host_handler
    )
    host = registry.make_action(INTERACT_WITH_LLM_SCHEMA.name)
    host.set_header(LlmHeaders.ALLOWED_LLM_ACTIONS.value, b"echo_tool")
    host.run()
    await host.wait()
    round_one = executed[0]

    # One result per call the model made, the two rejections among them.
    assert sorted(round_one.outputs) == ["absent", "good", "stray"]
    assert round_one.error_message("good") is None
    assert "words" in (round_one.error_message("stray") or "")
    assert round_one.error_message("absent") is not None


def test_a_round_of_nothing_but_failures_ends_the_conversation_after_five():
    rounds = FailedToolRounds()
    all_failed = runner.ExecutedActions(
        outputs={"call-1": []},
        errors={
            "call-1": Status(
                code=StatusCode.INVALID_ARGUMENT, message="unexpected input"
            )
        },
    )
    one_worked = runner.ExecutedActions(
        outputs={"call-1": [], "call-2": []},
        errors={
            "call-1": Status(
                code=StatusCode.INVALID_ARGUMENT, message="unexpected input"
            )
        },
    )

    assert [rounds.record(all_failed) for _ in range(4)] == [True] * 4
    # A round with one call that worked is a model making progress.
    assert rounds.record(one_worked)
    assert rounds.rounds == 0
    assert [rounds.record(all_failed) for _ in range(4)] == [True] * 4
    with pytest.raises(StatusException) as raised:
        rounds.record(all_failed)
    assert raised.value.status.code == StatusCode.RESOURCE_EXHAUSTED
    assert raised.value.status.details == [{"failed_tool_rounds": 5}]


def test_a_round_with_no_calls_at_all_counts_as_no_failure():
    rounds = FailedToolRounds()
    assert rounds.record(runner.ExecutedActions(outputs={}, errors={}))
    assert rounds.rounds == 0


def test_successful_tool_rounds_end_with_an_explicit_safety_status():
    rounds = FailedToolRounds(total_limit=3)
    worked = runner.ExecutedActions(outputs={"call-1": []}, errors={})

    assert rounds.record(worked)
    assert rounds.record(worked)
    with pytest.raises(StatusException) as raised:
        rounds.record(worked)

    assert raised.value.status.code == StatusCode.RESOURCE_EXHAUSTED
    assert raised.value.status.details == [{"tool_rounds": 3}]


_TYPED_SCHEMA = ActionSchema(
    name="typed_tool",
    description="Take one structured request.",
    inputs={
        "request": ActionPortSchema(
            "request",
            "application/json;type=Ask",
            typeinfo=None,
            unary=True,
            required=True,
        ),
        "note": ActionPortSchema("note", "text/plain", typeinfo=str, unary=True),
    },
    outputs={"done": ActionPortSchema("done", "text/plain", required=True)},
)


@pytest.mark.asyncio
async def test_an_argument_sent_as_a_string_reaches_its_port_as_the_object():
    """A model asked for an object sometimes sends one inside a JSON string.

    Put verbatim it arrived as `text/plain`, and no codec built the port's own
    type out of text: the call failed on a mimetype the model never chose.
    """
    call = ToolCall(
        name="typed_tool",
        id="call-1",
        params={
            "request": '{"question": "how far?"}',
            "note": '{"still": "text"}',
        },
    )
    adapter = ActionCallAdapter.create(call, _TYPED_SCHEMA)
    by_port = {}
    for fragment in await adapter.get_action_inputs():
        if fragment is None:
            continue
        by_port[fragment.id] = fragment.get_chunk()

    structured = by_port["request"]
    assert structured.metadata.mimetype == "application/json"
    assert a11.from_chunk(structured) == {"question": "how far?"}

    # The text port keeps what it was sent, JSON-shaped or not.
    assert by_port["note"].metadata.mimetype == "text/plain"


@pytest.mark.asyncio
async def test_a_string_that_is_not_json_reaches_its_port_unchanged():
    """So the port's own error explains the value, rather than this guessing."""
    call = ToolCall(name="typed_tool", id="call-1", params={"request": "how far?"})
    adapter = ActionCallAdapter.create(call, _TYPED_SCHEMA)
    chunks = [
        fragment.get_chunk()
        for fragment in await adapter.get_action_inputs()
        if fragment is not None
    ]
    assert chunks[0].metadata.mimetype == "text/plain"


@pytest.mark.asyncio
async def test_a_json_array_is_one_value_on_a_unary_port():
    call = ToolCall(
        name="typed_tool",
        id="call-1",
        params={"request": [{"label": "one"}, {"label": "two"}]},
    )
    adapter = ActionCallAdapter.create(call, _TYPED_SCHEMA)
    fragments = [
        fragment
        for fragment in await adapter.get_action_inputs()
        if fragment is not None
    ]

    assert len(fragments) == 1
    assert a11.from_chunk(fragments[0].get_chunk()) == [
        {"label": "one"},
        {"label": "two"},
    ]


@pytest.mark.asyncio
@pytest.mark.parametrize("unary", [False, True])
async def test_empty_array_preserves_port_identity_and_serializes(unary):
    schema = ActionSchema(
        name="empty_array",
        inputs={"items": ActionPortSchema("items", "application/json", unary=unary)},
    )
    adapter = ActionCallAdapter.create(
        ToolCall(name=schema.name, id="call", params={"items": []}), schema
    )
    fragments = await adapter.get_action_inputs()
    assert len(fragments) == 1
    assert fragments[0].id == "items" and not fragments[0].continued
    assert fragments[0].get_chunk().is_null() is not unary
    if unary:
        assert a11.from_chunk(fragments[0].get_chunk()) == []
    interaction = Interaction(role=Role.ASSISTANT, action_inputs={"call": fragments})
    for mimetype in ("application/json", "application/x-msgpack"):
        restored = a11.from_chunk(
            a11.to_chunk(interaction, mimetype), obj_type=Interaction
        )
        assert restored.model_dump() == interaction.model_dump()
