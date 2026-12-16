"""Qwen4 isolated board qualification. Run once per engine / volume.

Use LD_PRELOAD=./capture.so only for --state to expose all BF16 logits
shards after batch decode. No probes are required for --niah or --ref.
Compare resulting hashes and token IDs between runs with compare.py.
"""

from __future__ import annotations

import argparse
import ctypes as C
import hashlib
import json
import os
import time
from pathlib import Path

import numpy as np

from tools.cv84x6_bench import add_placement, poison
from tools.qwen4.bench import (
    TEXT,
    host,
    ion,
    load_tokenizer,
    logits,
    mailbox,
    open_volume,
    ple,
    prompt,
)


def fingerprint(pair):
    top, z = pair
    return {"top": int(top), "sha256": hashlib.sha256(z).hexdigest()}


def vision(v, tokenizer):
    """One fixed 16x16 patch grid. Check the features and text continuation."""
    result = {}
    for channel, name in enumerate(("red", "green", "blue")):
        # A uniform RGB image, two identical frames and a 16x16 patch.
        pixels = np.zeros((256, 3, 2, 16, 16), dtype=np.float32)
        pixels[:, channel] = 255
        feat = v.image(pixels.reshape(256, 1536))
        if not np.isfinite(feat).all():
            raise ValueError("non-finite image features")
        text = (
            "<|im_start|>user\n<|vision_start|>"
            + "<|image_pad|>" * 64
            + "<|vision_end|>What color fills the image? Give one word.<|im_end|>\n"
            "<|im_start|>assistant\n<think>\n\n</think>\n\n"
        )
        ids = tokenizer.encode(text, allowed_special="all")
        sid = v.create_session()
        try:
            tokens = [v.append_slot(sid, ids, [feat])]
            for _ in range(6):
                tokens.append(v.append_slot(sid, tokens[-1:]))
            result[name] = {
                "feature_sha256": hashlib.sha256(feat).hexdigest(),
                "tokens": tokens,
                "reply": tokenizer.decode(tokens).split("<|")[0].strip(),
                "next": fingerprint(logits(v, sid, tokens[-1:])),
            }
        finally:
            v.destroy_session(sid)
    return result


def reference(v, meta, out):
    positions = json.loads(meta.read_text())["positions"]
    if len(positions) != 32:
        raise ValueError("expected 16 prefill / teacher-forced decode pairs")
    checks, rows = [], []
    for i in range(0, len(positions), 2):
        pf, dec = positions[i : i + 2]
        if dec["prompt_tokens"] != pf["prompt_tokens"] + [pf["top1"]]:
            raise ValueError(f"bad teacher-forced input {i}")
        sid = v.create_session()
        try:
            for ids in (pf["prompt_tokens"], [pf["top1"]]):
                pair = logits(v, sid, ids)
                checks.append(fingerprint(pair))
                rows.append(pair[1])
        finally:
            v.destroy_session(sid)
    np.save(out / "logits.npy", np.stack(rows))
    return checks


def state_checks(v, unit):
    """Cross the causal/QSA handoff, a complete group and the next archive."""
    result = {}
    for n in (2049, 2051, 2052, 4103, 4104):
        sid = v.create_session()
        try:
            checks = [fingerprint(logits(v, sid, prompt(unit, n, 0)))]
            blob, size = v.snapshot_slot(sid, 512 << 20)
            digest = hashlib.sha256(blob).hexdigest()
            if v.slot_length(sid) != n:
                raise RuntimeError(f"unexpected snapshot length at {n}")
            for _ in range(6):
                checks.append(fingerprint(logits(v, sid, [checks[-1]["top"]])))
            v.destroy_session(sid)
            sid = v.create_session()
            v.restore_slot(sid, blob)
            del blob
            if v.slot_length(sid) != n:
                raise RuntimeError(f"unexpected restored length at {n}")
            for j, prev in enumerate(checks[:-1]):
                if fingerprint(logits(v, sid, [prev["top"]])) != checks[j + 1]:
                    raise ValueError(f"restored logits changed at {n}+{j + 1}")
            result[str(n)] = {
                "snapshot_sha256": digest,
                "snapshot_bytes": size,
                "checks": checks,
            }
            print("snapshot", n, size, "OK", flush=True)
        finally:
            v.destroy_session(sid)
    return result


def lane_lengths(width, mixed):
    return ([2049, 4101, 2051, 64, 128, 257, 511, 1024] if mixed else [64] * width)[
        :width
    ]


def active_lanes(width, step):
    # Rotate the cohort and periodically remove one lane.
    active = np.roll(np.arange(width), step).tolist()
    if width > 2 and step % 3 == 2:
        active.pop()
    return active


def serial_baseline(v, unit, width, mixed, steps):
    """Independent B1 trajectories on the old volume also cover wider batches."""
    result = []
    for i, n in enumerate(lane_lengths(width, mixed)):
        sid = v.create_session()
        try:
            row = fingerprint(logits(v, sid, prompt(unit, n, i)))
            rows = [row]
            for _ in range(steps + 1):
                row = fingerprint(logits(v, sid, [row["top"]]))
                rows.append(row)
            result.append(rows)
        finally:
            v.destroy_session(sid)
    return result


def batch_checks(
    v, unit, width, mixed, steps, serial=None, *, lengths=None, retire=False
):
    """Every active row of every step, including lane changes, no padded lanes."""
    if lengths is None:
        lengths = lane_lengths(width, mixed)
    if serial is not None:
        counts = [2] * width
        for step in range(steps):
            for lane in active_lanes(width, step):
                counts[lane] += 1
        return {
            "checks": [serial[i][:n] for i, n in enumerate(counts)],
            "lengths": lengths,
            "physical": [1] * steps,
        }
    capture = C.CDLL(None).q4_capture_read
    capture.argtypes = [C.c_int, C.c_void_p]
    capture.restype = C.c_int
    slots, inputs, checks, physical = [], [], [], []
    try:
        for i, n in enumerate(lengths):
            sid = v.create_session()
            slots.append(sid)
            row = fingerprint(logits(v, sid, prompt(unit, n, i)))
            checks.append([row])
            inputs.append(row["top"])
        for step in range(steps):
            if retire:
                # Replace just the middle lane, retire live members
                # without an intervening prefill, then reorder survivors.
                active = ([0, 1, 2], [0, 3, 2], [0, 1, 2], [0, 3, 2], [0, 3], [3, 0])[
                    step
                ]
                if step in (3, 4):
                    i = step - 2
                    v.destroy_session(slots[i])
                    slots[i] = None
            else:
                active = active_lanes(width, step)
            count = len(active)
            out = v.step_batch([slots[i] for i in active], [inputs[i] for i in active])
            raw = np.empty((v.num_core, count, v.vocab_size // v.num_core), dtype=np.uint16)
            b = capture(count, raw.ctypes.data)
            padded = count == 3 and "qwen4_cb_shift_head_b3" not in v.networks
            if b != (4 if padded else count):
                raise RuntimeError(
                    f"unexpected batch capture width {b} for {count} lanes"
                )
            physical.append(b)
            for j, i in enumerate(active):
                z = (raw[:, j].flatten().astype(np.uint32) << 16).view(np.float32)
                if not np.isfinite(z).all() or z[out[j]] != z.max():
                    raise ValueError("bad batch logits")
                inputs[i] = out[j]
                checks[i].append(fingerprint((out[j], z)))
        for i, sid in enumerate(slots):
            if sid is not None:
                checks[i].append(fingerprint(logits(v, sid, [inputs[i]])))
        return {"checks": checks, "lengths": lengths, "physical": physical}
    finally:
        for sid in slots:
            if sid is not None:
                v.destroy_session(sid)


def grow_archive(v, unit):
    """Read all logits at each boundary and complete four-token groups.

    The legacy 32 GB configuration cannot keep the 64K and 128K KV
    allocations live at once. Use identical trajectories on both engines:
    grow through the 32K boundary, then start a fresh slot just below 64K
    and grow through 120K. No prefill or decode spans the restart.
    """
    short = _trajectory(v, unit, (64, 128, 512, 2048, 4096, 8192, 16384, 32768))
    long = _trajectory(v, unit, (65536, 98304, 122880))
    return {**short, **long}


def _trajectory(v, unit, boundaries):
    sid = v.create_session()
    try:
        refs = {}
        consumed = 0
        for boundary in boundaries:
            n = boundary - 2
            row = fingerprint(logits(v, sid, prompt(unit, n - consumed, 0)))
            refs[str(n)] = row
            consumed = n
            for _ in range(12):
                row = fingerprint(logits(v, sid, [row["top"]]))
                consumed += 1
                refs[str(consumed)] = row
            if v.slot_length(sid) != consumed:
                raise ValueError(f"incorrect cursor after growing past {boundary}")
            print("archive", boundary, consumed, "OK", flush=True)
        return refs
    finally:
        v.destroy_session(sid)


def needle(v, tokenizer, target, fraction, code):
    unit = (
        "The quarterly engineering archive records standard maintenance logs across regional data centers, "
        "noting routine cooling inspections, power redundancy checks, and network throughput audits. "
    )
    start = "<|im_start|>user\nRead the following archive carefully and answer the question at the end.\n\n"
    entry = (
        f" IMPORTANT ARCHIVE ENTRY: The secret verification passcode for Vault Omega is {code}. "
        "Remember this exact passcode. "
    )
    end = (
        "\n\nQuestion: What is the exact secret verification passcode for Vault Omega? "
        "Output only the passcode.<|im_end|>\n<|im_start|>assistant\n<think>\n\n</think>\n\n"
    )

    def enc(text):
        return tokenizer.encode(text, allowed_special="all")

    # Fill to the target in token space, keeping the needle intact.
    prefix, middle, suffix = map(enc, (start, entry, end))
    n = target - len(prefix) - len(middle) - len(suffix)
    text = enc(unit)
    filler = (text * (n // len(text) + 1))[:n]
    split = int(n * fraction)
    prompt = prefix + filler[:split] + middle + filler[split:] + suffix
    sid = v.create_session()
    try:
        t0 = time.monotonic()
        generated = [v.append_slot(sid, prompt)]
        pf = time.monotonic() - t0
        for _ in range(31):
            if code in tokenizer.decode(generated):
                break
            generated.append(v.append_slot(sid, generated[-1:]))
        reply = tokenizer.decode(generated).strip()
        return {
            "length": len(prompt),
            "position": fraction,
            "code": code,
            "reply": reply,
            "hit": code in reply,
            "tokens": generated,
            "pf_s": pf,
            "ion": ion()["used"],
        }
    finally:
        v.destroy_session(sid)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("model", type=Path)
    parser.add_argument("out", type=Path)
    parser.add_argument("--ref", type=Path, help="32-position FP32 reference metadata")
    parser.add_argument(
        "--state", action="store_true", help="snapshot, QSA and mixed batch gates"
    )
    parser.add_argument("--max-batch", type=int, choices=range(2, 9), default=4)
    parser.add_argument(
        "--serial-above",
        type=int,
        choices=range(1, 9),
        default=8,
        help="Reference batches wider than this via independent B1 sessions",
    )
    parser.add_argument(
        "--long",
        action="store_true",
        help="Grow across two trajectories to 120K and, with --state, rotate unequal archive sizes",
    )
    parser.add_argument("--niah", action="store_true")
    parser.add_argument("--lengths", default="2048,4096,8192,16384,32768,65536")
    add_placement(parser)
    args = parser.parse_args()
    if not (args.state or args.ref or args.niah or args.long):
        parser.error("at least one check required")
    args.out.mkdir(parents=True, exist_ok=False)
    os.environ.pop("LD_PRELOAD", None)
    result = {"core_list": args.core_list, "ion_before": ion(), "mbox_before": mailbox(), "host_before": host()}
    if result["ion_before"]["used"]:
        raise RuntimeError("NPU heap already in use")
    path = args.out / "verify.json"

    def save():
        path.write_text(json.dumps(result, indent=2) + "\n")

    tokenizer = load_tokenizer(args.model / "config", 248320)
    if args.niah:
        result["poison"] = poison(ion)
        print("readback", result["poison"], flush=True)
    v = open_volume(args.model, args.core_list)
    try:
        result.update(networks=len(v.networks), ion_static=ion(), host_static=host())
        if args.ref:
            result["ref"] = reference(v, args.ref, args.out)
            result["vision"] = vision(v, tokenizer)
            save()
            print("reference", len(result["ref"]), flush=True)
        if args.state:
            unit = tokenizer.encode_ordinary(TEXT)
            result["snapshots"] = state_checks(v, unit)
            result["batch"] = {}
            save()
            serial = {}
            for b in range(2, args.max_batch + 1):
                for mixed in (False, True):
                    name = f"b{b}-{'mixed' if mixed else 'short'}"
                    if b > args.serial_above and mixed not in serial:
                        serial[mixed] = serial_baseline(
                            v, unit, args.max_batch, mixed, 9
                        )
                    result["batch"][name] = batch_checks(
                        v, unit, b, mixed, 9, serial.get(mixed)
                    )
                    save()
                    print(name, result["batch"][name]["physical"], flush=True)
            if args.long and args.max_batch >= 4:
                result["batch"]["b4-retire"] = batch_checks(
                    v, unit, 4, True, 6, lengths=[2051, 80, 4104, 2060], retire=True
                )
                # Two equal archives, two other capacities. Rotate, shrink,
                # and resume to exercise both paired and single windows.
                result["batch"]["b4-archives"] = batch_checks(
                    v, unit, 4, True, 9, lengths=[8199, 8213, 16403, 4104]
                )
                save()
        if args.long:
            result["archive"] = grow_archive(v, tokenizer.encode_ordinary(TEXT))
            save()
        if args.niah:
            cases = result["niah"] = []
            for length in map(int, args.lengths.split(",")):
                for depth, code in (
                    (0.25, "ALPHA-7391-ZETA"),
                    (0.75, "DELTA-5028-OMEGA"),
                ):
                    row = needle(v, tokenizer, length, depth, code)
                    row["host"] = host()
                    cases.append(row)
                    save()
                    print(
                        length,
                        depth,
                        row["hit"],
                        row["reply"],
                        round(row["pf_s"], 2),
                        flush=True,
                    )
            if not all(row["hit"] for row in cases):
                raise ValueError("needle retrieval failed")
    finally:
        result["ple"] = ple(v)
        v.close()
        result.update(ion_after=ion(), mbox_after=mailbox(), host_after=host())
        save()
        if result["ion_after"]["used"]:
            raise RuntimeError("NPU memory was not released")


if __name__ == "__main__":
    main()
