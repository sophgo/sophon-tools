"""Native 4-core static fused MiniCPM-V-4.7-35B-A3B multimodal backend."""
from .layout import (
    expected_networks,
    external_weight_files,
    minicpmv47_external_memory_plan,
    volume_manifest,
)

__all__ = [
    "expected_networks",
    "external_weight_files",
    "minicpmv47_external_memory_plan",
    "volume_manifest",
]
