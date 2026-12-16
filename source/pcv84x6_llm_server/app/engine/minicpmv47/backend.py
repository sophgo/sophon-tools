"""Native static fused MiniCPM-V-4.7-35B-A3B EngineBackend & multi-slot Session."""
from __future__ import annotations

from concurrent.futures import ThreadPoolExecutor
import ctypes
from dataclasses import dataclass
import json
import os
from pathlib import Path
import re
from typing import Sequence

import numpy as np

from ..base import EngineBackend
from ..fused_session import SlotSession, run_native
from ..prefix_cache import default_max_bytes
from .layout import expected_networks, volume_manifest
from .vision import (
    MiniCPMV47SpecialIds,
    ProcessedImage,
    compute_canvas_mrope_position_ids,
    find_vision_block_offsets,
    preprocess_image,
)
from .volume import MiniCPMV47Volume

_IMAGE_MARKER_RE = re.compile(r"<\|vision_start\|><\|image_pad\|><\|vision_end\|>|<\|image_pad\|>")


class _NativeTokenizer:
    """Thin ctypes binding over libcv84x6_llm.so's C++ Tokenizer (zero torch/transformers)."""

    def __init__(self, lib: ctypes.CDLL, tokenizer_json: Path) -> None:
        self._lib = lib
        err = ctypes.POINTER(ctypes.c_char_p)
        int_p = ctypes.POINTER(ctypes.c_int)
        lib.llm_tokenizer_load.argtypes = [ctypes.c_char_p, err]
        lib.llm_tokenizer_load.restype = ctypes.c_void_p
        lib.llm_tokenizer_free.argtypes = [ctypes.c_void_p]
        lib.llm_tokenizer_encode.argtypes = [ctypes.c_void_p, ctypes.c_char_p, int_p, ctypes.c_int, err]
        lib.llm_tokenizer_encode.restype = ctypes.c_int
        lib.llm_tokenizer_decode.argtypes = [
            ctypes.c_void_p, int_p, ctypes.c_int, ctypes.c_char_p, ctypes.c_int, ctypes.c_int, err
        ]
        lib.llm_tokenizer_decode.restype = ctypes.c_int
        lib.llm_tokenizer_token_to_id.argtypes = [ctypes.c_void_p, ctypes.c_char_p]
        lib.llm_tokenizer_token_to_id.restype = ctypes.c_int
        lib.llm_tokenizer_vocab_size.argtypes = [ctypes.c_void_p]
        lib.llm_tokenizer_vocab_size.restype = ctypes.c_int

        err_msg = ctypes.c_char_p()
        handle = lib.llm_tokenizer_load(str(tokenizer_json).encode("utf-8"), ctypes.byref(err_msg))
        if not handle:
            msg = err_msg.value.decode("utf-8", "replace") if err_msg.value else "tokenizer load failed"
            raise RuntimeError(f"Could not load MiniCPM-V-4.7 tokenizer {tokenizer_json}: {msg}")
        self._handle = handle

    def close(self) -> None:
        handle, self._handle = self._handle, None
        if handle:
            self._lib.llm_tokenizer_free(handle)

    def encode(self, text: str) -> list[int]:
        raw = text.encode("utf-8")
        n = self._lib.llm_tokenizer_encode(self._handle, raw, None, 0, None)
        if n < 0:
            raise RuntimeError("MiniCPM-V-4.7 tokenizer encode failed")
        if n == 0:
            return []
        buf = (ctypes.c_int * n)()
        got = self._lib.llm_tokenizer_encode(self._handle, raw, buf, n, None)
        if got < 0:
            raise RuntimeError("MiniCPM-V-4.7 tokenizer encode failed")
        return list(buf[:got])

    def decode_bytes(self, tokens: Sequence[int], skip_special: bool = True) -> bytes:
        n = len(tokens)
        if n == 0:
            return b""
        ids = (ctypes.c_int * n)(*tokens)
        need = self._lib.llm_tokenizer_decode(
            self._handle, ids, n, None, 0, 1 if skip_special else 0, None
        )
        if need < 0:
            raise RuntimeError("MiniCPM-V-4.7 tokenizer decode failed")
        if need == 0:
            return b""
        buf = ctypes.create_string_buffer(need + 1)
        got = self._lib.llm_tokenizer_decode(
            self._handle, ids, n, buf, need + 1, 1 if skip_special else 0, None
        )
        if got < 0:
            raise RuntimeError("MiniCPM-V-4.7 tokenizer decode failed")
        return buf.raw[:got]

    def token_to_id(self, token: str) -> int:
        tid = int(self._lib.llm_tokenizer_token_to_id(self._handle, token.encode("utf-8")))
        if tid < 0:
            raise KeyError(f"Special token {token!r} not found in MiniCPM-V-4.7 tokenizer")
        return tid


class MiniCPMV47Prompt(list):
    """Token ids + optional preprocessed vision slices & 3D M-RoPE positions."""

    def __init__(
        self,
        ids: Sequence[int],
        *,
        images: Sequence[ProcessedImage] = (),
        pos3: np.ndarray | None = None,
        block_offsets: Sequence[tuple[int, int]] = (),
        downsample_mode: str = "16x",
    ) -> None:
        super().__init__(ids)
        self.images: tuple[ProcessedImage, ...] = tuple(images)
        self.pos3 = pos3
        self.block_offsets: tuple[tuple[int, int], ...] = tuple(block_offsets)
        self.downsample_mode = downsample_mode
        # Image prompts must not share text-only prefix cache keys (two distinct images can
        # produce identical placeholder token ids). Pure-text prompts get full prefix caching.
        self.cacheable = not bool(self.images)

    def segment(self, a: int, b: int) -> "MiniCPMV47Prompt":
        if self.images:
            raise ValueError("Cannot split a multimodal MiniCPM-V-4.7 prompt")
        sub = list.__getitem__(self, slice(a, b))
        return MiniCPMV47Prompt(sub, downsample_mode=self.downsample_mode)


@dataclass
class MiniCPMV47Snapshot:
    tokens: tuple[int, ...]
    next_id: int
    state: memoryview
    nbytes: int


def expand_minicpmv47_prompt(
    text: str,
    images: Sequence[bytes] | None,
    *,
    downsample_mode: str = "16x",
    max_patches: int | None = None,
) -> tuple[str, list[ProcessedImage]]:
    """Replace OpenAI/tool_calls image placeholders with MiniCPM-V-4.7 `<image>...</image>` blocks."""
    raw_images = list(images or ())
    matches = list(_IMAGE_MARKER_RE.finditer(text))
    if len(matches) != len(raw_images):
        raise ValueError(
            f"Image placeholder count ({len(matches)}) differs from supplied images ({len(raw_images)})"
        )
    if not raw_images:
        return text, []

    processed: list[ProcessedImage] = []
    parts: list[str] = []
    last_end = 0
    for m, blob in zip(matches, raw_images):
        parts.append(text[last_end : m.start()])
        pimg = preprocess_image(blob, downsample_mode=downsample_mode, max_patches=max_patches)
        processed.append(pimg)
        parts.append(pimg.placeholder)
        # Match MiniCPM-V-4.7 chat_template.jinja: separate image block from following text with newline
        tail = text[m.end() :]
        if tail and not tail.startswith("\n") and not tail.startswith("<|im_end|>"):
            parts.append("\n")
        last_end = m.end()
    parts.append(text[last_end:])
    return "".join(parts), processed


class MiniCPMV47Backend(EngineBackend):
    serial_only = False
    supports_chunked_prefill = False
    supports_sampling = False
    supports_vision = True
    cache_prompt_logits = True

    def __init__(
        self,
        model_path: str | Path,
        model_id: str,
        lib_path: str | Path | None = None,
        dev_id: int = 0,
        downsample_mode: str | None = None,
        *, core_list=None,
    ) -> None:
        model = Path(model_path)
        manifest = volume_manifest(model)
        if not manifest:
            raise ValueError("Expected a MiniCPM-V-4.7 fused4 model volume")
        cfg_dir = model.parent / "config"
        self.config = json.loads((cfg_dir / "config.json").read_text())
        gen_path = cfg_dir / "generation_config.json"
        stops = None
        if gen_path.is_file():
            gen = json.loads(gen_path.read_text())
            stops = gen.get("eos_token_id")
        if stops is None:
            stops = self.config["text_config"].get("eos_token_id") or [248044, 248046]
        self.stops: set[int] = set(stops if isinstance(stops, list) else [stops])

        env_mode = (os.getenv("CV84X6_MINICPMV47_DOWNSAMPLE_MODE") or "").strip().lower()
        mode = (downsample_mode or env_mode or "16x").lower()
        if mode not in ("16x", "4x"):
            raise ValueError(f"Unsupported MiniCPM-V-4.7 downsample_mode: {mode!r} (expected '16x' or '4x')")
        self.downsample_mode = mode
        self._model_id = model_id
        self.manifest = manifest

        lib = lib_path or os.getenv("CV84X6_LLM_LIB") or (
            Path(__file__).resolve().parents[3] / "lib/libcv84x6_llm.so"
        )
        self.volume = MiniCPMV47Volume(model, lib, dev_id, self.config, manifest, core_list=core_list)
        try:
            exp_nets = expected_networks(self.config, manifest)
            if exp_nets != self.volume.networks or len(exp_nets) != manifest["network_count"]:
                missing = sorted(exp_nets - self.volume.networks)
                extra = sorted(self.volume.networks - exp_nets)
                raise ValueError(
                    f"MiniCPM-V-4.7 network inventory mismatch (missing={missing[:5]}, extra={extra[:5]})"
                )
            self.tokenizer = _NativeTokenizer(self.volume.lib, cfg_dir / "tokenizer.json")
            self.image_pad_id = self.tokenizer.token_to_id("<|image_pad|>")
            self.im_start_id = self.tokenizer.token_to_id("<|im_start|>")
            self.im_end_id = self.tokenizer.token_to_id("<|im_end|>")
            self._sys_tokens = self.tokenizer.encode("system")
            self.special_ids = MiniCPMV47SpecialIds(
                image_start_id=int(self.config.get("image_start_id", 248078)),
                image_pad_id=self.image_pad_id,
                image_end_id=int(self.config.get("image_end_id", 248079)),
                video_pad_id=int(self.config.get("video_token_id", 248057)),
                slice_start_id=int(self.config.get("slice_start_id", 248088)),
                slice_end_id=int(self.config.get("slice_end_id", 248089)),
                newline_id=int(self.config.get("newline_id", 198)),
            )
        except BaseException:
            self.volume.close()
            raise

        self.session_state_bytes = int(self.volume.session_state_bytes)
        self.kv_bytes_per_token = int(self.volume.kv_bytes_per_token)
        self.linear_state_bytes = int(self.volume.linear_state_bytes)
        self.host_cache_cap = default_max_bytes()
        self._executor = ThreadPoolExecutor(max_workers=1, thread_name_prefix="minicpmv47-npu")

    batch_env = "CV84X6_MC47_BATCH"

    @property
    def supports_batch(self) -> bool:
        return getattr(self.volume, "supports_batch", False)

    @property
    def max_decode_batch(self) -> int:
        return int(getattr(self.volume, "max_batch", 4)) if self.supports_batch else 1

    def kv_peak_rows(self, tokens: int) -> int:
        return self.request_peak_rows(tokens, tokens)

    def request_peak_rows(self, prompt_tokens: int, total_tokens: int) -> int:
        """Worst simultaneous KV rows including prefix restore and prefill tail.

        A short prefill tile after a prefix can require a larger key window
        than decode. For each query size account for the smallest fitting
        static key bucket, then apply native choose_kv_target rounding.
        """
        sizes = [2048] + sorted(w for w in self.manifest["windows"] if w > 2048)
        # Decode grows the live KV window, but cannot trigger a *prefill*
        # FA tile. Charging the output to prefill jumps 8192+1 to 64K.
        need = total_tokens
        configs = self.manifest.get("fa_configs", ())
        pads = self.manifest.get("prefill_lens", ())
        for mq, mk in configs:
            if mq > prompt_tokens or mk < prompt_tokens:
                continue
            # pick_pf_fa_slice ranks coverage first, then the smallest
            # fitting key window. In particular 128x131072 cannot win
            # against 256x65536 for a <=64K context: no prefill tile
            # has width 128, and full slices consume multiples of 256
            # until this fallback becomes necessary.
            pad = min((p for p in pads if p >= mq), default=mq)
            best = min(k for q, k in configs if mq <= q <= pad and k >= prompt_tokens)
            need = max(need, best)
        for i, size in enumerate(sizes):
            if size >= need:
                return size + (sizes[i - 1] if i else 0)
        raise ValueError("Requested context exceeds compiled decode capacity")

    async def step_batch(self, sessions):
        if not all(s.owner is self and s.batch_ready for s in sessions):
            raise ValueError("Sessions must be ready on this backend")
        tokens = [s.pending for s in sessions]
        result = await run_native(self.volume.step_batch, [s._slot_id for s in sessions],
                            tokens, executor=self._executor)
        for s, pending, nxt in zip(sessions, tokens, result):
            s.consumed_tokens.append(pending)
            s._slot_len += 1
            s._token_len = s._slot_len
            s.pending = s.next_id = nxt
        return result

    @property
    def model_id(self) -> str:
        return self._model_id

    @property
    def context_length(self) -> int:
        return self.volume.capacity

    async def encode(self, text: str, images=None) -> MiniCPMV47Prompt:
        mode = self.downsample_mode
        max_p = self.volume.vit_max_patches or None
        rendered, proc_images = expand_minicpmv47_prompt(
            text, images, downsample_mode=mode, max_patches=max_p
        )
        ids = self.tokenizer.encode(rendered)
        if not proc_images:
            return MiniCPMV47Prompt(ids, downsample_mode=mode)

        block_starts = find_vision_block_offsets(ids, special=self.special_ids)
        all_blocks = [blk for im in proc_images for blk in im.blocks]
        if len(block_starts) != len(all_blocks):
            raise ValueError(
                f"Vision block count ({len(block_starts)}) != image block count ({len(all_blocks)})"
            )
        block_offsets: list[tuple[int, int]] = []
        for off, blk in zip(block_starts, all_blocks):
            cnt = blk.num_output_tokens
            if ids[off : off + cnt] != [self.image_pad_id] * cnt:
                raise ValueError(
                    f"Vision block tokens at offset {off} do not match expected {cnt} image_pad tokens"
                )
            block_offsets.append((off, cnt))
        target_sizes = [ts for im in proc_images for ts in im.target_sizes]
        pos3, _ = compute_canvas_mrope_position_ids(
            ids,
            target_sizes,
            downsample_mode=mode,
            special=self.special_ids,
        )
        return MiniCPMV47Prompt(
            ids,
            images=proc_images,
            pos3=pos3,
            block_offsets=block_offsets,
            downsample_mode=mode,
        )

    def snapshot_points(self, tokens) -> list[int]:
        """Snapshot after leading system prompt blocks (>= 128 tokens) on text-only prompts."""
        if not getattr(tokens, "cacheable", True):
            return []
        toks = list(tokens)
        n = len(toks)
        if n < 136 or not self._sys_tokens:
            return []
        pos = 0
        sys_end = 0
        sys_len = len(self._sys_tokens)
        while pos < n and toks[pos] == self.im_start_id:
            role_start = pos + 1
            if toks[role_start : role_start + sys_len] != self._sys_tokens:
                break
            try:
                end_idx = toks.index(self.im_end_id, role_start + sys_len)
            except ValueError:
                return []
            cut = end_idx + 1
            if cut < n and toks[cut] != self.im_start_id:
                cut += 1
            sys_end = cut
            pos = cut
        if 128 <= sys_end < n and self.im_start_id in toks[sys_end:]:
            return [sys_end]
        return []

    async def new_session(self) -> "MiniCPMV47Session":
        return MiniCPMV47Session(self)

    async def close(self) -> None:
        try:
            if hasattr(self, "tokenizer") and self.tokenizer is not None:
                self.tokenizer.close()
        finally:
            try:
                self.volume.close()
            finally:
                executor = getattr(self, "_executor", None)
                if executor is not None:
                    executor.shutdown(wait=True)
                    self._executor = None


class MiniCPMV47Session(SlotSession):
    """SigLIP image runs and MiniCPM tokenizer on the shared slot pipeline."""

    family = "MiniCPM-V-4.7"
    snapshot_type = MiniCPMV47Snapshot

    def _append_sync(self, tokens) -> None:
        if isinstance(tokens, MiniCPMV47Prompt) and tokens.images:
            mode_int = 16 if tokens.downsample_mode == "16x" else 4
            all_blocks = [blk for im in tokens.images for blk in im.blocks]
            embed_chunks: list[np.ndarray] = []
            img_row_idx = np.full(len(tokens), -1, dtype=np.int32)
            row_cursor = 0
            for (off, cnt), blk in zip(tokens.block_offsets, all_blocks):
                emb = self.volume.vit_forward(
                    mode=mode_int,
                    pixel_values=blk.pixel_values,
                    pos_ids=blk.pos_ids,
                    reorder_index=blk.reorder_index,
                    window_index=blk.window_index if mode_int == 16 else None,
                )
                embed_chunks.append(emb)
                img_row_idx[off : off + cnt] = np.arange(row_cursor, row_cursor + cnt, dtype=np.int32)
                row_cursor += cnt
            image_embeds = np.ascontiguousarray(np.concatenate(embed_chunks, axis=0), dtype=np.float32)
            pos3 = tokens.pos3
            if pos3 is not None and self._slot_len > 0:
                cur_max_pos = self.volume.slot_max_pos(self._slot_id)
                if cur_max_pos >= 0:
                    pos3 = pos3 + np.int32(cur_max_pos + 1)
            self.next_id = self.volume.append_slot(
                self._slot_id,
                tokens,
                pos3=pos3,
                img_row_idx=img_row_idx,
                image_embeds=image_embeds,
            )
        else:
            self.next_id = self.volume.append_slot(self._slot_id, tokens)
        self.consumed_tokens.extend(tokens)
        self._slot_len += len(tokens)

    @property
    def prefetch_solo_only(self):
        return self.owner.supports_batch

    def decode_bytes(self, tokens: Sequence[int]) -> bytes:
        filtered = [int(t) for t in tokens if t not in self.owner.stops]
        if not filtered:
            return b""
        return self.owner.tokenizer.decode_bytes(filtered, skip_special=True)

    def decode(self, tokens: Sequence[int]) -> str:
        return self.decode_bytes(tokens).decode("utf-8", errors="replace")
