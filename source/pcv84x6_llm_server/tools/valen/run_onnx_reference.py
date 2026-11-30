"""Official FP32 ONNX reference for Valen-Decision-1.5-0.8B on host CPU.

`run_reference.py` reproduces the checkpoint's *native* PyTorch path. The
vendors also publish an ONNX export, and the port is judged against the ONNX
numbers, so this runs that export through the Valen Python SDK
(``valen-sdk[onnx]``) on CPUExecutionProvider in FP32.

The point is comparison, not reimplementation: the SDK owns the request
compiler, the block mask, the vision path and the response formulas, so the
numbers here are the ones the vendors validated (`validation.json`: CPU FP32
MAE 4.5e-05 against the native model). Re-deriving any of that would compare
the port against a third thing rather than against the official graph.

Usage (host, x86, no board and no torch needed):

    python3 run_onnx_reference.py --model <onnx-model-dir> --out onnx.json \
        --cases requests.json [--scene assets/scene.png] [--verify-sha256]

Request input is the same `requests.json` the port replays, so both sides
answer byte-identical prompts.
"""

import argparse
import hashlib
import json
import os
import platform
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)

import corpus  # noqa: E402

DEFAULT_SCENE = os.environ.get("VALEN_SCENE", "assets/scene.png")


def sha256_file(path, chunk=8 * 1024 * 1024):
    digest = hashlib.sha256()
    with open(path, "rb") as stream:
        for block in iter(lambda: stream.read(chunk), b""):
            digest.update(block)
    return digest.hexdigest()


class MissingMedia(Exception):
    """A request names media the run cannot find; substitution would be a lie."""

    def __init__(self, missing):
        self.missing = missing
        super().__init__("; ".join(f"{item['case']}: {item['path']}" for item in missing))


def resolve_media(request, case_name, scene_dir, failures):
    """Resolve every image the request names, in place, without substituting.

    `requests.json` names media the way the developers wrote it ("scene.png"),
    relative to the directory the images live in. A name that does not resolve
    is an error: silently answering a *different* image would make the board
    comparison meaningless, and it is exactly how a one-image predicate case
    once "passed" on a picture that was never sent. Absolute paths are taken as
    given; relative ones are tried against the scene directory, then the
    working directory, so a caller can point at either.
    """
    images = []
    for item in request.get("input") if isinstance(request.get("input"), list) else []:
        for part in item.get("content", []):
            if part.get("type") != "input_image":
                continue
            name = part["image_url"]
            if os.path.isabs(name):
                candidates = [name]
            else:
                candidates = [os.path.join(scene_dir, name), os.path.abspath(name)]
            found = next((os.path.abspath(c) for c in candidates if os.path.isfile(c)), None)
            if found is None:
                failures.append({"case": case_name, "path": name,
                                 "tried": candidates, "error": "image not found"})
                continue
            part["image_url"] = found
            images.append({"path": found, "sha256": sha256_file(found)})
    return images


def load_requests(path, scene, on_missing=None):
    """Read the shared request list and resolve images to absolute paths.

    Every image is resolved and hashed so both sides can check they fed the same
    bytes. `on_missing` receives the list of unresolvable media and decides what
    to do; the CLI turns it into a non-zero exit that names the case and path.
    """
    scene_dir = os.path.dirname(os.path.abspath(scene))
    cases = json.load(open(path))
    resolved, failures = [], []
    for case in cases:
        request = json.loads(json.dumps(case["request"]))
        images = resolve_media(request, case["name"], scene_dir, failures)
        resolved.append({"name": case["name"], "request": request, "images": images})
    if failures:
        if on_missing is not None:
            on_missing(failures)
        raise MissingMedia(failures)
    return resolved


def flatten(result):
    """Key every answer by `<question>.<field>`, matching the port's output shape."""
    out = {}
    for answer in result["answers"]:
        base = answer["name"]
        for key, value in answer.items():
            if key in ("name", "type"):
                continue
            out[f"{base}.{key}"] = value
    return out


def asset_manifest(model_dir):
    """The pinned file list and hashes the model publishes for its fp32 variant."""
    manifest_path = os.path.join(model_dir, "valen_onnx.json")
    if not os.path.isfile(manifest_path):
        raise SystemExit(f"{manifest_path} missing: the ONNX bundle must carry its manifest")
    manifest = json.load(open(manifest_path))
    variant = manifest["variants"]["fp32"]
    return manifest, variant, variant.get("sha256", {})


def verify_assets(model_dir, variant):
    """Check the exact bytes the run will load against the vendors' SHA256 list."""
    checked, failed = [], []
    for name, want in sorted(variant.get("sha256", {}).items()):
        path = os.path.join(model_dir, name)
        if not os.path.isfile(path):
            failed.append({"file": name, "error": "missing"})
            continue
        got = sha256_file(path)
        entry = {"file": name, "bytes": os.path.getsize(path), "sha256": got,
                 "expected": want, "ok": got == want}
        checked.append(entry)
        if got != want:
            failed.append({"file": name, "error": "sha256 mismatch", "got": got, "expected": want})
    return checked, failed


def run(model_dir, cases, num_threads, verify):
    import numpy as np
    import onnxruntime as ort
    from valen_sdk import Valen

    manifest, variant, _ = asset_manifest(model_dir)
    assets, failed = verify_assets(model_dir, variant) if verify else ([], [])
    if failed:
        raise SystemExit("asset verification failed: " + json.dumps(failed, indent=1))

    started = time.monotonic()
    client = Valen.local(
        model_dir, variant="fp32", providers=["CPUExecutionProvider"],
        num_threads=num_threads, verify=verify,
    )
    load_seconds = time.monotonic() - started

    sessions = {}
    graphs = {}
    for name in ("embedding", "vision", "decision", "grounding"):
        client._backend.session(name)
        session = client._backend.sessions[name]
        graphs[name] = {
            "path": str(client._backend.directory / variant["graphs"][name]),
            "sha256": sha256_file(str(client._backend.directory / variant["graphs"][name])),
            "providers": session.get_providers(),
            "inputs": [{"name": i.name, "shape": i.shape, "type": i.type} for i in session.get_inputs()],
            "outputs": [{"name": o.name, "shape": o.shape, "type": o.type} for o in session.get_outputs()],
        }
        sessions[name] = session

    results = {
        "backend": "onnxruntime-cpu-fp32",
        "model_name": manifest.get("model_name"),
        "contract_version": manifest.get("contract_version"),
        "variant": "fp32",
        "variant_precision": variant.get("precision"),
        "opset": variant.get("opset"),
        "contrib_operators": variant.get("contrib_operators"),
        "runtime": {
            "onnxruntime": ort.__version__,
            "python": platform.python_version(),
            "platform": platform.platform(),
            "machine": platform.machine(),
            "num_threads": num_threads,
            "providers": ["CPUExecutionProvider"],
            "numpy": np.__version__,
        },
        "graphs": graphs,
        "assets_verified": assets,
        "load_seconds": load_seconds,
        "cases": {},
    }

    for case in cases:
        begin = time.monotonic()
        response = client.predict(case["request"], media_root=os.getcwd())
        elapsed = time.monotonic() - begin
        results["cases"][case["name"]] = {
            "request": case["request"],
            "images": case["images"],
            "answers": flatten(response),
            "raw": response["answers"],
            "usage": response.get("usage"),
            "internal_usage": response.get("internal_usage"),
            "seconds": elapsed,
        }
        print(f"{case['name']}: {elapsed * 1000:.0f} ms -> "
              f"{json.dumps(results['cases'][case['name']]['answers'], ensure_ascii=False)}")

    client.close()
    return results


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--model", required=True, help="fp32 ONNX bundle directory (holds valen_onnx.json)")
    parser.add_argument("--out", required=True, help="where to write the raw JSON results")
    parser.add_argument("--cases", default=None,
                        help="requests.json to replay; defaults to the tools/valen corpus")
    parser.add_argument("--scene", default=DEFAULT_SCENE, help="scene.png used by the image cases")
    parser.add_argument("--num-threads", type=int, default=4)
    parser.add_argument("--verify-sha256", action="store_true",
                        help="check every asset and graph against the published SHA256 before running")
    args = parser.parse_args()

    if args.cases:
        try:
            cases = load_requests(args.cases, args.scene)
        except MissingMedia as exc:
            # Name the case and the path, and refuse to run: answering a
            # different image would produce a reference the board can never match.
            print("missing media in the request list:", file=sys.stderr)
            for item in exc.missing:
                print(f"  {item['case']}: {item['path']} (tried {', '.join(item['tried'])})",
                      file=sys.stderr)
            return 2
    else:
        cases = [
            {"name": case["name"], "request": corpus.to_request(case, {"assets/scene.png": args.scene}),
             "images": [{"path": os.path.abspath(args.scene), "sha256": sha256_file(args.scene)}]}
            for case in corpus.text_cases() + corpus.image_cases()
        ]
    results = run(args.model, cases, args.num_threads, args.verify_sha256)
    results["requests_source"] = os.path.abspath(args.cases) if args.cases else "tools/valen/corpus.py"
    if args.cases:
        results["requests_sha256"] = sha256_file(args.cases)
    destination = args.out
    os.makedirs(os.path.dirname(os.path.abspath(destination)) or ".", exist_ok=True)
    with open(destination, "w", encoding="utf-8") as stream:
        json.dump(results, stream, ensure_ascii=False, indent=1)
    print(f"wrote {destination} cases={len(results['cases'])} load={results['load_seconds']:.2f}s")
    return 0


if __name__ == "__main__":
    sys.exit(main())
