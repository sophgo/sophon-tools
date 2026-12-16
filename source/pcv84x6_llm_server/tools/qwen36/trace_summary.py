"""Summarize bench.py CSV and JSON as microseconds per step or whole prefill.

The per-graph synchronous durations include host submit + completion time.
The asynchronous submit, bmlib, and ioctl measurements are nested and can
overlap NPU work. A fence is a deliberately inserted synchronization.
"""

from __future__ import annotations

import argparse
import csv
import json
import re
from collections import defaultdict
from pathlib import Path


def group(name):
    return re.sub(r"(?:_L?\d+)(?=_|$)", "", name.removeprefix("qwen36_"))


def stats(times, steps):
    xs = sorted(times)
    return {
        "count": len(xs),
        "calls_per_step": len(xs) / steps,
        "us_per_step": sum(xs) / steps / 1000,
        "us_per_call": sum(xs) / len(xs) / 1000,
        "median_us": xs[len(xs) // 2] / 1000,
        "p95_us": xs[len(xs) * 95 // 100] / 1000,
    }


def summarize(path, case, sync):
    steps = case.get("steps", 1)
    events = defaultdict(list)
    launches = defaultdict(list)
    shapes = defaultdict(list)
    totals = defaultdict(list)
    previous = None
    n = 0
    with path.open(newline="") as f:
        for kind, net, _, duration, arg0, arg1 in list_header(f):
            n += 1
            ns = int(duration)
            if kind == "ioctl":
                if int(arg1):
                    raise ValueError(f"{path}: ioctl error {arg0} -> {arg1}")
                kind += "_" + hex(int(arg0))
            events[kind].append(ns)
            if kind == "launch":
                launches[group(net)].append(ns)
                previous = net, arg0, arg1, ns
            elif kind == "fence":
                if previous is None or previous[0] != net or int(arg0):
                    raise ValueError(f"{path}: unexpected fence on {net}")
                _, a, b, submitted = previous
                totals[group(net)].append(ns + submitted)
                shapes[f"{group(net)}/{a}/{b}"].append(ns + submitted)
                previous = None
    if n != case["events"] or (sync and len(events["launch"]) != len(events["fence"])):
        raise ValueError(f"{path}: incomplete trace")

    def table(samples):
        return {name: stats(xs, steps) for name, xs in sorted(samples.items())}

    wall = case["elapsed_ns"] / 1000 / steps
    synchronous_host = sum(sum(events.get(k, ())) for k in ("launch", "fence", "sync")) / 1000 / steps
    return {
        "wall_us": wall,
        "outside_launch_and_sync_us": wall - synchronous_host,
        "mailbox_seq_delta": case["mbox_seq_delta"],
        "host": table(events),
        "launch_by_group": table(launches),
        "fenced_by_group": table(totals),
        "fenced_by_shape": table(shapes),
    }


def list_header(f):
    it = csv.reader(f)
    if next(it) != ["kind", "net", "start_ns", "ns", "arg0", "arg1"]:
        raise ValueError("unexpected trace format")
    return it


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("dir", type=Path)
    parser.add_argument("out", type=Path)
    args = parser.parse_args()
    data = json.loads((args.dir / "bench.json").read_text())
    result = {}
    for case in data["cases"].values():
        for measurement in [case, *case["prefill"]]:
            key = measurement["label"]
            result[key] = summarize(args.dir / (key + ".csv"), measurement, data["trace"] == "sync")
    args.out.write_text(json.dumps(result, indent=2) + "\n")


if __name__ == "__main__":
    main()
