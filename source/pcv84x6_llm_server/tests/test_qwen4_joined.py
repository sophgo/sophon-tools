from types import SimpleNamespace

import numpy as np

from app.engine.qwen4.layout import tpu_networks
from app.engine.qwen4.tpu_volume import TpuSequence


def test_fused_layer_replaces_only_its_scalar_trunk_and_bank():
    config = {'text_config': {'layer_types': ['linear_attention', 'full_attention'],
                              'vocab_size': 8}, 'vision_config': {'depth': 0}}
    base = tpu_networks(config, 8)
    fused = tpu_networks(config, 8, [1])
    assert base - fused == {'qwen4_dense_1_1', 'qwen4_experts_1_1'}
    assert fused - base == {'qwen4_layer_1'}


def test_fused_recurrent_outputs_survive_next_forward():
    conv = np.ones((2, 3), dtype=np.float32)
    hidden = np.zeros((1, 8), dtype=np.float32)
    received = []
    def run(name, **inputs):
        assert name == 'qwen4_layer_1'
        received.append(inputs)
        return hidden, conv
    volume = SimpleNamespace(fused_layers={1}, net=lambda name: (None, {
        'dense_residual': hidden, 'dense_conv_history': conv}), run=run)
    s = TpuSequence(volume)
    assert s._block(1, hidden, None) is hidden
    conv[:] = 2
    s._block(1, hidden, None)
    assert received[0]['dense_conv_history'] == 0
    np.testing.assert_array_equal(received[1]['dense_conv_history'], np.ones_like(conv))
