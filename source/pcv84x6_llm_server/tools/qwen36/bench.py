"""Reproducible single-engine Qwen3.6 SoC benchmark.

Set PYTHONPATH to the server root and vendor directory. Example:
    python3 bench.py VOLUME OUT --lengths 64,4096,65536 --batches 2,3,4
    LD_PRELOAD=./trace.so python3 bench.py VOLUME OUT --trace async
Use a separate output directory for each run. The trace probe adds overhead.
"""

from __future__ import annotations

# Retain the imports consumed by verify.py, cb_check.py and kv_check.py.
from app.engine.qwen36.backend import Qwen36MoeBackend
from tools.cv84x6_bench import ion, mailbox, main

__all__ = ["Qwen36MoeBackend", "ion", "mailbox", "main"]


if __name__ == "__main__":
    main()
