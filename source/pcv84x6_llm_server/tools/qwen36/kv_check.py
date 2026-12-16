"""Fingerprint full logits and native state across decode windows on two volumes.

Run once per volume and compare the JSON files byte for byte. This exercises
decode after partial prefill, prefill after decode and rollback over a live slot.
"""

from __future__ import annotations

import argparse
import asyncio
import hashlib
import json
from pathlib import Path

import numpy as np
from bench import Qwen36MoeBackend, ion, mailbox


def append(v, sid, tokens):
    top, row = v.append_slot(sid, tokens, return_logits=True)
    if row.size != 248320 or not np.isfinite(row).all():
        raise ValueError("invalid vocabulary logits")
    return {"position": v.slot_length(sid), "top": top, "logits": hashlib.sha256(row).hexdigest()}


def check(backend):
    v = backend.volume
    unit = backend.tokenizer_encode("Cross a boundary, then continue the conversation. 继续写。")
    sid = v.create_session()
    rows, states = [], []
    try:
        for edge in (4352, 8448, 12544, 16640, 24832, 33024, 49408, 65792, 98560):
            n = edge - 1 - v.slot_length(sid)
            rows.append(append(v, sid, (unit * (n // len(unit) + 1))[:n]))
            for pos in range(edge, edge + 3):
                rows.append(append(v, sid, [rows[-1]["top"]]))
                assert rows[-1]["position"] == pos
            if edge in (4352, 33024, 98560):
                raw, size = v.snapshot_slot(sid, 3 << 30)
                states.append(
                    {"position": edge + 2, "size": size, "sha256": hashlib.sha256(raw).hexdigest()}
                )
                # Decode repacks the prefix. Restore must discard that layout.
                token = [rows[-1]["top"]]
                rows.append(append(v, sid, token))
                v.restore_slot(sid, raw)
                del raw
                assert rows[-1] == append(v, sid, token)
            rows.append(append(v, sid, unit * 2))
            rows.append(append(v, sid, [rows[-1]["top"]]))
            print(f"window={edge} logits={len(rows)} snapshots={len(states)}", flush=True)
    finally:
        v.destroy_session(sid)
    return {"logits": rows, "snapshots": states}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("model", type=Path)
    parser.add_argument("out", type=Path)
    args = parser.parse_args()
    if not __debug__:
        raise ValueError("enable assertions")
    baseline = ion()
    mailbox()
    manifest = json.loads((args.model / "model-manifest.json").read_text())
    backend = Qwen36MoeBackend(str(args.model / manifest["model"]), "qwen3.6-35b-a3b-128k")
    try:
        result = check(backend)
    finally:
        asyncio.run(backend.close())
        assert ion() == baseline
        mailbox()
    args.out.write_text(json.dumps(result, indent=2) + "\n")


if __name__ == "__main__":
    main()
