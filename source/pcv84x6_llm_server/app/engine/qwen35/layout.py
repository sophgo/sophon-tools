"""Manifest discovery, network inventory, and memory planning for Qwen3.5 fused4 volumes."""
from __future__ import annotations

import json
import os
from pathlib import Path


def _safe_rel_filename(name) -> str:
    if not isinstance(name, str) or not name or "/" in name or "\\" in name or name in (".", ".."):
        raise ValueError(f"Invalid Qwen3.5 external weight filename: {name!r}")
    return name


def external_weight_files(manifest: dict, model_dir: Path) -> list[Path]:
    """Return external CPU weight files (embed_w8.bin) declared by a Qwen3.5 fused4 manifest."""
    out: list[Path] = []
    fn = manifest.get("embed_file")
    if fn:
        out.append(Path(model_dir) / _safe_rel_filename(fn))
    return out


def _proc_mem_available_bytes() -> int | None:
    try:
        for line in Path("/proc/meminfo").read_text().splitlines():
            if line.startswith("MemAvailable:"):
                parts = line.split()
                return int(parts[1]) * 1024
    except (OSError, ValueError, IndexError):
        return None
    return None


def effective_embed_mem_mode(manifest: dict, model_dir: Path, avail_host_bytes: int | None = None) -> str:
    """Resolve placement ('mmap'|'host'|'ion') for Qwen3.5 `embed_w8.bin`.

    Defaults to `auto`: uses file-backed `mmap` (0 anonymous Host RAM, 0 ION) when
    `MemAvailable <= file_size + 2 GiB` (critical on 32 GB boards with ~2.6 GiB OS RAM),
    and `host` RAM on high-RAM hosts.
    """
    if manifest.get("embed_layout") != "cpu_w8":
        return "tpu"
    raw = (os.environ.get("CV_Q35F_EMBED_MEM") or "auto").strip().lower()
    if raw in ("mmap", "host", "ion"):
        return raw
    if raw == "auto":
        ext_bytes = sum(p.stat().st_size for p in external_weight_files(manifest, model_dir) if p.is_file())
        avail = _proc_mem_available_bytes() if avail_host_bytes is None else avail_host_bytes
        if avail is not None and avail > ext_bytes + (2 << 30):
            return "host"
        return "mmap"
    raise ValueError(
        f"Unsupported CV_Q35F_EMBED_MEM mode: {raw!r} (expected auto|mmap|host|ion)"
    )


def qwen35_external_memory_plan(model_path: str | Path, avail_host_bytes: int | None = None) -> dict | None:
    """Summarize Host RAM vs extra ION footprint for a Qwen3.5 fused4 volume."""
    model = Path(model_path)
    try:
        manifest = volume_manifest(model)
    except (OSError, ValueError):
        return None
    if not manifest or manifest.get("embed_layout") != "cpu_w8":
        return None
    files = external_weight_files(manifest, model.parent)
    ext_bytes = sum(p.stat().st_size for p in files if p.is_file())
    mode = effective_embed_mem_mode(manifest, model.parent, avail_host_bytes=avail_host_bytes)
    if mode == "host":
        host_bytes = ext_bytes
        ion_extra_bytes = 0
    elif mode == "ion":
        host_bytes = 0
        ion_extra_bytes = ext_bytes
    else:
        # File-backed MAP_SHARED mmap uses reclaimable page cache, 0 anonymous RAM, 0 ION.
        host_bytes = 0
        ion_extra_bytes = 0
    return {
        "mode": mode,
        "files": [p.name for p in files],
        "total_ext_bytes": ext_bytes,
        "host_bytes": host_bytes,
        "ion_extra_bytes": ion_extra_bytes,
    }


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
        _safe_rel_filename(manifest["embed_file"])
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
