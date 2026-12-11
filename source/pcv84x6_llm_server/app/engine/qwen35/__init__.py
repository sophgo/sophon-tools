"""Qwen3.5 Dense (9B / 4B) 128K 4-core static fused engine package."""
from .backend import Qwen35Backend
from .layout import (
    external_weight_files,
    fused4_networks,
    qwen35_external_memory_plan,
    volume_manifest,
)

__all__ = [
    "Qwen35Backend",
    "external_weight_files",
    "fused4_networks",
    "qwen35_external_memory_plan",
    "volume_manifest",
]
