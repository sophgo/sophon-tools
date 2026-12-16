"""Sample ION and Linux memory in an independent, untimed bench.py run.

Example: python3 memory.py MODEL RUN_DIRECTORY --steps 4 --cases 122880,64+64+64+64
The companion bench.json is for correctness only. Use fresh uninstrumented
runs of bench.py for throughput. Peaks between samples can be missed.
"""

import itertools
import json
import re
import subprocess
import sys
import time
from pathlib import Path

from bench import ion


def sample(pid):
    info = Path("/proc/meminfo").read_text()
    if pid:
        try:
            info += Path(f"/proc/{pid}/status").read_text()
        except ProcessLookupError:
            pass
        except FileNotFoundError:
            pass
    row = {
        k: int(n) * 1024
        for k, n in re.findall(
            r"^(MemAvailable|VmRSS|RssAnon|VmHWM):\s+(\d+)", info, re.MULTILINE
        )
    }
    heap = ion()
    row.update(ns=time.monotonic_ns(), npu=heap["used"], vpp=heap["vpp"]["used"])
    return row


def main():
    if len(sys.argv) < 3:
        raise SystemExit(__doc__)
    out = Path(sys.argv[2])
    rows = [sample(None)]
    cmd = [
        sys.executable,
        "-u",
        str(Path(__file__).with_name("bench.py")),
        *sys.argv[1:],
    ]
    # Always let the child unload its runtime, even on a sampling error.
    with subprocess.Popen(cmd) as process:
        while process.poll() is None:
            rows.append(sample(process.pid))
            try:
                process.wait(timeout=0.20)
            except subprocess.TimeoutExpired:
                pass
    if process.returncode:
        raise SystemExit(process.returncode)
    rows.append(sample(None))
    summary = {
        "samples": len(rows),
        "max_gap_ms": max((b["ns"] - a["ns"]) / 1e6 for a, b in itertools.pairwise(rows)),
        "min_available": min(r["MemAvailable"] for r in rows),
        "max_npu_vpp": max(r["npu"] + r["vpp"] for r in rows),
        **{
            f"max_{k}": max(r.get(k, 0) for r in rows)
            for k in ("VmHWM", "RssAnon", "npu", "vpp")
        },
    }
    print(json.dumps(summary))
    (out / "memory.json").write_text(
        json.dumps({"summary": summary, "rows": rows}, indent=2)
    )
    if rows[0]["npu"] != rows[-1]["npu"] or rows[0]["vpp"] != rows[-1]["vpp"]:
        raise RuntimeError("ION heaps did not return to initial usage")


if __name__ == "__main__":
    main()
