"""Cancellation cannot release a slot while its native call is still running."""

import asyncio
import threading
from concurrent.futures import ThreadPoolExecutor
from types import SimpleNamespace

import pytest

from app.engine.fused_session import SlotSession, run_native


class FakeSession(SlotSession):
    family = "test"

    def decode(self, tokens):
        return str(tokens)


async def cancel_twice(task):
    for _ in range(2):
        task.cancel()
        # Allow the cancellation to propagate through the asyncio wrapper.
        for _ in range(3):
            await asyncio.sleep(0)


@pytest.mark.asyncio
@pytest.mark.parametrize("dedicated", [False, True])
async def test_second_cancel_keeps_native_buffers_alive(dedicated):
    ready = asyncio.Event()
    release = threading.Event()
    loop = asyncio.get_running_loop()

    def forward():
        loop.call_soon_threadsafe(ready.set)
        assert release.wait(5)

    with ThreadPoolExecutor(max_workers=1) as pool:
        task = asyncio.create_task(run_native(forward, executor=pool if dedicated else None))
        try:
            await asyncio.wait_for(ready.wait(), 5)
            await cancel_twice(task)
            assert not task.done()
        finally:
            release.set()
            with pytest.raises(asyncio.CancelledError):
                await task


@pytest.mark.asyncio
async def test_cancelled_burst_cleanup_joins_worker_before_destroy():
    ready = asyncio.Event()
    release = threading.Event()
    loop = asyncio.get_running_loop()
    events = []

    class Session(FakeSession):
        def _append_sync(self, ids):
            loop.call_soon_threadsafe(ready.set)
            assert release.wait(5)
            events.append("appended")
            self.next_id = ids[0] + 1

    volume = SimpleNamespace(capacity=32, destroy_session=lambda slot: events.append(slot))
    session = Session(SimpleNamespace(volume=volume, stops=set()), slot_id=7)
    session.pending = 1
    assert session.start_prefetch_burst(max_steps=2)
    await asyncio.wait_for(ready.wait(), 5)
    closing = asyncio.create_task(session.close())
    try:
        await asyncio.sleep(0)
        await cancel_twice(closing)
        assert not closing.done()
        assert not session.batch_ready
        assert events == []
    finally:
        release.set()
        await closing
    assert events == ["appended", 7]
    await session.close()
    assert events == ["appended", 7]


@pytest.mark.asyncio
async def test_worker_exception_reaches_consumer_after_buffered_token():
    class Session(FakeSession):
        def _append_sync(self, ids):
            if ids[0] == 2:
                raise RuntimeError("native call failed")
            self.next_id = 2

    volume = SimpleNamespace(capacity=32, destroy_session=lambda slot: None)
    session = Session(SimpleNamespace(volume=volume, stops=set()), slot_id=1)
    session.pending = 1
    assert session.start_prefetch_burst(max_steps=2)
    assert await session.step() == 2
    with pytest.raises(RuntimeError, match="native call failed"):
        await session.step()
    await session.close()
