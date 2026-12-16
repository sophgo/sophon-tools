"""Compare Qwen4 board checks against the old engine and an FP32 reference.

Example:
    python3 compare.py old new ref.npy --bench old-long new-long --out report.json
Compare the raw float32 bit patterns, not an epsilon. For the FP32 reference
report KL(ref || board), greedy agreement, recall@5 and Top-5 set overlap.
Break score ties by increasing vocabulary index.
"""

from __future__ import annotations

import argparse
import hashlib
import json
from pathlib import Path

import numpy as np


def log_softmax(row):
    row = row - np.max(row)
    return row - np.log(np.exp(row).sum())


def metrics(ref, data):
    if data.shape != ref.shape or data.shape != (32, 248320):
        raise ValueError("expected 32 rows, 248320 columns")
    rows = []
    for i, (a, b) in enumerate(zip(ref, data)):
        x, y = a.astype(np.float64), b.astype(np.float64)
        if not (np.isfinite(x).all() and np.isfinite(y).all()):
            raise ValueError(f"non-finite logits at {i}")
        lp, lq = log_softmax(x), log_softmax(y)
        ax = np.argsort(-x, kind="stable")[:5].tolist()
        ay = np.argsort(-y, kind="stable")[:5].tolist()
        rows.append(
            {
                "position": i,
                "cos": float(np.dot(x, y) / (np.linalg.norm(x) * np.linalg.norm(y))),
                "kl": float(np.dot(np.exp(lp), lp - lq)),
                "top1": ax[0] == ay[0],
                "top5": ax[0] in ay,
                "overlap": len(set(ax).intersection(ay)) / 5.0,
                "reference": ax,
                "board": ay,
            }
        )
    fields = ("cos", "kl", "top1", "top5", "overlap")
    return {
        "mean": {k: float(np.mean([r[k] for r in rows])) for k in fields},
        "min_cos": min(r["cos"] for r in rows),
        "max_kl": max(r["kl"] for r in rows),
        "positions": rows,
    }


def exact(old, new, label):
    if old != new:
        raise ValueError(f"mismatch: {label}")


def compare(old, new, ref):
    a, b = [json.loads((d / "verify.json").read_text()) for d in (old, new)]
    for x in (a, b):
        if x["ion_after"]["used"]:
            raise ValueError("unreleased device memory")
    if not a["snapshots"] or not a["batch"] or not a["vision"]:
        raise ValueError("missing reference snapshots or batches")
    for field in ("snapshots", "batch"):
        exact(set(a[field]), set(b[field]), field + " cases")
    for n, record in a["snapshots"].items():
        exact(record, b["snapshots"][n], f"snapshot bytes or resumed logits at {n}")
    exact(a.get("archive"), b.get("archive"), "growing archive logits")
    batch = {}
    for k, record in a["batch"].items():
        for field in ("lengths", "checks"):
            exact(record[field], b["batch"][k][field], k + " " + field)
        if len(record["lengths"]) != len(record["checks"]) or not all(record["checks"]):
            raise ValueError(f"incomplete batch capture: {k}")
        batch[k] = sum(map(len, record["checks"]))
    exact(a["vision"], b["vision"], "vision")
    exact(a["ref"], b["ref"], "FP32 prompt logit hashes")
    x, y = (np.load(d / "logits.npy", allow_pickle=False) for d in (old, new))
    if (
        x.dtype != np.float32
        or y.dtype != x.dtype
        or not np.array_equal(x.view("u4"), y.view("u4"))
    ):
        raise ValueError("raw logits differ")
    if x.shape != (32, 248320) or len(a["ref"]) != len(x):
        raise ValueError("incomplete reference capture")
    for i, row in enumerate(x):
        exact(
            hashlib.sha256(row).hexdigest(),
            a["ref"][i]["sha256"],
            f"reference checksum at {i}",
        )
    return {
        "identical": True,
        "vision_cases": len(a["vision"]),
        "archive_positions": len(a.get("archive", {})),
        "snapshot_positions": sum(len(r["checks"]) for r in a["snapshots"].values()),
        "batch_positions": batch,
        "ref_positions": len(a["ref"]),
        "fp32": metrics(np.load(ref, allow_pickle=False), y),
    }


def benchmark(old, new):
    a, b = [json.loads((d / "bench.json").read_text()) for d in (old, new)]
    if a["trace"] or b["trace"] or a["ion_after"]["used"] or b["ion_after"]["used"]:
        raise ValueError("benchmark requires clean, uninstrumented runs")
    exact(a["text_sha256"], b["text_sha256"], "text")
    exact(set(a["cases"]), set(b["cases"]), "benchmark cases")
    if not a["cases"]:
        raise ValueError("no measurements")
    result = {}
    for k, before in a["cases"].items():
        after = b["cases"][k]
        for field in ("batch", "lengths", "steps", "tokens", "logits"):
            exact(before[field], after[field], k + " " + field)
        for run in (before, after):
            width = run["batch"]
            if (
                width < 1
                or run["steps"] < 1
                or len(run["lengths"]) != width
                or len(run["prefill"]) != width
                or len(run["logits"]) != width
                or len(run["tokens"]) != 1 + len(run["warmup_ns"]) + run["steps"]
                or any(len(step) != width for step in run["tokens"])
            ):
                raise ValueError(f"incomplete measurements: {k}")
        rec = {
            "token_ids": before["batch"] * len(before["tokens"]),
            "logits": len(before["logits"]),
        }
        for key, first, last in (
            ("pf", before["prefill"][0]["tps"], after["prefill"][0]["tps"]),
            ("dec", before["tps"], after["tps"]),
        ):
            rec[key] = {"old": first, "new": last, "gain": last / first - 1}
        result[k] = rec
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("old", type=Path)
    parser.add_argument("new", type=Path)
    parser.add_argument("ref", type=Path)
    parser.add_argument("--bench", type=Path, nargs=2, action="append", default=[])
    parser.add_argument("--out", type=Path, required=True)
    args = parser.parse_args()
    report = compare(args.old, args.new, args.ref)
    report["bench"] = [benchmark(*pair) for pair in args.bench]
    args.out.write_text(json.dumps(report, indent=2, allow_nan=False) + "\n")
    print(report["fp32"]["mean"])


if __name__ == "__main__":
    main()
