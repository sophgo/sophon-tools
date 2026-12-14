"""Qwen3.8 manifest discovery. The dense trunk shares the Qwen3_5 graph ABI."""
from __future__ import annotations

import json
from pathlib import Path

from ..external_tables import embed_plan, safe_filename, table_path
from ..qwen35.layout import fused4_networks as dense_networks


def external_weight_files(manifest: dict, model_dir: Path) -> list[Path]:
    return [table_path(manifest, model_dir), model_dir / "mtp_norm.bin"]


def qwen38_external_memory_plan(model_path: str | Path, avail_host_bytes: int | None = None) -> dict | None:
    return embed_plan(model_path, volume_manifest, "CV_Q38F_EMBED_MEM", avail_host_bytes)


def fused4_networks(config: dict, manifest: dict) -> set[str]:
    names = dense_networks(config, manifest)
    return {name.replace("qwen35_cb_", "qwen38_cb_") for name in names} | {
        'qwen38_mtp_pre', 'qwen38_mtp_post', 'qwen38_verify_rec'
    }


def volume_manifest(model: str | Path) -> dict | None:
    model = Path(model)
    try:
        m = json.loads((model.parent / 'model-manifest.json').read_text())
    except (ValueError, OSError):
        return None
    if not isinstance(m, dict) or m.get('indexer') != 'qwen38-dense-fused4' or m.get('model') != model.name:
        return None
    cfg = json.loads((model.parent / 'config' / 'config.json').read_text())
    tc = cfg.get('text_config', {})
    if (cfg.get('model_type') != 'qwen3_5' or tc.get('hidden_size') != 5120
            or tc.get('num_key_value_heads') != 4 or tc.get('num_hidden_layers') != 64
            or tc.get('layer_types') != (['linear_attention'] * 3 + ['full_attention']) * 16
            or m.get('hidden_size') != 5120 or m.get('num_layers') != 64
            or m.get('decode_batches', []) not in ([], [2, 4])
            or m.get('mtp_seed_norm', 'mtp_norm.bin') != 'mtp_norm.bin'
            or type(m.get('capacity')) is not int or not 0 < m['capacity'] <= 131072
            or m.get('network_count') != len(fused4_networks(cfg, m))):
        raise ValueError('Incompatible Qwen3.8-27B manifest')
    if m.get("embed_file") is not None:
        safe_filename(m["embed_file"])
    return m
