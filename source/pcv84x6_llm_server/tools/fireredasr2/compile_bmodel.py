#!/usr/bin/env python3
"""Compile exported FireRedASR2-AED ONNX graphs to a weight-shared static CV84X6 BModel.

Runs inside ``tpu-mlir:1.30.2-38`` (or directly with tpu-mlir on PATH).
Each (net, stage) is compiled in its own isolated subdirectory so weight .npz files
never collide, then combined via ``model_tool --combine`` so all static duration
buckets share 100% of weights with ``host mem size: 0`` and ``addr_mode: io_tag``.
"""

from __future__ import annotations

import argparse
import concurrent.futures
import hashlib
import json
import re
import shutil
import subprocess
import time
from pathlib import Path


def _hash_file(path: Path) -> tuple[int, str, str]:
    md5 = hashlib.md5()
    sha = hashlib.sha256()
    size = 0
    with open(path, "rb") as fh:
        while True:
            chunk = fh.read(4 * 1024 * 1024)
            if not chunk:
                break
            size += len(chunk)
            md5.update(chunk)
            sha.update(chunk)
    return size, md5.hexdigest(), sha.hexdigest()


def _compile_one(task: dict) -> tuple[str, float, Path]:
    net = task["net"]
    t_enc = task["t_enc"]
    onnx_path = Path(task["onnx_path"])
    work_dir = Path(task["work_dir"])
    quantize = task["quantize"]
    chip = task["chip"]
    num_core = task["num_core"]
    addr_mode = task["addr_mode"]
    q_group_size = task["q_group_size"]
    skip_existing = task["skip_existing"]

    work_dir.mkdir(parents=True, exist_ok=True)
    bmodel_path = work_dir / f"{net}.bmodel"
    log_path = work_dir / "compile.log"
    if skip_existing and bmodel_path.is_file() and bmodel_path.stat().st_size > 0:
        return f"{net}_t{t_enc} (cached)", 0.0, bmodel_path

    t0 = time.monotonic()
    mlir_path = work_dir / f"{net}.mlir"
    cmd_transform = [
        "model_transform.py",
        "--model_name", net,
        "--model_def", str(onnx_path),
        "--mlir", str(mlir_path),
    ]
    cmd_deploy = [
        "model_deploy.py",
        "--mlir", str(mlir_path),
        "--quantize", quantize,
        "--quant_input",
        "--quant_output",
        "--chip", chip,
        "--num_core", str(num_core),
        "--addr_mode", addr_mode,
        "--model", str(bmodel_path),
    ]
    if quantize.startswith("W4") and q_group_size > 0:
        cmd_deploy += ["--q_group_size", str(q_group_size)]

    with open(log_path, "w", encoding="utf-8") as logf:
        for cmd in (cmd_transform, cmd_deploy):
            logf.write("$ " + " ".join(cmd) + "\n")
            logf.flush()
            rc = subprocess.run(cmd, cwd=str(work_dir), stdout=logf, stderr=subprocess.STDOUT)
            if rc.returncode != 0:
                tail = log_path.read_text(encoding="utf-8", errors="replace").splitlines()[-40:]
                raise RuntimeError(
                    f"Failed compiling {net}_t{t_enc} ({quantize}): exit={rc.returncode}\n"
                    + "\n".join(tail)
                )
    elapsed = time.monotonic() - t0
    return f"{net}_t{t_enc} ({quantize})", elapsed, bmodel_path


def _parse_model_info(info_text: str) -> dict:
    host_m = re.search(r"host mem size:\s*(\d+)", info_text)
    dev_m = re.search(
        r"device mem size:\s*(\d+)\s*\(weight:\s*(\d+),\s*instruct:\s*(\d+),\s*runtime:\s*(\d+)\)",
        info_text,
    )
    return {
        "host_mem_bytes": int(host_m.group(1)) if host_m else -1,
        "device_mem_bytes": int(dev_m.group(1)) if dev_m else -1,
        "weight_bytes": int(dev_m.group(2)) if dev_m else -1,
        "instruct_bytes": int(dev_m.group(3)) if dev_m else -1,
        "runtime_bytes": int(dev_m.group(4)) if dev_m else -1,
    }


def main() -> None:
    parser = argparse.ArgumentParser(description="Compile FireRedASR2-AED ONNX graphs to CV84X6 BModel")
    parser.add_argument("--onnx-dir", required=True, help="Directory with exported ONNX + export_meta.json")
    parser.add_argument("--build-dir", required=True, help="Intermediate build directory")
    parser.add_argument("--out-bmodel", required=True, help="Final combined .bmodel output path")
    parser.add_argument("--chip", default="bm1684x2", help="TPU-MLIR chip target (bm1684x2 == CV84X6)")
    parser.add_argument("--num-core", "--num_core", type=int, choices=(1, 2, 4), default=4)
    parser.add_argument("--addr-mode", default="io_tag", choices=["io_tag", "io_alone", "basic"])
    parser.add_argument(
        "--enc-quantize",
        default="BF16",
        help="Encoder quantization mode (BF16 recommended on bm1684x2; W8BF16 A16MatMul with M>=128 produces NaN on tpu-mlir 1.30.2)",
    )
    parser.add_argument("--cross-kv-quantize", default="BF16")
    parser.add_argument("--dec-quantize", default="BF16")
    parser.add_argument("--q-group-size", type=int, default=64)
    parser.add_argument("--jobs", type=int, default=4, help="Parallel compile workers (cap <= 6)")
    parser.add_argument("--skip-existing", action="store_true")
    parser.add_argument("--assets-dir", default="", help="Optional dir with cmvn.ark/dict.txt/train_bpe1000.model/config.yaml to package")
    parser.add_argument("--package-dir", default="", help="Optional deliverables directory to populate with manifest + hashes")
    args = parser.parse_args()

    onnx_dir = Path(args.onnx_dir).resolve()
    build_dir = Path(args.build_dir).resolve()
    out_bmodel = Path(args.out_bmodel).resolve()
    out_bmodel.parent.mkdir(parents=True, exist_ok=True)
    build_dir.mkdir(parents=True, exist_ok=True)

    meta = json.loads((onnx_dir / "export_meta.json").read_text(encoding="utf-8"))
    quant_map = {
        "encoder": args.enc_quantize,
        "cross_kv": args.cross_kv_quantize,
        "decoder": args.dec_quantize,
    }

    tasks: list[dict] = []
    for g in meta["graphs"]:
        grp = g["group"]
        net = g["net"]
        t_enc = int(g["t_enc"])
        q = quant_map[grp]
        work_dir = build_dir / f"{net}_t{t_enc}_{q.lower()}"
        tasks.append({
            "group": grp,
            "net": net,
            "stage": int(g["stage"]),
            "t_enc": t_enc,
            "onnx_path": str(onnx_dir / g["onnx"]),
            "work_dir": str(work_dir),
            "quantize": q,
            "chip": args.chip,
            "num_core": args.num_core,
            "addr_mode": args.addr_mode,
            "q_group_size": args.q_group_size,
            "skip_existing": args.skip_existing,
        })

    jobs = max(1, min(6, int(args.jobs)))
    print(f"[compile] Compiling {len(tasks)} static stage graphs with jobs={jobs}, chip={args.chip}, "
          f"cores={args.num_core}, addr_mode={args.addr_mode}, "
          f"quant=(enc={args.enc_quantize}, ckv={args.cross_kv_quantize}, dec={args.dec_quantize})")

    t_start = time.monotonic()
    bmodels_in_order: list[Path | None] = [None] * len(tasks)
    with concurrent.futures.ThreadPoolExecutor(max_workers=jobs) as pool:
        fut_to_idx = {pool.submit(_compile_one, t): idx for idx, t in enumerate(tasks)}
        for fut in concurrent.futures.as_completed(fut_to_idx):
            idx = fut_to_idx[fut]
            label, dt, bm_path = fut.result()
            bmodels_in_order[idx] = bm_path
            print(f"[compile] OK {label} in {dt:.1f}s -> {bm_path.stat().st_size / 1e6:.2f} MB", flush=True)

    # Sort combine order by (net_order, stage) so stages align identically across all nets
    ordered_pairs = sorted(
        zip(tasks, bmodels_in_order),
        key=lambda pair: (pair[0]["group"] != "encoder", pair[0]["net"], pair[0]["stage"]),
    )
    combine_inputs = [str(p) for _, p in ordered_pairs]
    cmd_combine = ["model_tool", "--combine", *combine_inputs, "-o", str(out_bmodel)]
    print(f"[compile] Combining {len(combine_inputs)} stage bmodels -> {out_bmodel}")
    subprocess.run(cmd_combine, check=True)

    info_proc = subprocess.run(
        ["model_tool", "--info", str(out_bmodel)],
        check=True,
        capture_output=True,
        text=True,
    )
    info_text = info_proc.stdout
    (out_bmodel.parent / (out_bmodel.stem + ".info.txt")).write_text(info_text, encoding="utf-8")
    widths = [int(n) for n in re.findall(r"^stage \d+, core num: (\d+)", info_text, re.MULTILINE)]
    if widths != [args.num_core] * len(tasks):
        raise RuntimeError("Unexpected graph width or stage count. Use a fresh --build-dir per target")
    mem_stats = _parse_model_info(info_text)
    print(f"[compile] Combined info: {mem_stats}")
    if mem_stats["host_mem_bytes"] != 0:
        raise RuntimeError(f"Expected host mem size: 0, got {mem_stats['host_mem_bytes']}")

    bm_size, bm_md5, bm_sha256 = _hash_file(out_bmodel)
    total_dt = time.monotonic() - t_start
    print(f"[compile] SUCCESS in {total_dt:.1f}s: {out_bmodel} ({bm_size} B, md5={bm_md5}, sha256={bm_sha256})")

    if args.package_dir:
        pkg_dir = Path(args.package_dir).resolve()
        pkg_dir.mkdir(parents=True, exist_ok=True)
        dst_bm = pkg_dir / out_bmodel.name
        if dst_bm != out_bmodel:
            shutil.copy2(out_bmodel, dst_bm)
        files_manifest = [{
            "name": dst_bm.name,
            "size_bytes": bm_size,
            "md5": bm_md5,
            "sha256": bm_sha256,
        }]
        if args.assets_dir:
            adir = Path(args.assets_dir).resolve()
            for fn in ("cmvn.ark", "dict.txt", "train_bpe1000.model", "config.yaml"):
                src = adir / fn
                if src.is_file():
                    dst = pkg_dir / fn
                    if dst != src:
                        shutil.copy2(src, dst)
                    sz, m5, s256 = _hash_file(dst)
                    files_manifest.append({
                        "name": fn,
                        "size_bytes": sz,
                        "md5": m5,
                        "sha256": s256,
                    })
        manifest = {
            "model_family": "fireredasr2-aed",
            "model": dst_bm.name,
            "chip": "cv84x6",
            "tpu_mlir_chip": args.chip,
            "num_core": args.num_core,
            "addr_mode": args.addr_mode,
            "quantize": quant_map,
            "buckets_t_enc": meta["buckets_t_enc"],
            "buckets_t_in": meta["buckets_t_in"],
            "max_dec_len": meta["max_dec_len"],
            "d_model": meta["d_model"],
            "n_head": meta["n_head"],
            "n_layers_enc": meta["n_layers_enc"],
            "n_layers_dec": meta["n_layers_dec"],
            "vocab_size": meta["vocab_size"],
            "sos_id": meta["sos_id"],
            "eos_id": meta["eos_id"],
            "pad_id": meta["pad_id"],
            "device_mem": mem_stats,
            "files": files_manifest,
        }
        (pkg_dir / "model-manifest.json").write_text(
            json.dumps(manifest, indent=2, ensure_ascii=False) + "\n", encoding="utf-8"
        )
        print(f"[compile] Packaged deliverables + model-manifest.json into {pkg_dir}")


if __name__ == "__main__":
    main()
