"""Correlate native wait samples with tracerpt XML ReadyThread events."""

from __future__ import annotations

import argparse
import bisect
import calendar
import collections
import datetime
import json
import pathlib
import xml.etree.ElementTree as ET

_EVENT = "http://schemas.microsoft.com/win/2004/08/events/event"
_TRACE = "http://schemas.microsoft.com/win/2004/08/events/trace"
_NS = {"e": _EVENT, "t": _TRACE}
_THREAD = "{3d6fa8d1-fe05-11d0-9dda-00c04fd7ba7c}"


def _utc_ticks(value: str) -> int:
    if not value.endswith("+00:00"):
        raise ValueError("ETW export must use UTC timestamps")
    whole, fraction = value[:-6].split(".")
    seconds = calendar.timegm(
        datetime.datetime.fromisoformat(whole).timetuple()
    )
    return (
        seconds * 10_000_000
        + int(fraction[:7].ljust(7, "0"))
        + 116_444_736_000_000_000
    )


def _stats(values: list[int]) -> dict[str, int]:
    values.sort()
    return {
        "samples": len(values),
        "p50_ns": values[len(values) // 2],
        "p95_ns": values[len(values) * 95 // 100],
        "max_ns": values[-1],
    }


def analyze(directory: pathlib.Path, events: pathlib.Path) -> dict:
    runs = {}
    for file in directory.glob("*.jsonl"):
        rows = [json.loads(line) for line in file.read_text().splitlines()]
        metadata = rows[0]
        if metadata["kind"] != "metadata":
            raise ValueError(f"Missing benchmark metadata: {file}")
        tid = metadata["tid"]
        if tid in runs:
            raise ValueError(
                "Analyze one trace per directory; a TID was reused"
            )
        runs[tid] = (file.stem, rows)
    if not runs:
        raise ValueError("No native wait sample files")
    ready = collections.defaultdict(list)
    iterator = ET.iterparse(events, events=("start", "end"))
    _, root = next(iterator)
    for kind, event in iterator:
        if kind != "end" or event.tag != f"{{{_EVENT}}}Event":
            continue
        guid = event.findtext(
            "t:ExtendedTracingInfo/t:EventGuid", namespaces=_NS
        )
        opcode = event.findtext("e:System/e:Opcode", namespaces=_NS)
        if guid == _THREAD and opcode == "50":
            fields = {
                field.attrib["Name"]: field.text.strip()
                for field in event.findall("e:EventData/e:Data", _NS)
            }
            tid = int(fields["TThreadId"], 0)
            if tid in runs:
                time = event.find("e:System/e:TimeCreated", _NS)
                ready[tid].append(_utc_ticks(time.attrib["SystemTime"]))
        root.clear()
    report = {}
    for tid, (name, rows) in runs.items():
        references = [row for row in rows if row["kind"] == "clock_reference"]
        first, last = references
        frequency = rows[0]["qpc_frequency"]
        origin = (first["before_qpc"] + first["after_qpc"]) // 2

        def utc(qpc: int) -> int:
            return (
                first["utc_filetime"] + (qpc - origin) * 10_000_000 // frequency
            )

        drift = last["utc_filetime"] - utc(
            (last["before_qpc"] + last["after_qpc"]) // 2
        )
        if abs(drift) > 1000:
            raise ValueError(f"Clock correlation drift exceeds 100 us: {name}")
        timestamps = sorted(ready[tid])
        groups = collections.defaultdict(list)
        unmatched = 0
        for row in rows:
            if row["kind"] != "sample":
                continue
            start = utc(row["after_arm_qpc"])
            stop = utc(row["woke_qpc"])
            index = bisect.bisect_left(timestamps, start)
            if index == len(timestamps) or timestamps[index] > stop:
                unmatched += 1
                continue
            made_ready = timestamps[index]
            due = start + row["requested_ms"] * 10_000
            groups[(row["wait"], row["requested_ms"])].append(
                ((made_ready - due) * 100, (stop - made_ready) * 100)
            )
        if unmatched:
            raise ValueError(f"Unmatched timer samples: {name}: {unmatched}")
        report[name] = {
            "reference_drift_ns": drift * 100,
            "groups": [
                {
                    "wait": wait,
                    "requested_ms": requested,
                    "deadline_to_ready": _stats([pair[0] for pair in pairs]),
                    "ready_to_return": _stats([pair[1] for pair in pairs]),
                }
                for (wait, requested), pairs in groups.items()
            ],
        }
    return report


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("directory", type=pathlib.Path)
    parser.add_argument("events", type=pathlib.Path)
    args = parser.parse_args()
    print(json.dumps(analyze(args.directory, args.events), indent=2))
