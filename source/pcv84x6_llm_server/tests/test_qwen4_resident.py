from types import SimpleNamespace

import numpy as np
import pytest

from app.engine.qwen4.tpu_volume import TpuSequence, TpuVolume


class Device:
    supports_recurrence = True

    def __init__(self):
        self.states = {}
        self.reuse = []
        self.reads = []
        self.refuse = False

    def read_recurrent(self, layer, dest):
        self.reads.append(layer)
        dest[...] = self.states[layer]

    def release_prefix_kv(self):
        pass

    def release_recurrent(self):
        self.states.clear()

    def Net(self, name):
        def port(key):
            return SimpleNamespace(name=key, data=np.zeros((1, 4), np.float32))

        positions = name == "text_positions"
        inputs = [
            port(n)
            for n in (
                ("cursor", "patch") if positions else ("dense_residual", "dense_recurrent_state")
            )
        ]
        outputs = [port(str(i)) for i in range(4 if positions else 2)]

        def forward():
            outputs[0].data[:] = outputs[1].data[:] = inputs[0].data + inputs[1].data

        def resident(layer, state_in, state_out, reuse):
            if self.refuse:
                return False
            self.reuse.append(reuse)
            prior = self.states[layer] if reuse else inputs[state_in].data
            self.states[layer] = prior + inputs[0].data
            outputs[0].data[:] = self.states[layer]
            outputs[state_out].data.fill(np.nan)
            return True

        return SimpleNamespace(
            inputs=inputs, outputs=outputs, forward=forward, forward_recurrent=resident
        )


def volume():
    dev = Device()
    return TpuVolume(
        dev,
        {"text_config": {}},
        dict(capacity=2304, grid=[16, 16], logits_slab=16, fused_layers=[1]),
    )


def advance(seq, value):
    output = seq._block(1, np.full((1, 4), value, np.float32), None)
    return float(output[0, 0])


def test_resident_state_snapshot_switch_restore_and_release(monkeypatch):
    monkeypatch.delenv("CV84X6_QWEN4_RESIDENT_STATE", raising=False)
    vol = volume()
    a, b = TpuSequence(vol), TpuSequence(vol)
    assert advance(a, 1) == 1 and advance(a, 2) == 3
    assert vol.model.reuse == [False, True] and vol.model.reads == []
    with pytest.raises(ValueError, match="host cache budget"):
        a.snapshot(15)
    assert vol.model.reads == []
    snap, size = a.snapshot(16)
    assert size == 16 and vol.model.reads == [1]
    assert advance(b, 10) == 10 and advance(a, 4) == 7
    a.restore(snap)
    assert advance(a, 5) == 8
    assert advance(b, 1) == 11
    b.close()
    assert not vol.model.states
    assert advance(a, 2) == 10


def test_allocation_fallback_preserves_live_state(monkeypatch):
    monkeypatch.delenv("CV84X6_QWEN4_RESIDENT_STATE", raising=False)
    vol = volume()
    seq = TpuSequence(vol)
    assert advance(seq, 3) == 3
    vol.model.refuse = True
    assert advance(seq, 2) == 5
    assert not vol.model.states and vol.model.reads == [1]
    assert advance(seq, 4) == 9


def test_opt_out_uses_host_forward(monkeypatch):
    monkeypatch.setenv("CV84X6_QWEN4_RESIDENT_STATE", "0")
    vol = volume()
    seq = TpuSequence(vol)
    assert advance(seq, 2) == 2 and advance(seq, 3) == 5
    assert vol.model.reuse == []


def test_attention_uses_canonical_arrays_and_falls_back(monkeypatch):
    monkeypatch.delenv("CV84X6_QWEN4_PREFIX_KV", raising=False)
    vol = volume()
    shape = (8, 2, 4)
    keys = np.zeros(shape, np.float32)
    values = np.zeros_like(keys)
    values[:2] = 7
    q = np.ones((1, 4), np.float32)
    indices = np.array([1], np.int32)
    ports = {
        k: np.empty_like(a)
        for k, a in dict(query=q, gate=q, keys=keys, values=values, kv_indices=indices).items()
    }
    result = np.zeros_like(q)

    def prefix(rows, k, v):
        assert rows == 2 and k is keys and v is values
        assert not np.shares_memory(k, ports["keys"])
        return False

    def forward():
        np.testing.assert_array_equal(ports["values"], values)
        result[:] = ports["values"][1, 0]

    net = SimpleNamespace(
        forward_prefix=prefix, forward=forward, outputs=[SimpleNamespace(data=result)]
    )
    vol.prefix_kv = True
    vol.nets["qsa_attend_3"] = net, ports
    (out,) = vol.attend(
        "qsa_attend_3", 2, query=q, gate=q, keys=keys, values=values, kv_indices=indices
    )
    np.testing.assert_array_equal(out, [[7] * 4])
    assert not vol.prefix_kv


def test_kv_allocation_failure_spills_recurrence_before_host_retry():
    vol = volume()
    seq = TpuSequence(vol)
    assert advance(seq, 7) == 7
    vol.prefix_kv = True
    x = np.ones((1, 4), np.float32)
    arrays = {k: x.copy() for k in ("query", "gate", "keys", "values", "kv_indices")}

    def retry():
        assert not vol.model.states

    net = SimpleNamespace(
        forward_prefix=lambda *a: False, forward=retry, outputs=[SimpleNamespace(data=x)]
    )
    vol.nets["attention"] = net, {k: np.empty_like(a) for k, a in arrays.items()}
    vol.attend("attention", 1, **arrays)
    assert advance(seq, 2) == 9


@pytest.mark.asyncio
async def test_duplicate_close_preserves_the_next_session_reservation():
    pytest.importorskip("tiktoken")
    from app.engine.qwen4.backend import Qwen4Backend

    backend = SimpleNamespace(volume=volume(), all_tpu=True, active=False)
    first = await Qwen4Backend.new_session(backend)
    await first.close()
    second = await Qwen4Backend.new_session(backend)
    await first.close()
    assert backend.active
    with pytest.raises(RuntimeError, match="in use"):
        await Qwen4Backend.new_session(backend)
    await second.close()
    assert not backend.active
