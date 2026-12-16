"""Static Qwen3.8 chat with model-specific KV admission."""
from __future__ import annotations

import os
import time
from collections import deque

from ..fused_session import run_native
from ..qwen_backend import QwenBackend, QwenSession
from .fused4_volume import Qwen38Fused4Volume
from .layout import fused4_networks, volume_manifest


class Qwen38Session(QwenSession):
    """Expose one token at a time even when MTP commits several target rows."""

    family = "Qwen3.8"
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
            predictions = await run_native(self.volume.speculate, self._slot_id, self.pending, k,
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


class Qwen38Backend(QwenBackend):
    family = "Qwen3.8"
    model_name = "Qwen3.8"
    read_manifest = staticmethod(volume_manifest)
    expected_networks = staticmethod(fused4_networks)
    volume_type = Qwen38Fused4Volume
    session_type = Qwen38Session
    batch_env = "CV84X6_Q38_BATCH"

    def __init__(self, model_path: str, model_id: str, tokenizer_path: str | None = None,
                 lib_path: str | None = None, dev_id: int = 0, *, core_list=None) -> None:
        self.mtp_k = int(os.getenv("CV84X6_Q38_MTP", "2"))
        if not 0 <= self.mtp_k <= 3:
            raise ValueError("CV84X6_Q38_MTP must be 0..3")
        super().__init__(model_path, model_id, tokenizer_path, lib_path, dev_id, core_list=core_list)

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
