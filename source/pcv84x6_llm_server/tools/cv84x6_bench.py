"""Single-engine benchmark for CV84X6 static chat volumes.

Set PYTHONPATH to the server root and vendor directory. Example:
    python3 -m tools.cv84x6_bench VOLUME OUT --lengths 64,4096,65536 --batches 2,3,4
    LD_PRELOAD=./trace.so python3 -m tools.cv84x6_bench VOLUME OUT --trace async --core-list 2,3
Use a separate output directory for each run. The trace probe adds overhead.
"""

from __future__ import annotations

import argparse
import asyncio
import ctypes as C
import json
import os
import re
import statistics
import subprocess
import time
from contextlib import contextmanager
from pathlib import Path

from app.engine.cores import parse_core_list
from app.engine.volumes import family_for

SINGLE = "The distributed storage cluster maintains linearizable state transitions across replicated consensus nodes. "
MULTI = (
    "In modern computer architecture, memory bandwidth and parallel execution determine system throughput. "
)
STEPS = {64: 64, 2048: 48, 4096: 48, 8192: 40, 16384: 32, 32768: 24, 65536: 20}


def heap(name):
    path = Path(f"/sys/kernel/debug/ion/cvi_{name}_heap_dump/summary")
    try:
        text = path.read_text()
    except PermissionError:
        text = subprocess.check_output(["sudo", "-n", "cat", str(path)], text=True)
    m = re.search(rf"{name} heap size:\s*(\d+) bytes, used:\s*(\d+) bytes", text)
    if not m:
        raise RuntimeError(f"{name} heap unavailable")
    return {"total": int(m[1]), "used": int(m[2])}


def ion():
    return heap("npu")


def mailbox():
    text = Path("/proc/bmtpu/mbox_info").read_text()
    seq = re.findall(r"\bseq=(\d+) ack=(\d+)", text)
    if not re.search(r"degraded=0 .*fails=0\b", text) or len(seq) != 4:
        raise RuntimeError(text)
    return [int(x) for x, _ in seq]


def add_placement(parser):
    parser.add_argument("--core-list", "--core_list", type=parse_core_list,
                        help="Consecutive physical TPU IDs. Omit for BMRT scheduling.")


class Mem(C.Structure):
    # SoC bm_device_mem_t (64-bit Linux).
    _fields_ = [
        ("device_addr", C.c_uint64),
        ("reserved", C.c_uint64),
        ("flags", C.c_uint),
        ("size", C.c_uint),
    ]


def poison(ion):
    """Write BF16 NaNs to 384 MiB of live allocations and free before load."""
    import numpy as np

    lib = C.CDLL("libbmlib.so")
    handle = C.c_void_p
    lib.bm_dev_request.argtypes = [C.POINTER(handle), C.c_int]
    lib.bm_dev_free.argtypes = [handle]
    lib.bm_dev_free.restype = None
    lib.bm_malloc_device_byte.argtypes = [handle, C.POINTER(Mem), C.c_uint]
    lib.bm_free_device.argtypes = [handle, Mem]
    lib.bm_free_device.restype = None
    lib.bm_memcpy_s2d.argtypes = [handle, Mem, C.c_void_p]
    lib.bm_memcpy_d2s_partial.argtypes = [handle, C.c_void_p, Mem, C.c_uint]
    dev = handle()
    before = ion()["used"]
    if lib.bm_dev_request(C.byref(dev), 0):
        raise RuntimeError("bm_dev_request")
    pattern = np.full(16 << 20, 0x7FC0, dtype=np.uint16)
    sample = np.empty_like(pattern)
    allocs = []
    try:
        for _ in range(12):
            mem = Mem()
            if lib.bm_malloc_device_byte(dev, C.byref(mem), pattern.nbytes):
                raise RuntimeError("cannot allocate poison buffer")
            allocs.append(mem)
            if (
                lib.bm_memcpy_s2d(dev, mem, pattern.ctypes.data)
                or lib.bm_memcpy_d2s_partial(
                    dev, sample.ctypes.data, mem, sample.nbytes
                )
                or not np.array_equal(sample, pattern)
            ):
                raise RuntimeError("poison write/readback failed")
        peak = ion()["used"]
    finally:
        for mem in allocs:
            lib.bm_free_device(dev, mem)
        lib.bm_dev_free(dev)
    after = ion()["used"]
    if peak - before < 384 << 20 or after != before:
        raise RuntimeError(f"unexpected poison usage {before}, {peak}, {after}")
    return {
        "pattern": "0x7fc0",
        "bytes": 384 << 20,
        "checked_words": 12 * sample.size,
        "peak": peak,
        "after": after,
    }


def encode(backend, text):
    if hasattr(backend, "tokenizer_encode"):
        return backend.tokenizer_encode(text)
    tokenizer = backend.tokenizer
    if hasattr(tokenizer, "encode_ordinary"):
        return tokenizer.encode_ordinary(text)
    return tokenizer.encode(text)


@contextmanager
def phase(args, name):
    stats = {"label": name}
    before = mailbox()
    if args.trace:
        probe = C.CDLL(None)
        probe.q36_trace_begin.argtypes = [C.c_int]
        probe.q36_trace_begin.restype = None
        probe.q36_trace_end.argtypes = [C.c_char_p]
        probe.q36_trace_begin(int(args.trace == "sync"))
    t0 = time.monotonic_ns()
    try:
        yield stats
    finally:
        stats["elapsed_ns"] = time.monotonic_ns() - t0
        if args.trace:
            stats["events"] = probe.q36_trace_end(bytes(args.out / (name + ".csv")))
            if stats["events"] <= 0:
                raise RuntimeError(f"trace failed for {name}: {stats}")
        stats["mbox_seq_delta"] = [b - a for a, b in zip(before, mailbox())]


def benchmark(args, backend, lengths, label, steps, result):
    batch = len(lengths)
    unit = encode(backend, SINGLE if batch == 1 else MULTI)
    volume = backend.volume
    slots, tokens, prompts = [], [], []
    try:
        for i, n in enumerate(lengths):
            sid = volume.create_session()
            slots.append(sid)
            ids = (unit * ((n + i) // len(unit) + 2))[i : i + n]
            with phase(args, f"{label}_pf{i}") as pf:
                tokens.append(volume.append_slot(sid, ids))
            pf.update(length=n, tps=n * 1e9 / pf["elapsed_ns"])
            prompts.append(pf)

        def step():
            if batch == 1:
                return [volume.append_slot(slots[0], tokens)]
            return volume.step_batch(slots, tokens)

        outputs = [tokens]
        warmup = []
        for _ in range(2):
            t0 = time.monotonic_ns()
            tokens = step()
            warmup.append(time.monotonic_ns() - t0)
            outputs.append(tokens)
        times = []
        with phase(args, f"{label}_dec") as stats:
            for _ in range(steps):
                t0 = time.monotonic_ns()
                tokens = step()
                times.append(time.monotonic_ns() - t0)
                outputs.append(tokens)
        stats.update(
            lengths=lengths,
            batch=batch,
            steps=steps,
            step0_ns=warmup[0],
            step_ns=times,
            warmup_ns=warmup,
            tps_including_warmup=batch * (steps + 2) * 1e9 / sum(warmup + times),
            prefill=prompts,
            tokens=outputs,
            ion=ion(),
            mean_us=statistics.mean(times) / 1000,
            median_us=statistics.median(times) / 1000,
            tps=batch * steps * 1e9 / sum(times),
        )
        result["cases"][label] = stats
        print(
            f"{label}: pf {prompts[0]['tps']:.2f}, decode {stats['tps']:.3f} tok/s, "
            f"{stats['mean_us']:.2f} us, ION {stats['ion']['used'] / 2**30:.4f} GiB",
            flush=True,
        )
    finally:
        for sid in slots:
            volume.destroy_session(sid)


def integers(value):
    return [int(x) for x in value.split(",") if x]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("model", type=Path)
    parser.add_argument("out", type=Path)
    parser.add_argument("--lengths", type=integers, default=[64, 4096, 65536])
    parser.add_argument("--batches", type=integers, default=[4])
    parser.add_argument("--steps", type=int)
    parser.add_argument("--repeat", type=int, default=1)
    parser.add_argument("--batch-contexts", action="store_true")
    parser.add_argument(
        "--interleaved",
        action="store_true",
        help="Alternate slots with different Split-K windows at B=4 and B=8",
    )
    parser.add_argument("--trace", choices=("sync", "async"))
    add_placement(parser)
    args = parser.parse_args()
    args.out.mkdir(parents=True, exist_ok=False)
    os.environ.pop("LD_PRELOAD", None)  # Never instrument diagnostic subprocesses.
    manifest = json.loads((args.model / "model-manifest.json").read_text())
    result = {
        "trace": args.trace,
        "core_list": args.core_list,
        "model": manifest["model"],
        "cases": {},
        "ion_before": ion(),
        "mbox_before": mailbox(),
    }
    from app.engine.worker import build_backend

    model = args.model / manifest["model"]
    family = family_for(model)
    if not family or not manifest["indexer"].endswith("fused4"):
        raise ValueError("Expected a static fused chat volume")
    start = time.monotonic()
    backend = build_backend("native", args.model.name, str(model), str(args.model / "config"),
                            0, core_list=args.core_list)
    path = args.out / "bench.json"
    try:
        result.update(
            load_s=time.monotonic() - start, ion_static=ion(), networks=len(backend.volume.networks)
        )
        print(
            f"load {result['load_s']:.3f}s, static {result['ion_static']['used'] / 2**30:.4f} GiB",
            flush=True,
        )
        for r in range(args.repeat):
            cases = [(f"b1_{n}", [n], STEPS.get(n, 32)) for n in args.lengths]
            cases.extend((f"b{b}_64", [64] * b, 64) for b in args.batches)
            if args.batch_contexts:
                cases.extend(
                    [
                        ("b4_2048", [2048] * 4, 40),
                        ("b4_8192", [8192] * 4, 40),
                        ("b4_mixed", [8192, 512, 512, 512], 40),
                    ]
                )
            if args.interleaved:
                for width in (4, 8):
                    if width <= backend.max_decode_batch:
                        cases.append((f"b{width}_alternating", [64, 512] * (width // 2), 64))
            for name, sizes, steps in cases:
                if len(sizes) > backend.max_decode_batch:
                    raise ValueError(f"Requested batch {len(sizes)} exceeds {backend.max_decode_batch}")
                benchmark(args, backend, sizes, f"{name}_r{r}", args.steps or steps, result)
                path.write_text(json.dumps(result, indent=2) + "\n")
    finally:
        asyncio.run(backend.close())
        result.update(ion_after=ion(), mbox_after=mailbox())
        path.write_text(json.dumps(result, indent=2) + "\n")
        print("unloaded", result["ion_after"], flush=True)
        if result["ion_after"]["used"] != result["ion_before"]["used"]:
            raise RuntimeError("ION usage changed across benchmark")


if __name__ == "__main__":
    main()
