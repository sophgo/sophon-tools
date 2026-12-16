"""Unit tests for MiniCPM-V-4.7-35B-A3B layout, zero-torch vision, backend, and model discovery."""
from __future__ import annotations

import asyncio
from io import BytesIO
import json
from pathlib import Path
from unittest import mock

import numpy as np
from PIL import Image
import pytest

from app.core.models import ModelManager, discover_models
from app.engine.minicpmv47.backend import (
    MiniCPMV47Backend,
    MiniCPMV47Prompt,
    MiniCPMV47Session,
    expand_minicpmv47_prompt,
)
from app.engine.minicpmv47.layout import (
    expected_networks,
    external_weight_files,
    minicpmv47_external_memory_plan,
    volume_manifest,
)
from app.engine.minicpmv47.vision import (
    MiniCPMV47SpecialIds,
    compute_canvas_mrope_position_ids,
    find_vision_block_offsets,
    preprocess_image,
)


def _make_jpeg_bytes(w: int, h: int, color=(120, 180, 60)) -> bytes:
    img = Image.new("RGB", (w, h), color=color)
    buf = BytesIO()
    img.save(buf, format="JPEG", quality=90)
    return buf.getvalue()


def _make_minicpmv47_config() -> dict:
    layer_types = [
        "full_attention" if (i + 1) % 4 == 0 else "linear_attention"
        for i in range(40)
    ]
    return {
        "model_type": "minicpmv4_7",
        "version": 4.7,
        "image_token_id": 248056,
        "image_start_id": 248078,
        "image_end_id": 248079,
        "slice_start_id": 248088,
        "slice_end_id": 248089,
        "newline_id": 198,
        "text_config": {
            "model_type": "qwen3_5_moe_text",
            "hidden_size": 2048,
            "num_hidden_layers": 40,
            "layer_types": layer_types,
            "vocab_size": 248144,
            "eos_token_id": None,
        },
        "vision_config": {
            "hidden_size": 1152,
            "intermediate_size": 4304,
            "num_hidden_layers": 27,
            "num_attention_heads": 16,
            "patch_size": 14,
            "image_size": 980,
        },
    }


def _make_volume_dir(root: Path, *, with_embed: bool = True, with_tokenizer: bool = True) -> Path:
    mdir = root / "minicpm-v-4.7-35b-a3b"
    (mdir / "config").mkdir(parents=True)
    bmodel = mdir / "minicpm-v-4.7-35b-a3b_w4bf16_seq131072_cv84x6_4core_fused.bmodel"
    bmodel.write_bytes(b"stub-bmodel")
    cfg = _make_minicpmv47_config()
    (mdir / "config" / "config.json").write_text(json.dumps(cfg))
    (mdir / "config" / "generation_config.json").write_text(
        json.dumps({"eos_token_id": [248044, 248046]})
    )
    if with_tokenizer:
        (mdir / "config" / "tokenizer.json").write_text("{}")
    if with_embed:
        (mdir / "embed_w8.bin").write_bytes(b"0" * 4096)
    manifest = {
        "model": bmodel.name,
        "arch": "minicpmv4_7",
        "indexer": "minicpmv47-fused4",
        "capacity": 131072,
        "vocab_size": 248144,
        "padded_vocab_size": 248320,
        "network_count": 101,
        "batched_prefill": True,
        "embed_file": "embed_w8.bin",
        "vit_buckets": [256, 512, 768, 1024, 1280],
        "vit_modes": ["16x", "4x"],
    }
    (mdir / "model-manifest.json").write_text(json.dumps(manifest))
    return bmodel


def test_layout_manifest_and_inventory(tmp_path):
    bmodel = _make_volume_dir(tmp_path)
    mf = volume_manifest(bmodel)
    assert mf is not None
    assert mf["indexer"] == "minicpmv47-fused4"
    assert mf["capacity"] == 131072

    ext = external_weight_files(mf, bmodel.parent)
    assert [p.name for p in ext] == ["embed_w8.bin"]

    plan = minicpmv47_external_memory_plan(bmodel)
    assert plan is not None
    assert plan["host_bytes"] == 4096
    assert plan["ion_extra_bytes"] == 0

    nets = expected_networks(_make_minicpmv47_config(), mf)
    assert len(nets) == 101
    assert "minicpmv47_shift_head" in nets
    assert "minicpmv47_shift_tail" in nets
    assert "minicpmv47_lm_head" in nets
    assert "minicpmv47_vit_16x" in nets and "minicpmv47_vit_4x" in nets
    assert "minicpmv47_pf_res_add" in nets

    # Both v1 9-window and v2 14-window + Split-K manifests must load cleanly
    v1_mf = dict(mf, windows=[64, 256, 1024, 4096, 8192, 16384, 32768, 65536, 131072])
    (bmodel.parent / "model-manifest.json").write_text(json.dumps(v1_mf))
    loaded_v1 = volume_manifest(bmodel)
    assert loaded_v1 is not None and len(loaded_v1["windows"]) == 9
    assert len(expected_networks(_make_minicpmv47_config(), loaded_v1)) == 101

    v2_mf = dict(
        mf,
        windows=[64, 256, 1024, 2304, 4352, 8448, 12544, 16640, 24832, 33024, 49408, 65792, 98560, 131072],
        fa_splitk_min_window=2304,
        fa_splitk_mode="block_diag_matmul_f32sm",
    )
    (bmodel.parent / "model-manifest.json").write_text(json.dumps(v2_mf))
    loaded_v2 = volume_manifest(bmodel)
    assert loaded_v2 is not None and len(loaded_v2["windows"]) == 14
    assert loaded_v2["fa_splitk_min_window"] == 2304
    assert len(expected_networks(_make_minicpmv47_config(), loaded_v2)) == 101

    # Path traversal in embed_file must be rejected
    bad_mf = dict(mf, embed_file="../escape.bin")
    (bmodel.parent / "model-manifest.json").write_text(json.dumps(bad_mf))
    with pytest.raises(ValueError):
        volume_manifest(bmodel)


def test_vision_preprocess_16x_4x_and_max_patches_clamp():
    jpg = _make_jpeg_bytes(640, 480)
    for mode, div in (("16x", 16), ("4x", 4)):
        proc = preprocess_image(jpg, downsample_mode=mode, max_patches=1280)
        assert len(proc.blocks) >= 1
        assert "<image>" in proc.placeholder and "</image>" in proc.placeholder
        for blk in proc.blocks:
            n_patches = blk.h_patches * blk.w_patches
            assert n_patches <= 1280
            assert n_patches % div == 0
            assert blk.pixel_values.shape == (1, 3, 14, n_patches * 14)
            assert blk.pos_ids.shape == (n_patches,)
            assert blk.num_output_tokens == n_patches // div
            if mode == "16x":
                assert blk.window_index.shape == (n_patches,)
                assert blk.reorder_index.shape == (n_patches // 4,)
            else:
                assert blk.reorder_index.shape == (n_patches,)

    # Extreme panorama must be clamped smoothly to <= max_patches
    pano = _make_jpeg_bytes(4096, 300)
    proc_p = preprocess_image(pano, downsample_mode="16x", max_patches=1024)
    for blk in proc_p.blocks:
        assert blk.h_patches * blk.w_patches <= 1024
        assert (blk.h_patches * blk.w_patches) % 16 == 0


def test_expand_prompt_and_canvas_mrope():
    jpg_a = _make_jpeg_bytes(448, 448, color=(200, 10, 10))
    jpg_b = _make_jpeg_bytes(320, 240, color=(10, 10, 200))

    raw = (
        "<|im_start|>user\n"
        "<|vision_start|><|image_pad|><|vision_end|>"
        "Compare with "
        "<|vision_start|><|image_pad|><|vision_end|>"
        "now<|im_end|>\n<|im_start|>assistant\n"
    )
    rendered, imgs = expand_minicpmv47_prompt(raw, [jpg_a, jpg_b], downsample_mode="16x")
    assert len(imgs) == 2
    assert "<|vision_start|>" not in rendered
    assert rendered.count("<image>") == 2
    assert "</image>\nCompare with " in rendered

    # Mismatched count raises ValueError
    with pytest.raises(ValueError):
        expand_minicpmv47_prompt(raw, [jpg_a], downsample_mode="16x")

    # Verify Canvas 3D M-RoPE offsets and monotonic resumption after image blocks
    sp = MiniCPMV47SpecialIds()
    toks = [10, 11, sp.image_start_id] + [sp.image_pad_id] * 64 + [sp.image_end_id, 198, 20, 21]
    offsets = find_vision_block_offsets(toks, special=sp)
    assert offsets == [3]
    pos3, max_p = compute_canvas_mrope_position_ids(toks, [[32, 32]], downsample_mode="16x", special=sp)
    assert pos3.shape == (3, len(toks))
    assert max_p == int(pos3.max())
    # Last two text tokens advance strictly after canvas
    assert pos3[0, -1] == pos3[0, -2] + 1
    assert pos3[0, -1] == pos3[1, -1] == pos3[2, -1]


def test_discover_models_and_config_dir(tmp_path):
    _make_volume_dir(tmp_path, with_embed=True, with_tokenizer=True)
    found = discover_models(tmp_path)
    assert len(found) == 1
    info = found[0]
    assert info.minicpmv47_volume is True
    assert info.qwen4_volume is False
    assert info.supports_vision is True
    assert info.supports_sampling is False
    assert info.context_length == 131072
    assert info.has_config is True

    mgr = ModelManager(tmp_path, backend_kind="mock")
    assert mgr.config_dir_for(info) == Path(info.path) / "config"

    # Missing embed_w8.bin marks has_config False
    (Path(info.path) / "embed_w8.bin").unlink()
    found2 = discover_models(tmp_path)
    assert found2[0].has_config is False


def test_backend_session_multimodal_and_concurrent_slots(tmp_path):
    bmodel = _make_volume_dir(tmp_path)
    cfg = _make_minicpmv47_config()
    mf = volume_manifest(bmodel)
    assert mf is not None

    class FakeVolume:
        def __init__(self):
            self.capacity = 131072
            self.networks = expected_networks(cfg, mf)
            self.vit_max_patches = 1280
            self.session_state_bytes = 64 << 20
            self.kv_bytes_per_token = 20480
            self.linear_state_bytes = 32 << 20
            self.lib = None
            self._next_sid = 1
            self.slots: dict[int, dict] = {}
            self.vit_calls: list[tuple[int, tuple]] = []

        def create_session(self):
            sid = self._next_sid
            self._next_sid += 1
            self.slots[sid] = {"len": 0, "max_pos": -1, "tokens": []}
            return sid

        def destroy_session(self, sid):
            self.slots.pop(sid, None)

        def slot_max_pos(self, sid):
            return self.slots[sid]["max_pos"]

        def vit_forward(self, *, mode, pixel_values, pos_ids, reorder_index, window_index):
            self.vit_calls.append((mode, tuple(pixel_values.shape)))
            n_out = len(pos_ids) // mode
            return np.ones((n_out, 2048), dtype=np.float32)

        def append_slot(self, sid, ids, *, pos3=None, img_row_idx=None, image_embeds=None, return_logits=False):
            st = self.slots[sid]
            st["tokens"].extend(int(x) for x in ids)
            st["len"] += len(ids)
            st["max_pos"] = int(pos3.max()) if pos3 is not None else (st["max_pos"] + len(ids))
            return 248044 if st["len"] > 100 else (1000 + st["len"])

        def snapshot_slot(self, sid, limit):
            raw = json.dumps(self.slots[sid]).encode("utf-8")
            return memoryview(raw), len(raw)

        def restore_slot(self, sid, blob):
            self.slots[sid] = json.loads(bytes(blob).decode("utf-8"))

        def close(self):
            pass

    class FakeTok:
        def __init__(self, *_a, **_kw):
            self._special = {
                "<|image_pad|>": 248056,
                "<image>": 248078,
                "</image>": 248079,
                "<slice>": 248088,
                "</slice>": 248089,
                "<|im_start|>": 248045,
                "<|im_end|>": 248046,
            }

        def token_to_id(self, t):
            return self._special[t]

        def encode(self, text):
            # Tokenize special markers literally and everything else by words/newlines
            import re
            pat = re.compile(r"(<\|image_pad\|>|<image>|</image>|<slice>|</slice>|<\|im_start\|>|<\|im_end\|>|\n)")
            out = []
            for part in pat.split(text):
                if not part:
                    continue
                if part in self._special:
                    out.append(self._special[part])
                elif part == "\n":
                    out.append(198)
                elif part == "system":
                    out.append(500)
                else:
                    out.extend([50 + (ord(c) % 40) for c in part[:8]])
            return out

        def decode_bytes(self, tokens, skip_special=True):
            return f"tok{tokens[0]}".encode("utf-8")

        def close(self):
            pass

    fake_vol = FakeVolume()
    with mock.patch("app.engine.minicpmv47.backend.MiniCPMV47Volume", return_value=fake_vol), \
         mock.patch("app.engine.minicpmv47.backend._NativeTokenizer", FakeTok):
        backend = MiniCPMV47Backend(bmodel, "minicpm-v-4.7-35b-a3b")
        assert backend.serial_only is False
        assert backend.supports_vision is True
        assert backend.supports_sampling is False

        async def _run_scenario():
            # 1) Text prompt is cacheable; image prompt is NOT cacheable
            tp = await backend.encode("<|im_start|>user\nhello<|im_end|>\n")
            assert isinstance(tp, MiniCPMV47Prompt) and tp.cacheable is True

            jpg = _make_jpeg_bytes(448, 448)
            mp = await backend.encode("<|im_start|>user\n<|vision_start|><|image_pad|><|vision_end|>describe<|im_end|>\n", [jpg])
            assert mp.cacheable is False
            assert mp.pos3 is not None and mp.pos3.shape == (3, len(mp))

            # 2) Two concurrent sessions run independently without crosstalk
            s1 = await backend.new_session()
            s2 = await backend.new_session()
            await s1.feed_prompt(mp)
            await s2.feed_prompt(tp)
            assert len(fake_vol.vit_calls) >= 1 and fake_vol.vit_calls[0][0] == 16
            t1, _, cached1 = await s1.step_timed()
            t2, _, cached2 = await s2.step_timed()
            assert cached1 is True and cached2 is True and t1 != t2

            # 3) Snapshot & restore on pure text session
            snap = await s2.snapshot(s2.token_len)
            s3 = await backend.new_session()
            await s3.restore(snap)
            assert s3.token_len == s2.token_len

            await s1.close()
            await s2.close()
            await s3.close()
            assert len(fake_vol.slots) == 0
            assert not backend.supports_batch
            fake_vol.supports_batch = True
            backend.manifest["windows"] = [64, 256, 1024, 2304, 4352, 8448, 12544, 16640,
                                           24832, 33024, 49408, 65792, 98560, 131072]
            calls = []

            def batch(slots, tokens):
                calls.append(tuple(slots))
                return [fake_vol.append_slot(i, [token]) for i, token in zip(slots, tokens)]

            fake_vol.step_batch = batch
            from app.engine.base import GenerateParams
            from app.engine.prefix_cache import PrefixCache
            from app.engine.scheduler import Scheduler
            scheduler = Scheduler(backend, prefix_cache=PrefixCache(max_bytes=0), max_concurrent=4)
            scheduler.kv_budget_bytes = 3 << 30
            requests = []

            async def sink(event):
                if len(requests[0].generated) == 2:
                    scheduler.cancel("0")

            await scheduler.start()
            try:
                for i in range(5):
                    requests.append(scheduler.enqueue(str(i), [i+1], GenerateParams(max_tokens=8), sink))
                await asyncio.wait_for(asyncio.gather(*(scheduler.wait(r) for r in requests)), 5)
                assert requests[0].finish_reason == "cancelled"
                assert [len(r.generated) for r in requests[1:]] == [8]*4
                assert any(len(c) == 4 for c in calls)
                assert calls[0][0] not in calls[-1]
                assert not fake_vol.slots
            finally:
                await scheduler.stop()
            await backend.close()

        asyncio.run(_run_scenario())


def test_minicpmv47_catalog_entry_and_required_files():
    import re
    from app.core.downloader import (
        MINICPMV47_128K_ARTIFACTS,
        MINICPMV47_128K_ID,
        MINICPMV47_128K_PREFIX,
        REQUIRED_FILES,
        catalog_entry,
    )

    entry = catalog_entry(MINICPMV47_128K_ID)
    assert entry is not None
    assert entry["kind"] == "chat"
    assert entry["vision"] is True
    assert entry["verified"] is True
    assert entry["context"] == 131072
    assert entry["prefix_cache"] is True
    files = entry["files"]
    assert len(files) == len(MINICPMV47_128K_ARTIFACTS) == 10
    install_paths = [f["install_as"] for f in files]
    assert entry["required_files"] == list(REQUIRED_FILES[MINICPMV47_128K_ID]) == install_paths
    for req in ("embed_bf16.bin", "model-manifest.json", "config/config.json", "config/tokenizer.json"):
        assert req in install_paths
    for f in files:
        assert f["dfss"].startswith(MINICPMV47_128K_PREFIX)
        assert re.match(r"^[0-9a-f]{32}$", f["md5"])
        assert f["size_bytes"] > 0
    assert entry["size_bytes"] == sum(f["size_bytes"] for f in files)


def test_batch_inventory_and_memory():
    mf = dict(decode_batches=[2, 4], windows=[64, 256, 1024, 2304, 4352, 8448, 12544,
                                               16640, 24832, 33024, 49408, 65792, 98560, 131072])
    names = expected_networks(_make_minicpmv47_config(), mf)
    assert len(names) == 204
    assert "minicpmv47_cb_L39_pre_b4" in names
    backend = MiniCPMV47Backend.__new__(MiniCPMV47Backend)
    backend.manifest = mf
    assert backend.kv_peak_rows(256) == 2048
    assert backend.kv_peak_rows(2048) == 2048
    assert backend.kv_peak_rows(2049) == 4352
    assert backend.kv_peak_rows(8192) == 12800
    assert backend.kv_peak_rows(131072) == 229632

    # A four-token tail after restoring a prefix can select a larger
    # prefill key bucket than decode and then round to a +256 window.
    mf["fa_configs"] = [[4, 4096], [4, 16384], [512, 8192]]
    assert backend.kv_peak_rows(8192) == 29184

    # Real 14-window artifact contains a 128 x 131072 FA fallback. It cannot
    # win until 256 x 65536 is exhausted, since there is no 128-row PF graph.
    mf["prefill_lens"] = [4, 16, 64, 256, 512, 1024, 2048]
    mf["fa_configs"] = [[4, k] for k in [256, 1024, 4096, 16384]] + [
        [128, 131072], [256, 256], [256, 2048], [256, 8192], [256, 65536]]
    assert backend.kv_peak_rows(256) == 2048
    assert backend.kv_peak_rows(2048) == 6656
    assert backend.kv_peak_rows(8192) == 29184
    assert backend.kv_peak_rows(65536) == 115200
    assert backend.kv_peak_rows(65537) == 229632


def test_upgraded_b8_manifest_inventory_and_batch_limit(tmp_path):
    """Upgraded B=2..8 manifest expands expected_networks, kv_peak_rows, and batch_limit."""
    bmodel = _make_volume_dir(tmp_path)
    mf = {
        "model": bmodel.name,
        "arch": "minicpmv4_7",
        "indexer": "minicpmv47-fused4",
        "capacity": 131072,
        "vocab_size": 248144,
        "padded_vocab_size": 248320,
        "network_count": 265,
        "windows": [64, 256, 1024, 2304, 4352, 8448, 12544, 16640,
                    24832, 33024, 49408, 65792, 98560, 131072],
        "prefill_lens": [4, 16, 64, 256, 512, 1024, 2048],
        "gdn_lens": [4, 16, 64, 256, 512, 1024, 2048],
        "decode_batches": [2, 3, 4, 5, 6, 7, 8],
        "cb_segment_batches": [2, 3, 4, 5, 6, 7, 8],
        "cb_fa_batches": [2, 3, 4, 5, 6, 7, 8],
        "fa_causal_configs": [[4, 4], [16, 16], [64, 64], [256, 256],
                              [512, 512], [1024, 1024], [2048, 2048],
                              [2048, 4096], [2048, 8192], [2048, 16384]],
        "expert_mlp_8x_lens": [1, 2, 4, 8, 12] + list(range(16, 257, 16)),
        "expert_mlp_12x_lens": [1, 2, 4, 8, 12] + list(range(16, 257, 16)),
        "batched_prefill": True,
        "embed_file": "embed_w8.bin",
        "vit_buckets": [256, 512, 768, 1024, 1280],
        "vit_modes": ["16x", "4x"],
    }
    (bmodel.parent / "model-manifest.json").write_text(json.dumps(mf))
    loaded = volume_manifest(bmodel)
    assert loaded is not None
    nets = expected_networks(_make_minicpmv47_config(), loaded)
    assert "minicpmv47_pf_fa_causal" in nets
    assert "minicpmv47_pf_expert_mlp_8x" in nets
    assert "minicpmv47_pf_expert_mlp_12x" in nets
    assert "minicpmv47_cb_fa_b8" in nets
    assert "minicpmv47_cb_lm_b8" in nets
    assert "minicpmv47_cb_segment_0_b8" in nets
    assert "minicpmv47_cb_segment_9_b8" in nets
    assert "minicpmv47_cb_L39_b8" in nets

    # Legacy manifest reports batch_limit 4; upgraded B=2..8 manifest reports 8.
    (info,) = discover_models(tmp_path)
    assert info.batch_limit == 8

    legacy_mf = dict(mf, decode_batches=[2, 4])
    legacy_mf.pop("cb_segment_batches")
    legacy_mf.pop("cb_fa_batches")
    (bmodel.parent / "model-manifest.json").write_text(json.dumps(legacy_mf))
    (legacy_info,) = discover_models(tmp_path)
    assert legacy_info.batch_limit == 4

    # Backend must expose max_decode_batch (consumed by scheduler.py & worker._concurrency_limit).
    from app.engine import worker as worker_mod

    class _StubVol:
        def __init__(self, supports_batch: bool, max_batch: int):
            self.supports_batch = supports_batch
            self.max_batch = max_batch

    be_334 = MiniCPMV47Backend.__new__(MiniCPMV47Backend)
    be_334.volume = _StubVol(True, 8)
    assert be_334.max_decode_batch == 8
    assert worker_mod._concurrency_limit(be_334) == 8

    be_204 = MiniCPMV47Backend.__new__(MiniCPMV47Backend)
    be_204.volume = _StubVol(True, 4)
    assert be_204.max_decode_batch == 4
    assert worker_mod._concurrency_limit(be_204) == 4

    be_nobatch = MiniCPMV47Backend.__new__(MiniCPMV47Backend)
    be_nobatch.volume = _StubVol(False, 1)
    assert be_nobatch.max_decode_batch == 1
