"""Reuse the dense prompt, image, snapshot and streaming interfaces."""
from __future__ import annotations

from concurrent.futures import ThreadPoolExecutor
import json
import os
import time
from collections import deque
from pathlib import Path

from ..native import _TokLib, _VisionProc
from ..prefix_cache import default_max_bytes
from ..qwen35.backend import Qwen35Backend as DenseBackend, _SharedLibAdapter
from ..qwen35.backend import Qwen35Fused4ChatSession, _run
from .fused4_volume import Qwen38Fused4Volume
from .layout import fused4_networks, volume_manifest


class Qwen38Backend(DenseBackend):
    """4-core static fused Qwen3.8 Dense (27B) backend with O10 multi-slot & Host-RAM Prefix Cache."""

    batch_env = "CV84X6_Q38_BATCH"
    serial_only = False
    supports_chunked_prefill = False
    supports_sampling = False
    cache_prompt_logits = True

    def __init__(self, model_path: str, model_id: str, tokenizer_path: str | None = None,
                 lib_path: str | None = None, dev_id: int = 0) -> None:
        self.mtp_k = int(os.getenv("CV84X6_Q38_MTP", "2"))
        if not 0 <= self.mtp_k <= 3:
            raise ValueError("CV84X6_Q38_MTP must be 0..3")
        model = Path(model_path)
        manifest = volume_manifest(model)
        if not manifest:
            raise ValueError(f"Expected a Qwen3.8 fused4 volume, got {model_path}")
        cfg_dir = model.parent / "config"
        self.config = json.loads((cfg_dir / "config.json").read_text())
        self.manifest = manifest
        self._model_id = model_id

        lib = lib_path or os.getenv("CV84X6_LLM_LIB") or str(
            Path(__file__).resolve().parents[3] / "lib/libcv84x6_llm.so"
        )
        self.volume = Qwen38Fused4Volume(model, lib, dev_id, self.config, manifest)
        try:
            want = fused4_networks(self.config, manifest)
            if want != self.volume.networks or len(want) != manifest["network_count"]:
                raise ValueError(
                    f"Qwen3.8 fused4 network inventory mismatch: got {len(self.volume.networks)}, "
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
        self._executor = ThreadPoolExecutor(max_workers=1, thread_name_prefix="qwen38-npu")

    def kv_peak_rows(self, tokens: int) -> int:
        # The verifier reserves four rows. Growth swaps one of 16 FA layers
        # at a time, so only one old layer coexists with the new window.
        previous = 0
        need = min(tokens + 3, self.context_length)
        for size in self.manifest["windows"]:
            if size >= need:
                return size + (previous + 15) // 16
            previous = size
        return need

    async def new_session(self):
        slot = await _run(self.volume.create_session, executor=self._executor)
        return Qwen38Session(self, slot_id=slot)


class Qwen38Session(Qwen35Fused4ChatSession):
    """Expose one token at a time even when MTP commits several target rows."""

    prefetch_solo_only = True

    def __init__(self, owner, *, slot_id):
        super().__init__(owner, slot_id=slot_id)
        self._verified = deque()
        self._draft = 0

    def start_prefetch_burst(self, *, max_steps, **kwargs):
        # Grant a single verification on the next step. A join can revoke
        # this grant before launch but cannot undo already committed rows.
        self._draft = min(self.owner.mtp_k, max_steps - 1) if not self._verified else 0
        return self._draft > 0

    def pause_prefetch(self):
        self._draft = 0

    @property
    def batch_ready(self):
        return not self._verified and super().batch_ready

    async def step_timed(self):
        k, self._draft = self._draft, 0
        if not self._verified:
            if k <= 0 or self.pending is None:
                return await super().step_timed()
            start = time.monotonic()
            predictions = await _run(self.volume.speculate, self._slot_id, self.pending, k,
                                     executor=self._executor)
            dt = (time.monotonic() - start) / len(predictions)
            self.consumed_tokens.extend([self.pending, *predictions[:-1]])
            self._slot_len += len(predictions)
            self.next_id = predictions[-1]
            self._verified.extend((token, dt) for token in predictions)
        self.pending, dt = self._verified.popleft()
        self._token_len += 1
        return self.pending, dt, False

    async def snapshot(self, token_len):
        if self._verified:
            raise ValueError("Cannot cache a partially emitted verification")
        return await super().snapshot(token_len)
