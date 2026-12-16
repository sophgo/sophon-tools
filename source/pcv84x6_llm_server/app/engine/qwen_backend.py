"""Shared tokenizer, image prompts and multi-slot execution for fused Qwen3 models."""
from __future__ import annotations

import asyncio
import ctypes
import json
import os
from collections.abc import Sequence
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

from .base import EngineBackend, Session, Token
from .fused_session import SlotSession, run_native
from .native import (
    _GRID_PER_SIDE,
    _MIN_SNAPSHOT_TOKENS,
    _SPATIAL_MERGE,
    Prompt,
    _TokLib,
    _VisionProc,
)
from .prefix_cache import default_max_bytes


class _SharedLibAdapter:
    """Adapter exposing `.lib` and `.error()` so `_TokLib` and `_VisionProc` share `libcv84x6_llm.so`."""

    def __init__(self, cdll: ctypes.CDLL) -> None:
        self.lib = cdll
        self.lib.llm_last_error.restype = ctypes.c_char_p

    def error(self) -> str:
        raw = self.lib.llm_last_error()
        return raw.decode("utf-8", "replace") if raw else "unknown engine error"


class QwenSession(SlotSession):
    """Append text, coalesced ViT embeddings and three-axis RoPE coordinates."""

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

    def prefetch_next(self) -> bool:
        return self.start_prefetch_burst(max_steps=1)


class QwenBackend(EngineBackend):
    """The family selects its ABI, network inventory, KV budget and session type."""

    family: str
    volume_type: type
    session_type: type[QwenSession]
    model_name: str
    read_manifest: staticmethod
    expected_networks: staticmethod

    serial_only = False
    supports_chunked_prefill = False
    supports_sampling = False
    cache_prompt_logits = True

    def __init__(self, model_path: str, model_id: str, tokenizer_path: str | None = None,
                 lib_path: str | None = None, dev_id: int = 0, *, core_list=None) -> None:
        model = Path(model_path)
        manifest = self.read_manifest(model)
        if not manifest:
            raise ValueError(f"Expected a {self.model_name} fused4 volume, got {model_path}")
        cfg_dir = model.parent / "config"
        self.config = json.loads((cfg_dir / "config.json").read_text())
        self.manifest = manifest
        self._model_id = model_id

        lib = lib_path or os.getenv("CV84X6_LLM_LIB") or str(
            Path(__file__).resolve().parents[2] / "lib/libcv84x6_llm.so"
        )
        self.volume = self.volume_type(model, lib, dev_id, self.config, manifest, core_list=core_list)
        try:
            want = self.expected_networks(self.config, manifest)
            if want != self.volume.networks or len(want) != manifest["network_count"]:
                raise ValueError(
                    f"{self.model_name} fused4 network inventory mismatch: got {len(self.volume.networks)}, "
                    f"expected {len(want)} (manifest={manifest['network_count']})"
                )
            self._init_tokenizer(cfg_dir, tokenizer_path)
        except BaseException:
            self._close()
            raise

    def _init_tokenizer(self, cfg_dir, tokenizer_path):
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
        self._executor = ThreadPoolExecutor(max_workers=1, thread_name_prefix=self.family.lower().replace(".", "") + "-npu")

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
            raise ValueError(f"this {self.family} model has no vit graph; it cannot take images")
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

    @property
    def max_decode_batch(self) -> int:
        return getattr(self.volume, "max_batch", 4)

    async def step_batch(self, sessions):
        if not all(s.owner is self and s.batch_ready for s in sessions):
            raise ValueError("Sessions must be ready on this backend")
        tokens = [s.pending for s in sessions]
        result = await run_native(self.volume.step_batch, [s._slot_id for s in sessions],
                            tokens, executor=self._executor)
        for session, token, nxt in zip(sessions, tokens, result):
            session.consumed_tokens.append(token)
            session._slot_len += 1
            session._token_len = session._slot_len
            session.pending = session.next_id = nxt
        return result

    async def new_session(self) -> Session:
        slot_id = await run_native(self.volume.create_session, executor=self._executor)
        return self.session_type(self, slot_id=slot_id)

    async def close(self) -> None:
        self._close()

    def _close(self):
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
