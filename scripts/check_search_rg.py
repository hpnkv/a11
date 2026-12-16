#!/usr/bin/env python3
"""Compare native search offsets with ripgrep on shared matching semantics."""

import argparse
import json
from pathlib import Path
import random
import subprocess
import tempfile


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", type=Path)
    args = parser.parse_args()
    randomizer = random.Random(991)
    with tempfile.TemporaryDirectory(prefix="a11-rg-") as temporary:
        root = Path(temporary)
        for index in range(25):
            target = root / ("sub" if index % 2 else "") / f"file{index}.txt"
            target.parent.mkdir(exist_ok=True)
            target.write_text(
                "".join(
                    randomizer.choice(
                        [
                            "alpha beta needle needle\n",
                            "HELLO hello\n",
                            "ab a abab\n",
                            " - a-b - \n",
                            "écho αβ needle\n",
                            "last record\r\n",
                            "\n",
                        ]
                    )
                    for _ in range(100)
                ),
                encoding="utf-8",
            )
        checked = 0
        for pattern, flags in [
            ("needle", ["--literal"]),
            ("absent-pattern", ["--literal"]),
            ("hello", ["--literal", "--ignore-case"]),
            ("a|ab", ["--word"]),
            ("-", ["--word"]),
            ("^alpha.*needle$", []),
            ("[a-z]+", []),
            ("écho", ["--literal"]),
            ("(alpha|beta)", []),
        ]:
            for workers in [0, 3]:
                native = subprocess.run(
                    [
                        str(args.binary.resolve()),
                        "--offsets",
                        "--hidden",
                        "--no-ignore",
                        "--text",
                        *flags,
                        "--workers",
                        str(workers),
                        pattern,
                        str(root),
                    ],
                    check=True,
                    text=True,
                    capture_output=True,
                )
                actual = []
                for row in native.stdout.splitlines():
                    path, offset, length, line = row.split("\t")
                    actual.append((path, int(offset), int(length), int(line)))
                rg_flags = []
                if "--literal" in flags:
                    rg_flags.append("--fixed-strings")
                if "--ignore-case" in flags:
                    rg_flags.append("--ignore-case")
                if "--word" in flags:
                    rg_flags.append("--word-regexp")
                reference = subprocess.run(
                    [
                        "rg",
                        "--json",
                        "--no-config",
                        "--no-ignore",
                        "--hidden",
                        "--text",
                        *rg_flags,
                        "--",
                        pattern,
                        str(root),
                    ],
                    text=True,
                    capture_output=True,
                )
                if reference.returncode not in [0, 1]:
                    raise RuntimeError(reference.stderr)
                expected = []
                for row in reference.stdout.splitlines():
                    event = json.loads(row)
                    if event["type"] != "match":
                        continue
                    data = event["data"]
                    path = (
                        Path(data["path"]["text"]).relative_to(root).as_posix()
                    )
                    for match in data["submatches"]:
                        expected.append(
                            (
                                path,
                                data["absolute_offset"] + match["start"],
                                match["end"] - match["start"],
                                data["line_number"],
                            )
                        )
                assert sorted(actual) == sorted(expected), (
                    pattern,
                    workers,
                    actual[:5],
                    expected[:5],
                )
                checked += 1
        print(f"{checked} native/ripgrep comparisons passed")


if __name__ == "__main__":
    main()
