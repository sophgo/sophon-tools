"""Manifest detection, network inventory, and Host-RAM accounting for MiniCPM-V-4.7-35B-A3B."""
from __future__ import annotations

import json
from pathlib import Path


def _safe_rel_filename(name) -> str:
    if not isinstance(name, str) or not name or "/" in name or "\\" in name or name in (".", ".."):
        raise ValueError(f"Invalid MiniCPM-V-4.7 external weight filename: {name!r}")
    return name


def external_weight_files(manifest: dict, model_dir: Path) -> list[Path]:
    """Return paths of external CPU weight files declared by a MiniCPM-V-4.7 manifest."""
    out: list[Path] = []
    fn = manifest.get("embed_file")
    if fn:
        out.append(Path(model_dir) / _safe_rel_filename(fn))
    return out


def volume_manifest(model: str | Path) -> dict | None:
    """Recognise a compiled 4-core static fused MiniCPM-V-4.7 volume."""
    model = Path(model)
    file = model.parent / "model-manifest.json"
    if not file.is_file():
        return None
    try:
        manifest = json.loads(file.read_text())
    except (OSError, ValueError):
        return None
    if not isinstance(manifest, dict):
        return None
    if manifest.get("indexer") != "minicpmv47-fused4" or manifest.get("model") != model.name:
        return None
    cfg_path = file.parent / "config/config.json"
    if not cfg_path.is_file():
        return None
    try:
        config = json.loads(cfg_path.read_text())
    except (OSError, ValueError):
        return None
    if not isinstance(config, dict) or config.get("model_type") != "minicpmv4_7":
        return None
    for key in ("capacity", "network_count", "vocab_size"):
        if type(manifest.get(key)) is not int or manifest[key] <= 0:
            raise ValueError(f"Invalid MiniCPM-V-4.7 manifest field {key!r}")
    if manifest.get("embed_file") is not None:
        _safe_rel_filename(manifest["embed_file"])
    return manifest


def minicpmv47_external_memory_plan(model_path: str | Path) -> dict | None:
    """Summarize Host RAM vs extra ION footprint for MiniCPM-V-4.7 external weights (embed_w8.bin)."""
    model = Path(model_path)
    try:
        manifest = volume_manifest(model)
    except (OSError, ValueError):
        return None
    if not manifest:
        return None
    files = external_weight_files(manifest, model.parent)
    ext_bytes = sum(p.stat().st_size for p in files if p.is_file())
    return {
        "files": [p.name for p in files],
        "host_bytes": ext_bytes,
        "ion_extra_bytes": 0,
    }


def expected_networks(config: dict, manifest: dict | None = None) -> set[str]:
    """Expected compiled network names inside the combined MiniCPM-V-4.7 4-core BModel."""
    text = config["text_config"]
    num_layers = len(text["layer_types"])
    num_stages = num_layers // 4
    names: set[str] = {
        "minicpmv47_shift_head",
        "minicpmv47_shift_tail",
        "minicpmv47_lm_head",
    }
    names.update(f"minicpmv47_shift_stage_{s}" for s in range(num_stages - 1))

    if manifest is None or manifest.get("batched_prefill", True):
        names.update({
            "minicpmv47_pf_gdn",
            "minicpmv47_pf_res_add",
            "minicpmv47_pf_fa",
            "minicpmv47_pf_expert_mlp",
            "minicpmv47_pf_expert_mlp_2x",
            "minicpmv47_pf_expert_mlp_4x",
            "minicpmv47_pf_row_gather",
        })
        for lid in range(num_layers):
            names.add(f"minicpmv47_pf_L{lid}_pre")
            names.add(f"minicpmv47_pf_L{lid}_mid")

    modes = (manifest or {}).get("vit_modes") or ["16x", "4x"]
    for m in modes:
        names.add(f"minicpmv47_vit_{m}")
    if (manifest or {}).get("decode_batches"):
        if manifest["decode_batches"] != [2, 4]:
            raise ValueError("Unsupported MiniCPM decode batches")
        names.add("minicpmv47_cb_fa")
        for b in (2, 4):
            names.add(f"minicpmv47_cb_lm_b{b}")
            for lid in range(num_layers):
                names.add(f"minicpmv47_cb_L{lid}_b{b}")
                if lid % 4 == 3:
                    names.add(f"minicpmv47_cb_L{lid}_pre_b{b}")
    return names
