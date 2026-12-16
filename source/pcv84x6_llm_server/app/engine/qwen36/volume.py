"""Qwen3.6 graph contract for the common shifted Qwen runtime."""
from ..fused_volume import QwenVolume
from . import layout


class Qwen36MoeFused4Volume(QwenVolume):
    prefix = "cv_q36m_"
    label = "Qwen3.6"
    layout = layout
    memory_plan = staticmethod(layout.qwen36_external_memory_plan)
    batch_logits = False
