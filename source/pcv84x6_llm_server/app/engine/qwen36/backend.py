"""Static Qwen3.6 MoE chat with model-specific KV admission."""
from __future__ import annotations

from ..fused_session import SlotSnapshot
from ..qwen_backend import QwenBackend, QwenSession
from .volume import Qwen36MoeFused4Volume
from .layout import fused4_networks, volume_manifest


class Qwen36MoeSnapshot(SlotSnapshot):
    """Opaque Qwen3.6 prefix-cache entry."""


class Qwen36MoeChatSession(QwenSession):
    family = "Qwen3.6"
    snapshot_type = Qwen36MoeSnapshot


class Qwen36MoeBackend(QwenBackend):
    family = "Qwen3.6"
    model_name = "Qwen3.6 MoE"
    read_manifest = staticmethod(volume_manifest)
    expected_networks = staticmethod(fused4_networks)
    volume_type = Qwen36MoeFused4Volume
    session_type = Qwen36MoeChatSession
    batch_env = "CV84X6_Q36_BATCH"

    def kv_peak_rows(self, tokens: int) -> int:
        """During KV growth the old and replacement ION buffers coexist."""
        previous = min(2304, self.context_length)
        if tokens <= previous:
            return previous
        for size in self.manifest["windows"]:
            if size >= tokens:
                return previous + size
            previous = max(previous, size)
        raise ValueError("No KV window covers this request")
