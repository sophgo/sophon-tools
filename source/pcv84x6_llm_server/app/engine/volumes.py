"""Static volume discovery shared by the manager and native workers.

This module must stay light: scanning a directory does not load the runtime,
tokenizer, numpy or optional model-specific dependencies.
"""
from __future__ import annotations

import json
from importlib import import_module
from pathlib import Path

from .cores import model_cores
from .external_tables import safe_filename

FAMILIES = {
    "qwen35-dense-fused4": "qwen35",
    "qwen38-dense-fused4": "qwen38",
    "qwen36-moe-fused4": "qwen36",
    "minicpmv47-fused4": "minicpmv47",
    "tpu-qsa-fused4": "qwen4",
    "tpu-qsa": "qwen4",
    "cpu-fp32-stable": "qwen4",
}


def read_manifest(model: str | Path, *, include_parts: bool = False) -> dict | None:
    """Only the primary identifies a volume. Named auxiliary parts share its width."""
    model = Path(model)
    try:
        data = json.loads((model.parent / "model-manifest.json").read_text())
    except (OSError, ValueError):
        return None
    if not isinstance(data, dict) or not isinstance(data.get("model"), str):
        return None
    if data["model"] == model.name:
        return data
    parts = data.get("parts")
    if include_parts and isinstance(parts, list) and model.name in parts:
        return data
    return None


def fused_manifest(model, indexer, model_type, label, *, dimensions=("hidden_size", "num_layers")):
    manifest = read_manifest(model)
    if not manifest or manifest.get("indexer") != indexer:
        return None
    try:
        config = json.loads((Path(model).parent / "config/config.json").read_text())
    except (OSError, ValueError):
        return None
    if not isinstance(config, dict) or config.get("model_type") != model_type:
        return None
    for key in ("capacity", "network_count", *dimensions):
        if type(manifest.get(key)) is not int or manifest[key] <= 0:
            raise ValueError(f"Invalid {label} manifest field {key!r}")
    model_cores(manifest)
    if manifest.get("embed_file") is not None:
        safe_filename(manifest["embed_file"])
    return manifest


def static_batches(manifest: dict, error: str, *, sparse: bool = False) -> tuple[int, ...]:
    widths = manifest.get("decode_batches")
    if widths is None:
        return ()
    legal = [[2, 4], [2, 3, 4], list(range(2, 9))]
    if sparse:
        legal.extend(([2, 3, 4, 6], [2, 3, 4, 6, 8]))
    if widths not in legal or not all(type(w) is int for w in widths):
        raise ValueError(error)
    return tuple(widths)


def volume_cores(model, manifest: dict | None) -> int | None:
    """Only known fused volumes imply four cores in the absence of metadata."""
    if manifest:
        return model_cores(manifest)
    aux = read_manifest(model)
    if aux and "num_core" in aux:
        try:
            return model_cores(aux)
        except ValueError:
            # Damaged metadata must not prevent discovery of other models.
            # Opening the worker still validates the original field.
            pass
    return None


def family_for(model) -> str | None:
    manifest = read_manifest(model)
    indexer = manifest.get("indexer") if manifest else None
    return FAMILIES.get(indexer) if isinstance(indexer, str) else None


def inspect_volume(model) -> tuple[str | None, dict | None, int]:
    """Only import the matching layout. Never let a damaged volume hide its peers."""
    family = family_for(model)
    if family:
        layout = import_module(f".{family}.layout", __package__)
        try:
            manifest = layout.volume_manifest(model)
            if manifest:
                try:
                    limit = max(layout.decode_batches(manifest), default=4)
                except ValueError:
                    # Discovery keeps the volume visible with the legacy budget.
                    # The worker still validates every width before opening it.
                    limit = 4
                return family, manifest, limit
        except (OSError, ValueError, TypeError, KeyError, AttributeError):
            pass
    return None, None, 4
