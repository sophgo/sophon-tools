"""Logical graph width, command line, load conflicts and the optional C ABI."""
import asyncio
import ctypes
import json
from types import SimpleNamespace
from unittest.mock import Mock

import pytest
from pydantic import ValidationError

from app.api.admin_api import LoadOptions
from app.core.models import ModelBusy, ModelManager
from app.engine.cores import (
    check_core_list,
    model_cores,
    open_aux,
    open_native,
    parse_core_list,
    worker_cores,
)
from app.engine.volumes import read_manifest
from app.engine.worker import build_backend


@pytest.mark.parametrize("bad", [0, 3, 5, 1.0, "4", True, None, []])
def test_width_is_exact(bad):
    assert model_cores({}) == 4
    with pytest.raises(ValueError, match="num_core"):
        model_cores({"num_core": bad})


@pytest.mark.parametrize("bad", [
    [], [3, 2], [0, 2], [1, 1], [0, 1, 2], [-1], [4], [1.0], [True], ["1"], "3", 2,
])
def test_invalid_core_list(bad):
    with pytest.raises(ValueError, match="core_list"):
        check_core_list(bad)


@pytest.mark.parametrize("bad", [[True], ["1"], [2.0], "2,3"])
def test_load_api_rejects_coercion(bad):
    with pytest.raises(ValidationError):
        LoadOptions(core_list=bad)


@pytest.mark.parametrize("ids", [[3], [0, 1], [1, 2], [2, 3], [0, 1, 2, 3]])
def test_cli_c_abi_and_adoption(ids):
    n = len(ids)
    csv = ",".join(map(str, ids))
    assert parse_core_list(csv) == parse_core_list(json.dumps(ids)) == tuple(ids)
    assert worker_cores(["--core-list", csv], n) == tuple(ids)
    assert worker_cores(["--core_list=" + csv], n) == tuple(ids)
    assert worker_cores([], n) is None
    with pytest.raises(ValueError, match="num_core"):
        worker_cores(["--core-list", csv], 2 if n == 1 else 1)
    original = Mock(argtypes=[ctypes.c_char_p], restype=ctypes.c_void_p)
    bound = Mock(return_value=17)
    lib = SimpleNamespace(create=original, create_with_cores=bound)
    assert open_native(lib, "create", (b"model",), ids, n) == 17
    original.assert_not_called()
    path, array, count, declared = bound.call_args.args
    assert (path, list(array), count, declared) == (b"model", ids, n, n)
    assert bound.restype == original.restype and len(bound.argtypes) == 4


def test_old_library_keeps_default_and_fails_closed_on_affinity():
    lib = SimpleNamespace(create=Mock(return_value=1))
    assert open_native(lib, "create", (), None) == 1
    assert open_native(lib, "create", (), None, 4) == 1
    with pytest.raises(RuntimeError, match="create_with_cores"):
        open_native(lib, "create", (), [3], 1)
    with pytest.raises(RuntimeError, match="create_with_cores"):
        open_native(lib, "create", (), None, 2)
    assert lib.create.call_count == 2


def model(tmp_path, width=2, *, fused=False):
    root = tmp_path / "models" / "demo"
    (root / "config").mkdir(parents=True)
    path = root / "qwen3.5-4b_seq2048.bmodel"
    path.touch()
    (root / "config/config.json").write_text(json.dumps({"model_type": "qwen3_5"}))
    meta = {"model": path.name}
    if width is not None:
        meta.update(num_core=width)
    if fused:
        meta.update(indexer="qwen35-dense-fused4", network_count=190, hidden_size=2560,
                    num_layers=32, capacity=131072, decode_batches=list(range(2, 9)))
    (root / "model-manifest.json").write_text(json.dumps(meta))
    return path


def test_aux_declared_width_uses_abi_even_without_affinity(tmp_path):
    path = model(tmp_path)
    lib = SimpleNamespace(create=Mock(argtypes=[], restype=ctypes.c_void_p),
                          create_with_cores=Mock(return_value=9))
    assert open_aux(lib, "create", None, bytes(path)) == 9
    lib.create_with_cores.assert_called_once_with(bytes(path), None, 0, 2)
    with pytest.raises(ValueError, match="num_core"):
        open_aux(lib, "create", [3], bytes(path))
    assert lib.create_with_cores.call_count == 1


def test_only_aux_parts_inherit_the_primary_width(tmp_path):
    primary = tmp_path / "det.bmodel"
    rec = tmp_path / "rec.bmodel"
    other = tmp_path / "other.bmodel"
    meta = {"model": primary.name, "num_core": 2, "parts": [rec.name]}
    (tmp_path / "model-manifest.json").write_text(json.dumps(meta))
    lib = SimpleNamespace(create=Mock(return_value=1, argtypes=[ctypes.c_char_p], restype=ctypes.c_void_p),
                          create_with_cores=Mock(return_value=9))
    # Discovery must still treat only the primary as the volume's entry point.
    assert read_manifest(rec) is None
    assert open_aux(lib, "create", None, bytes(rec)) == 9
    lib.create_with_cores.assert_called_once_with(bytes(rec), None, 0, 2)
    with pytest.raises(ValueError, match="num_core"):
        open_aux(lib, "create", [3], bytes(rec))
    assert open_aux(lib, "create", None, bytes(other)) == 1
    lib.create.assert_called_once_with(bytes(other))


@pytest.mark.parametrize("width,fused,expected", [
    (None, True, 4), (1, True, 1), (2, True, 2), (4, True, 4),
    (None, False, None), (2, False, 2), (3, False, None),
])
def test_volume_discovery(tmp_path, width, fused, expected):
    model(tmp_path, width, fused=fused)
    mgr = ModelManager(tmp_path / "models", backend_kind="native", log_dir=tmp_path / "logs")
    mgr.refresh()
    info = mgr.get("demo")
    assert info.public()["num_core"] == expected
    assert info.public()["core_list"] is None
    assert info.batch_limit == (8 if fused else 4)


@pytest.mark.asyncio
async def test_join_load_conflicts_and_forget(tmp_path, monkeypatch):
    model(tmp_path)
    mgr = ModelManager(tmp_path / "models", backend_kind="native", log_dir=tmp_path / "logs",
                       core_list=[0, 1])
    mgr.refresh()
    started, release = asyncio.Event(), asyncio.Event()
    commands = []

    async def fake_spawn(info):
        commands.append(mgr._worker_cmdline(info, 12345))
        started.set()
        await release.wait()
        info.loaded = True
        return info

    monkeypatch.setattr(mgr, "_load_locked", fake_spawn)
    monkeypatch.setattr(mgr, "still_loaded", lambda _: True)
    with pytest.raises(ValueError, match="num_core"):
        await mgr.load("demo", core_list=[3])
    first = asyncio.create_task(mgr.load("demo", core_list=[2, 3]))
    await asyncio.wait_for(started.wait(), 3)
    try:
        with pytest.raises(ModelBusy, match="core_list"):
            await mgr.load("demo", core_list=[0, 1])
        second = asyncio.create_task(mgr.load("demo"))
        await asyncio.sleep(0)
    finally:
        release.set()
    info, joined = await asyncio.gather(first, second)
    assert joined is info and len(commands) == 1
    assert worker_cores(commands[0], 2) == (2, 3)
    assert info.public()["core_list"] == [2, 3]
    assert await mgr.load("demo", core_list=[2, 3]) is info
    with pytest.raises(ModelBusy):
        await mgr.load("demo", core_list=[1, 2])
    mgr._forget(info)
    assert info.core_list is None
    assert (await mgr.load("demo")).core_list == (0, 1)


@pytest.mark.asyncio
async def test_failed_load_clears_placement(tmp_path, monkeypatch):
    model(tmp_path)
    mgr = ModelManager(tmp_path / "models", backend_kind="native", log_dir=tmp_path / "logs")
    mgr.refresh()

    async def fail(info):
        assert info.core_list == (2, 3)
        raise RuntimeError("bind failed")

    monkeypatch.setattr(mgr, "_load_locked", fail)
    with pytest.raises(RuntimeError, match="bind failed"):
        await mgr.load("demo", core_list=[2, 3])
    assert mgr.get("demo").core_list is None


@pytest.mark.parametrize("kind,constructor", [
    ("chat", "qwen35.backend.Qwen35Backend"), ("decisions", "valen.ValenBackend"),
    ("asr", "aux_backend.AsrBackend"), ("ocr", "ocr_ppocr.OcrBackend"),
    ("embedding", "aux_backend.AuxEmbedBackend"), ("rerank", "aux_backend.AuxRerankBackend"),
    ("ocr_vl", "paddle_vl.PaddleVlBackend"),
])
def test_worker_passes_placement(tmp_path, monkeypatch, kind, constructor):
    path = model(tmp_path, fused=kind == "chat")
    instantiate = Mock()
    monkeypatch.setattr("app.engine." + constructor, instantiate)
    build_backend("native", "demo", str(path), str(path.parent / "config"), 0,
                  model_kind=kind, core_list=[2, 3])
    assert instantiate.call_args.kwargs["core_list"] == (2, 3)
    with pytest.raises(ValueError, match="native backend"):
        build_backend("mock", "demo", str(path), "", 0, model_kind=kind, core_list=[3])
