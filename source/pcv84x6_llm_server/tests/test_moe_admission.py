"""Exercise the manager, worker clamp and actual 35B batch reservation methods."""
from types import SimpleNamespace

import pytest

from app.core import monitor
from app.core.models import ModelInfo, ModelManager
from app.engine.base import GenerateParams
from app.engine.minicpmv47.backend import MiniCPMV47Backend
from app.engine.qwen36.backend import Qwen36MoeBackend
from app.engine.qwen4.backend import Qwen4Backend
from app.engine.scheduler import Scheduler
from app.engine.worker import apply_mem_limit

MIB = 1 << 20
WINDOWS = [64, 256, 1024, 2304, 4352, 8448, 12544, 16640,
           24832, 33024, 49408, 65792, 98560, 131072]


def board(tmp_path, monkeypatch, total, family, static, reserve=1024):
    monkeypatch.setenv("CV84X6_NPU_RESERVE_MB", str(reserve))
    heaps = [dict(name="vpp", total_bytes=4096 * MIB, free_bytes=4096 * MIB),
             dict(name="npu", total_bytes=total * MIB, free_bytes=total * MIB)]
    monkeypatch.setattr(monitor, "device_memory", lambda: {"heaps": heaps})
    mgr = ModelManager(tmp_path, backend_kind="native", max_concurrent_per_model=4)
    mgr.max_concurrent_for_limits = 4
    info = ModelInfo("chat", str(tmp_path), "chat", measured_static_bytes=static,
                     context_length=131072, **{family + "_volume": True})
    return mgr, info


@pytest.mark.parametrize("family,cls,total,static", [
    ("qwen4", Qwen4Backend, 26624, 21_895_806_976),
    ("qwen36", Qwen36MoeBackend, 30720, 21000 * MIB),
    ("minicpmv47", MiniCPMV47Backend, 24320, 20432 * MIB),
])
@pytest.mark.parametrize("length", [256, 2048, 8192, 65536])
def test_default_batch_admission(tmp_path, monkeypatch, family, cls, total, static, length):
    mgr, info = board(tmp_path, monkeypatch, total, family, static)
    limit = mgr.mem_limit_bytes(info)
    assert limit <= (total - 1024) * MIB
    mgr._check_npu_reserve(info)
    backend = object.__new__(cls)
    backend.volume = SimpleNamespace(capacity=131072, supports_batch=True)
    backend.serial_only = False
    backend.kv_bytes_per_token = 20480
    backend.linear_state_bytes = 35 * MIB
    backend.session_state_bytes = 183_730_176
    backend.manifest = dict(windows=WINDOWS, prefill_lens=[4, 16, 64, 256, 512, 1024, 2048],
                            fa_configs=[[4, 4096], [4, 16384], [256, 8192], [256, 65536]])
    sched = Scheduler(backend, max_concurrent=4)
    sched.device_budget_bytes = (total - 1024) * MIB - static
    apply_mem_limit(sched, backend, limit, static)
    for i in range(4):
        sched.submit(str(i), [1] * length, GenerateParams(max_tokens=128))
    sched._admit()
    if length == 65536:
        assert len(sched._active) == 1 and len(sched._queue) == 3
    else:
        assert len(sched._active) == 4
        assert sum(map(sched.reservation, sched._active)) <= sched.kv_budget_bytes


def test_default_uses_npu_only_and_rounds_down_at_custom_reserve(tmp_path, monkeypatch):
    mgr, info = board(tmp_path, monkeypatch, 24320, "minicpmv47", 20432 * MIB, reserve=2055)
    assert mgr.mem_limit_bytes(info) == (24320 - 2055) * MIB
    mgr._check_npu_reserve(info)
    mgr.model_settings = lambda _: SimpleNamespace(mem_limit_mb=21000)
    assert mgr.mem_limit_bytes(info) == 21000 * MIB


def test_minicpm_prefill_and_decode_cross_distinct_windows():
    backend = object.__new__(MiniCPMV47Backend)
    backend.manifest = dict(windows=WINDOWS, prefill_lens=[4, 16, 64, 256, 512, 1024, 2048],
                            fa_configs=[[4, 4096], [4, 16384], [256, 8192], [256, 65536]])
    assert backend.request_peak_rows(8192, 8704) == 29184
    assert backend.request_peak_rows(8193, 8704) == 115200
    assert backend.request_peak_rows(2048, 65536) == 115200
