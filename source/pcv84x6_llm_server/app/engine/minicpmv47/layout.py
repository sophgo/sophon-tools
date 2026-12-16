"""Manifest detection, network inventory, and Host-RAM accounting for MiniCPM-V-4.7-35B-A3B."""
from __future__ import annotations

from pathlib import Path

from ..external_tables import embed_plan, external_weight_files as external_weight_files

from ..volumes import fused_manifest, static_batches


def volume_manifest(model: str | Path) -> dict | None:
    return fused_manifest(model, "minicpmv47-fused4", "minicpmv4_7", "MiniCPM-V-4.7",
                          dimensions=("vocab_size",))


def minicpmv47_external_memory_plan(model_path: str | Path, avail_host_bytes: int | None = None) -> dict | None:
    return embed_plan(model_path, volume_manifest, "CV_MC47_EMBED_MEM", avail_host_bytes)


def decode_batches(manifest: dict) -> tuple[int, ...]:
    """Static decode widths supported by a legacy or upgraded MiniCPM-V-4.7 volume."""
    return static_batches(manifest, "Unsupported MiniCPM decode batches", sparse=True)


def expected_networks(config: dict, manifest: dict | None = None) -> set[str]:
    """Expected compiled network names inside the combined MiniCPM-V-4.7 BModel."""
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
        if manifest:
            for width in (8, 12):
                key = f"expert_mlp_{width}x_lens"
                if key in manifest:
                    sizes = manifest[key]
                    regular = list(range(16, 257, 16))
                    if (sizes not in (regular, [1, 2, 4, 8, 12] + regular)
                            or not all(type(n) is int for n in sizes)):
                        raise ValueError(f"Invalid MiniCPM-V-4.7 {key}")
                    names.add(f"minicpmv47_pf_expert_mlp_{width}x")
            if manifest.get("fa_causal_configs"):
                names.add("minicpmv47_pf_fa_causal")
        for lid in range(num_layers):
            names.add(f"minicpmv47_pf_L{lid}_pre")
            names.add(f"minicpmv47_pf_L{lid}_mid")

    modes = (manifest or {}).get("vit_modes") or ["16x", "4x"]
    for m in modes:
        names.add(f"minicpmv47_vit_{m}")
    widths = decode_batches(manifest) if manifest else ()
    if widths:
        names.add("minicpmv47_cb_fa")
        groups = manifest.get("cb_fa_batches", [])
        if (groups not in ([], [2, 3, 4], list(range(2, 9)))
                or not all(type(g) is int and g in widths for g in groups)):
            raise ValueError("Invalid MiniCPM-V-4.7 cb_fa_batches")
        names.update(f"minicpmv47_cb_fa_b{g}" for g in groups)
        segments = manifest.get("cb_segment_batches", [])
        if (segments not in ([], [2, 3, 4], list(range(2, 9)))
                or not all(type(g) is int and g in widths for g in segments)):
            raise ValueError("Invalid MiniCPM-V-4.7 cb_segment_batches")
        seg_set = set(segments)
        names.update(f"minicpmv47_cb_segment_{s}_b{g}" for g in segments for s in range(num_stages))
        for b in widths:
            names.add(f"minicpmv47_cb_lm_b{b}")
            if b in (2, 4) or b not in seg_set:
                for lid in range(num_layers):
                    names.add(f"minicpmv47_cb_L{lid}_b{b}")
                    if lid % 4 == 3:
                        names.add(f"minicpmv47_cb_L{lid}_pre_b{b}")
            else:
                names.add(f"minicpmv47_cb_L{num_layers - 1}_b{b}")
                if b > 4:
                    for s in range(num_stages):
                        names.add(f"minicpmv47_cb_L{4 * s + 3}_pre_b{b}")
    return names
