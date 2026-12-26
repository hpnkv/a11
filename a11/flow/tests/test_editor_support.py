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

"""Ensure editors obtain Flow language knowledge from the native tooling.

``a11 flow syntax`` generates the Sublime Text and VS Code grammars.
Dynamic editor features query ``a11-flow``.
"""

import json
import pathlib

import pytest

ROOT = pathlib.Path(__file__).parents[3]

SUBLIME = ROOT / "editors" / "sublime-text" / "A11 Flow.sublime-syntax"

PYGMENTS = ROOT / "editors" / "pygments" / "a11flow_lexer.py"


def test_invalid_byte_escapes_reach_editor_and_strict_compiler():
    """An invalid decoded string uses the same diagnostic at both entry points."""
    from a11 import flow
    from a11._native import flow as native_flow
    from a11.flow.diagnostics import FlowSyntaxError

    source = r'flow main { out value: string; "\xFF" -> value }'
    checked = native_flow.check(source)
    assert any(
        item["code"] == "flow.syntax.invalid-unicode-string"
        for item in checked["diagnostics"]
    )
    with pytest.raises(FlowSyntaxError, match="valid UTF-8"):
        flow.loads(source)


def test_the_sublime_syntax_is_what_the_language_generates():
    """Keep the checked-in static grammar synchronized with its generator."""
    from a11._native import flow as native_flow

    if not SUBLIME.is_file():
        pytest.skip(f"{SUBLIME.name} is not in this checkout")
    generated = native_flow.syntax("sublime")
    assert generated["path"] == "editors/sublime-text/A11 Flow.sublime-syntax"
    assert SUBLIME.read_text(encoding="utf-8") == generated["text"], (
        "the Sublime syntax is out of date -- run"
        " `a11 flow syntax --target sublime --generate`"
    )


def test_the_pygments_lexer_is_what_the_language_generates():
    """The same check for the lexer that colours the documentation.

    In prose, an unknown Flow word looks like ordinary text rather than an
    error, so the generated-file comparison detects stale highlighting rules.
    """
    from a11._native import flow as native_flow

    if not PYGMENTS.is_file():
        pytest.skip(f"{PYGMENTS.name} is not in this checkout")
    generated = native_flow.syntax("pygments")
    assert generated["path"] == "editors/pygments/a11flow_lexer.py"
    assert PYGMENTS.read_text(encoding="utf-8") == generated["text"], (
        "the Pygments lexer is out of date -- run"
        " `a11 flow syntax --target pygments --generate`"
    )


def test_the_pygments_lexer_colours_every_flow_in_the_repository():
    """It is a static grammar, so this is what says it still reads the language.

    The staleness check above compares it with what the generator writes; this
    runs it. A rule that stopped matching -- a state that no longer pops, a
    pattern the language outgrew -- leaves `Error` tokens behind, and every
    ``.flow`` file in the checkout is the corpus that finds them.
    """
    pytest.importorskip("pygments")
    if not PYGMENTS.is_file():
        pytest.skip(f"{PYGMENTS.name} is not in this checkout")

    import importlib.util

    from pygments.token import Error

    spec = importlib.util.spec_from_file_location("a11flow_lexer", PYGMENTS)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    lexer = module.A11FlowLexer()

    flows = [
        path
        for path in ROOT.glob("**/*.flow")
        if "build" not in path.parts and ".venv" not in path.parts
    ]
    assert flows, "no .flow files to read"
    for path in flows:
        source = path.read_text(encoding="utf-8")
        unknown = [
            text for kind, text in lexer.get_tokens(source) if kind is Error
        ]
        assert not unknown, f"{path.name}: the lexer chokes on {unknown[:5]}"


def test_the_generated_syntax_says_it_is_generated():
    """Generated syntax files identify themselves as generated."""
    for generated in (SUBLIME, PYGMENTS):
        if not generated.is_file():
            pytest.skip(f"{generated.name} is not in this checkout")
        assert "GENERATED FILE" in generated.read_text(encoding="utf-8")
    text = SUBLIME.read_text(encoding="utf-8")
    assert "file_extensions: [flow]" in text
    assert list((ROOT / "examples" / "003-flow-dsl").glob("*.flow"))


@pytest.mark.parametrize("target", ["vscode", "vscode-injection"])
def test_vscode_registers_the_generated_grammar(target):
    """Both VS Code grammars come from the native Flow vocabulary."""
    from a11._native import flow as native_flow

    manifest = ROOT / "vscode-plugin" / "package.json"
    generated = native_flow.syntax(target)
    path = ROOT / generated["path"]
    if not manifest.is_file() and not path.is_file():
        pytest.skip("VS Code editor resources are missing from this checkout")
    text = path.read_text(encoding="utf-8")
    assert text == generated["text"]
    scope = json.loads(text)["scopeName"]
    package = json.loads(manifest.read_text(encoding="utf-8"))
    assert any(
        grammar["scopeName"] == scope
        and grammar["path"] == f"./syntaxes/{path.name}"
        for grammar in package["contributes"]["grammars"]
    )


def test_python_keeps_no_language_implementation_of_its_own():
    """Keep ``a11.flow`` as glue over ``a11._native.flow``."""
    package = ROOT / "a11" / "flow"
    for gone in ("lexer.py", "parser.py", "syntax.py", "values.py"):
        assert not (package / gone).exists(), f"a11/flow/{gone} is back"
    for gone in (
        "test_native_parity.py",
        "test_parser_parity.py",
        "test_resolve_parity.py",
    ):
        assert not (
            package / "tests" / gone
        ).exists(), (
            f"{gone} is back, which means a second implementation is too"
        )
    for module in ("plan.py", "runtime.py"):
        text = (package / module).read_text(encoding="utf-8")
        assert "_native" in text, f"a11/flow/{module} stopped asking natively"


def test_generated_pygments_wait_modes_and_take_expressions():
    """Static highlighting colours wait modes and expression take."""
    pytest.importorskip("pygments")
    import importlib.util

    from pygments.token import Keyword

    spec = importlib.util.spec_from_file_location(
        "a11flow_wait_lexer", PYGMENTS
    )
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    tokens = list(
        module.A11FlowLexer().get_tokens(
            "flow main {\n  string x = take rows\n  wait all\n  wait first of"
            " a, b\n}\n"
        )
    )
    for word in ("take", "wait", "all", "first"):
        matching = [kind for kind, text in tokens if text == word]
        assert matching and all(kind in Keyword for kind in matching), word
