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

"""Literal program arguments use the same CLI grammar across Python versions."""

import argparse

import pytest

from a11.cli.app import Command, build_parser


async def _run(args: argparse.Namespace) -> int:
    return 0


def _configure(parser: argparse.ArgumentParser) -> None:
    parser.add_argument("file")
    parser.add_argument("--root")
    parser.add_argument("arguments", nargs="*")
    parser.set_defaults(_literal_arguments="arguments")


@pytest.mark.parametrize(
    "literal", [("word",), ("--root", "other"), ("--", ""), ("雪", "-x", "")]
)
def test_literal_arguments_follow_options(literal):
    parser = build_parser(
        [Command("program", "Run a program", _run, _configure)]
    )
    args = parser.parse_args(
        ["program", "file.flow", "--root", "workspace", "--", *literal]
    )
    assert args.file == "file.flow"
    assert args.root == "workspace"
    assert args.arguments == list(literal)


def test_unknown_option_before_separator_is_rejected():
    parser = build_parser(
        [Command("program", "Run a program", _run, _configure)]
    )
    with pytest.raises(SystemExit) as error:
        parser.parse_args(
            ["program", "file.flow", "--unknown", "--", "literal"]
        )
    assert error.value.code == 2
