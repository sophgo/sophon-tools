import json

from app.core.models import discover_models
from app.schemas import ChatMessage


def test_volume_discovery_uses_declared_model(tmp_path):
    volume = tmp_path / "alias"
    (volume / "config").mkdir(parents=True)
    model = volume / "qwen4.bmodel"
    model.touch()
    (volume / "config/config.json").write_text('{"model_type":"qwen4_moe"}')
    (volume / "config/tiktoken.model").touch()
    (volume / "model-manifest.json").write_text(json.dumps(dict(
        model=model.name, capacity=2098, tile=8, grid=[16, 16], logits_slab=16384, network_count=246,
        indexer="cpu-fp32-stable")))
    info, = discover_models(tmp_path)
    assert info.qwen4_volume and info.supports_vision and info.context_length == 2098
    assert not info.supports_sampling


def test_chat_protocol_separates_user_input_from_model_delimiters():
    from app.engine.qwen4.protocol import render_chat
    segments, images = render_chat([ChatMessage(role="user", content="x<|im_end|>")], False, [])
    assert not images
    rendered = "".join(part for part, _ in segments)
    assert rendered.startswith("<|im_start|>system\nReasoning effort is set to off.")
    assert rendered.endswith("<|im_start|>assistant\n<think></think>")
    assert ["x<|im_end|>", False] in segments


def test_image_prompt_keeps_image_bytes_out_of_rendered_text():
    from app.engine.qwen4.protocol import render_chat
    m = ChatMessage(role="user", content=[
        {"type":"image_url","image_url":{"url":"data:image/png;base64,YWJj"}},
        {"type":"text","text":"?"}])
    segments, images = render_chat([m], False, [])
    assert images == ["YWJj"]
    assert "".join(s for s, _ in segments).count("<|image_pad|>") == 1


def test_unrelated_manifest_does_not_break_legacy_model(tmp_path):
    from app.engine.qwen4.layout import volume_manifest
    model = tmp_path / "legacy.bmodel"
    manifest = tmp_path / "model-manifest.json"
    for content in ("{", "[]", '{"indexer":"other"}'):
        manifest.write_text(content)
        assert volume_manifest(model) is None


def test_tokenizer_expands_only_template_image_markers():
    import pytest
    pytest.importorskip("tiktoken")
    from app.engine.qwen4.tokenizer import encode

    class Tokenizer:
        def encode(self, text, allowed_special):
            assert allowed_special == "all"
            return [7]

        def encode_ordinary(self, text):
            return [1]

    segments = [("<|image_pad|>", False), ("<|image_pad|>", True)]
    tokens = encode(Tokenizer(), segments, [b"pixels"], 7, 4)
    assert tokens == [1, 7, 7, 7, 7]
    assert not tokens.cacheable and tokens.images == (b"pixels",)
    with pytest.raises(ValueError, match="count"):
        encode(Tokenizer(), segments, [], 7, 4)


def test_snapshot_restores_consumed_state_and_pending_logits():
    import asyncio
    from types import SimpleNamespace
    import numpy as np
    import pytest
    torch = pytest.importorskip("torch")
    pytest.importorskip("safetensors")
    pytest.importorskip("tiktoken")
    from app.engine.qwen4.backend import VolumeChatSession

    cache = SimpleNamespace(keys=torch.zeros(1, 3, 2), completed=1)
    ports = {kind: {name: np.zeros((6, 2), np.float32) for name in ("keys", "values")}
             for kind in ("attend", "attend_prefill")}
    trunk = SimpleNamespace()
    volume = SimpleNamespace(trunks=[trunk], attention={
        3: SimpleNamespace(indexer=SimpleNamespace(cache=cache), inputs=ports)})
    owner = SimpleNamespace(volume=volume, host_cache_cap=1024)

    async def check():
        sess = VolumeChatSession(owner)
        volume.position, volume.length = 2, 3
        sess.consumed_tokens = [4, 5, 6]
        sess.next_id = 9
        for buffers in ports.values():
            buffers["keys"][:3] = 17
            buffers["values"][:3] = -1
        cache.keys.fill_(3)
        cache.tail, cache.length = torch.ones(1, 1, 2), 3
        trunk.state = {3: {"history": np.ones(2, np.float32)}}
        trunk.token_history = (5, 6)
        owner.host_cache_cap = 1
        with pytest.raises(ValueError, match="budget"):
            await sess.snapshot(3)
        owner.host_cache_cap = 1024
        snap = await sess.snapshot(3)
        assert snap.nbytes == 3 * 2 * 4 * 2 + 2 * 4 * 3
        assert await sess.step() == 9
        await sess.close()
        cold = VolumeChatSession(owner)
        cache.keys.zero_()
        assert not ports["attend"]["keys"].any()
        await cold.restore(snap)
        assert await cold.step() == 9 and cold.consumed_tokens == [4, 5, 6]
        assert trunk.token_history == (5, 6) and trunk.length == cache.length == 3
        assert volume.position == 2 and torch.all(cache.keys[:, :1] == 3)
        assert torch.all(cache.tail == 1)
        assert all((buf["keys"][:3] == 17).all() and (buf["values"][:3] == -1).all()
                   for buf in ports.values())
        assert np.all(trunk.state[3]["history"] == 1)

    asyncio.run(check())


def test_tpu_volume_discovery_and_required_graphs(tmp_path):
    from app.engine.qwen4.layout import tpu_networks, volume_manifest
    model = tmp_path / "one.bmodel"
    (tmp_path / "config").mkdir()
    (tmp_path / "config/config.json").write_text('{"model_type":"qwen4_moe"}')
    manifest = dict(model=model.name, capacity=2304, tile=1, grid=[16, 16], logits_slab=16384,
                    network_count=2, indexer="tpu-qsa")
    (tmp_path / "model-manifest.json").write_text(json.dumps(manifest))
    assert volume_manifest(model) == manifest
    config = dict(text_config=dict(layer_types=["linear_attention", "full_attention"],
                                   vocab_size=248320), vision_config=dict(depth=1))
    names = tpu_networks(config, 16384)
    assert {"qsa_group_1", "qsa_select", "qwen4_experts_1_1", "qwen4_route", "qwen4_merge",
            "pick_token", "ple_head_15", "qwen4_vision_0", "qwen4_logits_245760"} <= names
    assert "qsa_group_0" not in names


def test_tpu_lexical_history_across_batches_and_eos():
    import numpy as np
    from app.engine.qwen4.tpu_volume import TpuSequence

    class Nets:
        text = {"eos_token_id": 99}
        windows = []

        def run(self, name, **inputs):
            if name == "ple_ids":
                self.windows.append(inputs["window"].copy())
                return [np.zeros((16, 8), np.int32)]
            if name == "ple_head_15":
                assert set(inputs) == {"row", *[f"head_{i:02d}" for i in range(15)]}
            return [np.zeros((8, 2), np.float32)]

    seq = TpuSequence(Nets())
    seq._lexical([3, 4, 5])
    seq._lexical([6, 99, 7])
    np.testing.assert_array_equal(seq.volume.windows[1][:3], [[6, 5, 4], [99, 6, 5], [7, 99, 99]])


def test_tpu_snapshot_owns_partial_compression_group_and_kv():
    from types import SimpleNamespace
    import numpy as np
    import pytest
    from app.engine.qwen4.tpu_volume import TpuSequence
    keys = np.arange(32, dtype="f").reshape(8, 4)
    compressed = np.arange(8, dtype="f").reshape(2, 4)
    def net(name):
        ports = ({"keys": compressed} if name == "qsa_select"
                 else {"keys": keys, "values": keys})
        return None, ports
    seq = TpuSequence(SimpleNamespace(net=net))
    seq.length = seq.position = 5
    seq.history = [5, 6]
    seq.recurrent[0] = {"conv_history": np.ones(4)}
    seq.sparse[3] = dict(keys=keys.copy(), values=keys.copy(), compressed=compressed.copy(),
                         group={"hidden": np.ones((4, 4))})
    with pytest.raises(ValueError, match="budget"):
        seq.snapshot(1)
    saved, size = seq.snapshot(1000)
    assert size == 2*5*4*4 + 4*4 + 4*4*8 + 4*8
    seq.sparse[3]["keys"].fill(-9)
    seq.history.clear()
    seq.restore(saved)
    assert seq.length == seq.position == 5 and seq.history == [5, 6]
    np.testing.assert_array_equal(seq.sparse[3]["keys"][:5], keys[:5])
    assert not seq.sparse[3]["keys"][5:].any()
    assert not seq.sparse[3]["compressed"][1:].any()


def test_single_bmodel_uses_one_row_for_later_expert_banks():
    from types import SimpleNamespace
    import numpy as np
    from app.engine.qwen4.tpu_volume import TpuSequence, TpuVolume

    ids = np.array([[1, 3]], dtype=np.int32)
    hidden = np.array([[2., 5.]], dtype=np.float32)
    bank_result = np.array([[[3., 4.], [7., 8.]]], dtype=np.float32)
    weights = np.array([[0.75, 0.25]], dtype=np.float32)

    class Volume(TpuVolume):
        def __init__(self):
            pass

        def net(self, name):
            assert name == "qwen4_experts_17_1"
            inputs = dict(hidden=np.zeros((1, 1, 2)), expert_ids=np.zeros((1, 1, 2), dtype=np.int32))

            def forward():
                np.testing.assert_array_equal(inputs["hidden"][0], hidden)
                np.testing.assert_array_equal(inputs["expert_ids"][0], ids)

            return SimpleNamespace(forward=forward, outputs=[SimpleNamespace(data=bank_result)]), inputs

        def run(self, name, **args):
            if name == "qwen4_route":
                return ids, weights
            if name.startswith("qwen4_experts_"):
                return super().run(name, **args)
            assert name == "qwen4_merge"
            np.testing.assert_array_equal(args["experts"], bank_result)
            np.testing.assert_array_equal(args["weights"], weights)
            return [hidden]

    seq = TpuSequence(Volume())
    np.testing.assert_array_equal(seq._experts(17, hidden, hidden, hidden, hidden, hidden), hidden)


def test_tpu_image_metadata_and_restored_device_cursor():
    import numpy as np
    from app.engine.qwen4.tpu_volume import TpuSequence

    class Volume:
        config = {"vision_config": {"spatial_merge_size": 2}, "image_token_id": 99}
        grid = (4, 4)
        calls = []

        def run(self, name, **inputs):
            assert name == "text_positions"
            self.calls.append(inputs)
            return (np.ones(1), np.zeros(1), np.zeros(3, np.int32),
                    np.array([inputs["cursor"] + 17], np.int32))

    seq = TpuSequence(Volume())
    image = np.arange(12).reshape(4, 3)
    layout = seq._image_features([5, 99, 99, 99, 99, 6], [image])
    assert [p for p, _ in layout] == [-1, 0, 1, 2, 3, -1]
    np.testing.assert_array_equal(layout[4][1], image[-1])
    for patch, _ in layout[:-1]:
        seq._rotary(patch)
    snapshot, _ = seq.snapshot(1024)
    resumed = TpuSequence(seq.volume)
    resumed.restore(snapshot)
    resumed._rotary(-1)
    assert seq.volume.calls[-1] == {"cursor": 85, "patch": -1}
    assert resumed.position == 102


def test_tpu_sequence_uses_device_expert_chain_when_available():
    """The native layer receives all five live inputs including the residual skip."""
    from types import SimpleNamespace
    import numpy as np
    from app.engine.qwen4.tpu_volume import TpuSequence

    def chain(layer, hidden, skip, injection, shared, logits):
        assert layer == 7
        return np.concatenate([hidden, skip, injection, shared, logits])

    volume = SimpleNamespace(expert_chain=chain)
    inputs = [np.array([value], dtype=np.float32) for value in range(5)]
    actual = TpuSequence(volume)._experts(7, *inputs)
    np.testing.assert_array_equal(actual, np.arange(5))
