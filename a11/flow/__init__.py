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

r"""Compose asynchronous, streaming actions as reusable actions.

Use ``run`` for a local handler and ``call`` for a peer. Steps overlap; data
and explicit ``after`` dependencies determine their order. Every output is
read, including outputs that the composition does not expose.

```a11flow
flow answer {
  in question: string required
  out text: string
  work = run search(query: question) timeout 30s
  work.results | collect | map std::join(it, "\\n") -> text
}
```

Initialize values with ``x = expression`` or ``T x = expression``. Initializers
run once when their scope activates and dependencies are ready. Reassignment
uses source order; child scopes publish updates when they complete. Conflicting
updates in parallel loop passes are rejected. Capability and port names retain
their own categories and cannot be reassigned as ordinary values.

``take stream`` consumes the next item. Successive reads consume successive
items in source order, and EOF fails. ``try take stream`` returns an option with
``has_value`` and, when present, ``value``. Null items remain distinct from EOF;
upstream failures propagate. Destructuring reads its RHS once.
``T settings = try take options or T{}`` unwraps a present option and evaluates
the fallback only on absence. Present null, false, zero and empty values stay
present. Stored options support the same lazy ``or`` default.

Put loop postconditions after the closing brace:

```a11flow
flow forward {
  in words: string stream
  out result: string stream
  for word in words {
    word -> result
  } until word == "stop"
}
```

The stopping pass finishes before the condition is tested. ``close node`` ends
an owned node normally; ``wait subject`` observes completion. ``cancel`` stops
an action and ``abort`` ends a node with an error. ``try`` makes an operation's
failure available through its status.

``timeout`` accepts a positive ``std::duration`` expression.
``deadline`` accepts
an absolute ``std::time`` expression, evaluated eagerly once per scope
activation. ``deadline std::now() + 30s after prepared`` evaluates the entire
expression after ``prepared`` finishes. Parentheses around the expression do
not change this. Both words are contextual and may name variables.

Use ``::`` for module and type qualification, and ``.`` for runtime fields and
ports. Modules are declared with ``mod name { ... }``; ``declare mod`` contains
contracts and complete struct definitions. Modules and their members are
private by default; ``exported`` exposes a declaration and
``export symbol [as alias]`` exposes an accessible existing symbol.

``import "path/library.flow"`` binds ``library``; ``as alias`` selects another
name. ``from library import member`` and ``from library import *`` bind public
members in the current module or flow. The implicit reserved ``std`` module
needs no file import. Standard functions and nonprimitive types are lowercase
and qualified, such as ``std::now`` and ``std::duration``. Primitive names
``int``, ``int``, ``bool``, ``number``, ``string``, ``bytes``, ``object`` and
``null`` are available directly, together with their conversions. ``object[V]``
is a string-keyed homogeneous object; bare ``object`` has heterogeneous values.

Filesystem imports require explicit ``source_roots``. The default permits no
filesystem imports; supplied in-memory modules remain available. Compilation
uses host-configurable byte, token, nesting, import, work and time limits.

The lexer, parser, resolver, tooling and runtime live in ``cpp/a11/flow``.
Python, command-line tools and editors use that native implementation.
"""

from __future__ import annotations

import os
from collections.abc import Mapping, Sequence
from typing import Any

from a11._native import flow as _flow
from a11.flow.diagnostics import FlowSyntaxError
from a11.flow.plan import TYPE_NAMES, FlowPlan, Program, compile_source
from a11._native.flow import (
    CompilationLimits,
    Expression,
    Statement,
    CallOptions,
    Type,
    StructBuilder,
    FlowBuilder,
    ModuleDocument,
    DocumentSymbolHandle,
    SourceEdit,
    DocumentChange,
    ModuleGraphChange,
)
from a11.flow.runtime import invoke

#: Every function an expression may call, read from the language's own table.
BUILTINS: frozenset[str] = frozenset(_flow.vocabulary()["builtins"])

#: Every pipeline stage, and what each one takes after its name: ``"none"``,
#: ``"number"``, ``"expr"``, ``"string"``, ``"string?"`` or ``"stream"``.
STAGES: dict[str, str] = _flow.stages()

#: The names `fail` accepts, in the case they are canonically spelled in.
FAIL_CODES: tuple[str, ...] = tuple(
    sorted(code.upper() for code in _flow.vocabulary()["status_codes"])
)

#: A compact language reference for models that write flows. Action schemas
#: provide the remaining information needed to compose available actions.
REFERENCE = """A11 Flow composes streaming actions into actions.
Text uses '...' or "..."; bytes use b'...' or b"...". Triple quotes of
either kind hold line breaks. Prefix r keeps backslashes literal; br and rb
combine both modifiers. Escapes include \\0, \\a, \\b, \\e, \\f, \\n, \\r,
\\t, \\v, quotes, backslashes, octal, \\xHH, \\uHHHH, \\UHHHHHHHH, and
\\u{H...}. Text must decode to valid UTF-8; byte literals require ASCII
source and can hold arbitrary escaped octets. Other escapes yield the
following character. std::escape writes a literal body; std::unescape
returns text and std::unescape_bytes returns bytes.
Keywords are lower or UPPER
case. Statements overlap; data and after dependencies determine execution.

flow NAME [exported] {
  in input: string [stream] [required]
  out output: string [stream]
  job = run local_action(input: input) timeout 30s
  job.output | map std::upper(it) -> output
}
call invokes a peer; run invokes a local handler. All outputs are read.
An argument can omit `: source` when its port and source share a name:
run local_action(input) means run local_action(input: input). Arguments may
appear in any order or mix shorthand with explicit port: expression values.
A shorthand argument is one name. Write input: input | stage to feed a
pipeline; standard functions also accept pipelines as arguments.

x = expression or T x = expression initializes once per scope, eagerly.
const [T] kName = expression captures one scalar value when reached; the
binding and its Flow-owned list/record contents cannot be reassigned. At module
scope, const [T] kName [exported] = value requires a closed expression of
literals, lists, records, and other module constants. kThisLetterCase is a
naming convention, not a requirement. Module constants may be imported and
used in static defaults, patterns, enumerations, and bounds.
Reassignment follows source order, including child-scope updates. Parallel
conflicting updates are rejected. Names and destructuring patterns are lvalues.
x = take source consumes one successive item; EOF fails.
x = try take source returns {has_value: bool, value: T when present}.
Errors fail.
A real null item has has_value=true. Prefer if item = try take source { ... }.
if item = option evaluates once and binds its payload in the success branch.
EOF is absence; false-like payloads remain present. The name must be fresh.
Explicit option.has_value and option.value access remains available.
T settings = try take options or T{} unwraps the option or lazily evaluates T{}.
Stored std::option[T] values support the same or default. Presence, including
null, false, zero and empty payloads, skips the fallback. Errors propagate.
value?.field and value?[key] return an option. Missing fields or indices are
absent; a present null remains present. Safe projections chain through options.
An object field whose value is an absent option is omitted; a present option
contributes its payload, including null, false, zero and empty values.
Use | present to remove absent options from a stream and emit present payloads.
With ordinary values, or keeps its truthiness-based short-circuit behavior.
Read the RHS of destructuring only once.

for item in source [parallel N] { body }
  [until EXPR | while EXPR] [after subject]
A bare list literal, for x in [a, b, c] { ... }, iterates its elements once,
one level deep. Empty literals make no passes. Other sources keep their stream
values: use | flatten for named lists or list-valued pipelines.
parallel accepts an integer expression, e.g. parallel workers or
parallel (workers + 1), evaluated once per loop or stage activation. Dynamic
counts must be positive signed 32-bit integers and retain parallel safety
restrictions on loop updates and trailing conditions.
repeat [state = INITIAL] [max N] {
  body
  state <- NEXT
} [until EXPR | while EXPR]
Postconditions run after the entire pass, in that pass's scope. Postconditions
require sequential loops. A repeat needs a condition or an explicit bound.

a -> b -> out associates right and forwards b, then a. A transfer returns a
continuation sink: alias it without repeating work; attach streams on its right.
Independent attachments interleave after the prefix; wait/status include all
attached writers. Virtual sinks and serial chain flattening are enabled
by default.
A terminal comma list broadcasts. Group ambiguous combinations explicitly.

node() creates a node. close NODE ends it normally; abort NODE [CODE [MESSAGE]]
ends it with an error. wait SUBJECT observes completion; status SUBJECT is its
status. cancel ACTION cancels an action. fail [CODE [MESSAGE]] fails the scope.
try run/call or try { body } exposes a failure through the operation's status.
wait first of a, b chooses a completion; wait all of a, b waits for every one.
Bare wait all is a scope-local execution barrier: work directly induced by
preceding statements must complete successfully before any following statement
activates. This includes initializers, arguments, eager deadlines, owned calls,
feeds, reads activated before the barrier, automatic drains of unused call
outputs, and child scopes. A partial
read such as ``take`` does not exhaust its stream. Work within a phase remains
concurrent. Barriers inside branches, blocks, and loop passes affect only that
scope or pass. A stream may first be read on either side of a barrier, and
different outputs of one call may be read in different phases. Independent
readers of the same stream must stay in one phase; successive value reads
through one shared cursor may cross a barrier. Stream aliases do not read or
exhaust streams.
Bare wait all accepts no modifiers or value binding. wait all of a, b remains
an explicit-subject wait and does not gate following statements.
after a, b { body } gates a scope. Bound blocks and loops expose completion.

Call and wait modifiers: timeout DURATION_EXPRESSION, deadline TIME_EXPRESSION,
after SUBJECTS. Deadlines evaluate once eagerly; an after clause delays the
whole expression. deadline std::now() + 30s after action and the parenthesized
form have identical meaning. timeout timeout and deadline deadline are valid
when the names hold the corresponding values. The earlier bound applies when
both modifiers are present. Expiry is DEADLINE_EXCEEDED.
Other call modifiers: via MAP, tee, id EXPR, id-into DEST,
with "header": EXPR,
forward headers "name". Local nodes stay off the wire.
`id job` reads a run/call's action ID when it starts, without waiting for
completion. `id-into DEST` forwards that ID once to a writable destination.

source | stage -> destination [, destination]; -> _ discards results.
source | run flow_name(config: value) | call module::flow_name() composes
whole-stream invocations. After supplied arguments, exactly one input must
remain (optional inputs count too), and exactly one output must be declared.
run flow_name(input: source) | stage -> destination starts a pipeline when
every input is supplied (including optional inputs) and one output is declared.
run flow_name(input: source) -> destination forwards that output directly.
An unread pipeline does not start its invocations; use -> _ to execute and
discard the output. Bare run/call statements still execute when unused.
Unary inputs validate zero/one or exactly one item according to required.
Declare/import external interfaces before using them as stages. Calls retain
ordinary dispatch, modifiers, draining, failure, and cleanup semantics.
try run/call tolerates the invocation, not failures reading its output;
use a try block for the whole pipeline, or combine a try invocation with a
try pipe to tolerate transfer errors too. No item is dropped.

Stages include map EXPR, where EXPR, first N, drop N, collect, flatten, present,
scan INITIAL as state, EXPR, fold INITIAL as state, EXPR, sum, count,
take while EXPR, take until EXPR, as TYPE, json, packb, timeout DURATION.
`try STAGE failures into DEST` routes a tolerated failure as a record with
status fields, its original value in `it`, and a zero-based `seq` at that
stage. Casting or binding it to `std::status` keeps only status fields.
Use ``node | read_with {max_ref_depth: 2, max_ref_breadth: 3}`` to open an
independent reader with explicit options. ``view: "fragments"`` exposes raw
fragments; the default value view follows node references. The stage must come
first, directly after a node or port. ``source | ref -> destination`` writes a
reference to the source node, and ``ref(source, for: destination, offset: 1,
length: 2)`` produces a reference value. Reference windows count fragments.
first, last, drop, truncate, batch, window and chunk accept scalar integer
expressions as their counts, including fields and grouped calculations. Counts
evaluate once per pipeline activation, outside it.
context PREDICATE before N after M emits excerpts with N preceding items.
Matches within the M trailing items reset that count and extend the excerpt.
Normal EOF flushes shorter lists; upstream failures propagate. Counts evaluate
once outside it and must be nonnegative signed 32-bit integers. Optional
numbered [base EXPR] returns {index, value} items, counting every source item
from base (default 1). Base evaluates once and must be an integer; overflow
fails. Storage holds N preceding items plus the active excerpt, which can grow
with chained matches; bound endless sources upstream. Parallel and unordered
are unsupported.
Prefer context for file/tool matches (tests, web, external systems). Feed
original lines/items per source, keep neighborhoods small, cap groups with first
and joined excerpts with truncate. Filtering first loses neighboring evidence.
Spaces and indentation between tokens do not change meaning. Newlines inside
expression groups are whitespace. Incomplete constructs continue across lines;
optional arguments and tails continue when the next syntax belongs to them.
After a complete statement, a following complete statement keeps its boundary.
Use grouping to attach an expression that also reads as a separate statement.
Adjacent string literals concatenate; declaration descriptions retain their
ownership. The formatter targets 80 columns and orders declaration modifiers.
Equivalent whitespace formats alike. Groups stay compact when they fit or
expand with indented contents and dedented closing delimiters; trailing commas
request expanded item lists. Module bodies have no extra indentation. Long
ordinary strings split at spaces or character boundaries, preserving values and
escapes. Triple-quoted strings and comments remain intact.
Prefer list[T] and list(value). list is a prelude alias of std::list; neither
form requires an import. The qualified spelling remains valid.
Stages stay unqualified. Functions are qualified: std::len, std::upper,
std::casefold, std::join, std::match, std::matches, std::matches_pattern,
std::strformat, std::now, std::duration, std::time.
Regex literals use /.../ with optional i, m and s flags and RE2 syntax.
Named captures use (?<name>...). std::match returns the first match;
std::matches returns a list of nonoverlapping matches. A match stage emits
one result per input value; match all emits every result. An optional offset
name wraps each capture as {value: captured, NAME: character_offset}.
std::split(text, /separator/) and std::replace(text, /pattern/, replacement)
accept regex literals; quoted separators and search strings remain literal.
Regex replacements support $1, ${name}, and $$ for a literal dollar sign.
std::matches_pattern(text, /pattern/) returns a boolean. A quoted "\\W+"
is not a regex literal. Use and, or, not rather than &&, ||, !.
std::casefold(text) applies Unicode 17.0 default full case folding for
case-insensitive comparison: std::casefold("Straße") is "strasse". It requires
valid UTF-8; it neither normalizes Unicode nor applies locale-specific rules.
std::lower and std::upper change ASCII letters only.
from std import now makes now() available without a prefix.
std::parse_time(text) and std::parse_duration(text) fail on invalid text;
std::time(text) and std::duration(text) retain permissive conversions.

mod name [exported] { declarations }
declare mod name [exported] { contracts, declared modules, full structs }
declare flow company::search::find { interface }
struct Row [exported] {
  name: string required
  count: int
}
import "path/library.flow" [as alias] loads a module; default name is library.
from library import member [as alias], other; from library import *.
export library::member [as alias] publishes an accessible existing symbol.
Modules cannot be created inside flows or structs. std is reserved.
:: qualifies static modules/types; . projects runtime fields/ports.
?. and ?[] project optional fields and indexed items.
Host type source a11::sdk::Interaction retains wire tag a11.sdk.Interaction.

Primitive prelude: int/integer (strict i64), i8/i16/i32/i64/i128,
u8/u16/u32/u64/u128, f32/f64, bool, permissive number, string, bytes,
object, null;
literals true, false, null. Exposed types expose their conversions too.
Other standard types: std::status, std::time, std::duration, std::list[T],
std::option[T], std::stream[T]. object[V] has string keys and one value type;
bare object is heterogeneous. Typed initialization uses existing coercions and
checks the target invariant. Initializers may not be omitted.
Strict integer conversions require a whole value in range; signed and unsigned
arithmetic checks overflow. Strict floats are finite and f32 rounds explicitly.
Floating literals accept scientific notation such as 1e3 and 2.5E-2.
Use decimal text with i128/u128 constructors beyond literal i64 range.
Compatible numeric families support +, -, *, / and integer %. Integer division
requires an exact quotient. std::floor, std::ceil and std::round preserve
numeric width; std::round sends halfway values away from zero.
Time +/- duration and duration +/- duration work;
durations support unary minus. std::infinite_future(),
std::infinite_past(), std::infinite_duration(), and std::zero_duration()
construct temporal boundary values.
Durations multiply by numeric scalars in either order. Overflow, underflow,
and an infinite duration multiplied by zero fail.
std::nanoseconds(x), std::microseconds(x), std::milliseconds(x),
std::seconds(x), std::minutes(x), and std::hours(x) construct durations from
numbers. Given a duration, each returns its integral count in that unit,
truncated toward zero. Use std::parse_time(text) and
std::parse_duration(text) to parse temporal text explicitly; direct temporal
casts reject text. Declared temporal ports can decode their wire text values.
Conversion, arithmetic, and duration-construction failures propagate as Flow
statuses; `try` stages and blocks can handle them.

File imports require explicitly approved source_roots; none means filesystem
imports are disallowed. Explicit in-memory modules remain available. Parsing
and compilation have configurable depth, size, work and time limits.
"""


#: The conventional extension for a file of flows.
EXTENSION = ".flow"


def loads(
    source: str,
    source_name: str = "",
    *,
    modules: dict[str, str] | None = None,
    source_roots: list[str] | None = None,
    limits: CompilationLimits | None = None,
    single_item_slots: bool = True,
) -> Program:
    """Compile Flow source into a [Program][a11.flow.plan.Program].

    An anonymous ``flow { ... }`` is available as ``program.entry``. Pass that
    FlowPlan to [runtime.start][a11.flow.runtime.start] for live ports, or use
    [run_program][a11.flow.run_program] for CLI-style execution.

    Args:
        source: The text of one or more ``flow`` declarations.
        source_name: A name for error messages, usually a file path.

    Raises:
        FlowSyntaxError: On any problem, with the line and column it was at.
    """
    return compile_source(
        source,
        source_name,
        modules=modules,
        source_roots=source_roots,
        limits=limits,
        single_item_slots=single_item_slots,
    )


def load(
    path: str | os.PathLike[str],
    *,
    source_roots: list[str] | None = None,
    limits: CompilationLimits | None = None,
    single_item_slots: bool = True,
) -> Program:
    """Compile a ``.flow`` file."""
    with open(path, encoding="utf-8") as handle:
        return compile_source(
            handle.read(),
            os.path.abspath(path),
            source_roots=source_roots,
            limits=limits,
            single_item_slots=single_item_slots,
        )


def register(source: str, registry: Any, source_name: str = "") -> Program:
    """Compile Flow source and register its root implementations as actions.

    The one call a service needs to accept a composition from outside and
    make it runnable: after this the flows are in the registry, and a session
    dispatches them like any other action.
    """
    return loads(source, source_name).register_all(registry)


def run_program(
    source: str,
    source_name: str = "",
    *,
    arguments: Sequence[str] | None = None,
    roots: Sequence[str] | None = None,
    allow_write: bool = False,
    allow_run: bool = False,
    allow_net: bool = False,
    allow_local_net: bool = False,
    allow_env: Sequence[str] | None = None,
    unrestricted: bool = False,
    timeout_seconds: float | None = None,
    standard_streams: bool = True,
    registry: Any = None,
    session: Any = None,
    dispatch_stream: Any = None,
    source_roots: Sequence[str] | None = None,
    limits: CompilationLimits | None = None,
    single_item_slots: bool = True,
    frame_cache_bytes: int = 256 * 1024,
    frame_budget_bytes: int | None = None,
) -> dict[str, Any]:
    """Run a Flow program's entry flow — the `flow { ... }` with no name.

    This calls the `a11-flow-run` interpreter in process. Pass a registry to
    expose actions from the host process:

    ```python
    from a11 import flow
    from a11.actions import ActionRegistry
    from a11.sdk import llm_tools

    registry = ActionRegistry()
    llm_tools.register(registry)
    flow.run_program(
        source,
        "summarise.flow",
        registry=registry,
        arguments=["summarise.flow", "notes.txt"],
    )
    ```

    A name already in `registry` is never replaced by the standard library's: a
    host that registered its own `read_file` meant its own `read_file`.

    !!! important "Run off-loop for async action handlers"

        This runs the program to completion, so it blocks the thread it is
        called on. A Python action handler written `async def` has to be driven
        by an asyncio loop — and if that loop is on *this* thread, it cannot run
        while this call is blocking it, and the program waits forever on its own
        handler. So call it in a thread:

        ```python
        outcome = await asyncio.to_thread(
            flow.run_program, source, "program.flow", registry=registry
        )
        ```

        A program that only uses the standard library needs none of this: those
        actions are native and take no GIL.

    Args:
        source: The program's text.
        source_name: What diagnostics should call it, usually the path.
        arguments: The program's `argv`. By convention `arguments[0]` is the
            file, as a C program's is, so what a user passed starts at index 1.
        roots: Directories the program may reach. Defaults to the working
            directory.
        allow_write: Whether it may write, inside those roots.
        allow_run: Whether it may run programs, confined by the kernel where
            the platform can.
        allow_net: Whether it may reach the network. Loopback, private and
            link-local addresses stay refused unless `allow_local_net`.
        allow_local_net: Also allow loopback, private, and link-local
            addresses (e.g. cloud metadata services).
        allow_env: Environment variables it may read.
        unrestricted: No filesystem sandbox. Use only with trusted source.
        timeout_seconds: A bound on the whole run, applied as the deadline
            header every standard-library action honours.
        standard_streams: Whether to bind this process's stdin/stdout/stderr.
            Clear it in a host with no useful standard input. A read then fails
            instead of waiting indefinitely.
        registry: An [ActionRegistry][a11.actions.ActionRegistry] whose actions
            the program may call. One is made when omitted.

        frame_cache_bytes: Cached frame capacity per runner; zero disables
            reuse.
        frame_budget_bytes: Reserved frame capacity across local Flow calls.
            Excludes payloads, fiber stacks, and ordinary containers.

    Returns:
        `{"exit_code": int, "diagnostics": [...]}` — the code the program put on
        an `out exit_code: int` port (or 0), and whatever the compiler said
        that was not an error.

    Raises:
        Exception: When the source will not compile, declares no entry flow, or
            the program itself failed. What the flow failed with is the message.
    """
    return _flow.run_program(
        source,
        source_name,
        arguments=list(arguments or ()),
        roots=list(roots or ()),
        allow_write=allow_write,
        allow_run=allow_run,
        allow_net=allow_net,
        allow_local_net=allow_local_net,
        allow_env=list(allow_env or ()),
        unrestricted=unrestricted,
        timeout_seconds=timeout_seconds,
        standard_streams=standard_streams,
        registry=registry,
        session=session,
        dispatch_stream=dispatch_stream,
        source_roots=list(source_roots or []),
        limits=limits or CompilationLimits(),
        single_item_slots=single_item_slots,
        frame_cache_bytes=frame_cache_bytes,
        frame_budget_bytes=frame_budget_bytes,
    )


def register_standard_actions(
    registry: Any,
    roots: Sequence[str],
    *,
    allow_write: bool = False,
    allow_run: bool = False,
    require_sandbox: bool = True,
    inherit_environment: bool = False,
    max_seconds: int = 600,
    current_directory: str = ".",
    unrestricted: bool = False,
) -> None:
    """Register native filesystem and process actions with a fixed policy.

    ``spawn_process`` uses Landlock on Linux and Seatbelt on macOS. With
    ``require_sandbox=True``, registration succeeds but a process call refuses
    to start on a host where the kernel confinement is unavailable.
    Relative filesystem paths resolve against ``current_directory``.
    ``unrestricted=True`` disables filesystem containment and the kernel
    sandbox. Write/process permissions and resource limits still apply.
    """
    _flow.register_standard_actions(
        registry,
        list(roots),
        allow_write=allow_write,
        allow_run=allow_run,
        require_sandbox=require_sandbox,
        inherit_environment=inherit_environment,
        max_seconds=max_seconds,
        current_directory=current_directory,
        unrestricted=unrestricted,
    )


def check_program(source: str, source_name: str = "") -> str:
    """What a program's entry flow is, compiling it and running nothing.

    Raises if the source will not compile or declares no `flow { ... }`.
    """
    return _flow.check_program(source, source_name)


def request(payload: Mapping[str, Any]) -> dict[str, Any]:
    """Ask the language one question about one document.

    The Python adapter over the one service every Flow frontend is a frontend
    of — the same `{"method": .., "source": ..}` request `a11-flow serve` and
    `a11 flow serve` answer, and the same envelope back. A capability added
    there is available here without anything being added here.

    ```python
    from a11 import flow

    problems = flow.request({"method": "check", "source": "flow t { }"})
    schema = flow.request(
        {"method": "schema", "source": src, "struct": "Source"}
    )
    ```
    """
    return _flow.request(dict(payload))


__all__ = [
    "BUILTINS",
    "EXTENSION",
    "FAIL_CODES",
    "Expression",
    "Statement",
    "CallOptions",
    "Type",
    "StructBuilder",
    "FlowBuilder",
    "ModuleDocument",
    "DocumentSymbolHandle",
    "SourceEdit",
    "DocumentChange",
    "ModuleGraphChange",
    "FlowPlan",
    "FlowSyntaxError",
    "Program",
    "REFERENCE",
    "STAGES",
    "TYPE_NAMES",
    "compile_source",
    "invoke",
    "load",
    "loads",
    "register",
    "register_standard_actions",
    "check_program",
    "request",
    "run_program",
]
