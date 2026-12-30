"""CV84X6 physical core affinity (1/2/4-core) and multi-chip (TP/PP) placement.

Maps operator-selected core groups and multi-chip topologies directly onto
``libggml-cv84x6.so`` environment variables:

* ``CV84X6_CORE_LIST``      -- contiguous ascending physical cores in 0..3 (1/2/4 cores)
* ``CV84X6_MULTI_MODE``     -- ``none`` | ``tp`` | ``pp``
* ``CV84X6_MULTI_DEVICES``  -- comma-separated device indices, e.g. ``0,1`` or ``0,1,2,3``
* ``CV84X6_PP_SPLIT``       -- optional per-stage layer split for ``pp``, e.g. ``19,21``
* ``CV84X6_DEVICE_ID``      -- single-chip device index; **must never be set** when
  ``CV84X6_MULTI_MODE`` is ``tp`` or ``pp`` (``libggml-cv84x6.so`` gives
  ``CV84X6_DEVICE_ID`` priority and would silently disable multi-chip!).
"""

from __future__ import annotations

import json
import re
from itertools import pairwise

CORE_COUNTS = (1, 2, 4)
CoreList = tuple[int, ...] | list[int] | None

MULTI_MODES = ("none", "tp", "pp")
MultiDevices = tuple[int, ...] | list[int] | None

_PP_SPLIT_RE = re.compile(r"^\d+(?:[,:]\d+)+$")


def check_core_list(ids: CoreList, width: int | None = None) -> tuple[int, ...] | None:
    """Validate a contiguous ascending CV84X6 core list (1, 2, or 4 cores in 0..3)."""
    if ids is None:
        return None
    if (
        not isinstance(ids, (tuple, list))
        or len(ids) not in CORE_COUNTS
        or any(type(i) is not int or not 0 <= i < 4 for i in ids)
        or any(b != a + 1 for a, b in pairwise(ids))
    ):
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
    return check_core_list(parsed)  # type: ignore[return-value]


def check_multi_mode(mode: str | None) -> str:
    """Validate multi-chip coordination mode (none / tp / pp)."""
    if mode is None or mode == "":
        return "none"
    val = str(mode).strip().lower()
    if val not in MULTI_MODES:
        raise ValueError(f"multi_mode must be one of {MULTI_MODES}, got {mode!r}")
    return val


def check_multi_devices(devices: MultiDevices, multi_mode: str = "none") -> tuple[int, ...] | None:
    """Validate device index list for multi-chip execution."""
    mode = check_multi_mode(multi_mode)
    if devices is None:
        return None
    if (
        not isinstance(devices, (tuple, list))
        or any(type(d) is not int or d < 0 or d >= 16 for d in devices)
        or len(set(devices)) != len(devices)
    ):
        raise ValueError("multi_devices must be unique non-negative integer device IDs")
    if mode != "none" and len(devices) < 2:
        raise ValueError(f"multi_mode={mode!r} requires at least 2 devices in multi_devices")
    return tuple(devices)


def parse_multi_devices(text: str) -> tuple[int, ...]:
    """Parse CLI comma-separated or JSON array of device IDs."""
    try:
        parsed = json.loads(text if text.strip().startswith("[") else f"[{text}]")
    except ValueError as exc:
        raise ValueError("Invalid multi_devices, expected e.g. 0,1") from exc
    if not isinstance(parsed, list) or any(type(d) is not int or d < 0 for d in parsed):
        raise ValueError("Invalid multi_devices, expected non-negative integer IDs")
    return tuple(parsed)


def check_pp_split(split: str | None) -> str | None:
    """Validate optional ``CV84X6_PP_SPLIT`` specification (e.g. ``19,21``)."""
    if split is None:
        return None
    text = str(split).strip()
    if not text:
        return None
    if not _PP_SPLIT_RE.match(text):
        raise ValueError("pp_split must be comma- or colon-separated layer counts, e.g. '19,21'")
    parts = [int(p) for p in re.split(r"[,:]", text)]
    if any(p <= 0 for p in parts):
        raise ValueError("pp_split layer counts must be positive integers")
    return ",".join(str(p) for p in parts)


def worker_cores(argv: list[str], width: int | None = None) -> tuple[int, ...] | None:
    """Extract ``--core-list`` from a worker process's command line."""
    ids = None
    for i, arg in enumerate(argv):
        key, sep, value = arg.partition("=")
        if key in ("--core-list", "--core_list"):
            if not sep:
                value = argv[i + 1] if i + 1 < len(argv) else ""
            ids = parse_core_list(value)
    return check_core_list(ids, width)


def core_kwargs(ids: CoreList) -> dict:
    """Keep the keyword contract for constructors accepting optional core_list."""
    placement = check_core_list(ids)
    return {"core_list": placement} if placement else {}


def build_cv84x6_env(
    base_env: dict[str, str],
    *,
    core_list: CoreList = None,
    dev_id: int = 0,
    multi_mode: str = "none",
    multi_devices: MultiDevices = None,
    pp_split: str | None = None,
) -> dict[str, str]:
    """Construct clean CV84X6 backend environment variables for a child runtime.

    Guarantees that ``CV84X6_DEVICE_ID`` is never set alongside
    ``CV84X6_MULTI_MODE=tp|pp`` so multi-chip coordination is never masked.
    """
    env = dict(base_env)
    cores = check_core_list(core_list)
    mode = check_multi_mode(multi_mode)
    devs = check_multi_devices(multi_devices, mode)
    split = check_pp_split(pp_split)

    # Start clean from any inherited host env overrides.
    for key in ("CV84X6_CORE_LIST", "CV84X6_DEVICE_ID", "CV84X6_MULTI_MODE",
                "CV84X6_MULTI_DEVICES", "CV84X6_PP_SPLIT"):
        env.pop(key, None)

    if cores is not None:
        env["CV84X6_CORE_LIST"] = ",".join(str(c) for c in cores)

    if mode in ("tp", "pp"):
        env["CV84X6_MULTI_MODE"] = mode
        eff_devs = devs if devs is not None else (0, 1)
        env["CV84X6_MULTI_DEVICES"] = ",".join(str(d) for d in eff_devs)
        if mode == "pp" and split:
            env["CV84X6_PP_SPLIT"] = split
    else:
        if dev_id is not None and int(dev_id) != 0:
            env["CV84X6_DEVICE_ID"] = str(int(dev_id))

    return env
