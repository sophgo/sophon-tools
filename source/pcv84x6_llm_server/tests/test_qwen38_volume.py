import json

import pytest

from app.engine.qwen38.layout import fused4_networks, volume_manifest


def test_volume_discovery_and_legacy_graph_inventory(tmp_path):
    path = tmp_path / 'qwen3.8.bmodel'
    cfg = {'model_type': 'qwen3_5', 'text_config': {
        'layer_types': (['linear_attention'] * 3 + ['full_attention']) * 16,
        'hidden_size': 5120, 'num_hidden_layers': 64, 'num_key_value_heads': 4,
    }}
    (tmp_path / 'config').mkdir()
    (tmp_path / 'config/config.json').write_text(json.dumps(cfg))
    assert volume_manifest(path) is None
    m = {'model': path.name, 'indexer': 'qwen38-dense-fused4', 'has_vit': True,
         'network_count': 153, 'num_layers': 64, 'capacity': 131072,
         'hidden_size': 5120, 'embed_file': 'embed_w8.bin', 'fa_causal_configs': [[4, 4]]}
    info = tmp_path / 'model-manifest.json'
    info.write_text(json.dumps(m))
    assert volume_manifest(path) == m
    assert volume_manifest(tmp_path / 'unrelated.bmodel') is None
    nets = fused4_networks(cfg, m)
    assert len(nets) == 153
    assert {'qwen35_shift_stage_14', 'vit', 'qwen35_pf_L63_post',
            'qwen38_mtp_pre', 'qwen38_mtp_post', 'qwen38_verify_rec'} <= nets
    info.write_text(json.dumps(dict(m, indexer='qwen35-dense-fused4')))
    assert volume_manifest(path) is None
    for bad in [dict(embed_file='../embed.bin'), dict(num_layers=32),
                dict(network_count=150), dict(capacity=131073)]:
        info.write_text(json.dumps(dict(m, **bad)))
        with pytest.raises(ValueError):
            volume_manifest(path)


def test_batch_inventory_and_discovery(tmp_path):
    from app.core.models import discover_models
    folder = tmp_path / "pilot"
    cfg = folder / "config"
    cfg.mkdir(parents=True)
    (cfg / "config.json").write_text(json.dumps(dict(model_type="qwen3_5", text_config=dict(
        hidden_size=5120, num_hidden_layers=64, num_key_value_heads=4,
        layer_types=(["linear_attention"] * 3 + ["full_attention"]) * 16))))
    (cfg / "tokenizer.json").touch()
    path = folder / "test.bmodel"
    path.touch()
    (folder / "embed_w8.bin").touch()
    m = dict(indexer="qwen38-dense-fused4", model=path.name, has_vit=True, num_layers=64,
             capacity=131072, network_count=190, hidden_size=5120, embed_file="embed_w8.bin",
             decode_batches=[2, 4], mtp_seed_norm="mtp_norm.bin", fa_causal_configs=[[4, 4]])
    (folder / "model-manifest.json").write_text(json.dumps(m))
    nets = fused4_networks(json.loads((cfg / "config.json").read_text()), volume_manifest(path))
    assert {"qwen38_cb_fa", "qwen38_cb_lm_b2", "qwen38_cb_16_b4"} <= nets
    assert not discover_models(tmp_path)[0].has_config
    (folder / "mtp_norm.bin").touch()
    info, = discover_models(tmp_path)
    assert info.has_config and info.supports_vision and not info.supports_sampling
    (folder / "model-manifest.json").write_text(json.dumps(dict(m, embed_file="embed_bf16.bin")))
    assert not discover_models(tmp_path)[0].has_config
    (folder / "embed_bf16.bin").touch()
    assert discover_models(tmp_path)[0].has_config
    (folder / "model-manifest.json").write_text(json.dumps(m))
    assert info.context_length == 131072


def test_q38_mtp_commit_before_join_and_resume():
    import asyncio
    from app.engine.qwen38.backend import Qwen38Backend

    class Volume:
        supports_batch = True
        capacity = 131072

        def create_session(self):
            return 0

        def speculate(self, slot, seed, k):
            return list(range(seed + 1, seed + k + 2))

    async def scenario():
        b = Qwen38Backend.__new__(Qwen38Backend)
        b.volume = Volume()
        b._executor = None
        b.mtp_k = 2
        session = await b.new_session()
        session.pending = session.next_id = 40
        session.start_prefetch_burst(max_steps=6)
        assert await session.step() == 41
        session.pause_prefetch()
        assert not session.batch_ready
        assert [await session.step(), await session.step()] == [42, 43]
        assert session.batch_ready and session.consumed_tokens == [40, 41, 42]
        assert session.token_len == 3
        session.start_prefetch_burst(max_steps=2)
        assert [await session.step(), await session.step()] == [44, 45]
        assert session.batch_ready and session.token_len == 5

    asyncio.run(scenario())


def test_official_q38_catalog():
    from app.core.downloader import catalog_entry, _known_magic_ok
    model = "qwen3.8-27b-128k"
    entry = catalog_entry(model)
    assert entry and entry["vision"] and entry["context"] == 131072
    assert _known_magic_ok("embed_w8.bin", b"EMW8", model)
    assert len(entry["files"]) == 14
    assert {"mtp_norm.bin", "model-manifest.json"} <= set(entry["required_files"])
    for f in entry["files"]:
        assert f["dfss"] == f"open@sophgo.com:/tools/cv84x6_llm_server/{model}/" + f["install_as"]
        assert f["size_bytes"] > 0 and len(f["md5"]) == 32


def test_q38_kv_growth_and_default_budget():
    from types import SimpleNamespace
    from app.engine.qwen38.backend import Qwen38Backend
    from app.core.mem_limit import runtime_allowance_bytes
    b = Qwen38Backend.__new__(Qwen38Backend)
    b.volume = SimpleNamespace(capacity=131072)
    b.manifest = {"windows": [64, 256, 1024, 2304, 4352, 8448, 12544, 131072]}
    assert b.kv_peak_rows(8445) == 8448 + 4352 // 16
    assert b.kv_peak_rows(8446) == 12544 + 8448 // 16
    info = SimpleNamespace(kind="chat", qwen38_volume=True)
    allowance = runtime_allowance_bytes(info, max_concurrent=4)
    assert allowance >= 4 * (8720 * 65536 + (82 << 20)) + (220 << 20)
    assert allowance < 4 << 30


@pytest.mark.parametrize("value,enabled", [(None, True), ("0", False), ("1", True)])
def test_q38_batch_switch_is_independent(monkeypatch, value, enabled):
    from types import SimpleNamespace
    from app.engine.qwen38.backend import Qwen38Backend
    from app.engine.scheduler import Scheduler
    from app.engine.worker import _concurrency_limit
    b = Qwen38Backend.__new__(Qwen38Backend)
    b.volume = SimpleNamespace(capacity=131072, supports_batch=True)
    monkeypatch.setenv("CV84X6_Q35_BATCH", "0" if enabled else "1")
    monkeypatch.delenv("CV84X6_Q38_BATCH", raising=False)
    if value is not None:
        monkeypatch.setenv("CV84X6_Q38_BATCH", value)
    assert Scheduler(b)._batch is enabled
    assert _concurrency_limit(b) == 4
    b.volume.max_batch = 8
    assert _concurrency_limit(b) == 8
    b.volume.supports_batch = False
    assert not Scheduler(b)._batch
    assert _concurrency_limit(b) == 3


def test_q38_upgraded_b8_manifest_and_batch_limit(tmp_path):
    from app.core.models import discover_models

    folder = tmp_path / "upgraded"
    cfg_dir = folder / "config"
    cfg_dir.mkdir(parents=True)
    cfg = dict(model_type="qwen3_5", text_config=dict(
        hidden_size=5120, num_hidden_layers=64, num_key_value_heads=4,
        layer_types=(["linear_attention"] * 3 + ["full_attention"]) * 16))
    (cfg_dir / "config.json").write_text(json.dumps(cfg))
    (cfg_dir / "tokenizer.json").touch()
    path = folder / "qwen3.8.bmodel"
    path.touch()
    (folder / "embed_bf16.bin").touch()
    (folder / "mtp_norm.bin").touch()
    wins = [64, 256, 1024, 2304, 4352, 8448, 12544, 16640,
            24832, 33024, 49408, 65792, 98560, 131072]
    m = dict(
        indexer="qwen38-dense-fused4", model=path.name, has_vit=True, num_layers=64,
        capacity=131072, hidden_size=5120, embed_file="embed_bf16.bin",
        windows=wins, decode_batches=[2, 3, 4, 5, 6, 7, 8],
        cb_fa_batches=[2, 3, 4, 5, 6, 7, 8], verify_rec_batches=[2, 3, 4],
        kv_page_rows=2048, mtp_seed_norm="mtp_norm.bin", fa_causal_configs=[[256, 256]],
    )
    nets = fused4_networks(cfg, m)
    assert len(nets) == 292
    m["network_count"] = len(nets)
    (folder / "model-manifest.json").write_text(json.dumps(m))
    assert volume_manifest(path) == m
    assert {"qwen38_cb_16_b8", "qwen38_cb_lm_b8", "qwen38_cb_fa_b8",
            "qwen38_verify_rec_b2", "qwen38_verify_rec_b4",
            "qwen38_kv_pack", "qwen38_kv_unpack"} <= nets
    # Ensure Qwen3.5 KV/CB networks do not leak into Qwen3.8 inventory.
    assert not ({"qwen35_kv_pack", "qwen35_kv_unpack"} & nets)
    assert not any(n.startswith("qwen35_cb_") for n in nets)
    # Qwen3.5's 15-window list (with 512) must be rejected by Qwen3.8 KV page validation.
    q35_wins = [64, 256, 512, 1024, 2304, 4352, 8448, 12544, 16640,
                24832, 33024, 49408, 65792, 98560, 131072]
    with pytest.raises(ValueError, match="Invalid Qwen3.8 KV page layout"):
        fused4_networks(cfg, dict(m, windows=q35_wins))
    info, = discover_models(tmp_path)
    assert info.has_config and info.qwen38_volume and info.batch_limit == 8
