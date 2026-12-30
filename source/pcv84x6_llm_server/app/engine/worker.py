"""Per-model worker process (GGUF runtime supervisor + mock test backend).

One process per loaded model. The management plane talks to it over a
JSON-lines socket on 127.0.0.1:

* In ``--backend gguf`` mode (production CV84X6), this worker supervises the
  unmodified upstream ``llama-server`` or ``whisper-server`` process paired
  with ``libggml-cv84x6.so``. Stopping this worker sends ``SIGTERM`` to the
  child process group so CV84X6 ION heaps return cleanly to ``0 B``.
* In ``--backend mock`` mode (x86 CI & Playwright development), this worker
  runs deterministic mock engines for all 5 modalities without hardware.
"""

from __future__ import annotations

import argparse
import asyncio
import base64
import contextlib
import json
import logging
import os
import signal
import sys
from pathlib import Path

from .base import GenerateParams
from .common import AuxBusy, AuxRequestError, check_ocr_mode
from .cores import (
    CoreList,
    MultiDevices,
    parse_core_list,
    parse_multi_devices,
)
from .gguf_meta import inspect_gguf_dir
from .mock import (
    MockAsrBackend,
    MockBackend,
    MockEmbedBackend,
    MockOcrBackend,
    MockRerankBackend,
    MockVlEmbedBackend,
)
from .prefix_cache import PrefixCache
from .scheduler import (
    DEFAULT_DECODE_QUANTUM,
    MAX_DECODE_QUANTUM,
    Busy,
    Scheduler,
)

logger = logging.getLogger("worker")

KINDS = ("chat", "embedding", "rerank", "asr", "ocr")
AUX_KINDS = ("embedding", "rerank", "asr", "ocr")
GENERATE_KINDS = ("chat",)
MAX_CONCURRENCY = 8

STREAM_LIMIT = 64 * 1024 * 1024


def _asr_stream_limit() -> int:
    from ..api.audio_upload import MAX_UPLOAD_BYTES

    return (MAX_UPLOAD_BYTES * 4 // 3) + (1024 * 1024)


def stream_limit_for(model_kind: str) -> int:
    return _asr_stream_limit() if model_kind == "asr" else STREAM_LIMIT


def _seq_len_of(model_path: str | None) -> int:
    from .mock import MOCK_SEQ_LEN

    if model_path:
        p = Path(model_path)
        bundle = inspect_gguf_dir(p if p.is_dir() else p.parent)
        if bundle and bundle.context_length:
            return bundle.context_length
    for part in (model_path or "").rsplit("/", 1)[-1].lower().replace("-", "_").split("_"):
        if part.startswith("seq") and part[3:].isdigit():
            return int(part[3:]) or MOCK_SEQ_LEN
    return MOCK_SEQ_LEN


def _is_multimodal_embed(model_path: str | None, model_id: str) -> bool:
    if model_path:
        p = Path(model_path)
        bundle = inspect_gguf_dir(p if p.is_dir() else p.parent)
        if bundle and bundle.supports_vision:
            return True
    low = f"{model_id} {model_path or ''}".lower()
    return "wemm" in low or "vl-embed" in low or "vl_embed" in low


def build_mock_backend(
    model_kind: str,
    model_id: str,
    model_path: str,
    *,
    context_length: int = 2048,
    decode_delay_ms: float = 0.0,
    min_tokens: int = 24,
    max_queue: int = 16,
):
    if model_kind == "embedding":
        if _is_multimodal_embed(model_path, model_id):
            return MockVlEmbedBackend(model_id, seq_len=_seq_len_of(model_path), family="wemm_embedding")
        return MockEmbedBackend(model_id, seq_len=_seq_len_of(model_path))
    if model_kind == "rerank":
        return MockRerankBackend(model_id)
    if model_kind == "asr":
        return MockAsrBackend(
            model_id,
            segment_delay_ms=float(os.environ.get("CV84X6_MOCK_ASR_SEGMENT_MS") or 0.0),
            max_queue=max_queue,
        )
    if model_kind == "ocr":
        return MockOcrBackend(model_id)

    vision = False
    if model_path:
        p = Path(model_path)
        bundle = inspect_gguf_dir(p if p.is_dir() else p.parent)
        if bundle and bundle.supports_vision:
            vision = True
        else:
            low = f"{model_id} {p.name}".lower()
            vision = any(k in low for k in ("vl", "vit", "vision", "mmproj", "minicpm-v", "gemma-4"))
    return MockBackend(
        model_id,
        context_length=context_length,
        supports_vision=vision,
        decode_delay_per_token=decode_delay_ms / 1000.0,
        min_tokens=min_tokens,
    )


# ------------------------------------------------------------------
# RPC handlers: GGUF backend
# ------------------------------------------------------------------
async def _gguf_generate(backend, msg: dict, write) -> None:
    req_id = msg["req_id"]
    try:
        async for evt in backend.generate_stream(
            req_id,
            messages=msg.get("messages"),
            prompt=msg.get("prompt", ""),
            images=msg.get("images"),
            params=msg.get("params"),
            tools=msg.get("tools"),
            tool_choice=msg.get("tool_choice"),
            enable_thinking=bool(msg.get("enable_thinking", False)),
        ):
            await write(evt)
    except asyncio.CancelledError:
        raise
    except AuxBusy as exc:
        await write({"op": "error", "req_id": req_id, "message": str(exc), "kind": "busy"})
    except AuxRequestError as exc:
        await write({"op": "error", "req_id": req_id, "message": str(exc), "kind": exc.kind})
    except Exception as exc:
        logger.exception("gguf generate failed for %s", req_id)
        await write({"op": "error", "req_id": req_id, "message": str(exc), "kind": "server"})


async def _handle_embed(backend, msg: dict, write) -> None:
    req_id = msg["req_id"]
    dims = msg.get("dimensions")
    try:
        if "inputs" in msg and msg["inputs"] is not None:
            if hasattr(backend, "embed_multimodal"):
                vectors, tokens = await backend.embed_multimodal(
                    msg["inputs"], dimensions=dims, instruction=msg.get("instruction"),
                )
            else:
                texts = [i.get("text", "") if isinstance(i, dict) else str(i) for i in msg["inputs"]]
                vectors, tokens = await backend.embed(texts, dimensions=dims)
        else:
            texts = msg.get("texts") or []
            vectors, tokens = await backend.embed(texts, dimensions=dims)
        await write({"op": "embeddings", "req_id": req_id, "vectors": vectors, "tokens": tokens})
    except AuxBusy as exc:
        await write({"op": "error", "req_id": req_id, "message": str(exc), "kind": "busy"})
    except AuxRequestError as exc:
        await write({"op": "error", "req_id": req_id, "message": str(exc), "kind": exc.kind})
    except Exception as exc:
        logger.exception("embed failed for %s", req_id)
        await write({"op": "error", "req_id": req_id, "message": str(exc), "kind": "server"})


async def _handle_rerank(backend, msg: dict, write) -> None:
    req_id = msg["req_id"]
    try:
        logits, tokens = await backend.rerank(msg.get("query", ""), msg.get("documents") or [])
        scores_normalized = bool(getattr(backend, "rerank_scores_normalized", False))
        await write({
            "op": "scores",
            "req_id": req_id,
            "logits": logits,
            "tokens": tokens,
            "scores_normalized": scores_normalized,
        })
    except AuxBusy as exc:
        await write({"op": "error", "req_id": req_id, "message": str(exc), "kind": "busy"})
    except AuxRequestError as exc:
        await write({"op": "error", "req_id": req_id, "message": str(exc), "kind": exc.kind})
    except Exception as exc:
        logger.exception("rerank failed for %s", req_id)
        await write({"op": "error", "req_id": req_id, "message": str(exc), "kind": "server"})


def _transcribe_error(exc: Exception) -> dict:
    """Classify a backend exception raised during transcription into a protocol error."""
    if isinstance(exc, AuxBusy):
        return {"op": "error", "message": str(exc), "kind": "busy"}
    if isinstance(exc, AuxRequestError):
        return {"op": "error", "message": str(exc), "kind": exc.kind}
    return {"op": "error", "message": f"{type(exc).__name__}: {exc}", "kind": "server"}


async def _handle_transcribe(backend, msg: dict, write, *, stream: bool) -> None:
    req_id = msg["req_id"]
    try:
        raw_b64 = msg.get("audio_b64") or ""
        audio_bytes = base64.b64decode(raw_b64, validate=True)
    except Exception as exc:
        await write({"op": "error", "req_id": req_id, "message": f"音频 base64 无效：{exc}", "kind": "invalid_request"})
        return

    filename = msg.get("filename")
    language = msg.get("language")
    prompt = msg.get("prompt") or ""

    try:
        if hasattr(backend, "iter_transcribe"):
            final_done: dict | None = None
            async for raw_evt in backend.iter_transcribe(
                audio_bytes, req_id=req_id, filename=filename, language=language, prompt=prompt,
            ):
                evt = dict(raw_evt)
                op = evt.get("op") or evt.pop("type", None)
                if op:
                    evt["op"] = op
                evt.setdefault("req_id", req_id)
                if stream:
                    await write(evt)
                if evt.get("op") == "done":
                    final_done = evt
            if not stream and final_done is not None:
                await write({
                    "op": "transcript",
                    "req_id": req_id,
                    "text": final_done.get("text", ""),
                    "segments": final_done.get("segments", []),
                    "language": final_done.get("language"),
                    "duration": final_done.get("duration", 0.0),
                    "prompt_tokens": final_done.get("prompt_tokens", 0),
                    "completion_tokens": final_done.get("completion_tokens", 0),
                })
        else:
            if stream:
                if not hasattr(backend, "transcribe_stream"):
                    raise AuxRequestError("该模型不支持流式语音转写")
                async for evt in backend.transcribe_stream(
                    req_id, audio_bytes, filename=filename, language=language, prompt=prompt,
                ):
                    await write({"req_id": req_id, **evt})
            else:
                if not hasattr(backend, "transcribe"):
                    raise AuxRequestError("该模型不支持语音转写")
                res = await backend.transcribe(
                    audio_bytes, filename=filename, language=language, prompt=prompt,
                )
                await write({"op": "transcript", "req_id": req_id, **res})
    except (AuxBusy, AuxRequestError) as exc:
        await write({"req_id": req_id, **_transcribe_error(exc)})
    except Exception as exc:
        logger.exception("transcribe failed for %s", req_id)
        await write({"req_id": req_id, **_transcribe_error(exc)})


async def handle_transcribe_stream(backend, msg: dict, write) -> None:
    """Public streaming transcription RPC handler."""
    await _handle_transcribe(backend, msg, write, stream=True)


async def _handle_ocr(backend, msg: dict, write) -> None:
    req_id = msg["req_id"]
    try:
        image_bytes = base64.b64decode(msg.get("image_b64") or "", validate=True)
    except Exception as exc:
        await write({"op": "error", "req_id": req_id, "message": f"图片 base64 无效：{exc}", "kind": "invalid_request"})
        return
    mode = msg.get("mode") or "lines"
    try:
        mode = check_ocr_mode(mode)
        if hasattr(backend, "recognise_ocr"):
            result = await backend.recognise_ocr(image_bytes, mode=mode)
        elif hasattr(backend, "recognise"):
            result = await backend.recognise(image_bytes, mode=mode)
        elif getattr(backend, "supports_vision", False):
            # Mock VLM chat model invoked via /v1/ocr
            result = await MockOcrBackend(backend.model_id).recognise(image_bytes, mode=mode)
        else:
            raise AuxRequestError("该模型不支持 OCR 识别")

        lines_out = [
            {
                "text": ln.text,
                "score": ln.score,
                "box": [list(pt) for pt in ln.box] if ln.box else None,
                "width_tier": ln.width_tier,
            }
            for ln in result.lines
        ]
        payload: dict = {
            "op": "ocr_result",
            "req_id": req_id,
            "mode": result.mode,
            "text": result.text,
            "lines": lines_out,
            "det_ms": result.det_ms,
            "rec_ms": result.rec_ms,
            "width": result.width,
            "height": result.height,
        }
        if result.vl_ms is not None:
            payload["vl_ms"] = result.vl_ms
        if result.vl_tokens is not None:
            payload["vl_tokens"] = result.vl_tokens
        if result.blocks is not None:
            payload["layout_ms"] = result.layout_ms
            payload["blocks"] = [
                {
                    **{k: v for k, v in b.items() if k != "lines"},
                    "lines": [
                        {
                            "text": ln.text,
                            "score": ln.score,
                            "box": [list(pt) for pt in ln.box] if ln.box else None,
                        }
                        for ln in (b.get("lines") or [])
                    ],
                }
                for b in result.blocks
            ]
        await write(payload)
    except AuxBusy as exc:
        await write({"op": "error", "req_id": req_id, "message": str(exc), "kind": "busy"})
    except AuxRequestError as exc:
        await write({"op": "error", "req_id": req_id, "message": str(exc), "kind": exc.kind})
    except Exception as exc:
        logger.exception("ocr failed for %s", req_id)
        await write({"op": "error", "req_id": req_id, "message": str(exc), "kind": "server"})


handle_ocr = _handle_ocr


# ------------------------------------------------------------------
# RPC handlers: Mock chat scheduler
# ------------------------------------------------------------------
async def handle_mock_generate(sched: Scheduler, backend, msg: dict, write) -> None:
    req_id = msg["req_id"]
    raw_params = dict(msg.get("params") or {})
    allowed = {k: v for k, v in raw_params.items() if k in GenerateParams.__dataclass_fields__}
    params = GenerateParams(**allowed)
    try:
        images = [base64.b64decode(s, validate=True) for s in msg.get("images") or []]
        prompt_text = msg.get("prompt", "")
        if not prompt_text and msg.get("messages"):
            prompt_text = json.dumps(msg["messages"], ensure_ascii=False)
        tokens = await backend.encode(prompt_text, images or None)
    except (ValueError, OSError) as exc:
        await write({"op": "error", "req_id": req_id, "message": str(exc), "kind": "invalid_request"})
        return

    limit = getattr(backend, "max_prompt_length", backend.context_length - 1)
    if len(tokens) > limit:
        await write({
            "op": "error", "req_id": req_id, "kind": "invalid_request",
            "message": f"prompt is {len(tokens)} tokens, context limit is {limit}",
        })
        return

    prompt_len = len(tokens)
    reported = False
    state: dict = {}

    async def sink(text: str) -> None:
        nonlocal reported
        if not reported:
            reported = True
            await write({
                "op": "meta",
                "req_id": req_id,
                "prompt_tokens": prompt_len,
                "cached_tokens": state["req"].cached_tokens if "req" in state else 0,
            })
        try:
            await write({"op": "delta", "req_id": req_id, "text": text})
        except (ConnectionResetError, BrokenPipeError):
            sched.cancel(req_id)
            raise

    try:
        req = sched.enqueue(req_id, tokens, params, sink)
    except Busy as exc:
        await write({"op": "error", "req_id": req_id, "message": str(exc), "kind": "busy"})
        return
    state["req"] = req
    try:
        res = await sched.wait(req)
        if res.state == "error":
            await write({"op": "error", "req_id": req_id, "message": res.error or "generation failed", "kind": "server"})
            return
        pt = res.prompt_len
        ct = len(res.generated)
        ftl = (
            round(res.first_token_at - res.started_at, 4)
            if (res.first_token_at is not None and res.started_at is not None)
            else None
        )
        tps = None
        if ct > 1 and res.finished_at is not None and res.first_token_at is not None:
            dt = res.finished_at - res.first_token_at
            if dt > 0:
                tps = round((ct - 1) / dt, 2)
        elif ct >= 1 and res.finished_at is not None and res.started_at is not None:
            dt = res.finished_at - res.started_at
            if dt > 0:
                tps = round(ct / dt, 2)
        if not reported:
            await write({
                "op": "meta",
                "req_id": req_id,
                "prompt_tokens": pt,
                "cached_tokens": res.cached_tokens,
            })
        await write({
            "op": "done",
            "req_id": req_id,
            "finish_reason": res.finish_reason,
            "prompt_tokens": pt,
            "completion_tokens": ct,
            "cached_tokens": res.cached_tokens,
            "first_token_latency_s": ftl,
            "decode_tps": tps,
        })
    except asyncio.CancelledError:
        sched.cancel(req_id)
        raise
    except Exception as exc:
        logger.exception("mock generate failed for %s", req_id)
        await write({"op": "error", "req_id": req_id, "message": str(exc), "kind": "server"})


def configure_mock(sched: Scheduler | None, backend, msg: dict) -> dict:
    if sched is None:
        if msg.get("max_queue") is not None and hasattr(backend, "max_queue"):
            backend.max_queue = max(0, int(msg["max_queue"]))
        return {"max_queue": getattr(backend, "max_queue", 16)}
    if msg.get("mem_limit_mb") is not None:
        static = msg.get("mem_static_bytes")
        if static is None:
            static = int(msg.get("mem_static_mb") or 0) << 20
        limit_bytes = int(msg["mem_limit_mb"]) << 20
        wanted = max(0, limit_bytes - int(static))
        if sched._active and sched.kv_budget_bytes is not None and wanted < sched.kv_budget_bytes:
            return {"error": "模型仍有运行中的请求，不能调低内存额度；请等请求结束后重试"}
        sched.model_budget_bytes = wanted
        sched.model_static_bytes = int(static)
        sched.kv_budget_bytes = wanted
        if sched.prefix_cache.max_bytes is not None:
            sched.prefix_cache.set_limits(max_bytes=wanted)
    if msg.get("max_concurrent") is not None:
        sched.max_concurrent = max(1, min(MAX_CONCURRENCY, int(msg["max_concurrent"])))
    if msg.get("max_queue") is not None:
        sched.max_queue = max(0, int(msg["max_queue"]))
    if msg.get("decode_quantum") is not None:
        sched.decode_quantum = msg["decode_quantum"]
    ttl = msg.get("cache_ttl_min")
    sched.prefix_cache.set_limits(
        max_entries=msg.get("cache_entries"),
        max_bytes=sched.kv_budget_bytes,
        ttl_s=None if ttl is None else float(ttl) * 60.0,
    )
    return {
        "max_concurrent": sched.max_concurrent,
        "max_queue": sched.max_queue,
        "cache_max_bytes": sched.prefix_cache.max_bytes,
        "kv_budget_bytes": sched.kv_budget_bytes,
        "device_budget_bytes": None,
        "mem_runtime_budget_bytes": sched.model_budget_bytes,
        "cache_ttl_s": sched.prefix_cache.ttl_s,
        "cache_entries": sched.prefix_cache.max_entries,
    }


def _health_payload(model_id: str, backend, kind: str, ready: asyncio.Event) -> dict:
    loaded = ready.is_set()
    if hasattr(backend, "supervisor") and not backend.supervisor.alive:
        loaded = False
    return {
        "op": "health",
        "ok": True,
        "model": model_id,
        "kind": kind,
        "loaded": loaded,
        "context_length": getattr(backend, "context_length", None),
        "hidden_size": getattr(backend, "hidden_size", None),
        "supports_vision": bool(getattr(backend, "supports_vision", False)),
        "supports_audio": bool(getattr(backend, "supports_audio", False)),
        "supports_sampling": bool(getattr(backend, "supports_sampling", True)),
        "runtime_plugin": getattr(backend, "runtime_plugin", "mock"),
    }


def _stats_payload(sched: Scheduler | None, backend) -> dict:
    if hasattr(backend, "stats") and callable(backend.stats):
        return {"op": "stats", **backend.stats()}
    if sched is not None:
        st = sched.stats()
        st["supports_sampling"] = bool(getattr(backend, "supports_sampling", True))
        st["inflight"] = int(st.get("active", 0)) + int(st.get("queued", 0))
        return {"op": "stats", **st}
    return {
        "op": "stats",
        "active": 0,
        "queued": 0,
        "inflight": int(getattr(backend, "inflight", 0)),
        "supports_sampling": bool(getattr(backend, "supports_sampling", True)),
    }


async def serve(
    reader: asyncio.StreamReader,
    writer: asyncio.StreamWriter,
    sched: Scheduler | None,
    backend,
    model_id: str,
    kind: str | asyncio.Event = "chat",
    ready: asyncio.Event | None = None,
    is_gguf: bool = False,
) -> None:
    if isinstance(kind, asyncio.Event):
        ready = kind
        kind = "chat"
    if ready is None:
        ready = asyncio.Event()
        ready.set()
    write_lock = asyncio.Lock()
    tasks: dict[str, asyncio.Task] = {}

    async def write(obj: dict) -> None:
        data = (json.dumps(obj, ensure_ascii=False) + "\n").encode()
        async with write_lock:
            writer.write(data)
            await writer.drain()

    try:
        while True:
            line = await reader.readline()
            if not line:
                break
            try:
                msg = json.loads(line)
            except json.JSONDecodeError:
                continue
            op = msg.get("op")
            rid = msg.get("req_id")

            if op == "health":
                payload = _health_payload(model_id, backend, kind, ready)
                if rid:
                    payload["req_id"] = rid
                await write(payload)
            elif op == "stats":
                payload = _stats_payload(sched, backend)
                if rid:
                    payload["req_id"] = rid
                await write(payload)
            elif op == "configure":
                res = backend.configure(msg) if is_gguf else configure_mock(sched, backend, msg)
                payload = {"op": "configured", **res}
                if rid:
                    payload["req_id"] = rid
                await write(payload)
            elif op == "cancel":
                target = msg.get("req_id")
                if target:
                    if is_gguf:
                        backend.cancel(target)
                    elif sched is not None:
                        sched.cancel(target)
                    elif hasattr(backend, "cancel"):
                        backend.cancel(target)
                    t = tasks.get(target)
                    if t is not None and not t.done():
                        t.cancel()
            elif op == "generate":
                coro = (
                    _gguf_generate(backend, msg, write)
                    if is_gguf
                    else handle_mock_generate(sched, backend, msg, write)  # type: ignore[arg-type]
                )
                t = asyncio.create_task(coro)
                if rid:
                    tasks[rid] = t
                    t.add_done_callback(lambda _t, k=rid: tasks.pop(k, None))
            elif op == "embed":
                t = asyncio.create_task(_handle_embed(backend, msg, write))
                if rid:
                    tasks[rid] = t
                    t.add_done_callback(lambda _t, k=rid: tasks.pop(k, None))
            elif op == "rerank":
                t = asyncio.create_task(_handle_rerank(backend, msg, write))
                if rid:
                    tasks[rid] = t
                    t.add_done_callback(lambda _t, k=rid: tasks.pop(k, None))
            elif op == "transcribe":
                t = asyncio.create_task(_handle_transcribe(backend, msg, write, stream=False))
                if rid:
                    tasks[rid] = t
                    t.add_done_callback(lambda _t, k=rid: tasks.pop(k, None))
            elif op == "transcribe_stream":
                t = asyncio.create_task(_handle_transcribe(backend, msg, write, stream=True))
                if rid:
                    tasks[rid] = t
                    t.add_done_callback(lambda _t, k=rid: tasks.pop(k, None))
            elif op == "ocr":
                t = asyncio.create_task(_handle_ocr(backend, msg, write))
                if rid:
                    tasks[rid] = t
                    t.add_done_callback(lambda _t, k=rid: tasks.pop(k, None))
            else:
                await write({"op": "error", "req_id": rid, "message": f"unknown op: {op!r}", "kind": "invalid_request"})
    except (ConnectionResetError, BrokenPipeError, asyncio.CancelledError):
        pass
    finally:
        for rid, t in list(tasks.items()):
            if is_gguf:
                backend.cancel(rid)
            elif sched is not None:
                sched.cancel(rid)
            elif hasattr(backend, "cancel"):
                backend.cancel(rid)
            if not t.done():
                t.cancel()
        if tasks:
            await asyncio.gather(*tasks.values(), return_exceptions=True)
        with contextlib.suppress(Exception):
            writer.close()
            await writer.wait_closed()


async def amain(args) -> int:
    logging.basicConfig(
        level=logging.DEBUG if args.debug else logging.INFO,
        format="%(asctime)s %(levelname)s %(name)s: %(message)s",
    )
    is_gguf = args.backend == "gguf"
    sched: Scheduler | None = None

    if is_gguf:
        from .gguf_backend import GgufBackend

        backend = GgufBackend(
            args.model_id,
            args.model_path,
            model_kind=args.kind,
            max_concurrent=args.max_concurrent,
            max_queue=args.max_queue,
            context_length=args.context_length if args.context_length and args.context_length > 0 else None,
            dev_id=args.dev_id,
            core_list=args.core_list,
            multi_mode=args.multi_mode,
            multi_devices=args.multi_devices,
            pp_split=args.pp_split,
        )
        await backend.start()
        if args.mem_limit_mb:
            backend.configure({
                "mem_limit_mb": args.mem_limit_mb,
                "mem_static_bytes": args.mem_static_bytes if args.mem_static_bytes is not None
                else (args.mem_static_mb << 20),
            })
    else:
        backend = build_mock_backend(
            args.kind,
            args.model_id,
            args.model_path,
            context_length=args.context_length or 2048,
            decode_delay_ms=args.decode_delay_ms,
            min_tokens=args.mock_min_tokens,
            max_queue=args.max_queue,
        )
        if args.kind in GENERATE_KINDS:
            sched = Scheduler(
                backend,
                prefix_cache=PrefixCache(max_entries=args.cache_entries, ttl_s=args.cache_ttl_min * 60),
                max_concurrent=max(1, min(MAX_CONCURRENCY, args.max_concurrent)),
                max_queue=args.max_queue,
                decode_quantum=args.decode_quantum,
            )
            if args.no_prefix_cache:
                sched.prefix_cache.set_limits(max_bytes=0)
            if args.mem_limit_mb:
                configure_mock(sched, backend, {
                    "mem_limit_mb": args.mem_limit_mb,
                    "mem_static_bytes": args.mem_static_bytes if args.mem_static_bytes is not None
                    else (args.mem_static_mb << 20),
                })
            await sched.start()

    ready = asyncio.Event()
    ready.set()

    server = await asyncio.start_server(
        lambda r, w: serve(r, w, sched, backend, args.model_id, args.kind, ready, is_gguf),
        host="127.0.0.1",
        port=args.port,
        limit=stream_limit_for(args.kind),
    )
    logger.info("%s worker (%s) for %s listening on 127.0.0.1:%d",
                args.kind, args.backend, args.model_id, args.port)
    print(json.dumps({"event": "ready", "port": args.port, "model": args.model_id, "kind": args.kind}),
          flush=True)

    stop = asyncio.Event()
    loop = asyncio.get_running_loop()
    for sig in (signal.SIGTERM, signal.SIGINT):
        with contextlib.suppress(NotImplementedError):
            loop.add_signal_handler(sig, stop.set)

    # Also watch child supervisor exit if running GGUF runtime
    async def _watch_child():
        if not is_gguf:
            return
        while not stop.is_set():
            if not backend.supervisor.alive:
                logger.error("supervised %s child exited unexpectedly", backend.runtime_plugin)
                stop.set()
                return
            await asyncio.sleep(1.0)

    watcher = asyncio.create_task(_watch_child())
    async with server:
        await stop.wait()
    watcher.cancel()

    logger.info("worker shutting down")
    if sched is not None:
        await sched.stop()
        sched.prefix_cache.clear()
    await backend.close()
    logger.info("worker stopped cleanly")
    return 0


def main() -> int:
    p = argparse.ArgumentParser()
    p.add_argument("--model-id", required=True)
    p.add_argument("--port", type=int, required=True)
    p.add_argument("--backend", default="gguf", choices=["gguf", "mock"])
    p.add_argument("--kind", default="chat", choices=list(KINDS))
    p.add_argument("--model-path", default="")
    p.add_argument("--config-path", default="")
    p.add_argument("--dev-id", type=int, default=0)
    p.add_argument("--core-list", "--core_list", type=parse_core_list, default=None)
    p.add_argument("--multi-mode", default="none", choices=["none", "tp", "pp"])
    p.add_argument("--multi-devices", type=parse_multi_devices, default=None)
    p.add_argument("--pp-split", default=None)
    p.add_argument("--max-concurrent", type=int, default=2)
    p.add_argument("--max-queue", type=int, default=16)
    p.add_argument("--decode-quantum", type=int, default=DEFAULT_DECODE_QUANTUM)
    p.add_argument("--cache-ttl-min", type=float, default=120)
    p.add_argument("--cache-entries", type=int, default=32)
    p.add_argument("--context-length", type=int, default=0)
    p.add_argument("--decode-delay-ms", type=float, default=0.0)
    p.add_argument("--no-prefix-cache", action="store_true")
    p.add_argument("--mem-limit-mb", type=int, default=0)
    p.add_argument("--mem-static-mb", type=int, default=0)
    p.add_argument("--mem-static-bytes", type=int, default=None)
    p.add_argument("--mock-min-tokens", type=int, default=24)
    p.add_argument("--debug", action="store_true")
    return asyncio.run(amain(p.parse_args()))


if __name__ == "__main__":
    sys.exit(main())
