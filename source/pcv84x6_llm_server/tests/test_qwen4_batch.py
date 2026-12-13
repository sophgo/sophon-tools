import asyncio
from types import SimpleNamespace

import pytest

from app.engine.qwen4.backend import Fused4ChatSession, Qwen4Backend
from app.engine.qwen4.layout import batch_networks


def test_cb_inventory_and_peak():
    names = batch_networks()
    assert len(names) == 28
    assert {"qwen4_cb_shift_stage_8_b4", "qwen4_cb_fa_64", "qwen4_cb_lm_head_b2"} <= names
    backend = object.__new__(Qwen4Backend)
    backend.volume = SimpleNamespace(supports_batch=False)
    assert not backend.supports_batch
    assert backend.kv_peak_rows(128) >= 2304
    assert backend.kv_peak_rows(8193) >= 2304 + 8192 + 16384
    assert backend.kv_peak_rows(65537) >= 2304 + 65536 + 131072


def test_batch_commit_and_cancel():
    backend = object.__new__(Qwen4Backend)
    backend._executor = None
    ids = iter([12, 3, 20])
    calls = []
    def step(slots, tokens):
        calls.append((slots, tokens))
        return [45, 46, 47]
    backend.volume = SimpleNamespace(supports_batch=True, supports_multi_slot=True,
                                     create_session=ids.__next__, step_batch=step)
    lanes = [Fused4ChatSession(backend) for _ in range(3)]
    assert not lanes[0].batch_ready
    for i, session in enumerate(lanes):
        session.pending = 30 + i
    lanes[1]._burst_ready.append((40, .001))
    with pytest.raises(ValueError):
        asyncio.run(backend.step_batch(lanes))
    lanes[1]._burst_ready.clear()
    with pytest.raises(ValueError):
        asyncio.run(backend.step_batch([lanes[0], lanes[0]]))
    assert not calls
    assert asyncio.run(backend.step_batch(lanes)) == [45, 46, 47]
    assert calls == [([12, 3, 20], [30, 31, 32])]
    for i, session in enumerate(lanes):
        assert session.pending == session.next_id == 45+i
        assert session.token_len == 1 and session.consumed_tokens == [30+i]
    lanes[2]._closed = True
    assert not lanes[2].batch_ready


@pytest.mark.parametrize("length,old,new", [
    (2048, 0, 0),
    (2049, 0, 8192),
    (7936, 0, 8192),
    (7937, 8192, 16384),
    (16384, 16384, 32768),
    (40960, 32768, 65536),
    (65536, 65536, 131072),
    (131072, 65536, 131072),
])
def test_scheduler_reserves_dense_and_both_kv_archives(length, old, new):
    from app.engine.scheduler import Scheduler

    backend = object.__new__(Qwen4Backend)
    backend.volume = SimpleNamespace(supports_batch=True)
    backend.session_state_bytes = 183730176
    backend.linear_state_bytes = 35 << 20
    backend.kv_bytes_per_token = 20480
    backend.volume.capacity = 131072
    scheduler = object.__new__(Scheduler)
    scheduler.backend = backend
    request = SimpleNamespace(prompt_len=length-1, params=SimpleNamespace(max_tokens=1))
    # Ten 32768 x 128 BF16 key tables per live archive.
    keys = (int(old > 0) + int(new > 0)) * 10 * 32768 * 128 * 2
    need = backend.session_state_bytes + (old + new) * 20480 + keys
    reserved = scheduler.reservation(request)
    assert need <= reserved < need + 20480
    scheduler._active = [request]
    scheduler.kv_budget_bytes = reserved * 2 - 1
    assert not scheduler._fits(request)
