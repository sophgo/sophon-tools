import json
from pathlib import Path


def volume_manifest(model):
    """Recognise the compiler volume independently of the user-facing model alias."""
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
    if manifest.get("indexer") not in {"cpu-fp32-stable", "tpu-qsa", "tpu-qsa-fused4"} or manifest.get("model") != model.name:
        return None
    config = json.loads((file.parent / "config/config.json").read_text())
    if not isinstance(config, dict) or config.get("model_type") != "qwen4_moe":
        return None
    positive = ("capacity", "tile", "logits_slab", "network_count")
    if any(type(manifest.get(key)) is not int or manifest[key] <= 0 for key in positive):
        raise ValueError("Invalid Qwen4 capacity or network layout")
    grid = manifest.get("grid")
    if not isinstance(grid, list) or len(grid) != 2 or any(type(n) is not int or n < 1 for n in grid):
        raise ValueError("Invalid Qwen4 vision grid")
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


def fused4_networks(config, ple_layout=None):
    text = config["text_config"]
    stages = len(text["layer_types"]) // 4
    names = {"qwen4_lm_head", "qwen4_decode_prep", "token_embedding", "text_positions",
             "ple_ids", "qsa_select", "vision_normalize", "vision_positions",
             "qwen4_vision_stem", "qwen4_vision_merger"}
    names.update(f"qwen4_stage_{s}" for s in range(stages))
    if ple_layout == "quad4":
        names.update(f"ple_quad_{i}" for i in range(4))
    elif ple_layout in (None, "head16"):
        names.update(f"ple_head_{i:02d}" for i in range(16))
    else:
        raise ValueError(f"Unsupported Qwen4 PLE layout: {ple_layout}")
    for i, kind in enumerate(text["layer_types"]):
        if kind == "full_attention":
            names.add(f"qsa_group_{i}")
    names.update(f"qwen4_vision_{i}" for i in range(config["vision_config"]["depth"]))
    return names
