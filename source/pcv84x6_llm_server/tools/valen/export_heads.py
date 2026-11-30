"""Export the Valen decision/grounding head weights for the board runner.

The heads never touch the NPU: they are small FP32 graphs over a handful of
hidden-state rows. This dumps them as one flat `.npz` so `board_valen.py` can
evaluate them on the board's CPU with numpy.

Model semantics reproduced from the checkpoint's own `heads.py` / `grounding.py`:

Mixer head (the trained decision head)
    features = [context, instruction, candidate, decision] pooled over role spans
    x = projection(input_norm(features)) + roles          # [C, 4, 256]
    for each of `head_layers` blocks:
        x += token_mlp(token_norm(x).T).T                  # mix the 4 roles
        x += channel_mlp(channel_norm(x))                  # mix channels
    logit = output(x[:, 2])                                # read the candidate role

Grounding head
    q = query(decision_norm(decision))                     # [512]
    k = key(token_norm(tokens))                            # [N, 512]
    logits = k @ q / sqrt(512)
    distances = softplus(regress(k * sigmoid(gate(decision)))) + 0.5
    box = cell_centre +- distance_in_cells * cell_size
"""

import argparse
import json
import os

import numpy as np


def read_safetensors(path, wanted_prefixes):
    import struct

    with open(path, "rb") as stream:
        length = struct.unpack("<Q", stream.read(8))[0]
        header = json.loads(stream.read(length))
        base = 8 + length
        out = {}
        for name, meta in header.items():
            if name == "__metadata__":
                continue
            if not any(name.startswith(p) for p in wanted_prefixes):
                continue
            stream.seek(base + meta["data_offsets"][0])
            raw = stream.read(meta["data_offsets"][1] - meta["data_offsets"][0])
            if meta["dtype"] == "F32":
                array = np.frombuffer(raw, dtype=np.float32)
            elif meta["dtype"] == "F16":
                array = np.frombuffer(raw, dtype=np.float16).astype(np.float32)
            elif meta["dtype"] == "BF16":
                # bfloat16 is the top 16 bits of a float32.
                bits = np.frombuffer(raw, dtype=np.uint16).astype(np.uint32) << 16
                array = bits.view(np.float32)
            else:
                raise ValueError(f"unsupported dtype {meta['dtype']} for {name}")
            out[name] = array.reshape(meta["shape"]).astype(np.float32)
    return out


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("checkpoint")
    parser.add_argument("out")
    parser.add_argument("--config", default=None)
    args = parser.parse_args()

    tensors = read_safetensors(args.checkpoint, ["head.", "grounding."])
    if not tensors:
        raise SystemExit("no head/grounding tensors found")
    np.savez(args.out, **tensors)
    print(f"wrote {args.out}: {len(tensors)} tensors")
    config = json.load(open(args.config)) if args.config else {}
    for key in ("valen_head", "valen_grounding", "valen_max_length",
                "valen_full_attention_mask"):
        if key in config:
            print(f"  {key} = {config[key]}")


if __name__ == "__main__":
    main()
