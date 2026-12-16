"""Manifest discovery, network inventory, and memory planning for Qwen3.5 fused4 volumes."""
from __future__ import annotations

from pathlib import Path

from ..external_tables import embed_mode, embed_plan, external_weight_files as external_weight_files

from ..volumes import fused_manifest, static_batches


def effective_embed_mem_mode(manifest: dict, model_dir: Path, avail_host_bytes: int | None = None) -> str:
    return embed_mode(manifest, model_dir, "CV_Q35F_EMBED_MEM", avail_host_bytes)


def qwen35_external_memory_plan(model_path: str | Path, avail_host_bytes: int | None = None) -> dict | None:
    return embed_plan(model_path, volume_manifest, "CV_Q35F_EMBED_MEM", avail_host_bytes)


def volume_manifest(model: str | Path) -> dict | None:
    return fused_manifest(model, "qwen35-dense-fused4", "qwen3_5", "Qwen3.5")


def decode_batches(manifest: dict) -> tuple[int, ...]:
    """Static decode batch widths in a legacy (B=2,4) or extended (B=2..8) Qwen3.5 volume."""
    return static_batches(manifest, "Invalid Qwen3.5 decode_batches")


def fused4_networks(config: dict, manifest: dict) -> set[str]:
    """Return the exact set of expected networks in a Qwen3.5 fused4 BModel."""
    tc = config.get("text_config", config)
    num_layers = len(tc["layer_types"])
    stages = num_layers // 4
    names = {
        "qwen35_shift_head",
        "qwen35_shift_tail",
        "qwen35_lm_head",
        "qwen35_pf_gdn",
        "qwen35_pf_fa",
    }
    if manifest.get("fa_causal_configs"):
        names.add("qwen35_pf_fa_causal")
    for s in range(stages - 1):
        names.add(f"qwen35_shift_stage_{s}")
    for lid in range(num_layers):
        names.add(f"qwen35_pf_L{lid}_pre")
        names.add(f"qwen35_pf_L{lid}_post")
    if manifest.get("has_vit"):
        names.add("vit")
    widths = decode_batches(manifest)
    if "kv_page_rows" in manifest:
        pages = manifest["kv_page_rows"]
        windows = [
            64, 256, 512, 1024, 2304, 4352, 8448, 12544, 16640, 24832, 33024,
            49408, 65792, 98560, 131072,
        ]
        if (type(pages) is not int or pages != 2048
                or manifest.get("windows") != windows
                or not all(type(w) is int for w in manifest["windows"])):
            raise ValueError("Invalid Qwen3.5 KV page layout")
        names.update(("qwen35_kv_pack", "qwen35_kv_unpack"))
    if widths:
        names.add("qwen35_cb_fa")
        groups = manifest.get("cb_fa_batches", [])
        if (groups not in ([], [2, 3, 4], list(range(2, 9)))
                or not all(type(g) is int and g in widths for g in groups)):
            raise ValueError("Invalid Qwen3.5 cb_fa_batches")
        names.update(f"qwen35_cb_fa_b{g}" for g in groups)
        segments = manifest.get("cb_segment_batches", [])
        if (segments not in ([], [2, 3, 4], list(range(2, 9)))
                or not all(type(g) is int and g in widths for g in segments)):
            raise ValueError("Invalid Qwen3.5 cb_segment_batches")
        if segments:
            for batch in segments:
                names.add(f"qwen35_cb_lm_b{batch}")
                names.add(f"qwen35_cb_{stages}_b{batch}")
                names.update(f"qwen35_cb_segment_{s}_b{batch}" for s in range(stages))
                if batch > 4:
                    names.update(f"qwen35_cb_pre_{s}_b{batch}" for s in range(stages))
        else:
            for batch in widths:
                names.add(f"qwen35_cb_lm_b{batch}")
                names.update(f"qwen35_cb_{s}_b{batch}" for s in range(stages + 1))
    return names
