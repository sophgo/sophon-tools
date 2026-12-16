"""Unit tests for the 4-core static fused Qwen4 volume layout, manifest, and session."""
import json
from types import SimpleNamespace

import numpy as np
import pytest

from app.engine.qwen4.layout import fused4_networks, volume_manifest


def _sample_config():
    layer_types = ["linear_attention", "linear_attention", "linear_attention", "full_attention"] * 10
    return {
        "model_type": "qwen4_moe",
        "image_token_id": 248056,
        "text_config": {
            "vocab_size": 248320,
            "eos_token_id": [248044, 248046],
            "layer_types": layer_types,
        },
        "vision_config": {
            "depth": 27,
            "spatial_merge_size": 2,
        },
    }


def test_fused4_networks_inventory_matches_61_and_73_tpu_nets():
    cfg = _sample_config()
    names61 = fused4_networks(cfg, ple_layout="quad4")
    assert len(names61) == 61
    for i in range(4):
        assert f"ple_quad_{i}" in names61
    assert "ple_head_00" not in names61

    names = fused4_networks(cfg)
    assert len(names) == 73
    for s in range(10):
        assert f"qwen4_stage_{s}" in names
    assert "qwen4_lm_head" in names
    assert "qwen4_decode_prep" in names
    assert "token_embedding" in names
    assert "text_positions" in names
    assert "ple_ids" in names
    assert "qsa_select" in names
    for i in range(16):
        assert f"ple_head_{i:02d}" in names
    for lid in range(3, 40, 4):
        assert f"qsa_group_{lid}" in names
    for i in range(27):
        assert f"qwen4_vision_{i}" in names
    with pytest.raises(ValueError, match="Unsupported Qwen4 PLE layout"):
        fused4_networks(cfg, ple_layout="invalid")


def test_volume_manifest_accepts_tpu_qsa_fused4(tmp_path):
    cfg_dir = tmp_path / "config"
    cfg_dir.mkdir()
    (cfg_dir / "config.json").write_text(json.dumps(_sample_config()))
    model = tmp_path / "model.bmodel"
    model.write_bytes(b"stub")
    manifest = {
        "model": "model.bmodel",
        "capacity": 2304,
        "tile": 1,
        "grid": [16, 16],
        "logits_slab": 62080,
        "indexer": "tpu-qsa-fused4",
        "stages": 10,
        "windows": [64, 128, 512, 2304],
        "network_count": 73,
    }
    (tmp_path / "model-manifest.json").write_text(json.dumps(manifest))
    parsed = volume_manifest(model)
    assert parsed is not None
    assert parsed["indexer"] == "tpu-qsa-fused4"
    assert parsed["network_count"] == 73


@pytest.mark.asyncio
async def test_fused4_session_lifecycle_and_snapshot_restore():
    pytest.importorskip("tiktoken")
    from app.engine.qwen4.backend import Fused4ChatSession, Qwen4Backend

    class FakeFused4Volume:
        def __init__(self):
            self.grid = (16, 16)
            self.capacity = 2304
            self.length = 0
            self.resets = 0
            self.snaps = []
            self.restored = []

        def reset(self):
            self.length = 0
            self.resets += 1

        def append(self, ids, images=()):
            self.length += len(ids)
            return 42 + self.length

        def snapshot(self, limit):
            blob = f"snap:{self.length}".encode()
            assert len(blob) <= limit
            self.snaps.append(blob)
            return blob, len(blob)

        def restore(self, blob):
            self.restored.append(blob)
            self.length = int(blob.decode().split(":")[1])

    vol = FakeFused4Volume()
    backend = SimpleNamespace(
        volume=vol,
        fused4=True,
        all_tpu=False,
        active=False,
        host_cache_cap=1024 * 1024,
        stops={248044},
    )
    sess = await Qwen4Backend.new_session(backend)
    assert isinstance(sess, Fused4ChatSession)
    assert vol.resets == 1
    assert backend.active is True

    await sess.feed_prompt([1, 2, 3])
    assert sess.token_len == 3
    snap = await sess.snapshot(3)
    assert snap.tokens == (1, 2, 3)
    assert snap.next_id == 45

    tok = await sess.step()
    assert tok == 45
    await sess.restore(snap)
    assert vol.restored == [b"snap:3"]
    assert sess.token_len == 3

    await sess.close()
    assert backend.active is False
    # Duplicate close must not release a subsequent session
    sess2 = await Qwen4Backend.new_session(backend)
    await sess.close()
    assert backend.active is True
    await sess2.close()
    assert backend.active is False


@pytest.mark.asyncio
async def test_fused4_new_session_releases_active_on_reset_error():
    pytest.importorskip("tiktoken")
    from app.engine.qwen4.backend import Qwen4Backend

    class BrokenVolume:
        def reset(self):
            raise RuntimeError("faulted engine")

    backend = SimpleNamespace(volume=BrokenVolume(), fused4=True, all_tpu=False, active=False)
    with pytest.raises(RuntimeError, match="faulted engine"):
        await Qwen4Backend.new_session(backend)
    assert backend.active is False


def test_qwen4_128k_catalog_entry_required_files_and_discover(tmp_path):
    from app.core.downloader import (
        QWEN4_128K_ARTIFACTS,
        QWEN4_128K_ID,
        QWEN4_128K_PREFIX,
        REQUIRED_FILES,
        _relative_install_path,
        catalog_entry,
        catalog_file_set,
        catalog_files,
        install_incomplete,
    )
    from app.core.models import discover_models

    entry = catalog_entry(QWEN4_128K_ID)
    assert entry is not None
    assert entry["kind"] == "chat"
    assert entry["context"] == 131072
    assert entry["vision"] is True
    assert entry["verified"] is True
    assert entry["prefix_cache"] is True
    assert QWEN4_128K_PREFIX == "open@sophgo.com:/tools/cv84x6_llm_server/qwen4-35b-a3b-128k-v2/"
    assert QWEN4_128K_ARTIFACTS[0] == (
        "qwen4-35b-a3b_w4bf16_seq131072_cv84x6_4core_tier2_cb_bf16lm.bmodel",
        19_937_890_304,
        "09498079850db49469e2a54b51b890f4",
    )
    assert QWEN4_128K_ARTIFACTS[4] == (
        "model-manifest.json",
        4_582,
        "82ced3a5ee7ba0e2e2fe0b4ef99143db",
    )
    assert len(entry["files"]) == 10
    assert entry["required_files"] == list(REQUIRED_FILES[QWEN4_128K_ID])
    assert "ple_w4.bin" in entry["required_files"]
    assert "embed_bf16.bin" in entry["required_files"]

    file_set = catalog_file_set(entry)
    assert len(file_set) == 10
    assert [f["install_as"] for f in file_set] == [p for p, _, _ in QWEN4_128K_ARTIFACTS]
    assert all(f["target"].startswith(QWEN4_128K_PREFIX) for f in file_set)
    assert catalog_files(QWEN4_128K_ID, entry["dfss"]) == file_set

    with pytest.raises(ValueError):
        _relative_install_path("/etc/passwd", "x")
    with pytest.raises(ValueError):
        _relative_install_path("../escape.bin", "x")

    model_dir = tmp_path / QWEN4_128K_ID
    cfg_dir = model_dir / "config"
    cfg_dir.mkdir(parents=True)
    bmodel_name = QWEN4_128K_ARTIFACTS[0][0]
    (model_dir / bmodel_name).write_bytes(b"stub")
    (model_dir / "model-manifest.json").write_text(json.dumps({
        "model": bmodel_name,
        "capacity": 131072,
        "tile": 1,
        "grid": [16, 16],
        "logits_slab": 62080,
        "indexer": "tpu-qsa-fused4",
        "stages": 10,
        "windows": [64, 128, 512, 2304],
        "network_count": 141,
        "batched_prefill": True,
        "shift_stage": True,
        "prefill_lens": [4, 16, 64, 256, 512, 1024, 2048],
        "ple_layout": "cpu_w4",
        "ple_file": "ple_w4.bin",
        "embed_layout": "cpu_bf16",
        "embed_file": "embed_bf16.bin",
        "rope_layout": "cpu",
        "lm_head_argmax": True,
    }))
    (cfg_dir / "config.json").write_text(json.dumps(_sample_config()))
    (cfg_dir / "generation_config.json").write_text("{}")
    (cfg_dir / "preprocessor_config.json").write_text("{}")
    (cfg_dir / "tokenizer_config.json").write_text("{}")

    # Missing ple_w4.bin, embed_bf16.bin, and config/tiktoken.model must be reported
    assert install_incomplete(QWEN4_128K_ID, model_dir) == [
        "ple_w4.bin", "embed_bf16.bin", "config/tiktoken.model",
    ]

    (model_dir / "ple_w4.bin").write_bytes(b"ple")
    (model_dir / "embed_bf16.bin").write_bytes(b"emb")
    assert install_incomplete(QWEN4_128K_ID, model_dir) == ["config/tiktoken.model"]

    (cfg_dir / "tiktoken.model").write_bytes(b"tok")
    assert install_incomplete(QWEN4_128K_ID, model_dir) == []

    found = discover_models(tmp_path)
    assert len(found) == 1
    info = found[0]
    assert info.model_id == QWEN4_128K_ID
    assert info.qwen4_volume is True
    assert info.has_config is True
    assert info.context_length == 131072
    assert info.supports_vision is True


def test_huihui_qwen4_128k_catalog_entry_and_discover(tmp_path):
    from app.core.downloader import (
        HUIHUI_QWEN4_128K_ARTIFACTS,
        HUIHUI_QWEN4_128K_ID,
        HUIHUI_QWEN4_128K_PREFIX,
        REQUIRED_FILES,
        catalog_entry,
        catalog_file_set,
        catalog_files,
        install_incomplete,
    )
    from app.core.models import discover_models

    entry = catalog_entry(HUIHUI_QWEN4_128K_ID)
    assert entry is not None
    assert entry["kind"] == "chat"
    assert entry["context"] == 131072
    assert entry["vision"] is True
    assert entry["verified"] is True
    assert entry["prefix_cache"] is True
    assert HUIHUI_QWEN4_128K_PREFIX == (
        "open@sophgo.com:/tools/cv84x6_llm_server/huihui-qwen4-35b-a3b-128k/"
    )
    assert len(entry["files"]) == 10
    assert entry["required_files"] == list(REQUIRED_FILES[HUIHUI_QWEN4_128K_ID])
    assert {"ple_w4.bin", "embed_bf16.bin", "ple_trans_v1.bin"} <= set(entry["required_files"])
    file_set = catalog_file_set(entry)
    assert len(file_set) == 10
    assert [f["install_as"] for f in file_set] == [p for p, _, _ in HUIHUI_QWEN4_128K_ARTIFACTS]
    assert catalog_files(HUIHUI_QWEN4_128K_ID, entry["dfss"]) == file_set

    model_dir = tmp_path / HUIHUI_QWEN4_128K_ID
    cfg_dir = model_dir / "config"
    cfg_dir.mkdir(parents=True)
    bmodel_name = HUIHUI_QWEN4_128K_ARTIFACTS[0][0]
    (model_dir / bmodel_name).write_bytes(b"stub")
    (model_dir / "model-manifest.json").write_text(json.dumps({
        "model": bmodel_name,
        "capacity": 131072,
        "tile": 1,
        "grid": [16, 16],
        "logits_slab": 62080,
        "indexer": "tpu-qsa-fused4",
        "stages": 10,
        "windows": [64, 128, 512, 2304],
        "network_count": 141,
        "batched_prefill": True,
        "shift_stage": True,
        "prefill_lens": [4, 16, 64, 256, 512, 1024, 2048],
        "ple_layout": "cpu_w4",
        "ple_file": "ple_w4.bin",
        "embed_layout": "cpu_bf16",
        "embed_file": "embed_bf16.bin",
        "rope_layout": "cpu",
        "lm_head_argmax": True,
    }))
    (cfg_dir / "config.json").write_text(json.dumps(_sample_config()))
    (cfg_dir / "generation_config.json").write_text("{}")
    (cfg_dir / "preprocessor_config.json").write_text("{}")
    (cfg_dir / "tokenizer_config.json").write_text("{}")
    (cfg_dir / "tiktoken.model").write_bytes(b"tok")
    (model_dir / "ple_w4.bin").write_bytes(b"ple")
    (model_dir / "embed_bf16.bin").write_bytes(b"emb")
    assert install_incomplete(HUIHUI_QWEN4_128K_ID, model_dir) == ["ple_trans_v1.bin"]
    (model_dir / "ple_trans_v1.bin").write_bytes(b"tr")
    assert install_incomplete(HUIHUI_QWEN4_128K_ID, model_dir) == []

    info, = discover_models(tmp_path)
    assert info.model_id == HUIHUI_QWEN4_128K_ID
    assert info.qwen4_volume is True
    assert info.has_config is True
    assert info.context_length == 131072
    assert info.supports_vision is True


def test_qwen4_cpu_ple_51_net_inventory_and_memory_plan(tmp_path, monkeypatch):
    from app.core.mem_limit import estimate_static_bytes
    from app.core.models import discover_models
    from app.engine.qwen4.layout import (
        effective_ple_mem_mode,
        external_weight_files,
        qwen4_external_memory_plan,
    )

    cfg = _sample_config()
    names51 = fused4_networks(cfg, ple_layout="cpu_w4", embed_layout="cpu_w8", rope_layout="cpu")
    assert len(names51) == 51
    for stripped in ("ple_ids", "ple_quad_0", "token_embedding", "qwen4_decode_prep",
                     "text_positions", "vision_normalize", "vision_positions"):
        assert stripped not in names51
    assert "qwen4_stage_0" in names51 and "qwen4_lm_head" in names51 and "qsa_select" in names51

    model_dir = tmp_path / "qwen4-cpuple"
    cfg_dir = model_dir / "config"
    cfg_dir.mkdir(parents=True)
    bmodel = model_dir / "slim51.bmodel"
    bmodel.write_bytes(b"B" * 4096)
    (cfg_dir / "config.json").write_text(json.dumps(cfg))
    (cfg_dir / "tiktoken.model").write_bytes(b"tok")
    manifest = {
        "model": "slim51.bmodel",
        "capacity": 131072,
        "tile": 1,
        "grid": [16, 16],
        "logits_slab": 62080,
        "indexer": "tpu-qsa-fused4",
        "stages": 10,
        "windows": [64, 128, 512, 2304],
        "network_count": 51,
        "ple_layout": "cpu_w4",
        "ple_file": "ple_w4.bin",
        "embed_layout": "cpu_w8",
        "embed_file": "embed_w8.bin",
        "rope_layout": "cpu",
        "lm_head_argmax": True,
    }
    (model_dir / "model-manifest.json").write_text(json.dumps(manifest))

    # Before external weights exist, discover_models marks has_config=False
    found_missing = discover_models(tmp_path)
    assert len(found_missing) == 1
    assert found_missing[0].has_config is False

    (model_dir / "ple_w4.bin").write_bytes(b"P" * 2048)
    (model_dir / "embed_w8.bin").write_bytes(b"E" * 1024)
    assert [p.name for p in external_weight_files(manifest, model_dir)] == ["ple_w4.bin", "embed_w8.bin"]

    found = discover_models(tmp_path)
    info = found[0]
    assert info.has_config is True
    assert info.qwen4_volume is True

    # The default W4 plan reserves the row cache plus the legacy W8 embedding.
    for key in ("CV_Q4F_PLE_MEM", "CV_Q4F_PLE_CACHE_MB", "CV_Q4F_PLE_CACHE_VPP"):
        monkeypatch.delenv(key, raising=False)
    default = qwen4_external_memory_plan(bmodel)
    assert default["mode"] == "emmc_direct"
    assert default["host_bytes"] == 1024 + (256 << 20)
    assert default["ion_extra_bytes"] == 0
    assert estimate_static_bytes(info) == 4096

    # Explicit host mode: ION static estimate excludes ple_w4.bin + embed_w8.bin
    monkeypatch.setenv("CV_Q4F_PLE_MEM", "host")
    plan_host = qwen4_external_memory_plan(bmodel)
    assert plan_host["mode"] == "host"
    assert plan_host["host_bytes"] == 3072
    assert plan_host["ion_extra_bytes"] == 0
    assert estimate_static_bytes(info) == 4096

    # ION mode: ION static estimate includes ple_w4.bin + embed_w8.bin, Host RAM = 0
    monkeypatch.setenv("CV_Q4F_PLE_MEM", "ion")
    plan_ion = qwen4_external_memory_plan(bmodel)
    assert plan_ion["mode"] == "ion"
    assert plan_ion["host_bytes"] == 0
    assert plan_ion["ion_extra_bytes"] == 3072
    assert estimate_static_bytes(info) == 4096 + 3072

    # Auto mode switches between host and ion based on available Host RAM
    monkeypatch.setenv("CV_Q4F_PLE_MEM", "auto")
    assert effective_ple_mem_mode(manifest, model_dir, avail_host_bytes=16 << 30) == "host"
    assert effective_ple_mem_mode(manifest, model_dir, avail_host_bytes=1 << 30) == "ion"

    # Explicit direct mode without a size uses the same budget.
    monkeypatch.setenv("CV_Q4F_PLE_MEM", "emmc_direct")
    assert qwen4_external_memory_plan(bmodel) == default
    for value in ("", " ", "invalid"):
        monkeypatch.setenv("CV_Q4F_PLE_CACHE_MB", value)
        assert qwen4_external_memory_plan(bmodel) == default

    monkeypatch.setenv("CV_Q4F_PLE_CACHE_MB", "1024")
    plan_direct_1g = qwen4_external_memory_plan(bmodel)
    assert plan_direct_1g["host_bytes"] == 1024 + 1024 * 1024 * 1024

    monkeypatch.setenv("CV_Q4F_PLE_CACHE_MB", "0")
    plan_direct_0 = qwen4_external_memory_plan(bmodel)
    assert plan_direct_0["host_bytes"] == 1024

    # emmc_mmap mode keeps only embed_w8.bin in static host budget
    monkeypatch.setenv("CV_Q4F_PLE_MEM", "emmc_mmap")
    plan_mmap = qwen4_external_memory_plan(bmodel)
    assert plan_mmap["mode"] == "emmc_mmap"
    assert plan_mmap["host_bytes"] == 1024
    assert plan_mmap["ion_extra_bytes"] == 0

    # Removed experimental mode emmc_mmap_default must be rejected
    monkeypatch.setenv("CV_Q4F_PLE_MEM", "emmc_mmap_default")
    with pytest.raises(ValueError, match="Unsupported CV_Q4F_PLE_MEM"):
        effective_ple_mem_mode(manifest, model_dir)


def test_persisted_bundle_integrity_stamps_skip_restart_md5_and_catch_tampering(tmp_path, monkeypatch):
    import hashlib
    import os
    from pathlib import Path
    import app.core.downloader as dl

    models_root = tmp_path / "models"
    model_dir = models_root / "qwen4-test"
    model_dir.mkdir(parents=True)

    ple_payload = (0x504C4534).to_bytes(4, "little") + (b"\x11" * 8188) + b"\x22" * 4096
    emb_payload = (0x454D4238).to_bytes(4, "little") + (b"\x33" * 8188)
    bmodel_payload = b"BMHD" + (b"\x44" * 12284)

    (model_dir / "ple_w4.bin").write_bytes(ple_payload)
    (model_dir / "embed_w8.bin").write_bytes(emb_payload)
    (model_dir / "model.bmodel").write_bytes(bmodel_payload)

    entry = {
        "id": "qwen4-test",
        "files": [
            {
                "dfss": "x/ple_w4.bin",
                "install_as": "ple_w4.bin",
                "size_bytes": len(ple_payload),
                "md5": hashlib.md5(ple_payload).hexdigest(),
            },
            {
                "dfss": "x/embed_w8.bin",
                "install_as": "embed_w8.bin",
                "size_bytes": len(emb_payload),
                "md5": hashlib.md5(emb_payload).hexdigest(),
            },
            {
                "dfss": "x/model.bmodel",
                "install_as": "model.bmodel",
                "size_bytes": len(bmodel_payload),
                "md5": hashlib.md5(bmodel_payload).hexdigest(),
            },
        ],
    }

    md5_calls = []
    orig_md5 = dl._md5_file

    def tracked_md5(path, *args, **kwargs):
        md5_calls.append(Path(path).name)
        return orig_md5(path, *args, **kwargs)

    monkeypatch.setattr(dl, "_md5_file", tracked_md5)

    # 1) First run hashes all 3 files once and persists .bundle_integrity_v1.json
    dm1 = dl.DownloadManager(models_root)
    assert dm1.check_catalog_bundle(entry, model_dir) == ([], [])
    assert sorted(md5_calls) == ["embed_w8.bin", "model.bmodel", "ple_w4.bin"]
    assert (model_dir / dl.BUNDLE_INTEGRITY_FILENAME).is_file()

    # 2) Simulated service restart (fresh DownloadManager): 0 full MD5 calls!
    md5_calls.clear()
    dm2 = dl.DownloadManager(models_root)
    assert dm2.check_catalog_bundle(entry, model_dir) == ([], [])
    assert md5_calls == [], f"expected 0 MD5 calls on restart, got {md5_calls}"

    # 3) Tamper mtime (even with identical content) -> invalidates stamp & triggers full MD5
    ple_path = model_dir / "ple_w4.bin"
    st = ple_path.stat()
    os.utime(ple_path, ns=(st.st_atime_ns, st.st_mtime_ns + 1_000_000_000))
    dm3 = dl.DownloadManager(models_root)
    assert dm3.check_catalog_bundle(entry, model_dir) == ([], [])
    assert md5_calls == ["ple_w4.bin"]

    # 4) Tamper header magic ("PLE4" -> "PLE3") while preserving mtime -> rejected!
    md5_calls.clear()
    st_before = ple_path.stat()
    with ple_path.open("r+b") as f:
        f.seek(0)
        f.write(b"PLE3")
    os.utime(ple_path, ns=(st_before.st_atime_ns, st_before.st_mtime_ns))
    dm4 = dl.DownloadManager(models_root)
    assert dm4.check_catalog_bundle(entry, model_dir) == ([], ["ple_w4.bin"])

    # Restore valid ple_w4.bin and re-stamp
    ple_path.write_bytes(ple_payload)
    assert dm4.check_catalog_bundle(entry, model_dir) == ([], [])

    # 5) Tamper tail byte while preserving mtime -> rejected!
    st_before = ple_path.stat()
    with ple_path.open("r+b") as f:
        f.seek(-1, os.SEEK_END)
        b = f.read(1)[0]
        f.seek(-1, os.SEEK_END)
        f.write(bytes([b ^ 0xFF]))
    os.utime(ple_path, ns=(st_before.st_atime_ns, st_before.st_mtime_ns))
    dm5 = dl.DownloadManager(models_root)
    assert dm5.check_catalog_bundle(entry, model_dir) == ([], ["ple_w4.bin"])

    # 6) Size truncation -> rejected without reading entire file
    ple_path.write_bytes(ple_payload[:-10])
    dm6 = dl.DownloadManager(models_root)
    assert dm6.check_catalog_bundle(entry, model_dir) == ([], ["ple_w4.bin"])

    # 7) Missing file -> reported in missing
    ple_path.unlink()
    dm7 = dl.DownloadManager(models_root)
    assert dm7.check_catalog_bundle(entry, model_dir) == (["ple_w4.bin"], [])


def test_fused4_networks_p0_137_and_p1_141_contracts():
    cfg = _sample_config()
    names137 = fused4_networks(
        cfg, ple_layout="cpu_w4", embed_layout="cpu_w8", rope_layout="cpu",
        batched_prefill=True, shift_stage=False,
        qsa_kv_gather=False, pf_row_gather=False,
        expert_mlp_4x=False, expert_mlp_2x=True,
    )
    assert len(names137) == 137
    assert "qwen4_stage_0" in names137 and "qwen4_stage_9" in names137
    assert "qwen4_shift_head" not in names137
    assert "qwen4_pf_gdn" in names137 and "qwen4_pf_expert_mlp" in names137
    assert "qwen4_pf_expert_mlp_2x" in names137 and "qwen4_pf_expert_mlp_4x" not in names137

    names141 = fused4_networks(
        cfg, ple_layout="cpu_w4", embed_layout="cpu_w8", rope_layout="cpu",
        batched_prefill=True, shift_stage=True,
        qsa_kv_gather=True, pf_row_gather=True,
        expert_mlp_4x=True, expert_mlp_2x=True,
    )
    assert len(names141) == 141
    assert "qwen4_shift_head" in names141 and "qwen4_shift_tail" in names141
    for s in range(9):
        assert f"qwen4_shift_stage_{s}" in names141
    assert "qwen4_stage_0" not in names141
    assert "qwen4_qsa_kv_gather" in names141
    assert "qwen4_pf_row_gather" in names141
    assert "qwen4_pf_expert_mlp_4x" in names141


@pytest.mark.asyncio
async def test_fused4_multislot_scheduler_concurrent_streaming_and_zero_bleed():
    import asyncio
    from app.engine.base import GenerateParams
    from app.engine.qwen4.backend import Fused4ChatSession, Qwen4Backend
    from app.engine.scheduler import Scheduler

    class FakeMultiSlotVolume:
        def __init__(self):
            self.supports_multi_slot = True
            self.grid = (16, 16)
            self.capacity = 131072
            self.session_state_bytes = 88 << 20
            self.kv_bytes_per_token = 20480
            self.linear_state_bytes = 32 << 20
            self._next_slot = 1
            self.live_slots = {}  # slot_id -> list[int]
            self.destroyed = []

        def create_session(self):
            sid = self._next_slot
            self._next_slot += 1
            self.live_slots[sid] = []
            return sid

        def destroy_session(self, slot_id):
            self.live_slots.pop(slot_id, None)
            self.destroyed.append(slot_id)

        def slot_length(self, slot_id):
            return len(self.live_slots[slot_id])

        def append_slot(self, slot_id, ids, images=()):
            buf = self.live_slots[slot_id]
            buf.extend(int(x) for x in ids)
            # Encode owning prompt's base tag (buf[0]) + current length so cross-slot bleed is caught immediately!
            return buf[0] * 1000 + len(buf)

        def snapshot_slot(self, slot_id, limit):
            blob = json.dumps(self.live_slots[slot_id]).encode()
            return blob, len(blob)

        def restore_slot(self, slot_id, blob):
            self.live_slots[slot_id] = json.loads(blob.decode())

    vol = FakeMultiSlotVolume()

    class StubMultiSlotQwen4Backend(Qwen4Backend):
        def __init__(self, volume):
            self._model_id = "qwen4-p1-test"
            self.volume = volume
            self.fused4 = True
            self.all_tpu = False
            self.active = False
            self.host_cache_cap = 256 << 20
            self.stops = {248044}
            self.serial_only = not volume.supports_multi_slot
            self.session_state_bytes = volume.session_state_bytes
            self.kv_bytes_per_token = volume.kv_bytes_per_token
            self.linear_state_bytes = volume.linear_state_bytes
            self.supports_chunked_prefill = False
            self.supports_prefix_cache = True
            self.tokenizer = SimpleNamespace(
                decode=lambda ids: "".join(f"<{x}>" for x in ids),
                decode_bytes=lambda ids: "".join(f"<{x}>" for x in ids).encode("utf-8"),
                decode_single_token_bytes=lambda i: f"<{i}>".encode("utf-8"),
            )

        @property
        def context_length(self):
            return self.volume.capacity

        async def encode(self, text):
            return [int(text)]

    be = StubMultiSlotQwen4Backend(vol)
    assert be.serial_only is False
    sched = Scheduler(be, max_concurrent=8, decode_quantum=8)
    await sched.start()
    try:
        order = []
        outputs = {}

        async def run_stream(idx, n_toks):
            got = []
            async def sink(txt):
                order.append(idx)
                got.append(txt)
            req = await sched.generate(
                f"s-{idx}", [idx + 1],
                GenerateParams(max_tokens=n_toks, temperature=0.0, top_p=1.0, top_k=1),
                sink,
            )
            outputs[idx] = (req, got)

        # Launch 8 concurrent streaming sessions (1 long + 7 medium) -> zero HoL blocking, zero bleed
        await asyncio.gather(*(run_stream(i, 24 if i > 0 else 40) for i in range(8)))

        assert set(order) == set(range(8))
        # Within the first 8 * decode_quantum tokens, multiple distinct sessions must have streamed!
        assert len(set(order[:64])) >= 4, f"expected interleaved streaming, got {order[:64]}"
        for i in range(8):
            req, got = outputs[i]
            assert req.state == "done"
            want_n = 24 if i > 0 else 40
            assert len(req.generated) == want_n
            # Verify EVERY generated token belongs strictly to session i (base tag i+1, monotonic step)
            expected = [(i + 1) * 1000 + (k + 1) for k in range(want_n)]
            assert req.generated == expected, f"cross-session bleed in session {i}: {req.generated[:5]}"

        # Verify cancellation cleanly destroys the slot with 0 leak
        victim = sched.submit(
            "cancel-me", [99],
            GenerateParams(max_tokens=500, temperature=0.0, top_p=1.0, top_k=1),
        )
        await asyncio.sleep(0.02)
        assert sched.cancel("cancel-me") is True
        for _ in range(100):
            if victim.state in ("done", "error"):
                break
            await asyncio.sleep(0.01)
        assert victim.finish_reason == "cancelled"
        assert vol.live_slots == {}, f"leaked multi-slot sessions: {vol.live_slots}"
        assert len(vol.destroyed) == 9
    finally:
        await sched.stop()


def test_qwen4_host_prefix_cache_not_clamped_by_npu_mem_limit():
    """MYS-3441 Bug #2: Qwen4 snapshots live in Host RAM (0 B NPU ION) and must
    keep ``backend.host_cache_cap`` (e.g. 6 GiB on 64 GB board) even when the
    model's default NPU ``mem_limit - static`` runtime budget is ~510 MiB.
    """
    from app.engine.base import GenerateParams
    from app.engine.prefix_cache import PrefixCache
    from app.engine.scheduler import Request, Scheduler
    from app.engine.worker import apply_mem_limit, configure

    MIB = 1 << 20
    GIB = 1 << 30

    class HostCacheQwen4Backend:
        kind = "chat"
        serial_only = False
        context_length = 131072
        kv_bytes_per_token = 20480
        linear_state_bytes = 36_765_696
        session_state_bytes = 183_730_176
        host_cache_cap = 6 * GIB
        snapshot_store = None
        cache_prompt_logits = True

    backend = HostCacheQwen4Backend()
    sched = Scheduler(backend, prefix_cache=PrefixCache(max_entries=32), max_concurrent=4)
    sched.device_budget_bytes = 8 * GIB
    sched.kv_budget_bytes = sched.device_budget_bytes

    static = 20_705 * MIB
    default_limit = static + 510 * MIB  # reproduces MYS-3441 ~510 MiB NPU default budget
    apply_mem_limit(sched, backend, default_limit, static)
    applied = configure(sched, backend, {"cache_entries": 32, "cache_ttl_min": 120})

    # Host-RAM prefix cache keeps full 6 GiB instead of being clamped to 510 MiB
    assert applied["kv_budget_bytes"] == 510 * MIB
    assert applied["cache_max_bytes"] == 6 * GIB
    assert sched.prefix_cache.max_bytes == 6 * GIB
    assert sched.stats()["cache"]["location"] == "host"

    # Changing NPU mem_limit must NOT shrink the Host-RAM prefix cache ceiling
    apply_mem_limit(sched, backend, static + 256 * MIB, static)
    assert sched.kv_budget_bytes == 256 * MIB
    assert sched.prefix_cache.max_bytes == 6 * GIB

    # Active 64K session against a 256 MiB NPU budget must still allow caching
    # 32K / 64K Host-RAM snapshots, and Host-RAM cache bytes must not inflate
    # NPU ``used_bytes()`` or get evicted by NPU ``_make_cache_room``.
    active_req = Request("r64k", [1] * 65536, GenerateParams(max_tokens=512))
    sched._active.append(active_req)
    assert sched._cache_room_for(32768) is True
    assert sched._cache_room_for(65536) is True

    snap64k = SimpleNamespace(nbytes=1500 * MIB)
    sched.prefix_cache.put([1] * 65536, snap64k)
    assert sched.prefix_cache.nbytes == 1500 * MIB
    assert sched.used_bytes() < 1500 * MIB
    sched._make_cache_room(250 * MIB)
    assert sched.prefix_cache.nbytes == 1500 * MIB
    assert sched._relieve() is False

    # Explicit CLI ``--no-prefix-cache`` / ``--device-kv-budget-mb 0`` still turns cache OFF
    sched.cache_cli_cap_bytes = 0
    off = configure(sched, backend, {})
    assert off["cache_max_bytes"] == 0
    assert sched._cache_room_for(2048) is False


@pytest.mark.asyncio
async def test_qwen4_snapshot_points_reuses_long_system_prompt_across_queries():
    """Verify Qwen4Backend.snapshot_points enables shared long system-prompt reuse
    while preserving 100% identical replay, multi-turn continuation, and zero
    split overhead for short system prompts or user-only prompts.
    """
    from app.engine.base import GenerateParams
    from app.engine.qwen4.backend import Qwen4Backend
    from app.engine.qwen4.tokenizer import Prompt
    from app.engine.scheduler import Scheduler

    IM_START, IM_END, SYS_ID, NL = 248045, 248046, 8678, 198

    class FakeTok:
        def encode_single_token(self, s):
            return {"<|im_start|>": IM_START, "<|im_end|>": IM_END}[s]

        def encode_ordinary(self, s):
            return [SYS_ID] if s == "system" else [1]

        def decode(self, ids):
            return "".join(f"<{x}>" for x in ids)

        def decode_bytes(self, ids):
            return self.decode(ids).encode("utf-8")

        def decode_single_token_bytes(self, i):
            return f"<{i}>".encode("utf-8")

    class FakeMultiSlotVolume:
        supports_multi_slot = True
        grid = (16, 16)
        capacity = 131072
        session_state_bytes = 183_730_176
        kv_bytes_per_token = 20480
        linear_state_bytes = 36_765_696

        def __init__(self):
            self._next = 1
            self.slots = {}

        def create_session(self):
            sid = self._next
            self._next += 1
            self.slots[sid] = []
            return sid

        def destroy_session(self, sid):
            self.slots.pop(sid, None)

        def slot_length(self, sid):
            return len(self.slots[sid])

        def append_slot(self, sid, ids, images=()):
            self.slots[sid].extend(int(x) for x in ids)
            return 5000 + len(self.slots[sid])

        def snapshot_slot(self, sid, limit):
            blob = json.dumps(self.slots[sid]).encode()
            return blob, len(blob)

        def restore_slot(self, sid, blob):
            self.slots[sid] = json.loads(blob.decode())

    class StubQwen4(Qwen4Backend):
        def __init__(self):
            self._model_id = "qwen4-snap-test"
            self.volume = FakeMultiSlotVolume()
            self.fused4 = True
            self.all_tpu = False
            self.active = False
            self.serial_only = False
            self.cache_prompt_logits = True
            self.host_cache_cap = 256 << 20
            self.stops = {248044}
            self.tokenizer = FakeTok()
            self.kv_bytes_per_token = self.volume.kv_bytes_per_token
            self.linear_state_bytes = self.volume.linear_state_bytes
            self.session_state_bytes = self.volume.session_state_bytes

    be = StubQwen4()

    # 1. Short system prompt (<128 tok) and user-only prompt must NOT split
    short_sys = [IM_START, SYS_ID, NL] + [10] * 20 + [IM_END, NL, IM_START, 77, NL, 88, IM_END, NL, IM_START, 99, NL]
    assert be.snapshot_points(short_sys) == []
    user_only = [IM_START, 77, NL] + [10] * 200 + [IM_END, NL, IM_START, 99, NL]
    assert be.snapshot_points(user_only) == []
    img_prompt = Prompt([IM_START, SYS_ID, NL] + [10] * 200 + [IM_END, NL, IM_START, 77, NL, 88, IM_END, NL], images=[b"img"])
    assert be.snapshot_points(img_prompt) == []

    # 2. Long system prompt (>=128 tok): returns exact system_end boundary
    sys_prefix = [IM_START, SYS_ID, NL] + list(range(100, 260)) + [IM_END, NL]
    prompt_a = sys_prefix + [IM_START, 77, NL, 11, 12, 13, IM_END, NL, IM_START, 99, NL]
    prompt_b = sys_prefix + [IM_START, 77, NL, 21, 22, 23, 24, IM_END, NL, IM_START, 99, NL]
    assert be.snapshot_points(prompt_a) == [len(sys_prefix)]

    # 2b. Dual leading system blocks (Qwen4ChatEncoder reasoning-effort header + caller system prompt)
    hdr_sys = [IM_START, SYS_ID, NL, 1, 2, 3, 4, 5, 6, 7, 8, IM_END, NL]
    dual_sys_prefix = hdr_sys + sys_prefix
    dual_prompt = dual_sys_prefix + [IM_START, 77, NL, 11, 12, 13, IM_END, NL, IM_START, 99, NL]
    assert be.snapshot_points(dual_prompt) == [len(dual_sys_prefix)]

    async def _noop(_t):
        return None

    sched = Scheduler(be, max_concurrent=4)
    await sched.start()
    try:
        r1 = await sched.generate("q1", prompt_a, GenerateParams(max_tokens=4), _noop)
        assert r1.cached_tokens == 0
        assert sched.prefix_cache.has(sys_prefix)
        assert sched.prefix_cache.has(prompt_a)
        assert sched.prefix_cache.has(prompt_a + r1.generated[:-1])

        # Different user query sharing the same long system prompt -> hits system_end!
        r2 = await sched.generate("q2", prompt_b, GenerateParams(max_tokens=4), _noop)
        assert r2.cached_tokens == len(sys_prefix)

        # 100% identical prompt replay -> hits full prompt_a!
        r3 = await sched.generate("q3", prompt_a, GenerateParams(max_tokens=4), _noop)
        assert r3.cached_tokens == len(prompt_a)

        # Multi-turn continuation -> hits prompt_a + consumed generated tokens!
        turn2 = prompt_a + r1.generated + [IM_END, NL, IM_START, 77, NL, 31, 32, IM_END, NL, IM_START, 99, NL]
        r4 = await sched.generate("q4", turn2, GenerateParams(max_tokens=4), _noop)
        assert r4.cached_tokens == len(prompt_a) + len(r1.generated) - 1
    finally:
        await sched.stop()


@pytest.mark.asyncio
async def test_fused4_pipeline_prefetch_lockfree_len_and_drain():
    """Verify Fused4ChatSession single-step NPU prefetch overlap, lock-free token_len,
    and clean drain on close/reset (MYS-3447)."""
    import asyncio
    import threading
    import time
    from concurrent.futures import ThreadPoolExecutor

    from app.engine.base import GenerateParams
    from app.engine.qwen4.backend import Fused4ChatSession, Qwen4Backend

    class SlowAppendVolume:
        capacity = 4096
        kv_bytes_per_token = 0
        linear_state_bytes = 0
        session_state_bytes = 0
        supports_multi_slot = True

        def __init__(self):
            self.slots = {}
            self._next = 1
            self.append_calls = []
            self.slot_len_calls = 0
            self.lock = threading.Lock()

        def create_session(self):
            sid = self._next
            self._next += 1
            self.slots[sid] = []
            return sid

        def destroy_session(self, sid):
            self.slots.pop(sid, None)

        def slot_length(self, sid):
            self.slot_len_calls += 1
            return len(self.slots[sid])

        def append_slot(self, sid, ids, images=()):
            time.sleep(0.015)
            with self.lock:
                self.slots[sid].extend(int(x) for x in ids)
                self.append_calls.append((sid, list(ids)))
                return 100 + len(self.slots[sid])

        def reset_slot(self, sid):
            self.slots[sid] = []

    class StubPipeQwen4(Qwen4Backend):
        def __init__(self):
            self._model_id = "qwen4-pipe"
            self.volume = SlowAppendVolume()
            self.fused4 = True
            self.all_tpu = False
            self.active = False
            self.serial_only = False
            self.cache_prompt_logits = True
            self.host_cache_cap = 0
            self.stops = {248044}
            self.tokenizer = None
            self._executor = ThreadPoolExecutor(max_workers=1)
            self.kv_bytes_per_token = 0
            self.linear_state_bytes = 0
            self.session_state_bytes = 0

    be = StubPipeQwen4()
    try:
        sess = Fused4ChatSession(be)
        assert isinstance(sess, Fused4ChatSession)
        # Prefill 4 tokens -> cached next token 104, lock-free token_len == 4
        await sess.feed_prompt([1, 2, 3, 4])
        assert sess.token_len == 4
        assert be.volume.slot_len_calls == 0

        # Step 1 reads cached token 104 without calling append_slot
        t1, dt1, cached1 = await sess.step_timed()
        assert t1 == 104 and cached1 is True and dt1 == 0.0
        assert len(be.volume.append_calls) == 1

        # Prefetch step 2 while simulating async SSE/event-loop work (~12ms)
        assert sess.prefetch_next() is True
        await asyncio.sleep(0.012)
        t0 = time.perf_counter()
        t2, dt2, cached2 = await sess.step_timed()
        wait_wall = time.perf_counter() - t0
        assert t2 == 105 and cached2 is False
        assert sess.token_len == 5
        # Most of the 15ms append overlapped with the 12ms sleep, while dt2 reports full NPU step time
        assert wait_wall < 0.010, f"prefetch did not overlap: wait_wall={wait_wall:.4f}s"
        assert dt2 >= 0.012, f"step_timed lost true NPU duration: dt2={dt2:.4f}s"
        assert be.volume.slot_len_calls == 0

        # Close with an in-flight prefetch must drain cleanly before destroying slot
        assert sess.prefetch_next() is True
        await sess.close()
        assert sess._closed is True
        assert len(be.volume.slots) == 0
    finally:
        be._executor.shutdown(wait=True)


@pytest.mark.asyncio
async def test_fused4_continuous_burst_context_limit_stop_and_concurrency():
    """Verify continuous max-ahead=1 decode burst preserves exact consumed_tokens,
    context_limit boundary, mid-burst EOS, and 4-way concurrent isolation (MYS-3447)."""
    import asyncio
    import threading
    import time
    from concurrent.futures import ThreadPoolExecutor

    from app.engine.base import GenerateParams
    from app.engine.qwen4.backend import Qwen4Backend
    from app.engine.scheduler import Scheduler

    class BurstVolume:
        kv_bytes_per_token = 0
        linear_state_bytes = 0
        session_state_bytes = 0
        supports_multi_slot = True

        def __init__(self, capacity=2048, stop_after=None):
            self.capacity = capacity
            self.stop_after = stop_after
            self.slots = {}
            self.seq_base = {}
            self._next = 1
            self.lock = threading.Lock()

        def create_session(self):
            with self.lock:
                sid = self._next
                self._next += 1
                self.slots[sid] = []
                return sid

        def destroy_session(self, sid):
            with self.lock:
                self.slots.pop(sid, None)

        def slot_length(self, sid):
            return len(self.slots[sid])

        def append_slot(self, sid, ids, images=()):
            time.sleep(0.005)
            with self.lock:
                s = self.slots[sid]
                if not s:
                    self.seq_base[sid] = int(ids[0]) * 100
                s.extend(int(x) for x in ids)
                n = len(s)
                if self.stop_after is not None and n >= self.stop_after:
                    return 248044
                return self.seq_base[sid] + n

        def snapshot_slot(self, sid, limit):
            blob = json.dumps(self.slots[sid]).encode()
            return blob, len(blob)

        def restore_slot(self, sid, blob):
            self.slots[sid] = json.loads(blob.decode())

    class FakeTok:
        def encode_single_token(self, s):
            return {"<|im_start|>": 248045, "<|im_end|>": 248046}[s]

        def encode_ordinary(self, s):
            return [1]

        def decode_bytes(self, ids):
            return (" ".join(str(x) for x in ids)).encode()

        def decode_single_token_bytes(self, i):
            return f" {i}".encode()

    class StubBurstQwen4(Qwen4Backend):
        def __init__(self, capacity=2048, stop_after=None):
            self._model_id = "qwen4-burst"
            self.volume = BurstVolume(capacity=capacity, stop_after=stop_after)
            self.fused4 = True
            self.all_tpu = False
            self.active = False
            self.serial_only = False
            self.cache_prompt_logits = True
            self.host_cache_cap = 16 << 20
            self.stops = {248044}
            self.tokenizer = FakeTok()
            self._executor = ThreadPoolExecutor(max_workers=1)
            self.kv_bytes_per_token = 0
            self.linear_state_bytes = 0
            self.session_state_bytes = 0

    async def _noop(_t):
        return None

    # 1) Sole request: exact max_tokens=10, decode_steps=9, exact prefix cache snapshot
    be1 = StubBurstQwen4(capacity=2048)
    sched1 = Scheduler(be1, max_concurrent=4, decode_quantum=4)
    await sched1.start()
    try:
        prompt = [7, 1, 2, 3, 4, 5, 6, 8, 9, 10]
        r = await sched1.generate("sole", prompt, GenerateParams(max_tokens=10), _noop)
        assert r.finish_reason == "length"
        assert len(r.generated) == 10
        assert r.decode_steps == 9
        assert r.generated == [710 + i for i in range(10)]
        assert sched1.prefix_cache.has(prompt + r.generated[:-1])
    finally:
        await sched1.stop()
        be1._executor.shutdown(wait=True)

    # 2) Context limit boundary: capacity=20, prompt=16 -> stops at token_len==19 (4 tokens generated, not prematurely 2!)
    be2 = StubBurstQwen4(capacity=20)
    sched2 = Scheduler(be2, max_concurrent=2, decode_quantum=4)
    await sched2.start()
    try:
        prompt = [3] + list(range(15))
        r = await sched2.generate("ctx", prompt, GenerateParams(max_tokens=20), _noop)
        assert r.finish_reason == "length"
        assert len(r.generated) == 4, f"premature context cutoff: {r.generated}"
        assert r.decode_steps == 3
    finally:
        await sched2.stop()
        be2._executor.shutdown(wait=True)

    # 3) Mid-burst EOS stop token: stop_after=13 with prompt=10 -> 3 visible tokens + EOS on 4th
    be3 = StubBurstQwen4(capacity=2048, stop_after=13)
    sched3 = Scheduler(be3, max_concurrent=2, decode_quantum=4)
    await sched3.start()
    try:
        prompt = [5] + list(range(9))
        r = await sched3.generate("eos", prompt, GenerateParams(max_tokens=20), _noop)
        assert r.finish_reason == "stop"
        assert r.generated == [510, 511, 512]
        assert r.decode_steps == 3
    finally:
        await sched3.stop()
        be3._executor.shutdown(wait=True)

    # 4) 4-way concurrent burst with decode_quantum=4: zero bleed across all 4 slots
    be4 = StubBurstQwen4(capacity=2048)
    sched4 = Scheduler(be4, max_concurrent=4, decode_quantum=4)
    await sched4.start()
    try:
        prompts = [[k + 1] + list(range(10, 20)) for k in range(4)]
        reqs = await asyncio.gather(*(
            sched4.generate(f"c{k}", prompts[k], GenerateParams(max_tokens=12), _noop)
            for k in range(4)
        ))
        for k, r in enumerate(reqs):
            base = (k + 1) * 100 + 11
            assert r.finish_reason == "length"
            assert r.generated == [base + i for i in range(12)], f"slot {k} bleed: {r.generated}"
            assert r.decode_steps == 11
    finally:
        await sched4.stop()
        be4._executor.shutdown(wait=True)


@pytest.mark.parametrize("networks", [169, 257])
def test_direct_cache_vpp_budget(tmp_path, monkeypatch, networks):
    from app.engine.qwen4.layout import qwen4_external_memory_plan

    (tmp_path / "config").mkdir()
    (tmp_path / "config/config.json").write_text(json.dumps(_sample_config()))
    model = tmp_path / "qwen4.bmodel"
    manifest = {
        "indexer": "tpu-qsa-fused4", "model": model.name, "capacity": 131072,
        "tile": 1, "grid": [16, 16], "logits_slab": 62080, "network_count": networks,
        "ple_layout": "cpu_w4", "ple_file": "ple_w4.bin",
        "embed_layout": "cpu_bf16", "embed_file": "embed_bf16.bin",
    }
    (tmp_path / "model-manifest.json").write_text(json.dumps(manifest))
    (tmp_path / "ple_w4.bin").write_bytes(b"P" * 2048)
    (tmp_path / "embed_bf16.bin").write_bytes(b"E" * 1024)
    for key in ("CV_Q4F_PLE_MEM", "CV_Q4F_PLE_CACHE_MB", "CV_Q4F_PLE_CACHE_VPP"):
        monkeypatch.delenv(key, raising=False)
    default = qwen4_external_memory_plan(model)
    assert default["mode"] == "emmc_direct"
    assert default["host_bytes"] == 256 << 20 and default["ion_extra_bytes"] == 0

    monkeypatch.setenv("CV_Q4F_PLE_CACHE_MB", "2048")
    host = qwen4_external_memory_plan(model)
    assert host["host_bytes"] == 2 << 30 and host["ion_extra_bytes"] == 0
    monkeypatch.setenv("CV_Q4F_PLE_CACHE_VPP", "1")
    vpp = qwen4_external_memory_plan(model)
    assert (130 << 20) < vpp["host_bytes"] < (131 << 20)
    assert vpp["ion_extra_bytes"] % 4096 == 0
    assert 0 <= vpp["ion_extra_bytes"] + vpp["host_bytes"] - (2 << 30) < 4096
    monkeypatch.setenv("CV_Q4F_PLE_CACHE_MB", "2049")
    with pytest.raises(ValueError, match="2048"):
        qwen4_external_memory_plan(model)
    monkeypatch.setenv("CV_Q4F_PLE_MEM", "emmc_mmap")
    assert qwen4_external_memory_plan(model)["ion_extra_bytes"] == 0


def test_qwen4_static_shift_batch_inventory():
    from app.engine.qwen4.layout import batch_networks, decode_batches

    opts = {"ple_layout": "cpu_w4", "embed_layout": "cpu_bf16", "rope_layout": "cpu",
                "shift_stage": True, "batched_prefill": True}
    base = fused4_networks(_sample_config(), **opts)
    assert len(base | batch_networks(decode_batches({"decode_batches": [1, 2, 4]}))) == 169
    assert "qsa_select" in base
    assert "qwen4_cb_shift_head_b3" not in batch_networks()
    assert not batch_networks(decode_batches({}))
    assert not batch_networks(decode_batches({"decode_batches": [1]}))

    direct = fused4_networks(_sample_config(), **opts, expert_mlp_direct_views=True,
                             qsa_select_layout="group_index_v1")
    assert base - direct == {"qsa_select"}
    assert direct - base == {"qwen4_pf_expert_mlp_8x", "qwen4_pf_expert_mlp_12x"}
    manifest = {"indexer": "tpu-qsa-fused4", "shift_stage": True, "decode_batches": list(range(1, 9))}
    wide = direct | batch_networks(decode_batches(manifest))
    assert len(wide) == 234
    joined = fused4_networks(_sample_config(), **opts, expert_mlp_direct_views=True,
                             qsa_select_layout="group_index_v1", qsa_query_fused=True)
    assert joined - direct == {f"qwen4_qsa_query_{i}" for i in range(3, 40, 4)}
    assert len(joined | batch_networks(decode_batches(manifest))) == 244
    windows = fused4_networks(_sample_config(), **opts, expert_mlp_direct_views=True,
                              qsa_select_layout="group_index_v1", qsa_query_fused=True, qsa_window_fused=True)
    assert windows - joined == {"qwen4_qsa_fa", "qwen4_qsa_shift_tail",
                                *(f"qwen4_qsa_shift_stage_{s}" for s in range(9))}
    assert len(windows | batch_networks(decode_batches(manifest))) == 255
    paired = fused4_networks(_sample_config(), **opts, expert_mlp_direct_views=True,
                             qsa_select_layout="group_index_v1", qsa_query_fused=True,
                             qsa_window_fused=True, paired_decode_fa=True)
    assert paired - windows == {"qwen4_pair_fa"}
    assert len(paired | batch_networks(decode_batches(manifest))) == 256
    sparse = fused4_networks(_sample_config(), **opts, expert_mlp_direct_views=True,
                             qsa_select_layout="group_index_v1", qsa_query_fused=True, qsa_window_fused=True,
                             paired_decode_fa=True, paired_qsa_fa=True)
    assert sparse - paired == {"qwen4_pair_qsa_fa"}
    assert len(sparse | batch_networks(decode_batches(manifest))) == 257
    with pytest.raises(ValueError):
        fused4_networks(_sample_config(), **opts, paired_qsa_fa=True)
    with pytest.raises(ValueError):
        fused4_networks(_sample_config(), paired_decode_fa=True)
    with pytest.raises(ValueError):
        fused4_networks(_sample_config(), **opts, qsa_window_fused=True)
    with pytest.raises(ValueError):
        fused4_networks(_sample_config(), **opts, qsa_query_fused=True)
    for b in range(2, 9):
        assert f"qwen4_cb_lm_head_b{b}" in wide
        assert (f"qwen4_cb_scatter_b{b}" in wide) == (b > 4)
    for bad in ([1, 2], [2, 4], [True, 2, 4], [1, 2, 4, 5], [1, 2, 3, 4, 4],
                list(range(1, 10)), [1, 2, 3, 4.0], "124"):
        with pytest.raises(ValueError):
            decode_batches({**manifest, "decode_batches": bad})
    with pytest.raises(ValueError):
        decode_batches({**manifest, "shift_stage": False})
    with pytest.raises(ValueError):
        fused4_networks(_sample_config(), qsa_select_layout="group_index_v1")
    with pytest.raises(ValueError):
        fused4_networks(_sample_config(), **opts, qsa_select_layout="unsupported")


@pytest.mark.parametrize("widths,limit", [
    (None, 4), ([1, 2, 4], 4), ([1, 2, 3, 4], 4), ([1, 2, 4, 8], 4), (list(range(1, 9)), 8),
])
def test_only_declared_qwen4_widths_raise_discovery_limit(tmp_path, widths, limit):
    from app.core.models import discover_models

    folder = tmp_path / "custom-qwen4"
    (folder / "config").mkdir(parents=True)
    (folder / "config/config.json").write_text(json.dumps(_sample_config()))
    (folder / "config/tiktoken.model").write_bytes(b"stub")
    (folder / "custom.bmodel").write_bytes(b"stub")
    manifest = {"model": "custom.bmodel", "capacity": 131072, "tile": 1, "grid": [16, 16],
                    "logits_slab": 62080, "indexer": "tpu-qsa-fused4", "shift_stage": True,
                    "network_count": 244 if limit == 8 else 169}
    if widths is not None:
        manifest["decode_batches"] = widths
    (folder / "model-manifest.json").write_text(json.dumps(manifest))
    info, = discover_models(tmp_path)
    assert info.qwen4_volume and info.batch_limit == limit
