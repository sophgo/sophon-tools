"""Shared lifetime and decode pipeline for static chat volumes."""
from __future__ import annotations

import asyncio
import collections
import threading
import time
from collections.abc import Sequence
from dataclasses import dataclass

from .base import Session, Token


async def run_native(fn, *args, executor=None):
    """Wait for native ownership of buffers to end even when the client disconnects."""
    if executor is not None:
        job = asyncio.get_running_loop().run_in_executor(executor, fn, *args)
    else:
        job = asyncio.create_task(asyncio.to_thread(fn, *args))
    return await _join_native(job)


async def _join_native(job):
    """Only release the slot after the worker relinquishes its buffers.

    A second cancel can interrupt cleanup (e.g. disconnect during shutdown).
    Shield every wait, including those after the first cancellation.
    """
    cancelled = None
    while not job.done():
        try:
            await asyncio.shield(job)
        except asyncio.CancelledError as exc:
            cancelled = exc
    result = job.result()
    if cancelled is not None:
        raise cancelled
    return result


@dataclass
class SlotSnapshot:
    tokens: tuple[int, ...]
    next_id: int
    state: object
    nbytes: int


class SlotSession(Session):
    """Keep consumed, visible and pending tokens separate during one-step lookahead.

    Subclasses append the family-specific token/image representation to the slot.
    A cached prefix always ends at the native consumed position. Drain outstanding
    work before snapshot, restore, handoff to batched decode or destruction.
    """

    family: str
    snapshot_type = SlotSnapshot

    def __init__(self, owner, *, slot_id: int | None = None, multi_slot=True):
        self.owner = owner
        self.volume = owner.volume
        self._executor = getattr(owner, "_executor", None)
        self._multi_slot = multi_slot
        if multi_slot:
            self._slot_id = self.volume.create_session() if slot_id is None else int(slot_id)
        else:
            self._slot_id = None
            self.volume.reset()
        self.consumed_tokens: list[int] = []
        self._slot_len = 0
        self._token_len = 0
        self.next_id: int | None = None
        self.pending: int | None = None
        self._closed = False

        # The producer may prepare at most one further step while a token is streaming.
        self._burst_cond = threading.Condition()
        self._burst_ready: collections.deque[tuple[int | None, object]] = collections.deque()
        self._burst_stop = False
        self._burst_done = True
        self._burst_fut = None
        self._burst_event: asyncio.Event | None = None

    @property
    def token_len(self) -> int:
        return 0 if self._closed else self._token_len

    def is_stop_token(self, token: Token) -> bool:
        return token in self.owner.stops

    def _append_sync(self, ids):
        raise NotImplementedError

    def pause_prefetch(self) -> None:
        """Ask an active decode burst to stop cleanly after the current NPU step."""
        with self._burst_cond:
            self._burst_stop = True
            self._burst_cond.notify_all()

    async def _drain_inflight(self, suppress_error: bool = False) -> None:
        self.pause_prefetch()
        fut = self._burst_fut
        if fut is not None:
            try:
                await _join_native(fut)
            except BaseException:
                if not suppress_error:
                    raise
            finally:
                self._burst_fut = None
        with self._burst_cond:
            self._burst_ready.clear()
            self._burst_done = True
            self._burst_stop = False
            self._burst_event = None

    async def drain_prefetch(self) -> None:
        await self._drain_inflight(suppress_error=True)

    async def feed_prompt(self, tokens: Sequence[Token]) -> None:
        await self._drain_inflight()
        await run_native(self._append_sync, tokens, executor=self._executor)
        self._token_len = self._slot_len
        self.pending = None

    def _burst_worker(
        self, first_tok, max_steps, stop_ids, context_limit, gen_copy, is_looping_fn, loop, ev
    ) -> None:
        def _notify():
            try:
                loop.call_soon_threadsafe(ev.set)
            except RuntimeError:
                pass

        cur = first_tok
        produced = 0
        try:
            while produced < max_steps:
                with self._burst_cond:
                    if self._burst_stop or self._closed:
                        break
                t0 = time.monotonic()
                self._append_sync([cur])
                dt = time.monotonic() - t0
                nxt = self.next_id
                if nxt is None:
                    raise RuntimeError(f"{self.family} decode requires a nonempty prompt")
                produced += 1
                will_end = (
                    (nxt in stop_ids)
                    or (produced >= max_steps)
                    or (self._slot_len >= context_limit)
                )
                if not will_end and is_looping_fn is not None:
                    gen_copy.append(nxt)
                    if is_looping_fn(gen_copy):
                        will_end = True
                with self._burst_cond:
                    self._burst_ready.append((nxt, dt))
                    stop_now = will_end or self._burst_stop or self._closed
                _notify()
                if stop_now:
                    break
                cur = nxt
                with self._burst_cond:
                    while len(self._burst_ready) >= 2 and not self._burst_stop and not self._closed:
                        self._burst_cond.wait()
                    if self._burst_stop or self._closed:
                        break
        except BaseException as exc:  # noqa: BLE001 - re-raised in order by step_timed
            with self._burst_cond:
                self._burst_ready.append((None, exc))
            _notify()
        finally:
            with self._burst_cond:
                self._burst_done = True
            _notify()

    def start_prefetch_burst(
        self,
        *,
        max_steps: int,
        stop_ids=None,
        context_limit: int = 0,
        generated_prefix=(),
        is_looping_fn=None,
    ) -> bool:
        """Start (or keep running) a continuous max-ahead=1 decode burst on the NPU thread."""
        if self._closed or self.pending is None or max_steps <= 0:
            return False
        if self._burst_fut is not None:
            if not self._burst_fut.done():
                return True
            self._burst_fut = None
        with self._burst_cond:
            if self._burst_ready:
                return True
            self._burst_stop = False
            self._burst_done = False
        first_tok = self.pending
        stops = self.owner.stops if stop_ids is None else stop_ids
        ctx_lim = (self.volume.capacity - 1) if context_limit <= 0 else context_limit
        gen_copy = list(generated_prefix) if is_looping_fn is not None else []
        loop = asyncio.get_running_loop()
        ev = asyncio.Event()
        self._burst_event = ev
        if self._executor is not None:
            self._burst_fut = loop.run_in_executor(
                self._executor,
                self._burst_worker,
                first_tok, max_steps, stops, ctx_lim, gen_copy, is_looping_fn, loop, ev,
            )
        else:
            self._burst_fut = asyncio.create_task(
                asyncio.to_thread(
                    self._burst_worker,
                    first_tok, max_steps, stops, ctx_lim, gen_copy, is_looping_fn, loop, ev,
                )
            )
        return True

    @property
    def batch_ready(self) -> bool:
        # A paused burst may already have consumed the pending token. Drain its
        # results via step_timed before submitting the next native batch.
        with self._burst_cond:
            return (self._multi_slot and not self._closed and self.pending is not None
                    and self._burst_fut is None and not self._burst_ready and self._burst_done)

    async def step_timed(self):
        """Return `(token, step_dt_s, was_cached_first)` measuring pure NPU step time."""
        while self._burst_fut is not None or self._burst_ready:
            with self._burst_cond:
                if self._burst_ready:
                    tok, payload = self._burst_ready.popleft()
                    self._burst_cond.notify_all()
                    has_item = True
                    done_now = False
                elif self._burst_done:
                    has_item = False
                    done_now = True
                else:
                    has_item = False
                    done_now = False
                    ev = self._burst_event
                    if ev is not None:
                        ev.clear()
            if has_item:
                if tok is None:
                    await self._drain_inflight(suppress_error=True)
                    raise payload
                self._token_len += 1
                self.pending = tok
                return tok, payload, False
            if done_now:
                fut = self._burst_fut
                self._burst_fut = None
                if fut is not None:
                    await _join_native(fut)
                break
            try:
                await ev.wait()
            except asyncio.CancelledError:
                await self._drain_inflight(suppress_error=True)
                raise

        if self.pending is not None:
            t0 = time.monotonic()
            await run_native(self._append_sync, [self.pending], executor=self._executor)
            dt = time.monotonic() - t0
            if self.next_id is None:
                raise RuntimeError(f"{self.family} decode requires a nonempty prompt")
            self._token_len = self._slot_len
            self.pending = self.next_id
            return self.next_id, dt, False
        if self.next_id is None:
            raise RuntimeError(f"{self.family} decode requires a nonempty prompt")
        self.pending = self.next_id
        return self.next_id, 0.0, True

    async def step(self) -> Token:
        tok, _, _ = await self.step_timed()
        return tok

    async def snapshot(self, token_len: int) -> SlotSnapshot:
        await self._drain_inflight()
        self._token_len = self._slot_len
        if self.next_id is None or token_len != self._slot_len:
            raise ValueError(f"{self.family} snapshots require the exact consumed prefix")
        if self._multi_slot:
            blob, size = await run_native(
                self.volume.snapshot_slot, self._slot_id, self.owner.host_cache_cap,
                executor=self._executor,
            )
        else:
            blob, size = self.volume.snapshot(self.owner.host_cache_cap)
        return self.snapshot_type(tuple(self.consumed_tokens), self.next_id, blob, size)

    async def restore(self, snap: SlotSnapshot) -> None:
        await self._drain_inflight()
        if self._multi_slot:
            await run_native(self.volume.restore_slot, self._slot_id, snap.state, executor=self._executor)
        else:
            self.volume.restore(snap.state)
        self.consumed_tokens = list(snap.tokens)
        self._slot_len = len(snap.tokens)
        self._token_len = len(snap.tokens)
        self.next_id, self.pending = snap.next_id, None

    async def close(self) -> None:
        if self._closed:
            return
        await self._drain_inflight(suppress_error=True)
        self._closed = True
        self._token_len = 0
        if not self._multi_slot:
            self.owner.active = False
        elif self._executor is None:
            self.volume.destroy_session(self._slot_id)
        else:
            await run_native(self.volume.destroy_session, self._slot_id, executor=self._executor)
