"""Per-model device-memory accounting and limits for GGUF / Whisper models.

Pure GGUF architecture (v1.0.0): zero ``libbmrt`` dependency. Static device
memory is estimated from the on-disk ``.gguf`` / Whisper weight files (main
shards + optional ``mmproj``) plus JIT descriptor/workspace headroom, and
replaced by the actual measured ION delta once the model has been loaded.
"""

from __future__ import annotations

import os
from pathlib import Path

DEFAULT_ROUND_BYTES = 64 * 1024 * 1024
RUNTIME_HEADROOM = 0.10
DEFAULT_MAX_TOKENS = 512
DEFAULT_PROMPT_TOKENS = 2048
DEFAULT_PREFIX_CACHE_BYTES = 256 * 1024 * 1024

KV_KINDS = ("chat", "ocr")

#: Overhead multiplier on top of raw GGUF/Whisper weight file bytes for CV84X6
#: ION alignment, repacked tables, and JIT instruction buffers.
GGUF_STATIC_OVERHEAD = 1.08

_FALLBACK_SESSION = {
    "chat": (20480, 33423360),
    "ocr": (20480, 33423360),
}

AUX_WORKING_BYTES = {
    "embedding": 128 * 1024 * 1024,
    "rerank": 128 * 1024 * 1024,
    "asr": 256 * 1024 * 1024,
    "ocr": 256 * 1024 * 1024,
    "default": 128 * 1024 * 1024,
}

NPU_RESERVE_DEFAULT_BYTES = 1024 * 1024 * 1024
NPU_RESERVE_ENV = "CV84X6_NPU_RESERVE_MB"


def estimate_static_bytes(info) -> int:
    """Pre-load estimate of ``info``'s static device footprint, in bytes."""
    file_names = getattr(info, "gguf_files", None) or getattr(info, "bmodel_files", None) or ()
    total = 0
    for name in file_names:
        path = Path(info.path) / name
        try:
            if path.is_file():
                total += path.stat().st_size
        except OSError:
            pass
    if total <= 0:
        total = int(getattr(info, "size_bytes", 0) or 0)
    if total <= 0:
        return 0
    raw = int(total * GGUF_STATIC_OVERHEAD)
    mib = 1 << 20
    if total >= mib:
        return ((raw + mib - 1) // mib) * mib
    return raw


def static_bytes(info) -> int:
    """Alias for :func:`estimate_static_bytes`."""
    return estimate_static_bytes(info)


def _session_cost(info, backend=None) -> tuple[int, int]:
    per_tok = int(getattr(backend, "kv_bytes_per_token", 0) or 0)
    linear = int(getattr(backend, "linear_state_bytes", 0) or 0)
    if per_tok or linear:
        return per_tok, linear
    return _FALLBACK_SESSION.get(getattr(info, "kind", "chat"), (0, 0))


def prompt_completion_tokens(info) -> int:
    context = int(getattr(info, "context_length", 0) or 0)
    want = DEFAULT_PROMPT_TOKENS + DEFAULT_MAX_TOKENS
    return min(want, context) if context else want


def runtime_allowance_bytes(info, *, max_concurrent: int, backend=None) -> int:
    kind = getattr(info, "kind", "chat")
    if kind in KV_KINDS:
        per_tok, linear = _session_cost(info, backend)
        tokens = prompt_completion_tokens(info)
        sessions = max(1, int(max_concurrent or 1))
        raw = (linear + per_tok * tokens) * sessions + DEFAULT_PREFIX_CACHE_BYTES
    else:
        raw = AUX_WORKING_BYTES.get(kind, AUX_WORKING_BYTES["default"])
    return int(raw * (1.0 + RUNTIME_HEADROOM))


def default_limit_bytes(info, *, max_concurrent: int = 1, backend=None,
                        static: int | None = None) -> int:
    base = static_bytes(info) if static is None else int(static)
    total = base + runtime_allowance_bytes(
        info, max_concurrent=max_concurrent, backend=backend
    )
    return round_up(total)


def round_up(value: int, unit: int = DEFAULT_ROUND_BYTES) -> int:
    if value <= 0:
        return unit
    return ((int(value) + unit - 1) // unit) * unit


def runtime_budget_bytes(limit_bytes: int, static: int) -> int:
    return max(0, int(limit_bytes) - int(static))


def npu_reserve_bytes() -> int:
    raw = os.environ.get(NPU_RESERVE_ENV)
    if raw is None or not raw.strip():
        return NPU_RESERVE_DEFAULT_BYTES
    try:
        mb = int(raw.strip())
    except ValueError:
        return NPU_RESERVE_DEFAULT_BYTES
    return max(0, mb) * 1024 * 1024
