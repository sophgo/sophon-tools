from types import SimpleNamespace

import numpy as np
import pytest

from app.engine.qwen4.layout import tpu_networks
from app.engine.qwen4.tpu_volume import TpuSequence


def test_prefill_manifest_includes_single_row_experts_for_fused_layers():
    config = {"text_config": {"layer_types": ["linear_attention"] * 2, "vocab_size": 8},
              "vision_config": {"depth": 0}}
    base = tpu_networks(config, 8, [1])
    candidate = tpu_networks(config, 8, [1], [0, 1], 8)
    assert candidate - base == {"qwen4_prefill_layer_0_8", "qwen4_prefill_layer_1_8",
                                "qwen4_merge_8", "qwen4_experts_1_1"}
    with pytest.raises(ValueError):
        tpu_networks(config, 8, [1], [2], 8)


def test_prefill_block_preserves_row_positions_and_selects_only_the_last_hidden():
    volume = SimpleNamespace(text={"hc_count": 1, "layer_types": ["linear_attention", "full_attention"]},
                             prefill_layers={0})
    seq = TpuSequence(volume)
    seq.length = seq.position = 37
    lexical = np.arange(8, dtype=np.float32).reshape(8, 1)
    rotary_buf = np.empty((1, 1), np.float32)

    def rotary(patch):
        assert patch == -1
        rotary_buf[:] = seq.position
        seq.position += 1
        return rotary_buf, rotary_buf

    seq._rotary = rotary
    seq._prefill_layer = lambda layer, residual, lex: residual + lex
    reused = np.empty((1, 1), np.float32)

    def sparse(layer, residual, cos, sin, index=None):
        assert layer == 1 and cos.item() == sin.item() == index
        reused[:] = residual + index
        return reused

    seq._sparse = sparse

    def row(layer, residual, lex):
        assert layer == 1
        reused[:] = residual + lex
        return reused

    seq._block = row
    last = seq._prefill_tile(np.ones((8, 1), np.float32), lexical, [(-1, None)] * 8)
    np.testing.assert_array_equal(last, [[59]])
    assert seq.position == 45


@pytest.mark.parametrize("legacy_alias", [False, True])
def test_sparse_prefill_merges_the_post_attention_rows(legacy_alias):
    rows = np.arange(16, dtype=np.float32).reshape(8, 2)
    ids = np.arange(8, dtype=np.int32).reshape(8, 1)
    hidden = rows[:, :1].copy()
    gates = np.ones_like(hidden)
    calls = []

    def run(name, **inputs):
        if name == "qwen4_experts_3_1":
            calls.append(int(inputs["expert_ids"].item()))
            return (inputs["hidden"].copy(),)
        assert name == "qwen4_merge_8"
        np.testing.assert_array_equal(inputs["experts"], hidden)
        return (inputs["skip"].copy(),)

    volume = SimpleNamespace(text={"layer_types": ["linear_attention"] * 3 + ["full_attention"]}, run=run)
    seq = TpuSequence(volume)
    # The legacy second output can alias scratch overwritten by the graph.
    outputs = [hidden] + ([np.full_like(rows, -42)] if legacy_alias else []) + [gates, hidden, ids, gates]
    seq._dense = lambda *_: outputs
    merged = seq._prefill_layer(3, rows, ids)
    np.testing.assert_array_equal(merged, rows)
    assert calls == list(range(8))
