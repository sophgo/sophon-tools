"""CV84X6 logical width and per-handle physical placement."""
from __future__ import annotations

import ctypes as C
import json
import os
from itertools import pairwise

CORE_COUNTS = (1, 2, 4)
CoreList = tuple[int, ...] | list[int] | None


def model_cores(manifest: dict) -> int:
    """Legacy fused volumes are four-core, even with a single-core vision tower."""
    width = manifest.get("num_core", 4)
    if type(width) is not int or width not in CORE_COUNTS:
        raise ValueError("num_core must be 1, 2 or 4")
    return width


def check_core_list(ids: CoreList, width: int | None = None) -> tuple[int, ...] | None:
    """The CV84X6 mailbox accepts a contiguous (start, count) range."""
    if ids is None:
        return None
    if (not isinstance(ids, (tuple, list)) or len(ids) not in CORE_COUNTS
            or any(type(i) is not int or not 0 <= i < 4 for i in ids)
            or any(b != a + 1 for a, b in pairwise(ids))):
        raise ValueError("core_list must contain 1, 2 or 4 consecutive ascending core IDs in 0..3")
    if width is not None and len(ids) != width:
        raise ValueError(f"core_list length {len(ids)} disagrees with num_core={width}")
    return tuple(ids)


def parse_core_list(text: str) -> tuple[int, ...]:
    """Accept either a JSON array or comma-separated IDs on the command line."""
    try:
        parsed = json.loads(text if text.strip().startswith("[") else f"[{text}]")
    except ValueError as exc:
        raise ValueError("Invalid core_list, expected e.g. 2,3") from exc
    return check_core_list(parsed)


def worker_cores(argv: list[str], width: int | None) -> tuple[int, ...] | None:
    """Adopt the running worker's placement, independent of today's defaults."""
    ids = None
    for i, arg in enumerate(argv):
        key, sep, value = arg.partition("=")
        if key in ("--core-list", "--core_list"):
            if not sep:
                value = argv[i + 1] if i + 1 < len(argv) else ""
            ids = parse_core_list(value)
    return check_core_list(ids, width)


def open_native(lib, symbol, args, core_list: CoreList, declared: int | None = None):
    """Use the additive ABI only when requesting affinity or checking metadata."""
    ids = check_core_list(core_list, declared)
    old = getattr(lib, symbol)
    if ids is None and declared is None:
        return old(*args)
    create = getattr(lib, symbol + "_with_cores", None)
    if create is None:
        if ids is None and declared == 4:
            return old(*args)
        raise RuntimeError(f"Native library lacks {symbol}_with_cores")
    create.argtypes = [*old.argtypes, C.POINTER(C.c_int), C.c_int, C.c_int]
    create.restype = old.restype
    count = len(ids) if ids else 0
    data = (C.c_int * count)(*ids) if ids else None
    return create(*args, data, count, declared or 0)


def core_kwargs(ids: CoreList) -> dict:
    """Keep the old constructor contract for unpinned engines and their adapters."""
    placement = check_core_list(ids)
    return {"core_list": placement} if placement else {}


def open_aux(lib, symbol, core_list: CoreList, *args):
    """A legacy standalone graph has no declared width. Inspect it in BMRT."""
    from .volumes import read_manifest

    manifest = read_manifest(os.fsdecode(args[0]), include_parts=True)
    width = model_cores(manifest) if manifest and "num_core" in manifest else None
    return open_native(lib, symbol, args, core_list, width)
