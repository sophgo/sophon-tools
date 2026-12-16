"""Compare continuous batches with independent B=1 sessions on the same volume.

Test changes of width, lane permutation, unequal contexts, joining, leaving,
slot recycling and snapshot restoration. The final digest includes the full
convolution history, recurrent state and each live K/V row, including BF16 bits.
"""

from __future__ import annotations

import argparse
import asyncio
import hashlib
import json
from pathlib import Path
from random import Random

from bench import Qwen36MoeBackend, ion, mailbox

PROMPTS = [
    "When is an append-only log useful? ",
    "用一个例子说明开区间和闭区间的区别。",
    "def breadth_first_search(graph, start):\n",
    "The conjugate gradient method is most effective for ",
    "古代商旅从长安出发，沿着河西走廊前往西域。",
    "SELECT customer, SUM(amount) FROM purchases GROUP BY ",
    "Describe a three step protocol for a replicated key-value store. ",
    "What is the derivative of exp(x) * sin(x)? ",
]


def check(backend, rounds, long, kv_windows=False):
    v = backend.volume
    rng = Random(3524)
    count = v.max_batch
    assert v.supports_batch and 2 <= count <= len(PROMPTS)
    lengths = [61, 62, 63, 64, 81, 254, 255, 256][:count]
    if long:
        lengths[0:2] = [1278, 2302]
    if kv_windows:
        lengths = [4351, 4352, 4353, 8447, 8449, 12543, 16639, 24831][:count]
    limit = (768 if kv_windows else 256) << 20
    schedule = []
    for r in range(rounds):
        order = list(range(1, count + 1))
        if r:
            rng.shuffle(order)
        for n in order:
            schedule.append(rng.sample(range(count), n))
    required = [sum(i in s for s in schedule) for i in range(count)]
    expected = []
    hashes = []
    prompts = []
    for i, length in enumerate(lengths):
        unit = backend.tokenizer_encode(PROMPTS[i])
        prompt = (unit * (length // len(unit) + 1))[:length]
        prompts.append(prompt)
        sid = v.create_session()
        try:
            ids = [v.append_slot(sid, prompt)]
            for _ in range(required[i]):
                ids.append(v.append_slot(sid, [ids[-1]]))
            expected.append(ids)
            raw, _ = v.snapshot_slot(sid, limit)
            hashes.append(hashlib.sha256(raw).hexdigest())
            del raw
        finally:
            v.destroy_session(sid)
    slots = [None] * count
    positions = [0] * count
    resets, actual, tokens = 0, [], []
    try:
        for step, lanes in enumerate(schedule):
            for i in lanes:
                if slots[i] is None:
                    slots[i] = v.create_session()
                    assert v.append_slot(slots[i], prompts[i]) == expected[i][0]
            if step and step % 5 == 0:
                i = lanes[0]
                raw, _ = v.snapshot_slot(slots[i], limit)
                v.destroy_session(slots[i])
                slots[i] = v.create_session()
                v.restore_slot(slots[i], raw)
                del raw
                resets += 1
            outputs = v.step_batch([slots[i] for i in lanes], [expected[i][positions[i]] for i in lanes])
            for lane, i in enumerate(lanes):
                positions[i] += 1
                want = expected[i][positions[i]]
                assert outputs[lane] == want, (step, i, lanes, outputs[lane], want)
                assert v.slot_length(slots[i]) == lengths[i] + positions[i]
            tokens.append(list(outputs))
        for i, sid in enumerate(slots):
            raw, _ = v.snapshot_slot(sid, limit)
            actual.append(hashlib.sha256(raw).hexdigest())
            del raw
            print(
                f"slot={i} context={lengths[i]} tokens={positions[i]} exact={hashes[i] == actual[i]}",
                flush=True,
            )
    finally:
        for sid in slots:
            v.destroy_session(sid)
    return {
        "max_batch": count,
        "schedule": schedule,
        "lengths": lengths,
        "steps": positions,
        "restored": resets,
        "tokens": tokens,
        "reference": hashes,
        "actual": actual,
        "state_exact": hashes == actual,
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("model", type=Path)
    parser.add_argument("out", type=Path)
    parser.add_argument("--rounds", type=int, default=12)
    parser.add_argument("--long", action="store_true")
    parser.add_argument("--kv-windows", action="store_true")
    args = parser.parse_args()
    if args.rounds < 1 or not __debug__:
        raise ValueError("use at least one round and enable assertions")
    baseline = ion()
    mailbox()
    manifest = json.loads((args.model / "model-manifest.json").read_text())
    backend = Qwen36MoeBackend(str(args.model / manifest["model"]), "qwen3.6-35b-a3b-128k")
    try:
        result = check(backend, args.rounds, args.long, args.kv_windows)
    finally:
        asyncio.run(backend.close())
        assert ion() == baseline
        mailbox()
    args.out.write_text(json.dumps(result, indent=2) + "\n")
    assert result["state_exact"]


if __name__ == "__main__":
    main()
