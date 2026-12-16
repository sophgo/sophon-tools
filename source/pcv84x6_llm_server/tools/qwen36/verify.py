"""Isolated SoC checks for Qwen3.6 model changes. Supply FP32 ref_meta.json.

Run once per volume, preserving the raw .npy outputs for host comparison.
Pass --niah for two needle positions at each of six context lengths.
"""

from __future__ import annotations

import argparse
import asyncio
import io
import json
import time
from pathlib import Path

import numpy as np
from PIL import Image, ImageDraw

from tools.cv84x6_bench import add_placement, poison
from tools.qwen36.bench import Qwen36MoeBackend, ion, mailbox


def logits(backend, meta, out):
    rows, hits = [], []
    v = backend.volume
    positions = json.loads(meta.read_text())["positions"]
    if len(positions) != 32:
        raise ValueError("expected 16 prefill/decode pairs")
    for i in range(0, 32, 2):
        sid = v.create_session()
        try:
            first = positions[i]
            for j, ids in enumerate((first["prompt_tokens"], [first["top1"]])):
                top, row = v.append_slot(sid, ids, return_logits=True)
                if row.size != 248320 or not np.all(np.isfinite(row)):
                    raise ValueError(f"bad logits at row {i + j}")
                rows.append(row.copy())
                hits.append(int(top) == positions[i + j]["top1"])
        finally:
            v.destroy_session(sid)
    np.save(out / "logits.npy", np.stack(rows))
    return {"rows": len(rows), "top1": sum(hits), "matches": hits}


def needle(backend, target, fraction, code):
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
    enc = backend.tokenizer_encode
    # Fill to the target in token space, keeping the needle intact.
    prefix, middle, suffix = map(enc, (start, entry, end))
    n = target - len(prefix) - len(middle) - len(suffix)
    text = enc(unit)
    filler = (text * (n // len(text) + 1))[:n]
    split = int(n * fraction)
    prompt = prefix + filler[:split] + middle + filler[split:] + suffix
    sid = backend.volume.create_session()
    try:
        t0 = time.monotonic()
        generated = [backend.volume.append_slot(sid, prompt)]
        pf = time.monotonic() - t0
        for _ in range(31):
            if code in backend.tokenizer_decode(generated):
                break
            generated.append(backend.volume.append_slot(sid, generated[-1:]))
        reply = backend.tokenizer_decode(generated).strip()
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
        backend.volume.destroy_session(sid)


SPECS = [
    (224, 224, "red", "circle"),
    (384, 384, "blue", "square"),
    (768, 256, "green", "triangle"),
    (560, 560, "red", "square"),
    (784, 784, "blue", "circle"),
    (1024, 768, "green", "circle"),
    (256, 256, "red", "circle"),
    (512, 384, "green", "triangle"),
    (512, 512, "red", "square"),
    (768, 512, "green", "circle"),
    (768, 768, "blue", "circle"),
]
RGB = {"red": (220, 25, 25), "blue": (25, 70, 225), "green": (25, 175, 45)}
SHAPES = {
    "circle": ("circle", "round", "oval"),
    "square": ("square", "rect"),
    "triangle": ("triangle", "triangular"),
}


def png(w, h, color, shape):
    image = Image.new("RGB", (w, h), "white")
    draw = ImageDraw.Draw(image)
    x, y, r = w // 2, h // 2, min(w, h) // 3
    box = (x - r, y - r, x + r, y + r)
    if shape == "triangle":
        draw.polygon([(x, y - r), (x - r, y + r), (x + r, y + r)], fill=RGB[color], outline="black")
    else:
        draw_fn = draw.ellipse if shape == "circle" else draw.rectangle
        draw_fn(box, fill=RGB[color], outline="black", width=4)
    buf = io.BytesIO()
    image.save(buf, format="PNG")
    return buf.getvalue()


async def vision(backend, out, spec):
    w, h, color, shape = spec
    label = f"{w}x{h}"
    prompt = (
        "<|im_start|>user\n<|vision_start|><|image_pad|><|vision_end|>"
        "What color and geometric shape is in this image? Reply briefly."
        "<|im_end|>\n<|im_start|>assistant\n<think>\n\n</think>\n\n"
    )
    data = await backend.encode(prompt, images=[png(*spec)])
    volume = backend.volume
    run = volume.run_vit
    seen = []

    def capture(patches, *args):
        result = run(patches, *args)
        seen.append(patches)
        np.save(out / f"vit-{label}.npy", result)
        return result

    session = await backend.new_session()
    try:
        volume.run_vit = capture
        await session.feed_prompt(data)
        generated = []
        for _ in range(48):
            token, _, _ = await session.step_timed()
            if session.is_stop_token(token):
                break
            generated.append(int(token))
    finally:
        volume.run_vit = run
        await session.close()
    reply = backend.tokenizer_decode(generated).strip()
    ok = color in reply.lower() and any(x in reply.lower() for x in SHAPES[shape])
    (patches,) = seen
    return {
        "image": label,
        "expected": f"{color} {shape}",
        "patches": patches,
        "reply": reply,
        "hit": ok,
        "tokens": generated,
    }


async def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("model", type=Path)
    parser.add_argument("out", type=Path)
    parser.add_argument("--ref", type=Path, default=Path("ref_meta.json"))
    parser.add_argument("--niah", action="store_true")
    add_placement(parser)
    args = parser.parse_args()
    args.out.mkdir(exist_ok=False, parents=True)
    path = args.out / "verify.json"
    result = {"core_list": args.core_list, "ion_before": ion(), "mbox_before": mailbox(), "vision": [], "niah": []}
    result["poison"] = poison(ion)
    print(result["poison"], flush=True)
    manifest = json.loads((args.model / "model-manifest.json").read_text())
    model = args.model / manifest["model"]
    backend = Qwen36MoeBackend(str(model), "qwen3.6-35b-a3b-128k", core_list=args.core_list)

    def save():
        path.write_text(json.dumps(result, ensure_ascii=False, indent=2) + "\n")

    try:
        result["ion_static"] = ion()
        if args.niah:
            for size in (2, 4, 8, 16, 32, 64):
                for depth, key in ((0.25, 7391), (0.75, 6129)):
                    item = needle(backend, size * 1024, depth, f"OMEGA-{size}K-{key}")
                    print(item["length"], depth, item["reply"], item["hit"], flush=True)
                    result["niah"].append(item)
                    save()
        result["logits"] = logits(backend, args.ref, args.out)
        print(result["logits"], flush=True)
        save()
        for spec in SPECS:
            item = await vision(backend, args.out, spec)
            print(item["image"], item["patches"], item["reply"], item["hit"], flush=True)
            result["vision"].append(item)
            save()
    finally:
        await backend.close()
        result.update(ion_after=ion(), mbox_after=mailbox())
        save()
    ok = (
        result["ion_before"] == result["ion_after"]
        and result["logits"]["top1"] == 32
        and all(x["hit"] for x in result["vision"] + result["niah"])
    )
    if not ok:
        raise SystemExit("one or more verification checks failed")


if __name__ == "__main__":
    asyncio.run(main())
