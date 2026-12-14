"""Common sidecar selection for fused volumes. Mirrors cv84x6_embed_table.h."""
import os
from pathlib import Path


def safe_filename(name) -> str:
    if (not isinstance(name, str) or not name or name in (".", "..")
            or any(c in name for c in ("/", "\\", "\0"))):
        raise ValueError(f"Invalid external weight filename: {name!r}")
    return name


def table_path(manifest: dict, directory: Path, kind: str = "embed") -> Path:
    name = manifest.get(f"{kind}_file")
    if name is not None:
        return directory / safe_filename(name)
    preferred = directory / f"{kind}_bf16.bin"
    try:
        preferred.lstat()
    except FileNotFoundError:
        return directory / ("embed_w8.bin" if kind == "embed" else "ple_w4.bin")
    return preferred


def external_weight_files(manifest: dict, model_dir: Path) -> list[Path]:
    return [table_path(manifest, model_dir)]


def mem_available_bytes() -> int | None:
    try:
        for line in Path("/proc/meminfo").read_text().splitlines():
            if line.startswith("MemAvailable:"):
                return int(line.split()[1]) * 1024
    except (OSError, ValueError, IndexError):
        return None
    return None


def embed_mode(manifest, directory, env, available=None):
    if manifest.get("embed_layout") == "tpu":
        return "tpu"
    path = table_path(manifest, directory)
    legacy = path.name == "embed_w8.bin"
    default = "auto" if legacy and env == "CV_Q35F_EMBED_MEM" else "mmap"
    mode = (os.environ.get(env) or default).strip().lower()
    if mode in ("mmap", "host", "ion"):
        return mode
    if mode != "auto":
        raise ValueError(f"Unsupported {env} mode: {mode!r} (expected auto|mmap|host|ion)")
    avail = mem_available_bytes() if available is None else available
    size = path.stat().st_size if path.is_file() else 0
    reserve = 4 if env == "CV_Q36M_EMBED_MEM" else 2
    return "host" if avail is not None and avail > size + (reserve << 30) else "mmap"


def embed_plan(model_path, read_manifest, env, available=None):
    model = Path(model_path)
    try:
        manifest = read_manifest(model)
    except (OSError, ValueError):
        return None
    if not manifest or manifest.get("embed_layout") == "tpu":
        return None
    path = table_path(manifest, model.parent)
    size = path.stat().st_size if path.is_file() else 0
    mode = embed_mode(manifest, model.parent, env, available)
    # Preserve the conservative admission reserve for legacy MiniCPM volumes.
    reserve = env == "CV_MC47_EMBED_MEM" and path.name == "embed_w8.bin" and mode == "mmap"
    return {
        "mode": mode,
        "files": [path.name],
        "total_ext_bytes": size,
        "host_bytes": size if mode == "host" or reserve else 0,
        "ion_extra_bytes": size if mode == "ion" else 0,
    }
