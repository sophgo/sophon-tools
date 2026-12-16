"""Manifest discovery, network inventory, and memory planning for Qwen3.6 MoE fused4 volumes."""
from __future__ import annotations

from pathlib import Path

from ..external_tables import embed_mode, embed_plan, external_weight_files as external_weight_files

from ..volumes import fused_manifest, static_batches


def effective_embed_mem_mode(manifest: dict, model_dir: Path, avail_host_bytes: int | None = None) -> str:
    return embed_mode(manifest, model_dir, "CV_Q36M_EMBED_MEM", avail_host_bytes)


def qwen36_external_memory_plan(model_path: str | Path, avail_host_bytes: int | None = None) -> dict | None:
    return embed_plan(model_path, volume_manifest, "CV_Q36M_EMBED_MEM", avail_host_bytes)


def volume_manifest(model: str | Path) -> dict | None:
    return fused_manifest(model, "qwen36-moe-fused4", "qwen3_5_moe", "Qwen3.6")


def decode_batches(manifest: dict) -> tuple[int, ...]:
    """Static widths in a legacy, four-lane or extended Qwen3.6 volume."""
    return static_batches(manifest, "Invalid Qwen3.6 decode_batches", sparse=True)


def fused4_networks(config: dict, manifest: dict) -> set[str]:
    """Return the exact set of expected networks in a Qwen3.6 MoE fused4 BModel."""
    tc = config.get("text_config", config)
    num_layers = len(tc["layer_types"])
    stages = num_layers // 4
    names = {
        "qwen36_shift_head",
        "qwen36_shift_tail",
        "qwen36_lm_head",
        "qwen36_pf_gdn",
        "qwen36_pf_res_add",
        "qwen36_pf_fa",
        "qwen36_pf_expert_mlp",
        "qwen36_pf_expert_mlp_2x",
        "qwen36_pf_expert_mlp_4x",
        "qwen36_pf_row_gather",
    }
    for width in (8, 12):
        key = f"expert_mlp_{width}x_lens"
        if key in manifest:
            sizes = manifest[key]
            regular = list(range(16, 257, 16))
            if (sizes not in (regular, [1, 2, 4, 8, 12] + regular)
                    or not all(type(n) is int for n in sizes)):
                raise ValueError(f"Invalid Qwen3.6 {key}")
            names.add(f"qwen36_pf_expert_mlp_{width}x")
    if manifest.get("fa_causal_configs"):
        names.add("qwen36_pf_fa_causal")
    for s in range(stages - 1):
        names.add(f"qwen36_shift_stage_{s}")
    for lid in range(num_layers):
        names.add(f"qwen36_pf_L{lid}_pre")
        names.add(f"qwen36_pf_L{lid}_mid")
    if manifest.get("has_vit"):
        names.add("vit")
    widths = decode_batches(manifest)
    if "kv_page_rows" in manifest:
        pages = manifest["kv_page_rows"]
        windows = [64, 256, 1280, 2304, 4352, 8448, 12544, 16640, 24832,
                   33024, 49408, 65792, 98560, 131072]
        if (type(pages) is not int or pages != 4096 or not widths
                or manifest.get("windows") != windows
                or not all(type(w) is int for w in manifest["windows"])):
            raise ValueError("Invalid Qwen3.6 KV page layout")
        names.update(("qwen36_kv_pack", "qwen36_kv_unpack"))
    if widths:
        names.add("qwen36_cb_fa")
        groups = manifest.get("cb_fa_batches", [])
        if (groups not in ([], [2, 3, 4], list(range(2, 9)))
                or not all(type(g) is int and g in widths for g in groups)):
            raise ValueError("Invalid Qwen3.6 cb_fa_batches")
        names.update(f"qwen36_cb_fa_b{g}" for g in groups)
        segments = manifest.get("cb_segment_batches", [])
        if (segments not in ([], [2, 3, 4], list(range(2, 9))) or
                not all(type(g) is int and g in widths for g in segments)):
            raise ValueError("Invalid Qwen3.6 cb_segment_batches")
        names.update(f"qwen36_cb_segment_{s}_b{g}" for g in segments for s in range(stages))
        for batch in widths:
            names.add(f"qwen36_lm_head_b{batch}")
            for lid in range(num_layers):
                for kind in (("pre", "post") if lid % 4 == 3 else ("gdn",)):
                    names.add(f"qwen36_cb_{kind}_{lid:02d}_b{batch}")
    return names
