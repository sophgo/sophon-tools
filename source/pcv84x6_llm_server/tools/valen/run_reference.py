"""Run the model owners' own inference path and dump every number to reproduce.

Runs `AutoModel.from_pretrained(...).predict(...)` — the file the checkpoint
itself ships (`modeling_valen.py`) — on CPU in FP32. That is the only
definition of "official output" available without the paid hosted API, and it
is the same reference the ONNX export was validated against.

Usage (inside the tpu-mlir container, which has torch and transformers 5.6.2):

    python3 valen_ref/run_reference.py out/reference.json
    python3 valen_ref/run_reference.py out/reference.json --cases requests.json

`--cases` replays the same request list the port and the ONNX reference use, so
all three answer identical prompts; without it the built-in corpus is used.
"""

import argparse
import json
import os
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)

import corpus  # noqa: E402

MODEL_DIR = os.environ.get("VALEN_MODEL_DIR", "/w/model")
ROOT = os.environ.get("VALEN_ROOT", "/w")


def load_requests(path, scene):
    """Read a shared request list and resolve its media, without substituting.

    A named image that cannot be found is an error rather than a silent swap for
    the default scene: answering a different picture would make the two official
    references describe different inputs, and it is how a picture-only predicate
    case once got an answer for an image that was never sent.
    """
    scene_dir = os.path.dirname(os.path.abspath(scene))
    cases, missing = [], []
    for case in json.load(open(path)):
        request = json.loads(json.dumps(case["request"]))
        for message in request.get("input") if isinstance(request.get("input"), list) else []:
            for part in message.get("content", []):
                if part.get("type") != "input_image":
                    continue
                name = part["image_url"]
                candidates = [name] if os.path.isabs(name) else [
                    os.path.join(scene_dir, name), os.path.abspath(name)]
                found = next((os.path.abspath(c) for c in candidates if os.path.isfile(c)), None)
                if found is None:
                    missing.append({"case": case["name"], "path": name, "tried": candidates})
                    continue
                part["image_url"] = found
        cases.append({"name": case["name"], "request": request})
    if missing:
        print("missing media in the request list:", file=sys.stderr)
        for item in missing:
            print(f"  {item['case']}: {item['path']} (tried {', '.join(item['tried'])})",
                  file=sys.stderr)
        raise SystemExit(2)
    return cases


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("destination", nargs="?", default="out/reference.json")
    parser.add_argument("--cases", default=None,
                        help="requests.json to replay; defaults to the built-in corpus")
    parser.add_argument("--scene", default=os.path.join(ROOT, "assets", "scene.png"))
    args = parser.parse_args()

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

    image_paths = {"assets/scene.png": args.scene}
    if args.cases:
        cases = load_requests(args.cases, args.scene)
    else:
        cases = [{"name": case["name"], "request": corpus.to_request(case, image_paths)}
                 for case in corpus.text_cases() + corpus.image_cases()]

    results = {"model": MODEL_DIR, "dtype": "float32", "load_seconds": load_seconds, "cases": {}}
    for case in cases:
        request = case["request"]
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

    destination = args.destination
    os.makedirs(os.path.dirname(destination) or ".", exist_ok=True)
    json.dump(results, open(destination, "w"), ensure_ascii=False, indent=1)
    print("wrote", destination, "cases", len(results["cases"]), "load_s", round(load_seconds, 2))


if __name__ == "__main__":
    main()
