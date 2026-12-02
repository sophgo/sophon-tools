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


def test_adopted_worker_keeps_its_actual_budget_after_link_and_live_change(tmp_path, monkeypatch):
    from fastapi.testclient import TestClient

    from app.core.client import WorkerClient
    from app.main import create_app
    from tests.test_process_takeover_models import free_port, spawn_worker, worker_alive_on

    model = downloader.HUIHUI_ID
    root = tmp_path / "models" / model
    (root / "config").mkdir(parents=True)
    (root / "config/config.json").write_text("{}")
    graph = root / downloader.HUIHUI_ARTIFACTS[0][0]
    graph.write_bytes(b"worker identity")
    port = free_port()
    static = 23_851_172_374
    worker = spawn_worker(root.parent, model, port, extra=[
        "--max-concurrent", "1", "--mem-limit-mb", "25920", "--mem-static-bytes", str(static)])

    async def stats():
        client = WorkerClient(port)
        try:
            return await client.stats()
        finally:
            await client.close()

    try:
        assert worker_alive_on(port, model)
        before = asyncio.run(stats())
        # A healthy socket without a verifiable scheduler allocation must keep
        # its claim on the device until the worker exits or can be adopted.
        from app.core.models import DeviceBudgetUnverifiable
        from unittest.mock import AsyncMock

        uncertain = ModelManager(root.parent, data_root=tmp_path, backend_kind="mock")
        uncertain.refresh()
        with monkeypatch.context() as patch:
            patch.setattr(uncertain, "_probe_capabilities", AsyncMock(return_value={}))
            assert not asyncio.run(uncertain.adopt())
            assert uncertain.get(model).conflict
            with pytest.raises(DeviceBudgetUnverifiable):
                uncertain._check_npu_reserve(uncertain.get(model))
        app = create_app(data_root=tmp_path, backend_kind="mock")
        with TestClient(app) as client:
            manager = app.state.models
            info = manager.get(model)
            assert info.adopted and info.pid == worker.pid
            assert manager._committed_runtime_bytes() == before["mem_runtime_budget_bytes"]
            (tmp_path / "backup.bmodel").hardlink_to(graph)
            manager.refresh()
            assert manager.static_bytes(info) == static
            assert manager._headroom_left(before["mem_runtime_budget_bytes"], 1) == -1
            client.post("/api/login", json={"password": "admin"}).raise_for_status()
            # A replacement manager may restore different settings than those
            # in force when this surviving worker was admitted.
            with monkeypatch.context() as native:
                native.setattr(manager, "backend_kind", "native")
                assert manager.max_concurrent_per_model == 2
                client.post("/api/settings", json={"max_queue": 6}).raise_for_status()
                assert asyncio.run(stats())["max_concurrent"] == 1
                assert client.post("/api/settings", json={"max_concurrent_per_model": 2}).status_code == 409
                other_path = root.parent / "other-chat"
                other_path.mkdir()
                (other_path / "other.bmodel").write_bytes(b"other")
                manager.refresh()
                other = manager.get("other-chat")
                floor = (1024 << 20) + before["mem_runtime_budget_bytes"] + manager._declared_claim_bytes(other)
                native.setattr(manager, "_npu_free_bytes", lambda: floor)
                manager._check_npu_reserve(other)
                native.setattr(manager, "_npu_free_bytes", lambda: floor - 1)
                with pytest.raises(DeviceMemoryError):
                    manager._check_npu_reserve(other)
                native.setenv("CV84X6_NPU_RESERVE_MB", "0")
                with pytest.raises(DeviceMemoryError):
                    manager._check_npu_reserve(other)
                with pytest.raises(DeviceMemoryError):
                    asyncio.run(manager.begin_limit_change(info, 26048 << 20))
            for mb in (25888, 25952):
                client.put(f"/api/models/{model}/settings", json={"mem_limit_mb": mb}).raise_for_status()
                assert manager.mem_limit_bytes(info) == mb << 20
                assert manager._committed_runtime_bytes() == asyncio.run(stats())["mem_runtime_budget_bytes"]
            client.post(f"/api/models/{model}/unload").raise_for_status()
            assert manager._committed_runtime_bytes() == 0
    finally:
        worker.terminate()
        worker.wait(timeout=30)
