"""Measure greedy SSE throughput through a disposable loopback-only server.

Run from a private scratch directory with the same environment as bench.py.
The state, authentication and worker belong only to this process. No existing
service is contacted. Completion chunks can span multiple tokens. Keep both
overlap-window chunk rates and full-window token counts from usage.
"""

from __future__ import annotations

import argparse
import concurrent.futures
import hashlib
import json
import os
import secrets
import socket
import subprocess
import sys
import tempfile
import threading
import time
from pathlib import Path
from urllib.error import HTTPError
from urllib.request import Request, urlopen

from app.core.state import StateStore
from tools.cv84x6_bench import add_placement, mailbox

TOPICS = (
    "a binary search tree",
    "a reliable distributed database",
    "a train timetable",
    "a nonblocking socket",
    "the Moon",
    "a typical warehouse",
    "a greenhouse",
    "a Python compiler",
)


def stream(base, key, i, gate, count, stagger, model):
    prompt = (
        f"Case {i}. List 40 specific facts about {TOPICS[i]}. Use one full sentence for "
        "each fact and number them. Provide examples. Start now."
    )
    body = {
        "model": model,
        "messages": [{"role": "user", "content": prompt}],
        "stream": True,
        "max_tokens": count,
        "temperature": 0,
        "chat_template_kwargs": {"enable_thinking": False},
        "stream_options": {"include_usage": True},
    }
    req = Request(
        base + "/v1/chat/completions",
        json.dumps(body).encode(),
        {"Content-Type": "application/json", "Authorization": f"Bearer {key}"},
    )
    gate.wait(timeout=10)
    if stagger:
        time.sleep(i * 0.15)
    started = time.perf_counter()
    times, parts, usage, reason, done = [], [], {}, None, False
    with urlopen(req, timeout=300) as response:
        for line in response:
            if not line.startswith(b"data: "):
                continue
            if line.strip() == b"data: [DONE]":
                done = True
                break
            event = json.loads(line[6:])
            if "error" in event:
                raise RuntimeError(event["error"])
            usage = event.get("usage") or usage
            for choice in event.get("choices", []):
                delta = choice.get("delta") or {}
                chunk = delta.get("content") or delta.get("reasoning_content")
                if chunk:
                    times.append(time.perf_counter())
                    parts.append(chunk)
                reason = choice.get("finish_reason") or reason
    if not (done and reason and times and usage.get("completion_tokens")):
        raise RuntimeError(f"Incomplete stream {i} {done} {reason} {usage}")
    return {
        "start": started,
        "end": time.perf_counter(),
        "times": times,
        "usage": usage,
        "finish_reason": reason,
        "ttft_s": times[0] - started,
        "sha256": hashlib.sha256("".join(parts).encode()).hexdigest(),
    }


def measure(base, key, n, count, stagger, model, ion):
    gate = threading.Barrier(n)
    with concurrent.futures.ThreadPoolExecutor(n) as pool:
        jobs = [
            pool.submit(stream, base, key, i, gate, count, stagger, model) for i in range(n)
        ]
        rows = [job.result() for job in jobs]
    start = min(r["start"] for r in rows)
    stop = max(r["end"] for r in rows)
    first = min(r["times"][0] for r in rows)
    last = max(r["times"][-1] for r in rows)
    overlap = max(r["times"][0] for r in rows)
    until = min(r["times"][-1] for r in rows)
    chunks = sum(overlap < t <= until for r in rows for t in r["times"])
    generated = sum(r["usage"]["completion_tokens"] for r in rows)
    return {
        "n": n,
        "count": count,
        "stagger": stagger,
        "rows": rows,
        "ion": ion(),
        "request_tps": generated / (stop - start),
        "decode_tps": (generated - n) / (last - first) if last > first else None,
        "overlap_s": max(until - overlap, 0),
        "overlap_chunks_s": chunks / (until - overlap) if until > overlap else None,
    }


def run(args, root, result, model, ion):
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        port = s.getsockname()[1]
    base = f"http://127.0.0.1:{port}"
    cookie = {}

    def api(route, body=None, method=None):
        data = json.dumps(body).encode() if body is not None else None
        req = Request(
            base + route,
            data,
            {"Content-Type": "application/json", **cookie},
            method=method,
        )
        try:
            resp = urlopen(req, timeout=300)
        except HTTPError as exc:
            if route.endswith("/load"):
                print(exc.read(2048).decode(errors="replace"))
            raise
        with resp:
            if route == "/api/login":
                cookie["Cookie"] = resp.headers["Set-Cookie"].split(";")[0]
            return json.load(resp)

    password = secrets.token_hex(24)
    StateStore(root / "state" / "state.json").set_admin_password(password)
    (root / "models").mkdir()
    (root / "models" / model).symlink_to(args.model.resolve())
    with args.out.with_suffix(".server").open("x") as log:
        proc = subprocess.Popen(
            [
                sys.executable,
                "-m",
                "app.main",
                "--host",
                "127.0.0.1",
                "--port",
                str(port),
                "--backend",
                "native",
                "--native-lib",
                os.environ["CV84X6_LLM_LIB"],
                "--data-root",
                str(root),
            ],
            stdout=log,
            stderr=subprocess.STDOUT,
        )
        try:
            for _ in range(120):
                if proc.poll() is not None:
                    raise RuntimeError("Loopback server exited")
                try:
                    result["health"] = api("/healthz")
                    break
                except OSError:
                    time.sleep(0.25)
            else:
                raise RuntimeError("Loopback server did not become ready")
            api("/api/login", {"password": password})
            key = api("/api/keys", {"name": "private-benchmark"})["key"]
            api("/api/settings", {"max_concurrent_per_model": args.limit})
            settings = api("/api/settings")
            result["limit"] = settings["max_concurrent_per_model"]
            if result["limit"] != args.limit:
                raise RuntimeError("Failed to set concurrency")
            route = f"/api/models/{model}"
            if args.mem_limit_mb is not None:
                api(
                    route + "/settings",
                    {"mem_limit_mb": args.mem_limit_mb},
                    method="PUT",
                )
            body = {"core_list": args.core_list} if args.core_list else {}
            state = api(route + "/load", body)["model"]
            if args.core_list and state.get("core_list") != list(args.core_list):
                raise RuntimeError("Worker placement differs from request")
            result["model"] = {
                k: v
                for k, v in state.items()
                if any(s in k for s in ("mem", "context", "limit", "concurr", "core"))
            }
            result["static"] = ion()
            print("loaded", result["static"], flush=True)
            try:
                measure(base, key, args.limit, 4, False, model, ion)
                for n in [*range(1, args.limit + 1), 0]:
                    row = measure(base, key, n or args.limit, args.steps, not n, model, ion)
                    result["cases"].append(row)
                    args.out.write_text(json.dumps(result, indent=2))
                    print(
                        row["n"],
                        row["stagger"],
                        row["request_tps"],
                        row["decode_tps"],
                        row["overlap_chunks_s"],
                        flush=True,
                    )
            finally:
                api(route + "/unload", {})
        finally:
            proc.terminate()
            proc.wait(timeout=90)


def main(model, ion, *, mem_limit_mb=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("model", type=Path)
    parser.add_argument("out", type=Path)
    parser.add_argument("--limit", type=int, choices=range(1, 9), default=4)
    parser.add_argument("--steps", type=int, default=96)
    parser.add_argument(
        "--mem-limit-mb",
        type=int,
        default=mem_limit_mb,
        help="Override the service default in this isolated run",
    )
    add_placement(parser)
    args = parser.parse_args()
    if args.steps < 1 or (args.mem_limit_mb is not None and args.mem_limit_mb < 1):
        parser.error("token count and memory ceiling must be positive")
    result = {
        "cases": [],
        "before": ion(),
        "seq": mailbox(),
        "mem_limit_mb": args.mem_limit_mb,
    }
    with tempfile.TemporaryDirectory(dir=".", prefix="sse-") as scratch:
        run(args, Path(scratch).resolve(), result, model, ion)
    result.update(after=ion(), seq_end=mailbox())
    args.out.write_text(json.dumps(result, indent=2))
