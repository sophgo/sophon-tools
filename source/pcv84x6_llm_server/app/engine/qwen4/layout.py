import json
import os
from pathlib import Path

from ..cores import model_cores
from ..external_tables import mem_available_bytes, safe_filename, table_path
from ..volumes import read_manifest

# Keep admission in sync with the direct reader in qwen4_fast_engine.cpp.
_DEFAULT_PLE_CACHE_MB = 256


def external_weight_files(manifest: dict, model_dir: Path) -> list[Path]:
    return [
        table_path(manifest, model_dir, kind) for kind in ("ple", "embed")
        if manifest.get(f"{kind}_file") is not None
        or manifest.get(f"{kind}_layout") in ("cpu_w4", "cpu_w8", "cpu_bf16")
    ]


def effective_ple_mem_mode(manifest: dict, model_dir: Path, avail_host_bytes: int | None = None) -> str:
    """Resolve effective placement ('host'|'ion'|'emmc_mmap'|'emmc_direct'|'tpu') for Qwen4 external weights."""
    if manifest.get("ple_layout") not in ("cpu_w4", "cpu_bf16"):
        return "tpu"
    ple = table_path(manifest, model_dir, "ple")
    w4 = ple.name == "ple_w4.bin" and (manifest.get("ple_layout") == "cpu_w4" or ple.is_file())
    default = "emmc_direct" if w4 else "emmc_mmap"
    raw = (os.environ.get("CV_Q4F_PLE_MEM") or default).strip().lower()
    if raw in ("host", "ion", "emmc_mmap", "emmc_direct"):
        return raw
    if raw == "auto":
        ext_bytes = sum(p.stat().st_size for p in external_weight_files(manifest, model_dir) if p.is_file())
        avail = mem_available_bytes() if avail_host_bytes is None else avail_host_bytes
        if avail is not None and avail >= ext_bytes + (4 << 30):
            return "host"
        return "ion"
    raise ValueError(
        f"Unsupported CV_Q4F_PLE_MEM mode: {raw!r} (expected host|ion|auto|emmc_mmap|emmc_direct)"
    )


def qwen4_external_memory_plan(model_path: str | Path, avail_host_bytes: int | None = None) -> dict | None:
    """Summarize expected Host RAM vs extra ION footprint for a Qwen4 CPU-PLE volume."""
    model = Path(model_path)
    try:
        manifest = volume_manifest(model)
    except (OSError, ValueError):
        return None
    if not manifest or manifest.get("ple_layout") not in ("cpu_w4", "cpu_bf16"):
        return None
    files = external_weight_files(manifest, model.parent)
    ext_bytes = sum(p.stat().st_size for p in files if p.is_file())
    mode = effective_ple_mem_mode(manifest, model.parent, avail_host_bytes=avail_host_bytes)
    if mode == "host":
        host_bytes = ext_bytes
        ion_extra_bytes = 0
    elif mode == "ion":
        host_bytes = 0
        ion_extra_bytes = ext_bytes
    else:
        # Keep the legacy W8 reserve. BF16 uses reclaimable page cache.
        embed = table_path(manifest, model.parent)
        embed_bytes = embed.stat().st_size if embed.name == "embed_w8.bin" and embed.is_file() else 0
        cache_mb = 0
        if mode == "emmc_direct":
            try:
                cache_mb = max(0, int(os.environ.get("CV_Q4F_PLE_CACHE_MB") or _DEFAULT_PLE_CACHE_MB))
            except ValueError:
                cache_mb = _DEFAULT_PLE_CACHE_MB
        budget = cache_mb << 20
        host_bytes = embed_bytes + budget
        ion_extra_bytes = 0
        if budget and os.environ.get("CV_Q4F_PLE_CACHE_VPP") == "1":
            if cache_mb > 2048:
                raise ValueError("VPP PLE cache supports at most 2048 MiB")
            # PleRowCache uses 36 host bytes per 8-way set. Mirror the
            # single VPP payload reservation before partition rounding.
            data = 8 * (66 if manifest.get("ple_layout") == "cpu_w4" else 256)
            payload = budget // (36 + data) * data
            host_bytes -= payload
            ion_extra_bytes = (payload + 4095) & ~4095
    return {
        "mode": mode,
        "files": [p.name for p in files],
        "total_ext_bytes": ext_bytes,
        "host_bytes": host_bytes,
        "ion_extra_bytes": ion_extra_bytes,
    }


def volume_manifest(model):
    """Recognise the compiler volume independently of the user-facing model alias."""
    model = Path(model)
    manifest = read_manifest(model)
    if not manifest or manifest.get("indexer") not in ("cpu-fp32-stable", "tpu-qsa", "tpu-qsa-fused4"):
        return None
    model_cores(manifest)
    config = json.loads((model.parent / "config/config.json").read_text())
    if not isinstance(config, dict) or config.get("model_type") != "qwen4_moe":
        return None
    positive = ("capacity", "tile", "logits_slab", "network_count")
    if any(type(manifest.get(key)) is not int or manifest[key] <= 0 for key in positive):
        raise ValueError("Invalid Qwen4 capacity or network layout")
    grid = manifest.get("grid")
    if not isinstance(grid, list) or len(grid) != 2 or any(type(n) is not int or n < 1 for n in grid):
        raise ValueError("Invalid Qwen4 vision grid")
    for key in ("ple_file", "embed_file"):
        if manifest.get(key) is not None:
            safe_filename(manifest[key])
    return manifest


def expected_networks(config, tile, slab):
    text = config['text_config']
    names = {'qwen4_vision_stem', 'qwen4_vision_merger', 'qwen4_output_mix'}
    for layer, kind in enumerate(text['layer_types']):
        for rows in {1, tile}:
            names.add(f'qwen4_dense_{layer}_{rows}')
            names.add(f'qwen4_experts_{layer}_{rows}')
        if kind == 'full_attention':
            for part in ('project', 'project_decode', 'attend'):
                names.add(f'qsa_{part}_{layer}')
            if tile > 1:
                names.add(f'qsa_attend_prefill_{layer}')
    names.update(f'qwen4_vision_{i}' for i in range(config['vision_config']['depth']))
    names.update(f'qwen4_logits_{i}' for i in range(0, text['vocab_size'], slab))
    return names


def tpu_networks(config, slab, fused_layers=(), prefill_layers=(), prefill_rows=0):
    text = config["text_config"]
    if (len(set(fused_layers)) != len(fused_layers) or
            any(type(i) is not int or i < 1 or i >= len(text["layer_types"]) for i in fused_layers)):
        raise ValueError("Invalid Qwen4 fused layer inventory")
    names = {"qwen4_dense_0_8", "token_embedding", "ple_ids", "qsa_select", "qwen4_route", "qwen4_merge",
             "text_positions", "vision_positions", "attention_residual", "pick_token",
             "vision_normalize", "qwen4_output_mix", "qwen4_vision_stem", "qwen4_vision_merger"}
    names.update(f"ple_head_{i:02d}" for i in range(16))
    for i, kind in enumerate(text["layer_types"]):
        if i in fused_layers:
            names.add(f"qwen4_layer_{i}")
        else:
            names.update((f"qwen4_dense_{i}_1", f"qwen4_experts_{i}_1"))
        if kind == "full_attention":
            names.update(f"{base}_{i}" for base in
                         ("qwen4_sparse_gate", "qsa_group", "qsa_project_decode", "qsa_attend"))
    names.update(f"qwen4_vision_{i}" for i in range(config["vision_config"]["depth"]))
    names.update(f"qwen4_logits_{i}" for i in range(0, text["vocab_size"], slab))
    if prefill_layers or prefill_rows:
        if (type(prefill_rows) is not int or prefill_rows < 2 or not prefill_layers or
                any(type(i) is not int or not 0 <= i < len(text["layer_types"]) for i in prefill_layers)
                or len(set(prefill_layers)) != len(prefill_layers)):
            raise ValueError("Invalid Qwen4 block prefill inventory")
        names.add(f"qwen4_merge_{prefill_rows}")
        for i in prefill_layers:
            names.update((f"qwen4_prefill_layer_{i}_{prefill_rows}", f"qwen4_experts_{i}_1"))
    return names


def fused4_networks(
    config,
    ple_layout=None,
    *,
    embed_layout=None,
    rope_layout=None,
    batched_prefill=False,
    shift_stage=False,
    qsa_kv_gather=False,
    qsa_select_layout=None,
    qsa_query_fused=False,
    qsa_window_fused=False,
    paired_decode_fa=False,
    paired_qsa_fa=False,
    pf_row_gather=False,
    expert_mlp_4x=False,
    expert_mlp_direct_views=False,
    expert_mlp_2x=None,
):
    text = config["text_config"]
    num_layers = len(text["layer_types"])
    stages = num_layers // 4
    names = {"qwen4_lm_head", "qsa_select", "qwen4_vision_stem", "qwen4_vision_merger"}
    if qsa_select_layout is not None:
        if qsa_select_layout != "group_index_v1" or not shift_stage:
            raise ValueError("Unsupported Qwen4 QSA selection layout")
        names.remove("qsa_select")
    if paired_decode_fa:
        if not shift_stage:
            raise ValueError("Paired decode attention requires shifted stages")
        names.add("qwen4_pair_fa")
    if paired_qsa_fa:
        if not paired_decode_fa or not qsa_window_fused:
            raise ValueError("Paired QSA requires both paired attention and fused archive windows")
        names.add("qwen4_pair_qsa_fa")
    if qsa_window_fused:
        if not shift_stage or qsa_select_layout != "group_index_v1":
            raise ValueError("Fused QSA windows require shifted group indices")
        names.update({"qwen4_qsa_fa", "qwen4_qsa_shift_tail"})
        names.update(f"qwen4_qsa_shift_stage_{s}" for s in range(stages - 1))
    if qsa_query_fused:
        if not shift_stage or qsa_select_layout != "group_index_v1":
            raise ValueError("Fused QSA queries require shifted group indices")
        names.update(f"qwen4_qsa_query_{i}" for i, layer in enumerate(text["layer_types"])
                     if layer == "full_attention")
    if shift_stage:
        batched_prefill = True
        names.add("qwen4_shift_head")
        names.update(f"qwen4_shift_stage_{s}" for s in range(stages - 1))
        names.add("qwen4_shift_tail")
    else:
        names.update(f"qwen4_stage_{s}" for s in range(stages))

    if batched_prefill:
        names.update({"qwen4_pf_gdn", "qwen4_pf_hc_add", "qwen4_pf_fa", "qwen4_qsa_score", "qwen4_pf_expert_mlp"})
        if expert_mlp_2x is None or expert_mlp_2x:
            names.add("qwen4_pf_expert_mlp_2x")
        for lid in range(num_layers):
            names.add(f"qwen4_pf_L{lid}_pre")
            names.add(f"qwen4_pf_L{lid}_mid")
    if shift_stage or qsa_kv_gather:
        names.add("qwen4_qsa_kv_gather")
    if shift_stage or expert_mlp_4x:
        names.add("qwen4_pf_expert_mlp_4x")
    if expert_mlp_direct_views:
        if not shift_stage or not batched_prefill:
            raise ValueError("Direct Qwen4 experts require shifted batched prefill")
        names.update({"qwen4_pf_expert_mlp_8x", "qwen4_pf_expert_mlp_12x"})
    if shift_stage or pf_row_gather:
        names.add("qwen4_pf_row_gather")

    if rope_layout in (None, "tpu"):
        names.update({"qwen4_decode_prep", "text_positions", "vision_normalize", "vision_positions"})
    elif rope_layout != "cpu":
        raise ValueError(f"Unsupported Qwen4 RoPE layout: {rope_layout}")

    if embed_layout in (None, "tpu"):
        names.add("token_embedding")
    elif embed_layout not in ("cpu_w8", "cpu_bf16"):
        raise ValueError(f"Unsupported Qwen4 embedding layout: {embed_layout}")

    if ple_layout == "quad4":
        names.add("ple_ids")
        names.update(f"ple_quad_{i}" for i in range(4))
    elif ple_layout in (None, "head16"):
        names.add("ple_ids")
        names.update(f"ple_head_{i:02d}" for i in range(16))
    elif ple_layout not in ("cpu_w4", "cpu_bf16"):
        raise ValueError(f"Unsupported Qwen4 PLE layout: {ple_layout}")

    for i, kind in enumerate(text["layer_types"]):
        if kind == "full_attention":
            names.add(f"qsa_group_{i}")
    names.update(f"qwen4_vision_{i}" for i in range(config["vision_config"]["depth"]))
    return names


def decode_batches(manifest):
    """Legacy B3 pads to B4. Wider volumes need every intervening width."""
    widths = manifest.get("decode_batches")
    if widths is None:
        return ()
    if not isinstance(widths, list) or any(type(b) is not int for b in widths):
        raise ValueError("Invalid Qwen4 static batch widths")
    if widths in ([], [1]):
        return ()
    if widths == [1, 2, 4]:
        return tuple(widths)
    if (not 4 <= len(widths) <= 8 or widths != list(range(1, len(widths) + 1))
            or manifest.get("indexer") != "tpu-qsa-fused4"
            or manifest.get("shift_stage") is not True):
        raise ValueError("Invalid Qwen4 static batch widths")
    return tuple(widths)


def batch_networks(widths=(1, 2, 4)):
    """Shift and LM graph per width. Wide graphs also emit a row scatter."""
    if not widths:
        return set()
    names = {f"qwen4_cb_fa_{win}" for win in (64, 128, 512, 2304)}
    for width in widths[1:]:
        for part in ("shift_head", "shift_tail", "lm_head"):
            names.add(f"qwen4_cb_{part}_b{width}")
        names.update(f"qwen4_cb_shift_stage_{i}_b{width}" for i in range(9))
        if width > 4:
            names.add(f"qwen4_cb_scatter_b{width}")
    return names
