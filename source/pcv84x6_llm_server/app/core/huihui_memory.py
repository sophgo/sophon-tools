"""Serial r10.2 allocation on the release's CV84X6 native runtime."""
from dataclasses import dataclass
import hashlib
import os
from pathlib import Path

from .downloader import HUIHUI_ARTIFACTS, HUIHUI_ID

LIB_DIR = Path("/opt/sophon/libsophon-current/lib")
DIGESTS = (
    "5f33e4c78bf780f93e02917edcd09233445db34de17806aedd64f5f92de2fe02",
    "87a6679b7c0f42b34b5608588ad89cb45de39266f79688dfca07dbb2523bfad9",
    "36b5173e1c862ea4bc56e5e8e8651e07e1ee144604e7e3affaa3ceacf65ec90f",
    "814dc1f3931d20c54046bea195a224b5d39d6ae4947c254d5be2a2907cd84711",
)

# Coefficients, instructions, largest serial scratch, distinct graph I/O
# (including active KV), engine buffers. The bound exceeds the 23,827,599,360
# bytes measured between llm_engine_load and llm_engine_free on 10154.
STATIC_BYTES = 20_596_031_488 + 38_078_976 + 432_070_656 + 2_720_768_000 + 64_223_254
# A parked full-context session, linear state and the prefix cache with 10% headroom.
_RUNTIME = 131_072 * 20_480 + 33_423_360 + (256 << 20)
RUNTIME_BYTES = (_RUNTIME * 110 + 99) // 100


@dataclass(frozen=True)
class ResidentBudget:
    """The scheduler's confirmed allocation for one live worker."""
    static: int
    runtime: int
    concurrency: int

    @classmethod
    def from_stats(cls, stats):
        static = stats.get("mem_static_bytes")
        runtime = stats.get("mem_runtime_budget_bytes")
        if type(static) is not int or static < 0 or type(runtime) is not int or runtime < 0:
            raise ValueError("Huihui worker 未报告可确认的静态和运行时额度")
        concurrency = stats.get("max_concurrent")
        if type(concurrency) is not int or concurrency < 1:
            raise ValueError("Huihui worker 未报告可确认的并发数")
        return cls(static, runtime, concurrency)

    @property
    def limit(self):
        return self.static + self.runtime


def _signature(manager, info):
    if (info.model_id != HUIHUI_ID or info.kind != "chat" or manager.backend_kind != "native"
            or manager.max_concurrent_per_model != 1 or not manager.native_lib
            or info.bmodel_files != [HUIHUI_ARTIFACTS[0][0]]
            or os.environ.get("LD_LIBRARY_PATH") != str(LIB_DIR)
            or any(os.environ.get(key) for key in ("LD_PRELOAD", "LD_AUDIT", "CV84X6_LIBMRT"))
            or any(key.startswith(("BMRT_", "BMRUNTIME_")) for key in os.environ)):
        return None
    paths = (Path(info.path) / info.bmodel_files[0], Path(manager.native_lib),
             LIB_DIR / "libbmrt.so.1.0", LIB_DIR / "libbmlib.so.0")
    try:
        stamps = []
        for path in paths:
            resolved = path.resolve(strict=True)
            st = resolved.stat()
            stamps.append((resolved, st.st_dev, st.st_ino, st.st_size, st.st_ctime_ns))
        return tuple(stamps)
    except OSError:
        return None


class SerialAllocation:
    """Hash once off the event loop and invalidate on replacement or mode change."""

    def __init__(self):
        self.verified = None

    def verify(self, manager, info):
        signature = _signature(manager, info)
        if signature == self.verified:
            return
        self.verified = None
        if signature is None:
            return
        try:
            # Check the small libraries before reading the entire bmodel.
            for (path, *_), expected in reversed(tuple(zip(signature, DIGESTS))):
                digest = hashlib.sha256()
                with path.open("rb") as stream:
                    for chunk in iter(lambda: stream.read(4 << 20), b""):
                        digest.update(chunk)
                if digest.hexdigest() != expected:
                    return
        except OSError:
            return
        if signature == _signature(manager, info):
            self.verified = signature

    def applies(self, manager, info):
        return self.verified is not None and self.verified == _signature(manager, info)
