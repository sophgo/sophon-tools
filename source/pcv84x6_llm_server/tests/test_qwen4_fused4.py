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
    assert len(entry["files"]) == 7
    assert entry["required_files"] == list(REQUIRED_FILES[QWEN4_128K_ID])

    file_set = catalog_file_set(entry)
    assert len(file_set) == 7
    assert [f["install_as"] for f in file_set] == [p for p, _, _ in QWEN4_128K_ARTIFACTS]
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
        "network_count": 61,
        "ple_layout": "quad4",
        "lm_head_argmax": True,
    }))
    (cfg_dir / "config.json").write_text(json.dumps(_sample_config()))
    (cfg_dir / "generation_config.json").write_text("{}")
    (cfg_dir / "preprocessor_config.json").write_text("{}")
    (cfg_dir / "tokenizer_config.json").write_text("{}")

    # Missing config/tiktoken.model must be reported by install_incomplete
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
