"""Measure changing Qwen4 batch widths without loading or retiring users.

Grow and shrink the active prefix, or swap one middle lane with a spare
session at constant width (--replace).
Measure only step_batch(), then verify the next full-vocabulary read on
each independent slot. Run this with the same environment as bench.py.
"""

import argparse
import hashlib
import json
import statistics
import time
from pathlib import Path

from bench import TEXT, ion, load_tokenizer, logits, mailbox, open_volume, prompt


def measure(volume, unit, limit, rounds, replace):
    slots, tokens, history, rows = [], [], [], []
    try:
        for i in range(limit + int(replace)):
            slot = volume.create_session()
            slots.append(slot)
            token, _ = logits(volume, slot, prompt(unit, 64, i))
            tokens.append(token)
        schedule = [*range(2, limit + 1), *range(limit - 1, 2, -1)]
        if replace:
            schedule = [limit] * (2 * (limit - 2))
        for j in range(rounds + 1):
            for step, width in enumerate(schedule):
                active = list(range(width))
                if replace and step % 2:
                    active[width // 2] = limit
                prefix = [slots[i] for i in active]
                current = [tokens[i] for i in active]
                start = time.monotonic_ns()
                result = volume.step_batch(prefix, current)
                elapsed = time.monotonic_ns() - start
                for i, token in zip(active, result):
                    tokens[i] = token
                history.append(result)
                if j:
                    rows.append({"width": width, "ns": elapsed})
        checks = []
        for slot, token in zip(slots, tokens):
            top, z = logits(volume, slot, [token])
            checks.append({"top": top, "sha256": hashlib.sha256(z).hexdigest()})
        return {
            "tokens": history,
            "logits": checks,
            "schedule": schedule,
            "tps": sum(r["width"] for r in rows) * 1e9 / sum(r["ns"] for r in rows),
            "p50_ms": statistics.median(r["ns"] for r in rows) / 1e6,
            "rows": rows,
        }
    finally:
        for slot in slots:
            volume.destroy_session(slot)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("model", type=Path)
    parser.add_argument("out", type=Path)
    parser.add_argument("--limit", type=int, choices=range(3, 9), default=4)
    parser.add_argument("--rounds", type=int, default=4)
    parser.add_argument("--repeat", type=int, default=1)
    parser.add_argument("--replace", action="store_true")
    args = parser.parse_args()
    if min(args.repeat, args.rounds) < 1:
        parser.error("--repeat and --rounds must be positive")
    unit = load_tokenizer(args.model / "config", 248320).encode_ordinary(TEXT)
    data = {
        "replace": args.replace,
        "ion_before": ion(),
        "mbox_before": mailbox(),
        "runs": [],
    }
    if data["ion_before"]["used"]:
        raise RuntimeError("Board is in use")
    volume = open_volume(args.model)
    try:
        for r in range(args.repeat):
            run = measure(volume, unit, args.limit, args.rounds, args.replace)
            for k in ("tokens", "logits"):
                if r and data["runs"][0][k] != run[k]:
                    raise ValueError(f"non-repeatable {k}")
            print("turnover", r, run["tps"], run["p50_ms"], flush=True)
            data["runs"].append(run)
    finally:
        volume.close()
    data.update(ion_after=ion(), mbox_after=mailbox())
    if data["ion_after"]["used"]:
        raise RuntimeError("ION leak after turnover")
    args.out.write_text(json.dumps(data, indent=2, allow_nan=False))


if __name__ == "__main__":
    main()
