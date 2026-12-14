"""Manifest discovery, network inventory, and memory planning for Qwen3.5 fused4 volumes."""
from __future__ import annotations

import json
from pathlib import Path

from ..external_tables import embed_mode, embed_plan, external_weight_files as external_weight_files, safe_filename


def effective_embed_mem_mode(manifest: dict, model_dir: Path, avail_host_bytes: int | None = None) -> str:
    return embed_mode(manifest, model_dir, "CV_Q35F_EMBED_MEM", avail_host_bytes)


def qwen35_external_memory_plan(model_path: str | Path, avail_host_bytes: int | None = None) -> dict | None:
    return embed_plan(model_path, volume_manifest, "CV_Q35F_EMBED_MEM", avail_host_bytes)


def volume_manifest(model: str | Path) -> dict | None:
    """Recognise a compiled Qwen3.5 Dense 4-core static fused volume.

    Returns None cleanly for legacy dynamic Qwen3.5 BModels (no model-manifest.json)
    and for Qwen4 volumes (`indexer != "qwen35-dense-fused4"`).
    """
    model = Path(model)
    manifest_file = model.parent / "model-manifest.json"
    if not manifest_file.is_file():
        return None
    try:
        manifest = json.loads(manifest_file.read_text())
    except (OSError, ValueError):
        return None
    if not isinstance(manifest, dict):
        return None
    if manifest.get("indexer") != "qwen35-dense-fused4" or manifest.get("model") != model.name:
        return None
    cfg_file = model.parent / "config/config.json"
    if not cfg_file.is_file():
        return None
    try:
        config = json.loads(cfg_file.read_text())
    except (OSError, ValueError):
        return None
    if not isinstance(config, dict) or config.get("model_type") != "qwen3_5":
        return None
    for key in ("capacity", "network_count", "hidden_size", "num_layers"):
        if type(manifest.get(key)) is not int or manifest[key] <= 0:
            raise ValueError(f"Invalid Qwen3.5 manifest field {key!r}")
    if manifest.get("embed_file") is not None:
        safe_filename(manifest["embed_file"])
    return manifest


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
    if manifest.get("decode_batches") == [2, 4]:
        names.add("qwen35_cb_fa")
        for batch in (2, 4):
            names.add(f"qwen35_cb_lm_b{batch}")
            names.update(f"qwen35_cb_{s}_b{batch}" for s in range(stages + 1))
    return names
