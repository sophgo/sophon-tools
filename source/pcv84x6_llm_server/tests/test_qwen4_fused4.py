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
        "qwen4-35b-a3b_w4bf16_seq131072_cv84x6_4core_batched_pf_1024.bmodel",
        19_067_863_040,
        "1bb559b1a6ead6f8df7f37791017380d",
    )
    assert len(entry["files"]) == 9
    assert entry["required_files"] == list(REQUIRED_FILES[QWEN4_128K_ID])
    assert "ple_w4.bin" in entry["required_files"]
    assert "embed_w8.bin" in entry["required_files"]

    file_set = catalog_file_set(entry)
    assert len(file_set) == 9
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
        "network_count": 137,
        "batched_prefill": True,
        "prefill_lens": [4, 16, 64, 256, 512, 1024, 2048],
        "ple_layout": "cpu_w4",
        "ple_file": "ple_w4.bin",
        "embed_layout": "cpu_w8",
        "embed_file": "embed_w8.bin",
        "rope_layout": "cpu",
        "lm_head_argmax": True,
    }))
    (cfg_dir / "config.json").write_text(json.dumps(_sample_config()))
    (cfg_dir / "generation_config.json").write_text("{}")
    (cfg_dir / "preprocessor_config.json").write_text("{}")
    (cfg_dir / "tokenizer_config.json").write_text("{}")

    # Missing ple_w4.bin, embed_w8.bin, and config/tiktoken.model must be reported
    assert install_incomplete(QWEN4_128K_ID, model_dir) == [
        "ple_w4.bin", "embed_w8.bin", "config/tiktoken.model",
    ]

    (model_dir / "ple_w4.bin").write_bytes(b"ple")
    (model_dir / "embed_w8.bin").write_bytes(b"emb")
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

    # Default host mode: ION static estimate excludes ple_w4.bin + embed_w8.bin
    monkeypatch.delenv("CV_Q4F_PLE_MEM", raising=False)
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

    # eMMC INT4 direct mode: default 2048 MiB row cache + embed_w8.bin in Host RAM, 0 extra ION
    monkeypatch.setenv("CV_Q4F_PLE_MEM", "emmc_direct")
    monkeypatch.delenv("CV_Q4F_PLE_CACHE_MB", raising=False)
    plan_direct_def = qwen4_external_memory_plan(bmodel)
    assert plan_direct_def["mode"] == "emmc_direct"
    assert plan_direct_def["host_bytes"] == 1024 + 2048 * 1024 * 1024
    assert plan_direct_def["ion_extra_bytes"] == 0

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
