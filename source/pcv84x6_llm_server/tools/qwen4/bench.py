"""Qwen4 fused4 local C API benchmark, one isolated engine at a time.

Set CV84X6_LLM_LIB, PYTHONPATH and CV_Q4F_PLE_* explicitly. For example:
  python3 bench.py VOLUME OUT --cases 64,512,4096,64+64,64+128+512
  LD_PRELOAD=./trace.so python3 bench.py VOLUME OUT --trace sync --steps 8
Use tools/qwen36/trace.cpp and trace_summary.py for the shared BMRuntime probe.
Never report instrumented timings as application throughput.
"""

from __future__ import annotations

import argparse
import ctypes as C
import hashlib
import json
import os
import re
import statistics
import time
from pathlib import Path

import numpy as np

from app.engine.qwen4.fused4_volume import Fused4Volume
from app.engine.qwen4.tokenizer import load_tokenizer
from tools.cv84x6_bench import add_placement, heap, mailbox, phase

TEXT = (
    "The storage cluster keeps an ordered sequence of changes replicated across machines. "
    "A writer sends the next version to the leader, which confirms a majority before replying. "
    "After a restart the node recovers its state from local snapshots and the log. "
)


class PleStats(C.Structure):
    names = (
        "lookups",
        "hits",
        "misses",
        "pread_calls",
        "pread_bytes",
        "decode_steps",
        "prefill_tokens",
        "last_decode_ple_us",
        "last_prefill_ple_us",
        "cache_capacity_rows",
        "cache_used_rows",
        "cache_bytes",
        "bigram_lookups",
        "bigram_hits",
        "trigram_lookups",
        "trigram_hits",
        "io_uring_active",
        "direct_align_bytes",
        "warmup_loaded_rows",
        "warmup_done",
        "spec_steps",
        "spec_cand_hits",
        "spec_prefetch_rows",
        "spec_rescued_rows",
        "spec_budget_cutoffs",
    )
    _fields_ = [(k, C.c_double if k.endswith("_us") else C.c_uint64) for k in names]


def ple(v):
    stats = PleStats()
    fn = v.lib.cv_q4f_ple_stats
    fn.argtypes = [C.c_void_p, C.POINTER(PleStats)]
    fn.restype = None
    fn(v.handle, C.byref(stats))
    return {k: getattr(stats, k) for k in stats.names}


def ion():
    return {**heap("npu"), "vpp": heap("vpp")}


def host():
    proc = Path("/proc")
    info = (proc / "meminfo").read_text() + (proc / "self/status").read_text()
    return {
        k: int(n) * 1024
        for k, n in re.findall(
            r"^(MemAvailable|VmRSS|RssAnon|VmHWM):\s+(\d+)", info, re.MULTILINE
        )
    }


def open_volume(model, core_list=None):
    manifest = json.loads((model / "model-manifest.json").read_text())
    config = json.loads((model / "config/config.json").read_text())
    return Fused4Volume(
        model / manifest["model"], os.environ["CV84X6_LLM_LIB"], 0, config, manifest,
        core_list=core_list,
    )


def logits(v, slot, ids):
    """Force full-vocabulary output in a separate untimed call."""
    t = np.ascontiguousarray(ids, dtype=np.int32)
    z = np.empty(v.vocab_size, dtype=np.float32)
    token = C.c_int()
    ip = C.POINTER(C.c_int32)
    fp = C.POINTER(C.c_float)
    if not v.lib.cv_q4f_session_select(v.handle, slot) or not v.lib.cv_q4f_append(
        v.handle,
        t.ctypes.data_as(ip),
        t.size,
        None,
        None,
        0,
        C.byref(token),
        z.ctypes.data_as(fp),
    ):
        raise RuntimeError("full logits unavailable")
    if not np.isfinite(z).all() or z.max() != z[token.value]:
        raise ValueError("nonfinite logits or incorrect top token")
    return token.value, z


def prompt(unit, n, i):
    offset = 7 * i % len(unit)
    return (unit * ((n + offset) // len(unit) + 1))[offset : offset + n]


def measure(args, v, unit, lengths, name):
    slots, tokens, prefill = [], [], []
    batch = len(lengths)
    try:
        for i, n in enumerate(lengths):
            sid = v.create_session()
            slots.append(sid)
            ids = prompt(unit, n, i)
            with phase(args, f"{name}_pf{i}") as pf:
                tokens.append(v.append_slot(sid, ids))
            pf.update(
                length=n,
                tps=n * 1e9 / pf["elapsed_ns"],
                ple=ple(v),
                ion=ion(),
                host=host(),
            )
            prefill.append(pf)

        def step():
            return (
                v.step_batch(slots, tokens)
                if batch > 1
                else [v.append_slot(slots[0], tokens)]
            )

        steps = args.steps or (64 if max(lengths) <= 4096 else 32)
        history = [tokens]
        warmup = []
        for _ in range(2):
            start = time.monotonic_ns()
            tokens = step()
            warmup.append(time.monotonic_ns() - start)
            history.append(tokens)
        times = []
        start_ple = ple(v)
        with phase(args, name + "_dec") as stats:
            for _ in range(steps):
                start = time.monotonic_ns()
                tokens = step()
                times.append(time.monotonic_ns() - start)
                history.append(tokens)
        end_ple = ple(v)
        stats.update(
            batch=batch,
            lengths=lengths,
            prefill=prefill,
            steps=steps,
            warmup_ns=warmup,
            tokens=history,
            step_ns=times,
            mean_us=statistics.mean(times) / 1000,
            p50_us=statistics.median(times) / 1000,
            p95_us=sorted(times)[steps * 95 // 100] / 1000,
            tps=steps * batch * 1e9 / stats["elapsed_ns"],
            ion=ion(),
            host=host(),
            ple_before=start_ple,
            ple_after=end_ple,
        )
        checks = []
        for sid, token in zip(slots, tokens):
            top, z = logits(v, sid, [token])
            checks.append({"next": top, "sha256": hashlib.sha256(z).hexdigest()})
        stats["logits"] = checks
        print(
            f"{name} PF {prefill[0]['tps']:.2f} DEC {stats['tps']:.3f} "
            f"ION {stats['ion']['used'] / 2**30:.4f} GiB available {stats['host']['MemAvailable'] / 2**20:.0f} MiB",
            flush=True,
        )
        return stats
    finally:
        for sid in slots:
            v.destroy_session(sid)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("model", type=Path)
    parser.add_argument("out", type=Path)
    parser.add_argument(
        "--cases", default="64,512,2048,4096,64+64,64+64+64,64+64+64+64"
    )
    parser.add_argument("--steps", type=int)
    parser.add_argument("--repeat", type=int, default=1)
    parser.add_argument("--trace", choices=("async", "sync"))
    parser.add_argument(
        "--text", type=Path, help="Optional UTF-8 workload for testing eMMC misses"
    )
    add_placement(parser)
    args = parser.parse_args()
    args.out.mkdir(parents=True, exist_ok=False)
    os.environ.pop("LD_PRELOAD", None)
    result = {
        "trace": args.trace,
        "core_list": args.core_list,
        "ion_before": ion(),
        "mbox_before": mailbox(),
        "host_before": host(),
        "cases": {},
        "settings": {
            k: v
            for k, v in os.environ.items()
            if k.startswith(("CV_Q4F_", "CV84X6_Q4F_"))
        },
        "library_sha256": hashlib.sha256(
            Path(os.environ["CV84X6_LLM_LIB"]).read_bytes()
        ).hexdigest(),
    }
    if result["ion_before"]["used"]:
        raise RuntimeError("NPU heap already in use")
    path = args.out / "bench.json"
    text = args.text.read_text() if args.text else TEXT
    unit = load_tokenizer(args.model / "config", 248320).encode_ordinary(text)
    result["text_sha256"] = hashlib.sha256(text.encode()).hexdigest()
    t0 = time.monotonic()
    v = open_volume(args.model, args.core_list)
    try:
        result.update(
            load_s=time.monotonic() - t0,
            ion_static=ion(),
            host_static=host(),
            networks=len(v.networks),
            batch_support=v.supports_batch,
            ple=ple(v),
        )
        print(
            f"load {result['load_s']:.2f}s ION {result['ion_static']['used'] / 2**30:.4f} GiB "
            f"networks {len(v.networks)} batch {v.supports_batch}",
            flush=True,
        )
        for r in range(args.repeat):
            for spec in args.cases.split(","):
                lengths = list(map(int, spec.split("+")))
                if min(lengths) <= 0:
                    raise ValueError("positive lengths required")
                key = str(lengths[0]) if len(set(lengths)) == 1 else spec
                name = f"b{len(lengths)}_{key}_r{r}"
                result["cases"][name] = measure(args, v, unit, lengths, name)
                path.write_text(json.dumps(result, indent=2) + "\n")
    finally:
        v.close()
        result.update(ion_after=ion(), mbox_after=mailbox(), host_after=host())
        path.write_text(json.dumps(result, indent=2) + "\n")
        if result["ion_after"]["used"]:
            raise RuntimeError("NPU memory was not released")


if __name__ == "__main__":
    main()
