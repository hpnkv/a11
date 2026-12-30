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

"""CLI entrypoint for static SQL checks (`python -m a11.sql.check`)."""

from __future__ import annotations

import argparse
import json
import sys
from collections.abc import Sequence

from a11.sql._checker import check_path, extract_catalogue_shapes


def main(argv: Sequence[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        prog="python -m a11.sql.check",
        description=(
            "Static AST provenance checker and ApprovedCatalogue shape "
            "extractor for A11 Python SQL."
        ),
    )
    parser.add_argument(
        "paths",
        nargs="+",
        help="Python files or directories to inspect.",
    )
    parser.add_argument(
        "--allow-sqlite3",
        action="store_true",
        help="Do not flag direct sqlite3 imports or raw execute() calls.",
    )
    parser.add_argument(
        "--extract-catalogue",
        action="store_true",
        help="Emit extracted TemplateShapes as JSON instead of checking only.",
    )
    args = parser.parse_args(argv)

    diagnostics = []
    for path in args.paths:
        diagnostics.extend(
            check_path(path, check_sqlite3=not args.allow_sqlite3)
        )

    for diag in diagnostics:
        print(diag.format(), file=sys.stderr)

    if args.extract_catalogue:
        shapes = extract_catalogue_shapes(args.paths)
        payload = [
            {
                "id": item.id,
                "path": item.path,
                "line": item.line,
                "col": item.col,
                "static_segments": list(item.shape.static_segments),
                "slot_kinds": [k.name for k in item.shape.slot_kinds],
            }
            for item in shapes
        ]
        print(json.dumps(payload, indent=2))

    return 1 if diagnostics else 0


if __name__ == "__main__":
    raise SystemExit(main())
