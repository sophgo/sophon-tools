"""Multi-slot 4-core static fused Qwen3.5 backend with burst-prefetch SSE overlap & Host-RAM Prefix Cache."""
from __future__ import annotations

import asyncio
import collections
from concurrent.futures import ThreadPoolExecutor
import ctypes
from dataclasses import dataclass
import json
import os
from pathlib import Path
import threading
import time
from typing import Sequence

from ..base import EngineBackend, Session, Token
from ..native import Prompt, _GRID_PER_SIDE, _MIN_SNAPSHOT_TOKENS, _SPATIAL_MERGE, _TokLib, _VisionProc
from ..prefix_cache import default_max_bytes
from .fused4_volume import Qwen35Fused4Volume
from .layout import fused4_networks, volume_manifest


class _SharedLibAdapter:
    """Adapter exposing `.lib` and `.error()` so `_TokLib` and `_VisionProc` share `libcv84x6_llm.so`."""

    def __init__(self, cdll: ctypes.CDLL) -> None:
        self.lib = cdll
        self.lib.llm_last_error.restype = ctypes.c_char_p

    def error(self) -> str:
        raw = self.lib.llm_last_error()
        return raw.decode("utf-8", "replace") if raw else "unknown engine error"


async def _run(fn, *args, executor=None):
    if executor is not None:
        loop = asyncio.get_running_loop()
        job = loop.run_in_executor(executor, fn, *args)
        try:
            return await asyncio.shield(job)
        except asyncio.CancelledError:
            await job
            raise
    job = asyncio.create_task(asyncio.to_thread(fn, *args))
    try:
        return await asyncio.shield(job)
    except asyncio.CancelledError:
        await job
        raise


@dataclass
class Qwen35Snapshot:
    tokens: tuple
    next_id: int
    state: object
    nbytes: int


class Qwen35Backend(EngineBackend):
    """4-core static fused Qwen3.5 Dense (9B / 4B) backend with O10 multi-slot & Host-RAM Prefix Cache."""

    serial_only = False
    supports_chunked_prefill = False
    supports_sampling = False
    cache_prompt_logits = True

    def __init__(self, model_path: str, model_id: str, tokenizer_path: str | None = None,
                 lib_path: str | None = None, dev_id: int = 0) -> None:
        model = Path(model_path)
        manifest = volume_manifest(model)
        if not manifest:
            raise ValueError(f"Expected a Qwen3.5 fused4 volume, got {model_path}")
        cfg_dir = model.parent / "config"
        self.config = json.loads((cfg_dir / "config.json").read_text())
        self.manifest = manifest
        self._model_id = model_id

        lib = lib_path or os.getenv("CV84X6_LLM_LIB") or str(
            Path(__file__).resolve().parents[3] / "lib/libcv84x6_llm.so"
        )
        self.volume = Qwen35Fused4Volume(model, lib, dev_id, self.config, manifest)
        try:
            want = fused4_networks(self.config, manifest)
            if want != self.volume.networks or len(want) != manifest["network_count"]:
                raise ValueError(
                    f"Qwen3.5 fused4 network inventory mismatch: got {len(self.volume.networks)}, "
                    f"expected {len(want)} (manifest={manifest['network_count']})"
                )
        except BaseException:
            self.volume.close()
            raise

        self._lib_adapter = _SharedLibAdapter(self.volume.lib)
        tok_path = tokenizer_path or str(cfg_dir / "tokenizer.json")
        self._tok = _TokLib(self._lib_adapter)
        self._tok.load(tok_path)

        self._vision = bool(self.volume.has_vision)
        self._vision_proc = (
            _VisionProc(self._lib_adapter, self.volume.vit_max_patches)
            if self._vision
            else None
        )
        self._vision_start_id = self._tok.token_to_id("<|vision_start|>")
        self._image_pad_id = self._tok.token_to_id("<|image_pad|>")

        stops: set[int] = set()
        for name in ("<|im_end|>", "<|endoftext|>"):
            tid = self._tok.token_to_id(name)
            if tid is not None:
                stops.add(tid)
        gen_cfg_path = cfg_dir / "generation_config.json"
        if gen_cfg_path.is_file():
            try:
                gen = json.loads(gen_cfg_path.read_text())
                eos = gen.get("eos_token_id")
                if isinstance(eos, list):
                    stops.update(int(x) for x in eos)
                elif isinstance(eos, int):
                    stops.add(eos)
            except (OSError, ValueError):
                pass
        if not stops:
            tc_eos = self.config.get("text_config", self.config).get("eos_token_id", 248044)
            if isinstance(tc_eos, list):
                stops.update(int(x) for x in tc_eos)
            else:
                stops.add(int(tc_eos))
        self.stops = stops

        self.session_state_bytes = int(self.volume.session_state_bytes)
        self.kv_bytes_per_token = int(self.volume.kv_bytes_per_token)
        self.linear_state_bytes = int(self.volume.linear_state_bytes)
        # Host-RAM prefix cache bounded by Linux MemAvailable (zero NPU ION cost)
        self.host_cache_cap = default_max_bytes()
        # Dedicated single-thread NPU executor (avoids asyncio.to_thread context-copy overhead)
        self._executor = ThreadPoolExecutor(max_workers=1, thread_name_prefix="qwen35-npu")

    @property
    def model_id(self) -> str:
        return self._model_id

    @property
    def context_length(self) -> int:
        return self.volume.capacity

    @property
    def hidden_size(self) -> int:
        return self.volume.hidden_size

    @property
    def supports_vision(self) -> bool:
        return self._vision

    @property
    def kv_snapshots_verified(self) -> bool:
        return True

    def tokenizer_decode(self, tokens: Sequence[int]) -> str:
        return self._tok.decode(list(tokens), skip_special=True)

    def tokenizer_decode_bytes(self, tokens: Sequence[int]) -> bytes:
        return self._tok.decode_bytes(list(tokens), skip_special=True)

    def tokenizer_encode(self, text: str) -> list[int]:
        return self._tok.encode(text)

    async def encode(self, text: str, images: Sequence[bytes] | None = None) -> list[Token]:
        if not images:
            return Prompt(self.tokenizer_encode(text))
        if not self._vision or self._vision_proc is None:
            raise ValueError("this Qwen3.5 model has no vit graph; it cannot take images")
        return await asyncio.to_thread(self._encode_with_images, text, list(images))

    def _expand_image_pads(self, text: str, blobs: list[bytes]):
        ids = self.tokenizer_encode(text)
        starts = [i for i, t in enumerate(ids) if t == self._vision_start_id]
        if len(starts) != len(blobs):
            raise ValueError(f"prompt has {len(starts)} vision markers for {len(blobs)} images")
        out: list[int] = []
        vit = []
        grids = []
        cursor = 0
        for start, blob in zip(starts, blobs):
            grid, pixels = self._vision_proc(blob)
            t, gh, gw = grid
            patches = t * gh * gw
            pads = patches // (_SPATIAL_MERGE * _SPATIAL_MERGE)
            out.extend(ids[cursor:start + 1])
            vit.append({
                "offset": len(out),
                "patches": patches,
                "pixels": pixels,
                "pos_ids": (ctypes.c_int * (patches * 2))(),
                "pos_idx": (ctypes.c_int * (patches * 4))(),
                "pos_weight": (ctypes.c_float * (patches * 4))(),
            })
            self._lib_adapter.lib.llm_vision_pos_tables(
                t, gh, gw, _GRID_PER_SIDE,
                vit[-1]["pos_ids"], vit[-1]["pos_idx"], vit[-1]["pos_weight"],
            )
            out.extend([self._image_pad_id] * pads)
            grids.append(grid)
            cursor = start + 2
        out.extend(ids[cursor:])
        return out, vit, grids

    def _encode_with_images(self, text: str, blobs: list[bytes]) -> Prompt:
        if text.count("<|image_pad|>") != len(blobs):
            raise ValueError(
                f"prompt has {text.count('<|image_pad|>')} image placeholders for {len(blobs)} images"
            )
        tokens, vit, grids = self._expand_image_pads(text, blobs)
        if len(tokens) >= self.context_length:
            raise ValueError(
                f"prompt is {len(tokens)} tokens with images, limit is {self.context_length - 1}"
            )
        flat = [v for g in grids for v in g]
        garr = (ctypes.c_int * max(len(flat), 1))(*flat)
        tok_arr = (ctypes.c_int * max(len(tokens), 1))(*tokens)
        pos3 = (ctypes.c_int * (3 * max(len(tokens), 1)))()
        err = ctypes.c_char_p()
        rc = self._lib_adapter.lib.llm_vision_rope(
            tok_arr, len(tokens), garr, len(grids),
            self._vision_start_id, self._image_pad_id, _SPATIAL_MERGE,
            pos3, ctypes.byref(err),
        )
        if rc != 0:
            raise RuntimeError(self._lib_adapter.error())
        p = Prompt(tokens, pos3=list(pos3)[:3 * len(tokens)], images=vit)
        p.cacheable = False
        return p

    def snapshot_points(self, tokens: Sequence[Token]) -> list[int]:
        """Snapshot boundaries at leading system prompt end and final assistant turn start."""
        if not getattr(tokens, "cacheable", True):
            return []
        toks = list(tokens)
        n = len(toks)
        if n < _MIN_SNAPSHOT_TOKENS + 4:
            return []
        im_start = self._tok.token_to_id("<|im_start|>")
        im_end = self._tok.token_to_id("<|im_end|>")
        if im_start is None or im_end is None:
            return []

        points: set[int] = set()
        if toks[0] == im_start:
            try:
                p_sys = toks.index(im_end) + 2
                if p_sys < n:
                    points.add(p_sys)
            except ValueError:
                pass
        starts = [i for i, t in enumerate(toks) if t == im_start]
        if len(starts) > 1:
            # Skip redundant snapshot right before prompt_len (cache_prompt_logits already
            # caches the full prompt) or within 32 tokens of the system-prompt boundary,
            # preserving low-RAM host prefix-cache slots for the reusable system prompt.
            cand = starts[-1]
            if cand <= n - 32 and all(abs(cand - p) >= 32 for p in points):
                points.add(cand)

        # Never split inside an image placeholder run
        spans: list[tuple[int, int]] = []
        i = 0
        while i < n:
            if self._image_pad_id is not None and toks[i] == self._image_pad_id:
                j = i
                while j + 1 < n and toks[j + 1] == self._image_pad_id:
                    j += 1
                spans.append((i, j))
                i = j + 1
            else:
                i += 1

        out: list[int] = []
        for p in sorted(points):
            # Align down to multiple of 4 (smallest static prefill bucket) when >= 16
            p = (p // 4) * 4 if p >= 16 else p
            moved = True
            while moved:
                moved = False
                for lo, hi in spans:
                    if lo < p <= hi:
                        p = (lo // 4) * 4
                        moved = True
            if _MIN_SNAPSHOT_TOKENS <= p < n:
                out.append(p)
        return sorted(set(out))

    @property
    def supports_batch(self) -> bool:
        return getattr(self.volume, "supports_batch", False)

    def kv_peak_rows(self, tokens: int) -> int:
        """During KV growth the old and replacement ION buffers coexist."""
        previous = 0
        for size in getattr(self, "manifest", {}).get("windows", ()):
            if size >= tokens:
                return previous + size
            previous = size
        return tokens

    async def step_batch(self, sessions):
        if not all(s.owner is self and s.batch_ready for s in sessions):
            raise ValueError("Sessions must be ready on this backend")
        tokens = [s.pending for s in sessions]
        result = await _run(self.volume.step_batch, [s._slot_id for s in sessions],
                            tokens, executor=self._executor)
        for session, token, nxt in zip(sessions, tokens, result):
            session.consumed_tokens.append(token)
            session._slot_len += 1
            session._token_len = session._slot_len
            session.pending = session.next_id = nxt
        return result

    async def new_session(self) -> Session:
        slot_id = await _run(self.volume.create_session, executor=self._executor)
        return Qwen35Fused4ChatSession(self, slot_id=slot_id)

    async def close(self) -> None:
        try:
            self.volume.close()
        finally:
            executor = getattr(self, "_executor", None)
            if executor is not None:
                executor.shutdown(wait=True)
                self._executor = None
            tok = getattr(self, "_tok", None)
            if tok is not None:
                tok.close()


class Qwen35Fused4ChatSession(Session):
    """Multi-slot ION session with max-ahead=1 continuous decode burst overlap."""

    def __init__(self, owner: Qwen35Backend, *, slot_id: int | None = None) -> None:
        self.owner = owner
        self.volume = owner.volume
        self._executor = owner._executor
        self._slot_id = self.volume.create_session() if slot_id is None else int(slot_id)
        self.consumed_tokens: list[int] = []
        self._slot_len = 0
        self._token_len = 0
        self.next_id: int | None = None
        self.pending: int | None = None
        self._closed = False

        # Continuous max-ahead=1 decode burst state (matches Qwen4 Fused4ChatSession)
        self._burst_cond = threading.Condition()
        self._burst_ready: collections.deque[tuple[int | None, object]] = collections.deque()
        self._burst_stop = False
        self._burst_done = True
        self._burst_fut = None
        self._burst_event: asyncio.Event | None = None

    @property
    def token_len(self) -> int:
        return self._token_len

    def is_stop_token(self, token: Token) -> bool:
        return token in self.owner.stops

    def decode_bytes(self, tokens: Sequence[Token]) -> bytes:
        return self.owner.tokenizer_decode_bytes(tokens)

    def decode(self, tokens: Sequence[Token]) -> str:
        return self.owner.tokenizer_decode(tokens)

    def _append_sync(self, ids) -> int:
        pos3 = getattr(ids, "pos3", None)
        images = getattr(ids, "images", None) or ()
        nxt = self.volume.append_slot(self._slot_id, ids, pos3=pos3, images=images)
        self.next_id = nxt
        self.consumed_tokens.extend(ids)
        self._slot_len += len(ids)
        return nxt

    def pause_prefetch(self) -> None:
        """Ask an active decode burst to stop cleanly after the current NPU step."""
        with self._burst_cond:
            self._burst_stop = True
            self._burst_cond.notify_all()

    async def _drain_inflight(self, *, suppress_error: bool = False) -> None:
        self.pause_prefetch()
        fut = self._burst_fut
        self._burst_fut = None
        if fut is not None:
            try:
                await fut
            except BaseException:
                if not suppress_error:
                    raise
        with self._burst_cond:
            self._burst_ready.clear()
            self._burst_done = True
            self._burst_stop = False
            self._burst_event = None

    async def drain_prefetch(self) -> None:
        await self._drain_inflight(suppress_error=True)

    async def feed_prompt(self, tokens: Sequence[Token]) -> None:
        await self._drain_inflight()
        await _run(self._append_sync, tokens, executor=self._executor)
        self._token_len = self._slot_len
        self.pending = None

    def _burst_worker(self, first_tok: int, max_steps: int, stops, context_limit: int,
                      gen_copy: list[int], is_looping_fn, loop, ev: asyncio.Event) -> None:
        def _notify():
            try:
                loop.call_soon_threadsafe(ev.set)
            except RuntimeError:
                pass

        cur = first_tok
        try:
            for step_i in range(max_steps):
                t0 = time.monotonic()
                nxt = self._append_sync([cur])
                dt = time.monotonic() - t0
                will_end = (
                    (step_i + 1 >= max_steps)
                    or (nxt in stops)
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
        except BaseException as exc:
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
        self._burst_fut = loop.run_in_executor(
            self._executor,
            self._burst_worker,
            first_tok, max_steps, stops, ctx_lim, gen_copy, is_looping_fn, loop, ev,
        )
        return True

    def prefetch_next(self) -> bool:
        return self.start_prefetch_burst(max_steps=1)

    @property
    def batch_ready(self) -> bool:
        # A paused burst may already have consumed the pending token. Drain its
        # results via step_timed before submitting the next native batch.
        return (not self._closed and self.pending is not None
                and self._burst_fut is None and not self._burst_ready)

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
                    try:
                        await fut
                    except BaseException:
                        pass
                break
            try:
                await ev.wait()
            except asyncio.CancelledError:
                await self._drain_inflight(suppress_error=True)
                raise

        if self.pending is not None:
            t0 = time.monotonic()
            await _run(self._append_sync, [self.pending], executor=self._executor)
            dt = time.monotonic() - t0
            if self.next_id is None:
                raise RuntimeError("Qwen3.5 decode requires a nonempty prompt")
            self._token_len = self._slot_len
            self.pending = self.next_id
            return self.next_id, dt, False
        if self.next_id is None:
            raise RuntimeError("Qwen3.5 decode requires a nonempty prompt")
        self.pending = self.next_id
        return self.next_id, 0.0, True

    async def step(self) -> Token:
        tok, _, _ = await self.step_timed()
        return tok

    async def snapshot(self, token_len: int) -> Qwen35Snapshot:
        await self._drain_inflight()
        self._token_len = self._slot_len
        if self.next_id is None or token_len != self._slot_len:
            raise ValueError("Qwen3.5 snapshots require the exact consumed prefix")
        blob, size = await _run(
            self.volume.snapshot_slot, self._slot_id, self.owner.host_cache_cap,
            executor=self._executor,
        )
        return Qwen35Snapshot(tuple(self.consumed_tokens), self.next_id, blob, size)

    async def restore(self, snap: Qwen35Snapshot) -> None:
        await self._drain_inflight()
        await _run(self.volume.restore_slot, self._slot_id, snap.state, executor=self._executor)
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
        await _run(self.volume.destroy_session, self._slot_id, executor=self._executor)
