"""Unit and scheduler integration tests for 4-core static fused Qwen3.6-35B-A3B MoE."""
from __future__ import annotations

import asyncio
from concurrent.futures import ThreadPoolExecutor
import json
from pathlib import Path
from unittest.mock import patch

import pytest

from app.core.models import ModelManager, discover_models
from app.engine.base import GenerateParams
from app.engine.native import Prompt
from app.engine.prefix_cache import PrefixCache
from app.engine.qwen36.backend import Qwen36MoeBackend
from app.engine.qwen36.layout import (
    external_weight_files,
    fused4_networks,
    qwen36_external_memory_plan,
    volume_manifest,
)
from app.engine.scheduler import Scheduler
from app.engine.worker import build_backend


def _make_qwen36_config() -> dict:
    layer_types = [
        "full_attention" if (i + 1) % 4 == 0 else "linear_attention"
        for i in range(40)
    ]
    return {
        "model_type": "qwen3_5_moe",
        "text_config": {
            "hidden_size": 2048,
            "vocab_size": 248320,
            "num_hidden_layers": 40,
            "num_attention_heads": 16,
            "num_key_value_heads": 2,
            "head_dim": 256,
            "num_experts": 256,
            "num_experts_per_tok": 8,
            "layer_types": layer_types,
            "eos_token_id": [248044, 248046],
        },
        "vision_config": {
            "depth": 27,
            "hidden_size": 1152,
            "out_hidden_size": 2048,
        },
    }


def _make_qwen36_manifest(model_name: str, *, has_vit: bool = True) -> dict:
    return {
        "indexer": "qwen36-moe-fused4",
        "model": model_name,
        "capacity": 131072,
        "hidden_size": 2048,
        "num_layers": 40,
        "embed_layout": "cpu_w8",
        "embed_file": "embed_w8.bin",
        "has_vit": has_vit,
        "fa_causal_configs": [[4, 4], [16, 16], [2048, 2048]],
        "network_count": 101 if has_vit else 100,
    }


def _populate_volume(
    root: Path,
    dir_name: str = "qwen3.6-35b-a3b-128k",
    model_name: str = "qwen3.6-35b-a3b_w4bf16_seq131072_cv84x6_4core_fused4.bmodel",
    *,
    has_vit: bool = True,
    with_embed: bool = True,
    embed_size: int = 4096,
) -> Path:
    mdir = root / dir_name
    cfg_dir = mdir / "config"
    cfg_dir.mkdir(parents=True, exist_ok=True)
    bmodel = mdir / model_name
    bmodel.write_bytes(b"FAKE_BMODEL")
    (cfg_dir / "config.json").write_text(json.dumps(_make_qwen36_config()))
    (cfg_dir / "tokenizer.json").write_text("{}")
    (mdir / "model-manifest.json").write_text(
        json.dumps(_make_qwen36_manifest(model_name, has_vit=has_vit))
    )
    if with_embed:
        (mdir / "embed_w8.bin").write_bytes(b"\x00" * embed_size)
    return bmodel


def test_layout_volume_manifest_and_strict_isolation(tmp_path: Path) -> None:
    bmodel = _populate_volume(tmp_path)
    man = volume_manifest(bmodel)
    assert man is not None
    assert man["indexer"] == "qwen36-moe-fused4"
    assert man["capacity"] == 131072
    assert [p.name for p in external_weight_files(man, bmodel.parent)] == ["embed_w8.bin"]

    # Exact network count: 101 with ViT, 100 without ViT
    cfg = json.loads((bmodel.parent / "config/config.json").read_text())
    nets_vit = fused4_networks(cfg, man)
    assert len(nets_vit) == 101
    assert "vit" in nets_vit
    assert "qwen36_pf_fa_causal" in nets_vit
    assert "qwen36_shift_stage_8" in nets_vit
    assert "qwen36_pf_L39_mid" in nets_vit

    man_no_vit = dict(man, has_vit=False, network_count=100)
    nets_no_vit = fused4_networks(cfg, man_no_vit)
    assert len(nets_no_vit) == 100
    assert "vit" not in nets_no_vit

    # Legacy dynamic mask128 Qwen3.6 (no model-manifest.json) MUST return None cleanly
    legacy_dir = tmp_path / "qwen3.6-35b-mask128"
    (legacy_dir / "config").mkdir(parents=True)
    legacy_bm = legacy_dir / "qwen3.6-35b-a3b-int4-autoround_w4bf16_seq131072_bm1684x2_4core_history_dynamic_20261103_mask128.bmodel"
    legacy_bm.write_bytes(b"LEGACY_MASK128")
    (legacy_dir / "config/config.json").write_text(json.dumps(_make_qwen36_config()))
    assert volume_manifest(legacy_bm) is None

    # Qwen3.5 Dense & MiniCPM-V-4.7 manifests must NOT match Qwen3.6 volume_manifest
    for other_dir, other_indexer, other_mtype in (
        ("qwen35-vol", "qwen35-dense-fused4", "qwen3_5"),
        ("minicpm-vol", "minicpmv47-fused4", "minicpmv"),
        ("qwen4-vol", "qwen4-tier2-qsa", "qwen4"),
    ):
        od = tmp_path / other_dir
        (od / "config").mkdir(parents=True)
        obm = od / "model.bmodel"
        obm.write_bytes(b"OTHER")
        (od / "config/config.json").write_text(json.dumps({"model_type": other_mtype}))
        (od / "model-manifest.json").write_text(json.dumps({
            "indexer": other_indexer, "model": "model.bmodel", "capacity": 131072,
        }))
        assert volume_manifest(obm) is None


def test_external_memory_plan_default_mmap_and_overrides(tmp_path: Path, monkeypatch) -> None:
    bmodel = _populate_volume(tmp_path, embed_size=4096)
    monkeypatch.delenv("CV_Q36M_EMBED_MEM", raising=False)

    # Default mode is always file-backed MAP_SHARED mmap (0 anon Host RAM, 0 ION)
    plan_default = qwen36_external_memory_plan(bmodel, avail_host_bytes=20 << 30)
    assert plan_default is not None
    assert plan_default["mode"] == "mmap"
    assert plan_default["host_bytes"] == 0
    assert plan_default["ion_extra_bytes"] == 0

    # auto mode picks host only when plentiful RAM is available
    monkeypatch.setenv("CV_Q36M_EMBED_MEM", "auto")
    plan_auto_high = qwen36_external_memory_plan(bmodel, avail_host_bytes=12 << 30)
    assert plan_auto_high["mode"] == "host" and plan_auto_high["host_bytes"] == 4096
    plan_auto_low = qwen36_external_memory_plan(bmodel, avail_host_bytes=1800 << 20)
    assert plan_auto_low["mode"] == "mmap" and plan_auto_low["host_bytes"] == 0

    # Explicit ion override
    monkeypatch.setenv("CV_Q36M_EMBED_MEM", "ion")
    plan_ion = qwen36_external_memory_plan(bmodel, avail_host_bytes=12 << 30)
    assert plan_ion["mode"] == "ion" and plan_ion["ion_extra_bytes"] == 4096


def test_discover_models_and_worker_dispatch_preserve_legacy_mask128(tmp_path: Path) -> None:
    fused_bm = _populate_volume(tmp_path, dir_name="qwen3.6-35b-a3b-128k", has_vit=True)
    _populate_volume(tmp_path, dir_name="qwen3.6-missing-embed", with_embed=False)

    legacy = tmp_path / "qwen3.6-35b-mask128"
    (legacy / "config").mkdir(parents=True)
    legacy_bm = legacy / "qwen3.6-35b-a3b-int4-autoround_w4bf16_seq131072_bm1684x2_4core_history_dynamic_20261103_mask128.bmodel"
    legacy_bm.write_bytes(b"LEGACY_MASK128")
    (legacy / "config/config.json").write_text(json.dumps(_make_qwen36_config()))
    (legacy / "config/tokenizer.json").write_text("{}")

    models = {m.model_id: m for m in discover_models(tmp_path)}
    mf = models["qwen3.6-35b-a3b-128k"]
    assert mf.qwen36_volume is True
    assert mf.qwen35_volume is False
    assert mf.qwen4_volume is False
    assert mf.supports_vision is True
    assert mf.supports_sampling is False
    assert mf.context_length == 131072
    assert mf.has_config is True

    mm = models["qwen3.6-missing-embed"]
    assert mm.qwen36_volume is True
    assert mm.has_config is False

    ml = models["qwen3.6-35b-mask128"]
    assert ml.qwen36_volume is False
    assert ml.supports_sampling is True
    assert ml.has_config is True

    # Worker dispatch: fused4 -> Qwen36MoeBackend, legacy mask128 -> NativeBackend
    with patch("app.engine.qwen36.backend.Qwen36MoeBackend", return_value="Q36M_BACKEND") as mock_q36, \
         patch("app.engine.native.NativeBackend", return_value="NATIVE_BACKEND") as mock_nat:
        got_fused = build_backend("native", "qwen3.6-35b-a3b-128k", str(fused_bm), str(fused_bm.parent / "config"), 0)
        assert got_fused == "Q36M_BACKEND"
        assert mock_q36.call_count == 1
        assert mock_nat.call_count == 0

        got_leg = build_backend("native", "qwen3.6-35b-mask128", str(legacy_bm), str(legacy / "config"), 0)
        assert got_leg == "NATIVE_BACKEND"
        assert mock_nat.call_count == 1


class _FakeVolume:
    def __init__(self) -> None:
        self.capacity = 131072
        self.hidden_size = 2048
        self.vocab_size = 1000
        self.has_vision = True
        self.vit_max_patches = 2304
        self.session_state_bytes = 40 << 20
        self.kv_bytes_per_token = 20480
        self.linear_state_bytes = 35 << 20
        self.next_slot = 1
        self.slots: dict[int, list[int]] = {}
        self.append_calls: list[tuple[int, list[int]]] = []

    def create_session(self) -> int:
        sid = self.next_slot
        self.next_slot += 1
        self.slots[sid] = []
        return sid

    def destroy_session(self, slot_id: int) -> None:
        self.slots.pop(slot_id, None)

    def append_slot(self, slot_id: int, ids, pos3=None, images=()) -> int:
        seq = list(ids)
        self.slots[slot_id].extend(seq)
        self.append_calls.append((slot_id, seq))
        hist = self.slots[slot_id]
        if len(hist) >= 24:
            return 999
        return 100 + ((sum(hist) + len(hist)) % 50)

    def snapshot_slot(self, slot_id: int, limit: int):
        data = bytes(self.slots[slot_id])
        if len(data) > limit:
            raise ValueError("exceeds limit")
        return list(self.slots[slot_id]), max(len(data), 16)

    def restore_slot(self, slot_id: int, state) -> None:
        self.slots[slot_id] = list(state)

    def close(self) -> None:
        self.slots.clear()


class _FakeTok:
    def token_to_id(self, name: str) -> int | None:
        return {
            "<|im_start|>": 1,
            "<|im_end|>": 2,
            "<|image_pad|>": 3,
            "<|vision_start|>": 4,
            "<|endoftext|>": 999,
        }.get(name)

    def encode(self, text: str) -> list[int]:
        return [10 + (ord(c) % 80) for c in text] or [10]

    def decode_bytes(self, tokens, skip_special: bool = True) -> bytes:
        return (" ".join(str(t) for t in tokens)).encode("utf-8")

    def decode(self, tokens, skip_special: bool = True) -> str:
        return self.decode_bytes(tokens, skip_special=skip_special).decode("utf-8")

    def close(self) -> None:
        pass


def _make_fake_backend() -> Qwen36MoeBackend:
    b = Qwen36MoeBackend.__new__(Qwen36MoeBackend)
    b._model_id = "qwen3.6-35b-a3b-128k"
    b.volume = _FakeVolume()
    b._tok = _FakeTok()
    b._vision = True
    b._vision_proc = None
    b._vision_start_id = 4
    b._image_pad_id = 3
    b.stops = {2, 999}
    b.session_state_bytes = b.volume.session_state_bytes
    b.kv_bytes_per_token = b.volume.kv_bytes_per_token
    b.linear_state_bytes = b.volume.linear_state_bytes
    b.host_cache_cap = 64 << 20
    b._executor = ThreadPoolExecutor(max_workers=1)
    return b


def test_snapshot_points_and_vision_cacheability() -> None:
    b = _make_fake_backend()
    toks = [1] + [20] * 18 + [2, 10] + [1] + [30] * 12 + [2, 10] + [1, 40, 41]
    pts = b.snapshot_points(toks)
    assert len(pts) >= 1
    assert all(p % 4 == 0 for p in pts)

    vp = Prompt(toks, pos3=[0] * (3 * len(toks)), images=[{"offset": 5}])
    vp.cacheable = False
    assert b.snapshot_points(vp) == []
    b._executor.shutdown(wait=True)


def test_burst_prefetch_multi_slot_prefix_cache_and_4way_concurrency() -> None:
    async def _run_all() -> None:
        b = _make_fake_backend()
        try:
            s1 = await b.new_session()
            prompt = [1] + [20] * 19
            await s1.feed_prompt(prompt)
            t0, dt0, cached0 = await s1.step_timed()
            assert cached0 is True and dt0 == 0.0
            assert s1.start_prefetch_burst(max_steps=3) is True
            t1, dt1, cached1 = await s1.step_timed()
            assert cached1 is False and dt1 >= 0.0 and isinstance(t1, int)
            s1.pause_prefetch()
            await s1.drain_prefetch()

            snap = await s1.snapshot(len(s1.consumed_tokens))
            s2 = await b.new_session()
            assert s2._slot_id != s1._slot_id
            await s2.restore(snap)
            assert s2.token_len == len(s1.consumed_tokens)
            await s1.close()
            await s2.close()

            cache = PrefixCache(max_bytes=64 << 20)
            sched = Scheduler(b, prefix_cache=cache, max_concurrent=4)
            await sched.start()
            try:
                base_prefix = [1] + [25] * 15

                async def _run_req(rid: str, toks: list[int]):
                    deltas: list[str] = []

                    async def _on_delta(text: str) -> None:
                        deltas.append(text)

                    req = await sched.generate(rid, Prompt(toks), GenerateParams(max_tokens=3), _on_delta)
                    return req, "".join(deltas)

                r1, _ = await _run_req("r1", base_prefix + [50, 51, 52, 53])
                assert r1.state == "done" and len(r1.generated) == 3

                results = await asyncio.gather(*[
                    _run_req(f"c{i}", base_prefix + [60 + i, 70 + i, 80 + i, 90 + i])
                    for i in range(4)
                ])
                assert all(req.state == "done" and len(req.generated) == 3 for req, _ in results)
                assert len({txt for _, txt in results}) == 4
            finally:
                await sched.stop()
        finally:
            await b.close()

    asyncio.run(_run_all())


def test_batch_inventory_and_peak():
    b = _make_fake_backend()
    assert not b.supports_batch
    b.manifest = {"windows": [64, 256, 1280, 2304, 4352, 8448, 65792, 98560, 131072]}
    assert b.kv_peak_rows(64) == b.kv_peak_rows(2048) == 2304
    assert b.kv_peak_rows(2305) == 2304 + 4352
    assert b.kv_peak_rows(131072) == 98560 + 131072
    m = _make_qwen36_manifest("a")
    m["decode_batches"] = [2, 4]
    nets = fused4_networks(_make_qwen36_config(), m)
    assert len(nets) == 204
    assert {"qwen36_cb_gdn_00_b2", "qwen36_cb_post_39_b4", "qwen36_cb_fa"} <= nets


@pytest.mark.parametrize("widths", [[2, 3, 4], [2, 3, 4, 6], [2, 3, 4, 6, 8], list(range(2, 9))])
def test_extended_inventory(widths):
    manifest = _make_qwen36_manifest("a")
    manifest["decode_batches"] = widths
    nets = fused4_networks(_make_qwen36_config(), manifest)
    assert len(nets) == 102 + 51 * len(widths)
    for width in widths:
        assert {f"qwen36_cb_gdn_00_b{width}", f"qwen36_lm_head_b{width}",
                f"qwen36_cb_post_39_b{width}"} <= nets


@pytest.mark.parametrize("bad", [[2, 4, 8], [2, 3, 4, 5], [2, 3.0, 4], "2,4"])
def test_reject_bad_widths(bad):
    with pytest.raises(ValueError, match="decode_batches"):
        fused4_networks(_make_qwen36_config(), {"decode_batches": bad})


def test_budget_and_worker_limits_follow_volume(tmp_path):
    from app.engine.worker import _concurrency_limit

    for key, widths in (("old", [2, 4]), ("wide", list(range(2, 9)))):
        path = _populate_volume(tmp_path, dir_name=key)
        manifest = path.parent / "model-manifest.json"
        data = json.loads(manifest.read_text())
        data.update(decode_batches=widths, network_count=102+51*len(widths))
        manifest.write_text(json.dumps(data))
    mgr = ModelManager(tmp_path, backend_kind="native", max_concurrent_per_model=8)
    mgr.max_concurrent_for_limits = 8
    models = {info.model_id: info for info in discover_models(tmp_path)}
    assert mgr.live_concurrency(models["wide"]) == 8
    assert mgr.live_concurrency(models["old"]) == 4
    legacy = mgr.mem_limit_default_bytes(models["old"])
    mgr.max_concurrent_for_limits = 4
    assert mgr.mem_limit_default_bytes(models["old"]) == legacy
    backend = _make_fake_backend()
    backend.volume.supports_batch = True
    backend.volume.max_batch = 8
    assert _concurrency_limit(backend) == 8
    backend.volume.max_batch = 4
    assert _concurrency_limit(backend) == 4


def test_grouped_split_k_inventory():
    manifest = _make_qwen36_manifest("a")
    manifest.update(decode_batches=list(range(2, 9)), cb_fa_batches=[2, 3, 4])
    nets = fused4_networks(_make_qwen36_config(), manifest)
    assert len(nets) == 462
    assert {f"qwen36_cb_fa_b{g}" for g in (2, 3, 4)} <= nets
    manifest.update(cb_segment_batches=[2, 3, 4])
    nets = fused4_networks(_make_qwen36_config(), manifest)
    assert len(nets) == 492
    assert {f"qwen36_cb_segment_{s}_b{b}" for b in (2, 3, 4) for s in range(10)} <= nets
    wide = {**manifest, "cb_segment_batches": list(range(2, 9))}
    extended = fused4_networks(_make_qwen36_config(), wide)
    assert len(extended) == 532
    sizes = list(range(16, 257, 16))
    direct = {**wide, "expert_mlp_8x_lens": sizes, "expert_mlp_12x_lens": sizes}
    assert fused4_networks(_make_qwen36_config(), direct) - extended == {
        "qwen36_pf_expert_mlp_8x", "qwen36_pf_expert_mlp_12x"}
    smaller = {**direct, "expert_mlp_12x_lens": [1, 2, 4, 8, 12] + sizes}
    assert fused4_networks(_make_qwen36_config(), smaller) == fused4_networks(_make_qwen36_config(), direct)
    windows = [64, 256, 1280, 2304, 4352, 8448, 12544, 16640, 24832, 33024, 49408, 65792, 98560, 131072]
    paged = {**smaller, "windows": windows, "kv_page_rows": 4096}
    assert len(fused4_networks(_make_qwen36_config(), paged)) == 536
    packed = {**paged, "cb_fa_batches": list(range(2, 9))}
    assert len(fused4_networks(_make_qwen36_config(), packed)) == 540
    with pytest.raises(ValueError, match="cb_fa_batches"):
        fused4_networks(_make_qwen36_config(), {**packed, "decode_batches": [2, 3, 4]})
    for invalid in ({"windows": windows[:-1]}, {"kv_page_rows": 4096.0}, {"kv_page_rows": 2048},
                    {"windows": None}, {"decode_batches": None}):
        with pytest.raises(ValueError, match="KV page"):
            fused4_networks(_make_qwen36_config(), {**paged, **invalid})
    for invalid in (None, [], sizes[::-1], [16.0] + sizes[1:], [True, 2, 4, 8, 12] + sizes):
        with pytest.raises(ValueError, match="expert_mlp_12x_lens"):
            fused4_networks(_make_qwen36_config(), {**direct, "expert_mlp_12x_lens": invalid})
    assert extended - nets == {f"qwen36_cb_segment_{s}_b{b}" for b in range(5, 9) for s in range(10)}
    # Keep the three FA widths valid so this case isolates the segment inventory.
    with pytest.raises(ValueError, match="cb_segment_batches"):
        fused4_networks(_make_qwen36_config(), {**wide, "decode_batches": [2, 3, 4]})
    for key, value in (("cb_segment_batches", [3, 4]), ("cb_segment_batches", [2.0, 3, 4]),
                       ("cb_fa_batches", None)):
        with pytest.raises(ValueError, match=key):
            fused4_networks(_make_qwen36_config(), {**manifest, key: value})
    manifest["cb_fa_batches"] = [2, 4]
    with pytest.raises(ValueError, match="cb_fa_batches"):
        fused4_networks(_make_qwen36_config(), manifest)


@pytest.mark.parametrize("limit", [4, 6, 8])
def test_batch_scheduler_isolation(limit):
    async def run():
        b = _make_fake_backend()
        b.manifest = {"windows": [64, 256, 1280, 2304]}
        b.volume.supports_batch = True
        b.volume.max_batch = limit
        calls = []

        def batch(slots, tokens):
            assert len(slots) == len(set(slots))
            calls.append(len(slots))
            return [b.volume.append_slot(s, [t]) for s, t in zip(slots, tokens)]

        b.volume.step_batch = batch
        sched = Scheduler(b, prefix_cache=PrefixCache(max_bytes=0), max_concurrent=limit)
        await sched.start()
        try:
            async def generate(i, group):
                async def emit(_):
                    pass
                req = await sched.generate(f"{group}-{i}", Prompt([1, 22 + i, 31, 42]),
                                           GenerateParams(max_tokens=10 + i), emit)
                assert req.state == "done"
                return req.generated

            refs = [await generate(i, 0) for i in range(limit)]
            assert await asyncio.gather(*(generate(i, 1) for i in range(limit))) == refs
            assert max(calls) == limit and 3 in calls and 2 in calls
        finally:
            await sched.stop()
            await b.close()

    asyncio.run(run())


def test_batch_admission_reserves_kv_growth_per_slot():
    from types import SimpleNamespace

    b = _make_fake_backend()
    b.volume.supports_batch = True
    b.manifest = {"windows": [64, 256, 1280, 2304, 4352, 8448, 12544, 16640,
                              24832, 33024, 49408, 65792, 98560, 131072]}
    sched = Scheduler(b, prefix_cache=PrefixCache(max_bytes=0), max_concurrent=4)
    try:
        short = SimpleNamespace(prompt_len=2048, params=GenerateParams(max_tokens=256))
        long = SimpleNamespace(prompt_len=65536, params=GenerateParams(max_tokens=256))
        assert sched.reservation(long) == b.linear_state_bytes + b.kv_bytes_per_token * (49408 + 65792)
        # Simulate available budgets after static model allocations.
        sched.kv_budget_bytes = 512 << 20
        sched._active = [short] * 3
        assert sched._fits(short)
        assert not sched._fits(long)
        sched._active = [long] * 3
        sched.kv_budget_bytes = sched.reservation(long) * 4
        assert sched._fits(long)
        sched.kv_budget_bytes -= 1
        assert not sched._fits(long)
    finally:
        b._executor.shutdown(wait=True)
