"""Repack the Valen checkpoint into the layout tpu-mlir's Qwen3_5Converter expects.

tpu-mlir addresses weights through a fixed map (``QWEN3VL_INFO``), so the
checkpoint must be renamed, not the converter:

    valen                                  tpu-mlir QWEN3VL_INFO
    -------------------------------------  ------------------------------------
    backbone.language_model.*              model.language_model.*
    backbone.visual.*                      model.visual.*   (vit_path)
    head.*, grounding.*                    (not exported; they are CPU-side)
Two further adjustments, both verifiable in the converter source:

* The decision and grounding heads are dropped: they are plain FP32 MLP/GELU
  graphs that stay on the CPU, so the NPU graphs contain only the backbone.
* ``model.language_model.norm``/``lm_head`` are kept. Valen never samples a
  token (``output_tokens`` is always 0), but the converter's final block reads
  the terminal norm; a single-step lm_head costs almost nothing and keeps the
  graph shape identical to the upstream Qwen3.5 export.

Usage:
    python3 tools/repack_for_tpumlir.py SRC/model.safetensors DST_DIR
"""

import json
import os
import struct
import sys

import numpy as np


def read_header(path):
    with open(path, "rb") as stream:
        length = struct.unpack("<Q", stream.read(8))[0]
        header = json.loads(stream.read(length))
    return header, 8 + length


def convert(src, dst_dir):
    header, data_start = read_header(src)
    os.makedirs(dst_dir, exist_ok=True)

    mapping = {}
    skipped = []
    for name in header:
        if name == "__metadata__":
            continue
        if name.startswith("backbone."):
            # `backbone.` is Valen's wrapper; tpu-mlir addresses `model.*`.
            mapping[name] = "model." + name[len("backbone."):]
        else:
            # head.* / grounding.* live on the CPU side.
            skipped.append(name)

    out_path = os.path.join(dst_dir, "model.safetensors")
    tensors = {}
    with open(src, "rb") as stream:
        for name, new in mapping.items():
            meta = header[name]
            begin, end = meta["data_offsets"]
            stream.seek(data_start + begin)
            raw = stream.read(end - begin)
            dtype = {"BF16": np.uint16, "F16": np.float16, "F32": np.float32}[meta["dtype"]]
            array = np.frombuffer(raw, dtype=dtype).reshape(meta["shape"])
            # bfloat16 has no numpy dtype; store the raw 16-bit pattern, which is
            # exactly what safetensors does for BF16 anyway.
            tensors[new] = (array, meta["dtype"])

    _write_safetensors(out_path, tensors)
    return sorted(mapping), sorted(skipped), out_path


def _write_safetensors(path, tensors):
    header = {"__metadata__": {"format": "pt"}}
    offset = 0
    blobs = []
    for name, (array, dtype) in sorted(tensors.items()):
        raw = array.tobytes()
        header[name] = {
            "dtype": dtype,
            "shape": list(array.shape),
            "data_offsets": [offset, offset + len(raw)],
        }
        offset += len(raw)
        blobs.append(raw)
    encoded = json.dumps(header, separators=(",", ":")).encode()
    with open(path, "wb") as stream:
        stream.write(struct.pack("<Q", len(encoded)))
        stream.write(encoded)
        for blob in blobs:
            stream.write(blob)


if __name__ == "__main__":
    src, dst = sys.argv[1], sys.argv[2]
    kept, skipped, out = convert(src, dst)
    print(f"kept {len(kept)} tensors, dropped {len(skipped)} head tensors -> {out}")
    print("dropped:", skipped)
