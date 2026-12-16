"""Qwen3.8 graph contract for the common shifted Qwen runtime."""
import ctypes as C

from ..fused_volume import QwenVolume
from . import layout


class Qwen38Fused4Volume(QwenVolume):
    prefix = "cv_q38f_"
    label = "Qwen3.8"
    layout = layout
    mtp = True

    def speculate(self, slot_id: int, seed: int, k: int) -> list[int]:
        """Return verified greedy predictions. Caller consumes seed + all but the last."""
        if k not in (1, 2, 3) or not 0 <= seed < self.vocab_size:
            raise ValueError("Invalid MTP seed or draft length")
        target = (C.c_int32 * 4)()
        with self._lock:
            self._select_locked(slot_id)
            n = self.api.speculate(self.handle, seed, k, target)
            if not 1 <= n <= k + 1:
                raise RuntimeError(f"MTP verification failed: {self._last_error()}")
            return list(target[:n])
