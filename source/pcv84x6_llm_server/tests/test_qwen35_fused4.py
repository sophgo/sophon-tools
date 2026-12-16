"""Unit and scheduler integration tests for 4-core static fused Qwen3.5 Dense (9B / 4B)."""
from __future__ import annotations

import asyncio
from concurrent.futures import ThreadPoolExecutor
import json
from pathlib import Path
from unittest.mock import patch

import pytest

from app.core.models import discover_models
from app.engine.base import GenerateParams
from app.engine.native import Prompt
from app.engine.prefix_cache import PrefixCache
from app.engine.qwen35.backend import Qwen35Backend, Qwen35Fused4ChatSession
from app.engine.qwen35.layout import (
    external_weight_files,
    fused4_networks,
    qwen35_external_memory_plan,
    volume_manifest,
)
from app.engine.scheduler import Scheduler
from app.engine.worker import build_backend


def _make_qwen35_config(hidden_size: int = 2560, num_kv_heads: int = 2) -> dict:
    layer_types = [
        "full_attention" if (i + 1) % 4 == 0 else "linear_attention"
        for i in range(32)
    ]
    return {
        "model_type": "qwen3_5",
        "text_config": {
            "hidden_size": hidden_size,
            "vocab_size": 248320,
            "num_hidden_layers": 32,
            "num_attention_heads": 16,
            "num_key_value_heads": num_kv_heads,
            "head_dim": 256,
            "layer_types": layer_types,
            "eos_token_id": [248044, 248046],
        },
    }


def _make_qwen35_manifest(model_name: str, *, hidden_size: int = 2560, has_vit: bool = True) -> dict:
    return {
        "indexer": "qwen35-dense-fused4",
        "model": model_name,
        "capacity": 131072,
        "hidden_size": hidden_size,
        "num_layers": 32,
        "embed_layout": "cpu_w8",
        "embed_file": "embed_w8.bin",
        "has_vit": has_vit,
        "fa_causal_configs": [[4, 4], [16, 16], [2048, 2048]],
        "network_count": 78 if has_vit else 77,
    }


def _populate_volume(
    root: Path,
    dir_name: str = "qwen3.5-4b-128k",
    model_name: str = "qwen3.5-4b-int4_w4bf16_seq131072_cv84x6_4core_fused4.bmodel",
    *,
    hidden_size: int = 2560,
    has_vit: bool = True,
    with_embed: bool = True,
    embed_size: int = 1024,
) -> Path:
    mdir = root / dir_name
    cfg_dir = mdir / "config"
    cfg_dir.mkdir(parents=True, exist_ok=True)
    bmodel = mdir / model_name
    bmodel.write_bytes(b"FAKE_BMODEL")
    (cfg_dir / "config.json").write_text(json.dumps(_make_qwen35_config(hidden_size)))
    (cfg_dir / "tokenizer.json").write_text("{}")
    (mdir / "model-manifest.json").write_text(
        json.dumps(_make_qwen35_manifest(model_name, hidden_size=hidden_size, has_vit=has_vit))
    )
    if with_embed:
        (mdir / "embed_w8.bin").write_bytes(b"\x00" * embed_size)
    return bmodel


def test_layout_volume_manifest_and_isolation(tmp_path: Path) -> None:
    bmodel = _populate_volume(tmp_path)
    man = volume_manifest(bmodel)
    assert man is not None
    assert man["indexer"] == "qwen35-dense-fused4"
    assert man["capacity"] == 131072
    assert [p.name for p in external_weight_files(man, bmodel.parent)] == ["embed_w8.bin"]

    # Exact network count: 78 with ViT, 77 without ViT
    cfg = json.loads((bmodel.parent / "config/config.json").read_text())
    nets_vit = fused4_networks(cfg, man)
    assert len(nets_vit) == 78
    assert "vit" in nets_vit and "qwen35_pf_fa_causal" in nets_vit
    man_no_vit = dict(man, has_vit=False, network_count=77)
    nets_no_vit = fused4_networks(cfg, man_no_vit)
    assert len(nets_no_vit) == 77
    assert "vit" not in nets_no_vit

    # Legacy dynamic Qwen3.5 (no model-manifest.json) must return None cleanly
    legacy_dir = tmp_path / "legacy-qwen35"
    legacy_dir.mkdir()
    legacy_bm = legacy_dir / "qwen3.5-4b_w4bf16_seq131072_cv84x6_1dev.bmodel"
    legacy_bm.write_bytes(b"LEGACY")
    assert volume_manifest(legacy_bm) is None

    # Qwen4 manifest must NOT match Qwen3.5 volume_manifest
    q4_dir = tmp_path / "qwen4-vol"
    (q4_dir / "config").mkdir(parents=True)
    q4_bm = q4_dir / "qwen4.bmodel"
    q4_bm.write_bytes(b"Q4")
    (q4_dir / "config/config.json").write_text(json.dumps({"model_type": "qwen4"}))
    (q4_dir / "model-manifest.json").write_text(json.dumps({
        "indexer": "qwen4-tier2-qsa", "model": "qwen4.bmodel", "capacity": 131072,
    }))
    assert volume_manifest(q4_bm) is None


def test_external_memory_plan_32gb_low_ram_vs_high_ram(tmp_path: Path, monkeypatch) -> None:
    embed_size = 640 << 20  # 640 MiB (like 4B)
    bmodel = _populate_volume(tmp_path, embed_size=4096)
    monkeypatch.delenv("CV_Q35F_EMBED_MEM", raising=False)

    # Low-RAM 32 GB board (~1.8 GiB MemAvailable): auto picks mmap (0 host, 0 ion)
    plan_low = qwen35_external_memory_plan(bmodel, avail_host_bytes=1800 << 20)
    assert plan_low is not None
    assert plan_low["mode"] == "mmap"
    assert plan_low["host_bytes"] == 0
    assert plan_low["ion_extra_bytes"] == 0

    # High-RAM host (~12 GiB MemAvailable): auto picks host
    plan_high = qwen35_external_memory_plan(bmodel, avail_host_bytes=12 << 30)
    assert plan_high is not None
    assert plan_high["mode"] == "host"
    assert plan_high["host_bytes"] == 4096
    assert plan_high["ion_extra_bytes"] == 0

    # Explicit ion override
    monkeypatch.setenv("CV_Q35F_EMBED_MEM", "ion")
    plan_ion = qwen35_external_memory_plan(bmodel, avail_host_bytes=12 << 30)
    assert plan_ion is not None
    assert plan_ion["mode"] == "ion"
    assert plan_ion["host_bytes"] == 0
    assert plan_ion["ion_extra_bytes"] == 4096
    _ = embed_size


def test_discover_models_fused4_and_legacy_coexistence(tmp_path: Path) -> None:
    _populate_volume(tmp_path, dir_name="qwen3.5-9b-128k", hidden_size=4096, has_vit=True)
    _populate_volume(tmp_path, dir_name="qwen3.5-4b-missing-ext", with_embed=False)

    # Legacy dynamic Qwen3.5 alongside fused4
    legacy = tmp_path / "qwen3.5-4b-dynamic"
    (legacy / "config").mkdir(parents=True)
    (legacy / "qwen3.5-4b_w4bf16_seq131072_cv84x6_1dev.bmodel").write_bytes(b"LEGACY")
    (legacy / "config/tokenizer.json").write_text("{}")

    models = {m.model_id: m for m in discover_models(tmp_path)}
    m9 = models["qwen3.5-9b-128k"]
    assert m9.qwen35_volume is True
    assert m9.qwen4_volume is False
    assert m9.supports_sampling is False
    assert m9.supports_vision is True
    assert m9.context_length == 131072
    assert m9.has_config is True

    m_miss = models["qwen3.5-4b-missing-ext"]
    assert m_miss.qwen35_volume is True
    assert m_miss.has_config is False

    m_leg = models["qwen3.5-4b-dynamic"]
    assert m_leg.qwen35_volume is False
    assert m_leg.qwen4_volume is False
    assert m_leg.supports_sampling is True
    assert m_leg.has_config is True


def test_worker_build_backend_dispatch(tmp_path: Path) -> None:
    bmodel = _populate_volume(tmp_path)
    legacy_dir = tmp_path / "legacy"
    (legacy_dir / "config").mkdir(parents=True)
    legacy_bm = legacy_dir / "qwen3.5-4b_w4bf16_seq131072_cv84x6_1dev.bmodel"
    legacy_bm.write_bytes(b"LEGACY")
    (legacy_dir / "config/tokenizer.json").write_text("{}")

    with patch("app.engine.qwen35.backend.Qwen35Backend", return_value="Q35_BACKEND") as mock_q35, \
         patch("app.engine.native.NativeBackend", return_value="NATIVE_BACKEND") as mock_nat:
        got1 = build_backend("native", "qwen3.5-4b-128k", str(bmodel), str(bmodel.parent / "config"), 0)
        assert got1 == "Q35_BACKEND"
        assert mock_q35.call_count == 1
        assert mock_nat.call_count == 0

        got2 = build_backend("native", "legacy", str(legacy_bm), str(legacy_dir / "config"), 0)
        assert got2 == "NATIVE_BACKEND"
        assert mock_nat.call_count == 1


class _FakeVolume:
    """In-memory deterministic multi-slot volume mimicking Qwen35Fused4Volume."""

    def __init__(self) -> None:
        self.capacity = 4096
        self.hidden_size = 2560
        self.vocab_size = 1000
        self.has_vision = True
        self.vit_max_patches = 2304
        self.session_state_bytes = 25 << 20
        self.kv_bytes_per_token = 16384
        self.linear_state_bytes = 25 << 20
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
        # Deterministic next token from slot history (stops at 999 after 4 generated tokens)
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


def _make_fake_backend() -> Qwen35Backend:
    b = Qwen35Backend.__new__(Qwen35Backend)
    b._model_id = "qwen3.5-4b-128k"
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
    # System prompt + user turn + assistant header
    toks = [1] + [20] * 18 + [2, 10] + [1] + [30] * 12 + [2, 10] + [1, 40, 41]
    pts = b.snapshot_points(toks)
    assert len(pts) >= 1
    assert all(p % 4 == 0 for p in pts)

    # Vision prompt (cacheable=False) must return []
    vp = Prompt(toks, pos3=[0] * (3 * len(toks)), images=[{"offset": 5}])
    vp.cacheable = False
    assert b.snapshot_points(vp) == []
    b._executor.shutdown(wait=True)


def test_burst_prefetch_multi_slot_and_scheduler_prefix_cache() -> None:
    async def _run_all() -> None:
        b = _make_fake_backend()
        try:
            # 1. Direct session burst prefetch + snapshot/restore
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

            # 2. Full Scheduler: prefix cache miss -> hit + 4-way concurrent slots zero cross-talk
            cache = PrefixCache(max_bytes=64 << 20)
            sched = Scheduler(b, prefix_cache=cache, max_concurrent=4)
            await sched.start()
            try:
                base_prefix = [1] + [25] * 15
                # Cold request populates prefix cache
                async def _run_req(rid: str, toks: list[int]):
                    deltas: list[str] = []

                    async def _on_delta(text: str) -> None:
                        deltas.append(text)

                    req = await sched.generate(rid, Prompt(toks), GenerateParams(max_tokens=3), _on_delta)
                    return req, "".join(deltas)

                r1, _ = await _run_req("r1", base_prefix + [50, 51, 52, 53])
                assert r1.state == "done" and len(r1.generated) == 3

                # 4-way concurrent requests sharing prefix -> zero cross-talk
                results = await asyncio.gather(*[
                    _run_req(f"c{i}", base_prefix + [60 + i, 70 + i, 80 + i, 90 + i])
                    for i in range(4)
                ])
                assert all(req.state == "done" and len(req.generated) == 3 for req, _ in results)
                texts = [txt for _, txt in results]
                assert len(set(texts)) == 4
            finally:
                await sched.stop()
        finally:
            await b.close()

    asyncio.run(_run_all())


@pytest.mark.parametrize("enabled", [True, False])
def test_iteration_batch_cancel_stop_and_refill(monkeypatch, enabled):
    async def exercise():
        backend = _make_fake_backend()
        backend.volume.supports_batch = True
        batches = []

        def step(slots, tokens):
            batches.append(tuple(slots))
            return [backend.volume.append_slot(i, [t]) for i, t in zip(slots, tokens)]

        backend.volume.step_batch = step
        scheduler = Scheduler(backend, prefix_cache=PrefixCache(max_bytes=0), max_concurrent=4)
        requests = []

        async def sink(text):
            if len(requests[0].generated) == 2:
                scheduler.cancel("0")

        await scheduler.start()
        try:
            for i in range(5):
                requests.append(scheduler.enqueue(str(i), [i+1], GenerateParams(max_tokens=8), sink))
            await asyncio.wait_for(asyncio.gather(*(scheduler.wait(r) for r in requests)), 5)
            assert requests[0].finish_reason == "cancelled"
            assert all(len(r.generated) == 8 for r in requests[1:])
            assert not backend.volume.slots
            if enabled:
                assert (1, 2, 3, 4) in batches
                assert any(5 in batch and 1 not in batch for batch in batches)
                assert all(len(set(batch)) == len(batch) for batch in batches)
            else:
                assert not batches
        finally:
            await scheduler.stop()
            await backend.close()

    if not enabled:
        monkeypatch.setenv("CV84X6_Q35_BATCH", "0")
    asyncio.run(exercise())


def test_batch_inventory():
    manifest = _make_qwen35_manifest("batch.bmodel")
    manifest["decode_batches"] = [2, 4]
    nets = fused4_networks(_make_qwen35_config(), manifest)
    assert len(nets) == 99 and {"qwen35_cb_8_b2", "qwen35_cb_lm_b4", "qwen35_cb_fa"} <= nets


@pytest.mark.parametrize("enabled", [True, False])
def test_batch_split_stop_string_and_memory_budget(monkeypatch, enabled):
    if not enabled:
        monkeypatch.setenv("CV84X6_Q35_BATCH", "0")

    async def exercise():
        b = _make_fake_backend()
        b.volume.supports_batch = True
        b.manifest = {"windows": [256, 512, 1024, 2304, 4096]}
        b.volume.step_batch = lambda slots, tokens: [
            b.volume.append_slot(s, [t]) for s, t in zip(slots, tokens)
        ]
        sched = Scheduler(b, prefix_cache=PrefixCache(max_bytes=0), max_concurrent=4)
        got = []

        async def sink(text):
            got.append(text)

        await sched.start()
        try:
            # [1] -> "102" then "105", stop starts inside the first chunk.
            one = sched.enqueue("stop", [1], GenerateParams(max_tokens=6, stop=["0210"]), sink)
            two = sched.enqueue("peer", [2], GenerateParams(max_tokens=6), None)
            long = sched.enqueue("long", [1] * 250, GenerateParams(max_tokens=12), None)
            assert sched.reservation(long) == b.linear_state_bytes + (256 + 512) * b.kv_bytes_per_token
            await asyncio.wait_for(asyncio.gather(*(sched.wait(req) for req in [one, two, long])), 5)
            assert got == ["1"] and one.finish_reason == "stop"
            assert len(two.generated) == 6 and not b.volume.slots
        finally:
            await sched.stop()
            await b.close()

    asyncio.run(exercise())


def test_cached_prompts_join_first_decode_batch():
    async def exercise():
        backend = _make_fake_backend()
        backend.volume.supports_batch = True
        widths = []

        def step(slots, tokens):
            widths.append(len(slots))
            return [backend.volume.append_slot(s, [t]) for s, t in zip(slots, tokens)]

        backend.volume.step_batch = step
        scheduler = Scheduler(backend, prefix_cache=PrefixCache(max_bytes=64 << 20),
                              max_concurrent=4, decode_quantum=8)
        await scheduler.start()
        try:
            for run in range(2):
                widths.clear()
                reqs = [scheduler.enqueue(f"{run}-{i}", [i + 1] * 10,
                                          GenerateParams(max_tokens=5), None) for i in range(4)]
                await asyncio.wait_for(asyncio.gather(*(scheduler.wait(r) for r in reqs)), 5)
                assert [r.cached_tokens for r in reqs] == [run * 10] * 4
                assert widths == [4] * 4
        finally:
            await scheduler.stop()
            await backend.close()

    asyncio.run(exercise())


def test_native_ion_estimate_includes_external_table(tmp_path, monkeypatch):
    from app.core.mem_limit import estimate_static_bytes

    bmodel = _populate_volume(tmp_path, with_embed=False)
    path = bmodel.parent / "model-manifest.json"
    data = dict(json.loads(path.read_text()), embed_layout="cpu_bf16", embed_file="embed_bf16.bin")
    path.write_text(json.dumps(data))
    (bmodel.parent / "embed_bf16.bin").write_bytes(bytes(8192))
    info, = discover_models(tmp_path)
    assert info.has_config
    monkeypatch.setenv("CV_Q35F_EMBED_MEM", "mmap")
    baseline = estimate_static_bytes(info)
    monkeypatch.setenv("CV_Q35F_EMBED_MEM", "ion")
    assert estimate_static_bytes(info) == baseline + 8192


def test_upgraded_190net_layout_and_batch_limit_8(tmp_path: Path) -> None:
    from app.engine.qwen35.layout import decode_batches

    bmodel = _populate_volume(tmp_path, dir_name="qwen3.5-4b-128k-opt", with_embed=False)
    (bmodel.parent / "embed_bf16.bin").write_bytes(bytes(4096))
    windows = [
        64, 256, 512, 1024, 2304, 4352, 8448, 12544, 16640, 24832, 33024,
        49408, 65792, 98560, 131072,
    ]
    man = dict(
        json.loads((bmodel.parent / "model-manifest.json").read_text()),
        embed_layout="cpu_bf16",
        embed_file="embed_bf16.bin",
        windows=windows,
        kv_page_rows=2048,
        decode_batches=list(range(2, 9)),
        cb_fa_batches=list(range(2, 9)),
        cb_segment_batches=list(range(2, 9)),
        network_count=190,
    )
    (bmodel.parent / "model-manifest.json").write_text(json.dumps(man))
    cfg = json.loads((bmodel.parent / "config/config.json").read_text())
    nets = fused4_networks(cfg, man)
    assert len(nets) == 190
    assert "qwen35_kv_pack" in nets and "qwen35_kv_unpack" in nets
    assert "qwen35_cb_fa_b8" in nets and "qwen35_cb_segment_7_b8" in nets and "qwen35_cb_pre_7_b8" in nets
    assert decode_batches(man) == tuple(range(2, 9))

    info, = discover_models(tmp_path)
    assert info.qwen35_volume is True
    assert info.batch_limit == 8
