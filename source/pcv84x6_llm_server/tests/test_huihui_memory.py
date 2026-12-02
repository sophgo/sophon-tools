import asyncio
import hashlib
from types import SimpleNamespace

import pytest

from app.core import downloader, mem_limit
from app.core.models import DeviceMemoryError, ModelManager, ModelMemLimitError


def test_verified_serial_allocation_and_admission(tmp_path, monkeypatch):
    from app.core import huihui_memory as profile

    model = tmp_path / downloader.HUIHUI_ID
    model.mkdir()
    filename = downloader.HUIHUI_ARTIFACTS[0][0]
    bmodel = model / filename
    native = tmp_path / "native.so"
    runtime = tmp_path / "libbmrt.so.1.0"
    driver = tmp_path / "libbmlib.so.0"
    inputs = (bmodel, native, runtime, driver)
    for path in inputs:
        path.write_bytes(path.name.encode())
    monkeypatch.setattr(profile, "LIB_DIR", tmp_path)
    monkeypatch.setenv("LD_LIBRARY_PATH", str(tmp_path))
    monkeypatch.setattr(profile, "DIGESTS", tuple(hashlib.sha256(p.read_bytes()).hexdigest() for p in inputs))
    manager = ModelManager(tmp_path, backend_kind="native", native_lib=str(native), max_concurrent_per_model=1)
    manager.refresh()
    info = manager.get(model.name)
    declared = 30010 << 20
    monkeypatch.setattr(mem_limit, "estimate_static_bytes", lambda _: declared)
    assert manager.static_bytes(info) == declared
    manager._huihui_memory.verify(manager, info)
    assert manager.static_bytes(info) == profile.STATIC_BYTES
    assert manager.mem_limit_default_bytes(info) == 25920 << 20
    floor = manager.mem_limit_default_bytes(info) + (1024 << 20)
    monkeypatch.setattr(manager, "_npu_free_bytes", lambda: floor)
    manager._check_npu_reserve(info)
    with monkeypatch.context() as env:
        env.setenv("CV84X6_NPU_RESERVE_MB", "0")
        with pytest.raises(DeviceMemoryError):
            manager._check_npu_reserve(info)
    monkeypatch.setattr(manager, "_npu_free_bytes", lambda: floor - 1)
    with pytest.raises(DeviceMemoryError):
        manager._check_npu_reserve(info)
    monkeypatch.setattr(manager, "_npu_free_bytes", lambda: floor)
    manager.device_promises = (SimpleNamespace(bytes=1),)
    with pytest.raises(DeviceMemoryError):
        manager._check_npu_reserve(info)
    monkeypatch.setattr(manager, "_npu_free_bytes", lambda: None)
    with pytest.raises(DeviceMemoryError):
        manager._check_npu_reserve(info)
    monkeypatch.setattr(manager, "mem_limit_bytes", lambda _: (25920 << 20) - 1)
    with pytest.raises(ModelMemLimitError):
        manager._check_mem_limit(info)
    with pytest.raises(DeviceMemoryError):
        asyncio.run(manager.begin_limit_change(info, (25920 << 20) - 1))
    info.loaded = True
    assert manager.serial_concurrency_in_use()
    info.loaded = False
    assert not manager.serial_concurrency_in_use()
    manager.max_concurrent_per_model = 2
    assert manager.static_bytes(info) == declared
    manager.max_concurrent_per_model = 1
    monkeypatch.setenv("BMRT_DP_NUM", "2")
    assert manager.static_bytes(info) == declared
    monkeypatch.delenv("BMRT_DP_NUM")
    # Use a plausible real model size for the measurement plausibility check.
    info.size_bytes = 20_609_159_168
    manager._record_static_measurement(info, 0, profile.STATIC_BYTES + 1024)
    assert manager.static_bytes(info) == profile.STATIC_BYTES + 1024
    for path in inputs:
        body = path.read_bytes()
        path.write_bytes(b"x" * len(body))
        manager._huihui_memory.verify(manager, info)
        assert manager.static_bytes(info) == declared
        path.write_bytes(body)
        manager._huihui_memory.verify(manager, info)
        assert manager.static_bytes(info) == profile.STATIC_BYTES + 1024
