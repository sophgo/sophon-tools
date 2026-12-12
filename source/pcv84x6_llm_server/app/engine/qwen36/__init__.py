"""Qwen3.6-35B-A3B 128K 4-core static fused MoE + Vision backend."""

from .backend import Qwen36MoeBackend, Qwen36MoeChatSession, Qwen36MoeSnapshot
from .layout import (
    external_weight_files,
    fused4_networks,
    qwen36_external_memory_plan,
    volume_manifest,
)
from .volume import Qwen36MoeFused4Volume

__all__ = [
    "Qwen36MoeBackend",
    "Qwen36MoeChatSession",
    "Qwen36MoeFused4Volume",
    "Qwen36MoeSnapshot",
    "external_weight_files",
    "fused4_networks",
    "qwen36_external_memory_plan",
    "volume_manifest",
]
