#!/usr/bin/env python3
"""Sweep the free NPU heap and report, for each level, whether the R11 load
wedges (MYS-2703 step 3c: find the smallest NPU reserve R that survives).

The condition under test is *free heap*, isolated from *which models are
resident* by the ballast from step 2: five models are held constant and a
ballast process takes whatever is left beyond the target, so every point in the
sweep differs in exactly one number.

    for R in reserve_mb:
        reboot
        load the five models
        measure free NPU; start ballast for (free - R)
        run chat x2 for --minutes
        record hang / clean, requests, and the free heap actually reached

Each point ends with a forced reboot: a wedged device only clears that way, and
a clean point still leaves the heap in an unknown state after the workers park.

Usage (host, 13.24):
    python3 tools/e2e/d7_reserve_sweep.py --reserves 512,1024 --minutes 12
"""
from __future__ import annotations

import argparse
import json
import re
import subprocess
import sys
import time
from pathlib import Path

BOARD = "/home/zzt/workspace/cv84x6-demo-run/s155n.sh"
KEY = "/data/mys2693/d7rt/adminkey"
GO = "/data/mys2693/d7rt/go.sh"
BOARD_DIR = "/data/mys2693/d7rt"
BANNER = re.compile(
    r"Warning: Permanently added '[^']*'(?: \([^)]*\))? to the list of known"
    r" hosts\.\s*|Connection to [\w.\-]+ closed\.\s*")

MODELS5 = "chat,embed,rerank,asr,ocr"


def log(m: str) -> None:
    print(f"[{time.strftime('%H:%M:%S')}] {m}", flush=True)


def board(cmd: str, timeout: float = 600) -> str:
    p = subprocess.run([BOARD, cmd], capture_output=True, text=True, timeout=timeout)
    return BANNER.sub("", p.stdout + p.stderr).strip()


def boot_id() -> str:
    out = board("cat /proc/sys/kernel/random/boot_id", timeout=60)
    for line in out.splitlines():
        line = line.strip()
        if len(line) == 36 and line.count("-") == 4:
            return line
    return ""


def reboot() -> bool:
    before = boot_id()
    log(f"reboot (boot_id {before[:8]})")
    try:
        board("echo gaibwoCT2mLDd8UrbSRz | sudo -S systemctl reboot --force --force",
              timeout=60)
    except subprocess.TimeoutExpired:
        pass
    deadline = time.time() + 600
    while time.time() < deadline:
        time.sleep(10)
        try:
            after = boot_id()
        except subprocess.TimeoutExpired:
            continue
        if after and after != before:
            log(f"boot_id now {after[:8]}")
            return wait_service()
    log("!! boot_id never changed")
    return False


def wait_service() -> bool:
    deadline = time.time() + 600
    while time.time() < deadline:
        out = board("curl -s -m 5 http://127.0.0.1:8000/healthz", timeout=60)
        if '"ok":true' in out:
            log(f"service back: {out}")
            return True
        time.sleep(10)
    return False


def heap() -> dict:
    """NPU/VPP used and free, in MiB, from the service's own stats."""
    cmd = (f'K=$(cat {KEY}); curl -s -m 20 -H "Authorization: Bearer $K" '
           'http://127.0.0.1:8000/api/stats')
    out = board(cmd, timeout=120)
    try:
        d = json.loads(out)
        return {h["name"]: {"used": h["used_bytes"] >> 20,
                            "free": (h["total_bytes"] - h["used_bytes"]) >> 20}
                for h in d["device"]["device_mem"]["heaps"]}
    except Exception:
        return {}


def load_models(kinds: str) -> bool:
    ids = {
        "chat": "qwen3.6-35b-a3b-128k", "embed": "qwen3-embedding-0.6b",
        "rerank": "bge-reranker-v2-m3", "asr": "qwen3-asr-0.6b",
        "ocr": "ppocrv6-medium", "vl": "paddleocr-vl-1.5",
    }
    for kind in kinds.split(","):
        mid = ids[kind]
        out = board(f'K=$(cat {KEY}); curl -s -m 600 -X POST '
                    f'"http://127.0.0.1:8000/api/models/{mid}/load" '
                    f'-H "Authorization: Bearer $K" -o /dev/null '
                    f'-w "%{{http_code}}"', timeout=700)
        log(f"  load {kind}: {out}")
        if out.strip() != "200":
            return False
    return True


def run_point(r_mb: int, minutes: float, tag: str) -> dict:
    if not reboot():
        return {"reserve_mb": r_mb, "status": "boot_failed"}
    if not load_models(MODELS5):
        return {"reserve_mb": r_mb, "status": "load_failed"}
    h = heap()
    free = h.get("npu", {}).get("free")
    log(f"  after load: npu {h.get('npu')}")
    if free is None:
        return {"reserve_mb": r_mb, "status": "no_heap_stats"}

    # The ballast is what makes this a single-variable experiment: it holds the
    # difference between the free heap the models left and the target.
    take = int(free) - int(r_mb)
    if take > 0:
        # Started through an on-board wrapper, not as a backgrounded shell
        # command: ssh keeps the channel open on a backgrounded grandchild's
        # stdout no matter whether setsid/nohup is used, so the start call
        # blocks until the ballast exits. The wrapper's own argv has no such
        # handle, so it returns at once.
        board(f"cat > {BOARD_DIR}/ballast_{tag}.sh <<'EOS'\n"
              f"#!/bin/sh\n"
              f"exec /data/mys2703/ballast --mb {take} "
              f"--hold-s {int(minutes * 60) + 1800}\n"
              f"EOS\nchmod +x {BOARD_DIR}/ballast_{tag}.sh", timeout=120)
        board(f"setsid nohup {BOARD_DIR}/ballast_{tag}.sh "
              f"</dev/null >/data/mys2703/trace/ballast_{tag}.log 2>&1 & "
              f"echo BSTARTED", timeout=120)
        log(f"  ballast {take} MiB -> target free {r_mb}")
    h = heap()
    log(f"  heap now: npu {h.get('npu')}")

    board(f"rm -rf /data/mys2693/runs/{tag}", timeout=120)
    board(f"setsid nohup {GO} {tag} {minutes} {MODELS5} chat:2 "
          f"</dev/null >/data/mys2693/runs/{tag}.log 2>&1 & echo STARTED",
          timeout=120)
    deadline = time.time() + minutes * 60 + 1200
    while time.time() < deadline:
        time.sleep(20)
        if "True" in board(f"test -f /data/mys2693/runs/{tag}/DONE && "
                           f"cat /data/mys2693/runs/{tag}/DONE || echo PENDING",
                           timeout=120):
            break
        if "False" in board(f"test -f /data/mys2693/runs/{tag}/DONE && "
                            f"cat /data/mys2693/runs/{tag}/DONE || echo PENDING",
                            timeout=120):
            break
    raw = board(f"cat /data/mys2693/runs/{tag}/result.json 2>/dev/null", timeout=120)
    try:
        res = json.loads(raw)
    except Exception:
        return {"reserve_mb": r_mb, "status": "no_result", "tag": tag}
    return {
        "reserve_mb": r_mb, "tag": tag,
        "status": "hang" if res.get("hang", {}).get("detected") else "clean",
        "duration_s": res.get("duration_s"),
        "n_requests": res.get("n_requests"), "n_ok": res.get("n_ok"),
        "heaps_before": res.get("heaps_before"),
        "hang": res.get("hang", {}),
    }


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--reserves", default="512,1024",
                    help="target free NPU MiB, comma separated")
    ap.add_argument("--minutes", type=float, default=12)
    ap.add_argument("--out", default="/home/zzt/workspace/cv84x6-e2e/d7reserve")
    args = ap.parse_args()
    out = Path(args.out)
    out.mkdir(parents=True, exist_ok=True)
    results = []
    for r in [int(x) for x in args.reserves.split(",")]:
        tag = f"RS{r}"
        log(f"=== reserve {r} MiB")
        try:
            res = run_point(r, args.minutes, tag)
        except subprocess.TimeoutExpired as exc:
            res = {"reserve_mb": r, "status": f"ssh_timeout: {exc}"}
        results.append(res)
        log(f"  -> {json.dumps(res, ensure_ascii=False)[:300]}")
        (out / "results.json").write_text(json.dumps(results, ensure_ascii=False,
                                                     indent=1))
    log("sweep done")
    for r in results:
        log(f"  R={r['reserve_mb']:5d} {r['status']:6s} "
            f"req={r.get('n_requests')} ok={r.get('n_ok')} "
            f"dur={r.get('duration_s')}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
