"""Qwen3.5 graph contract for the common shifted Qwen runtime."""
from ..fused_volume import QwenVolume
from . import layout


class Qwen35Fused4Volume(QwenVolume):
    prefix = "cv_q35f_"
    label = "Qwen3.5"
    layout = layout
    memory_plan = staticmethod(layout.qwen35_external_memory_plan)
    legacy_batch = True
