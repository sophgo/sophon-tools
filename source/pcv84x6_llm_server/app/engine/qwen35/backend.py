"""Static Qwen3.5 chat with model-specific KV admission."""
from __future__ import annotations

from ..fused_session import SlotSnapshot
from ..qwen_backend import QwenBackend, QwenSession
from .fused4_volume import Qwen35Fused4Volume
from .layout import fused4_networks, volume_manifest


class Qwen35Snapshot(SlotSnapshot):
    """Opaque Qwen3.5 prefix-cache entry."""


class Qwen35Fused4ChatSession(QwenSession):
    family = "Qwen3.5"
    snapshot_type = Qwen35Snapshot


class Qwen35Backend(QwenBackend):
    family = "Qwen3.5"
    model_name = "Qwen3.5"
    read_manifest = staticmethod(volume_manifest)
    expected_networks = staticmethod(fused4_networks)
    volume_type = Qwen35Fused4Volume
    session_type = Qwen35Fused4ChatSession

    @property
    def max_decode_batch(self) -> int:
        return getattr(self.volume, "max_batch", 4) if self.supports_batch else 1

    def kv_peak_rows(self, tokens: int) -> int:
        """During KV growth the old and replacement ION buffers coexist."""
        previous = 0
        for size in getattr(self, "manifest", {}).get("windows", ()):
            if size >= tokens:
                return previous + size
            previous = size
        return tokens
