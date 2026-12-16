"""Qwen3.8 manifest discovery. The dense trunk shares the Qwen3_5 graph ABI."""
from __future__ import annotations

import json
from pathlib import Path

from ..cores import model_cores
from ..external_tables import embed_plan, safe_filename, table_path
from ..qwen35.layout import fused4_networks as dense_networks
from ..volumes import read_manifest

_WINDOWS_128K = [
    64, 256, 1024, 2304, 4352, 8448, 12544, 16640,
    24832, 33024, 49408, 65792, 98560, 131072,
]


def external_weight_files(manifest: dict, model_dir: Path) -> list[Path]:
    return [table_path(manifest, model_dir), model_dir / "mtp_norm.bin"]


def qwen38_external_memory_plan(model_path: str | Path, avail_host_bytes: int | None = None) -> dict | None:
    return embed_plan(model_path, volume_manifest, "CV_Q38F_EMBED_MEM", avail_host_bytes)


def decode_batches(manifest: dict) -> tuple[int, ...]:
    """Return validated static CB decode batch widths in a Qwen3.8 volume."""
    widths = manifest.get("decode_batches")
    if widths is None:
        return ()
    if (
        not isinstance(widths, list)
        or not all(type(w) is int and 2 <= w <= 8 for w in widths)
        or widths != sorted(set(widths))
    ):
        raise ValueError("Invalid Qwen3.8 decode_batches")
    if widths and widths not in ([2, 4], [2, 3, 4], list(range(2, 9))) and not (2 in widths and 4 in widths):
        raise ValueError("Invalid Qwen3.8 decode_batches")
    return tuple(widths)


def fused4_networks(config: dict, manifest: dict) -> set[str]:
    base_manifest = dict(manifest)
    widths = decode_batches(manifest)
    # qwen35.layout validates Qwen3.5-specific 15-window KV pages and CB fields;
    # strip them here and validate Qwen3.8's own 14-window KV pages and CB schema below.
    for key in ("decode_batches", "kv_page_rows", "cb_fa_batches", "cb_segment_batches"):
        base_manifest.pop(key, None)
    names = dense_networks(config, base_manifest)
    names = {name.replace("qwen35_cb_", "qwen38_cb_") for name in names}
    names.update({"qwen38_mtp_pre", "qwen38_mtp_post", "qwen38_verify_rec"})

    tc = config.get("text_config", config)
    stages = len(tc["layer_types"]) // 4
    if widths:
        names.add("qwen38_cb_fa")
        for b in widths:
            names.add(f"qwen38_cb_lm_b{b}")
            for s in range(stages + 1):
                names.add(f"qwen38_cb_{s}_b{b}")

    fa_groups = manifest.get("cb_fa_batches", [])
    if (
        not isinstance(fa_groups, list)
        or not all(type(g) is int and g in widths for g in fa_groups)
        or fa_groups != sorted(set(fa_groups))
    ):
        raise ValueError("Invalid Qwen3.8 cb_fa_batches")
    names.update(f"qwen38_cb_fa_b{g}" for g in fa_groups)

    vr_batches = manifest.get("verify_rec_batches", [])
    if (
        not isinstance(vr_batches, list)
        or not all(type(g) is int and 2 <= g <= 4 for g in vr_batches)
        or vr_batches != sorted(set(vr_batches))
    ):
        raise ValueError("Invalid Qwen3.8 verify_rec_batches")
    names.update(f"qwen38_verify_rec_b{g}" for g in vr_batches)

    if "kv_page_rows" in manifest:
        pages = manifest["kv_page_rows"]
        if (
            type(pages) is not int
            or pages != 2048
            or manifest.get("windows") != _WINDOWS_128K
            or not all(type(w) is int for w in manifest["windows"])
        ):
            raise ValueError("Invalid Qwen3.8 KV page layout")
        names.update(("qwen38_kv_pack", "qwen38_kv_unpack"))

    return names


def volume_manifest(model: str | Path) -> dict | None:
    model = Path(model)
    m = read_manifest(model)
    if not m or m.get("indexer") != "qwen38-dense-fused4":
        return None
    model_cores(m)
    cfg = json.loads((model.parent / 'config' / 'config.json').read_text())
    tc = cfg.get('text_config', {})
    decode_batches(m)
    if (cfg.get('model_type') != 'qwen3_5' or tc.get('hidden_size') != 5120
            or tc.get('num_key_value_heads') != 4 or tc.get('num_hidden_layers') != 64
            or tc.get('layer_types') != (['linear_attention'] * 3 + ['full_attention']) * 16
            or m.get('hidden_size') != 5120 or m.get('num_layers') != 64
            or m.get('mtp_seed_norm', 'mtp_norm.bin') != 'mtp_norm.bin'
            or type(m.get('capacity')) is not int or not 0 < m['capacity'] <= 131072
            or m.get('network_count') != len(fused4_networks(cfg, m))):
        raise ValueError('Incompatible Qwen3.8-27B manifest')
    if m.get("embed_file") is not None:
        safe_filename(m["embed_file"])
    return m
