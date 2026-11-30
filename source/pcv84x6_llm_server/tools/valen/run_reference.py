"""Run the model owners' own inference path and dump every number to reproduce.

Runs `AutoModel.from_pretrained(...).predict(...)` — the file the checkpoint
itself ships (`modeling_valen.py`) — on CPU in FP32. That is the only
definition of "official output" available without the paid hosted API, and it
is the same reference the ONNX export was validated against.

Usage (inside the tpu-mlir container, which has torch and transformers 5.6.2):

    python3 valen_ref/run_reference.py out/reference.json
"""

import json
import os
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)

import corpus  # noqa: E402

MODEL_DIR = os.environ.get("VALEN_MODEL_DIR", "/w/model")
ROOT = os.environ.get("VALEN_ROOT", "/w")


def main():
    import torch
    from transformers import AutoModel, AutoProcessor

    torch.set_grad_enabled(False)
    torch.set_float32_matmul_precision("highest")

    started = time.monotonic()
    model = AutoModel.from_pretrained(
        MODEL_DIR, trust_remote_code=True, dtype="float32", attn_implementation="sdpa"
    ).eval()
    processor = AutoProcessor.from_pretrained(MODEL_DIR, trust_remote_code=True)
    load_seconds = time.monotonic() - started

    scenes = json.load(open(os.path.join(ROOT, "assets/scenes.json")))
    image_paths = {"assets/scene.png": os.path.join(ROOT, "assets", "scene.png")}

    results = {"model": MODEL_DIR, "dtype": "float32", "load_seconds": load_seconds, "cases": {}}
    for case in corpus.text_cases() + corpus.image_cases():
        request = corpus.to_request(case, image_paths)
        begin = time.monotonic()
        output = model.predict(request, media_root=ROOT, processor=processor)
        elapsed = time.monotonic() - begin
        results["cases"][case["name"]] = {
            "request": request,
            "answers": corpus.flatten(output),
            "raw": output["answers"] if not isinstance(output["answers"], list) else output["answers"],
            "usage": output.get("usage"),
            "seconds": elapsed,
        }
        print(f"{case['name']}: {elapsed*1000:.0f} ms -> {json.dumps(results['cases'][case['name']]['answers'])}")

    destination = sys.argv[1] if len(sys.argv) > 1 else "out/reference.json"
    os.makedirs(os.path.dirname(destination) or ".", exist_ok=True)
    json.dump(results, open(destination, "w"), ensure_ascii=False, indent=1)
    print("wrote", destination, "cases", len(results["cases"]), "load_s", round(load_seconds, 2))


if __name__ == "__main__":
    main()
