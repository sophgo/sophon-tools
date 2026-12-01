#!/usr/bin/env python3
"""Assemble a Valen model directory the service can load.

The service loads a model from a directory it scans, and it decides *what a
model is* from the bmodel's file name (``core.models.kind_of_bmodel``). The
compiler's own output is named ``model_bf16_seq2048_…bmodel``, which matches no
prefix and would be served as a **chat** model -- a model that answers every
conversation with an empty string. This script exists to make that mistake
impossible: it copies the two artifacts the port needs under the names the kind
depends on.

What it produces:

    <out>/<model-id>/
      valen-decision-1.5-0.8b_<original suffix>.bmodel   (renamed, contents untouched)
      heads.npz                                          (decision + grounding heads)
      config/tokenizer.json …                            (copied from the checkpoint)

Usage:

    python3 tools/valen/package_model.py \
        --bmodel /data/valen_test/model_bf16_seq2048_…_20261130_132748.bmodel \
        --heads /data/valen_test/heads.npz \
        --config /path/to/Valen-Decision-1.5-0.8B \
        --out /data/cv84x6_llm_server/models \
        --model-id valen-decision-1.5-0.8b

It prints the SHA256 of every file it writes and refuses to overwrite an
existing different file unless ``--force``: a silent replacement of a bmodel is
how a board ends up serving numbers nobody verified.
"""

from __future__ import annotations

import argparse
import hashlib
import shutil
import sys
from pathlib import Path

#: The file-name prefix that makes a bmodel the ``decisions`` kind
#: (``app.core.models.KIND_PREFIXES``). Stated here rather than imported so the
#: script runs from a bare checkout without the service on the path.
PREFIX = "valen"

#: The files a decisions model directory needs, and the only ones copied.
CONFIG_FILES = ("tokenizer.json", "tokenizer_config.json", "processor_config.json",
                "chat_template.jinja")

HEADS_NAME = "heads.npz"


def sha256(path: Path, chunk: int = 8 * 1024 * 1024) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        for block in iter(lambda: stream.read(chunk), b""):
            digest.update(block)
    return digest.hexdigest()


def _place(src: Path, dst: Path, force: bool) -> bool:
    """Copy ``src`` to ``dst``; returns whether anything was written.

    An identical file is left alone (its mtime is part of what `rsync`-style
    copies by hand would churn). A *different* file at ``dst`` is a refusal
    unless ``force``: replacing a bmodel under a name the service already serves
    is exactly the "which build is this?" question the SHA256s exist to answer.
    """
    if dst.exists():
        if sha256(dst) == sha256(src):
            print(f"  = {dst.name} (unchanged)")
            return False
        if not force:
            raise SystemExit(
                f"{dst} exists with different contents; pass --force to replace it")
    shutil.copy2(src, dst)
    print(f"  + {dst.name}")
    return True


def package(bmodel: Path, heads: Path, config: Path, out: Path, model_id: str,
            force: bool = False) -> Path:
    for path, what in ((bmodel, "bmodel"), (heads, "heads"),
                       (config / "tokenizer.json", "tokenizer")):
        if not path.is_file():
            raise SystemExit(f"{what} not found: {path}")

    target = out / model_id
    target.mkdir(parents=True, exist_ok=True)
    (target / "config").mkdir(exist_ok=True)

    # Keep the compiler's suffix (seq length, chip, core count, dynamic/static)
    # -- the service reads the context length out of it -- and replace the stem.
    suffix = bmodel.name[len("model_"):] if bmodel.name.startswith("model_") else bmodel.name
    name = f"{PREFIX}-{suffix}" if not suffix.startswith(PREFIX) else suffix
    _place(bmodel, target / name, force)
    _place(heads, target / HEADS_NAME, force)
    for item in CONFIG_FILES:
        src = config / item
        if src.is_file():
            _place(src, target / "config" / item, force)

    print(f"\nwrote {target}")
    for path in sorted(target.rglob("*")):
        if path.is_file():
            print(f"  {sha256(path)}  {path.relative_to(target)}")
    print("\nThe service takes the kind from the bmodel's name; verify with:")
    print(f"  python3 -c \"from app.core.models import kind_of_bmodel; "
          f"print(kind_of_bmodel('{name}'))\"")
    return target


def main(argv=None) -> int:
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--bmodel", required=True, type=Path,
                        help="the compiled Valen bmodel")
    parser.add_argument("--heads", required=True, type=Path,
                        help="heads.npz from tools/valen/export_heads.py")
    parser.add_argument("--config", required=True, type=Path,
                        help="the checkpoint directory (for tokenizer.json)")
    parser.add_argument("--out", required=True, type=Path,
                        help="the service's models directory")
    parser.add_argument("--model-id", default="valen-decision-1.5-0.8b",
                        help="the directory name, which is the model id")
    parser.add_argument("--force", action="store_true",
                        help="replace files that exist with different contents")
    args = parser.parse_args(argv)
    package(args.bmodel, args.heads, args.config, args.out, args.model_id,
            force=args.force)
    return 0


if __name__ == "__main__":
    sys.exit(main())
