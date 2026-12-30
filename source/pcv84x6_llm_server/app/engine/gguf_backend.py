"""Unified GGUF inference backend driving supervised ``llama-server`` / ``whisper-server``.

Covers all 5 active modalities of ``cv84x6-llm-server v1.0.0`` through one
clean async HTTP bridge:

* ``chat`` (LLM + VLM): ``llama-server`` ``/v1/chat/completions`` (SSE streaming,
  true temperature/top_p/top_k/repeat_penalty/seed sampling, native tool calling,
  native reasoning_content, continuous batching, KV prefix cache, 1/2/4-core &
  multi-chip TP/PP).
* ``embedding``: ``llama-server --embeddings`` (``/v1/embeddings``, text &
  multimodal WeMM-Embedding-Omni, MRL truncation + L2 re-normalisation).
* ``rerank``: ``llama-server --embeddings --pooling rank`` (``/v1/rerank``).
* ``asr``: ``Qwen3-ASR`` GGUF (``llama-server`` + audio ``mmproj`` via
  ``input_audio``) and ``whisper.cpp`` (``whisper-server`` ``/inference``).
* ``ocr``: VLM GGUF (``PaddleOCR-VL`` / ``Qwen3.5-VL`` / any VLM GGUF via
  ``llama-server`` unified vision pipeline supporting ``lines`` / ``layout`` /
  ``vl`` / ``table`` / ``formula``).
"""

from __future__ import annotations

import asyncio
import base64
import io
import json
import logging
import re
import time
from pathlib import Path
from typing import Any, AsyncIterator

import httpx

from .asr_audio import CHUNK_LENGTH_S, SAMPLE_RATE, UnsupportedAudio, decode_audio
from .asr_prompt import normalize_language
from .common import (
    AsrStreaming,
    AuxBusy,
    AuxRequestError,
    OcrLine,
    OcrResult,
    check_ocr_mode,
    encode_wav_pcm16,
    join_transcript_segments,
    truncate_and_normalize,
)
from .cores import CoreList, MultiDevices
from .gguf_meta import GgufBundle, inspect_gguf_dir
from .supervisor import ProcessSupervisor, alloc_local_port, get_plugin

logger = logging.getLogger("gguf_backend")

_ASR_TAG_RE = re.compile(r"^language\s+([^<]+?)<asr_text>(.*)$", re.IGNORECASE | re.DOTALL)

#: Upstream llama.cpp (``src/llama-graph.cpp`` ``build_pooling``) appends
#: ``ggml_soft_max`` on ``RANK`` pooling for Qwen3 / Qwen3-VL rerankers, so
#: ``llama-server /v1/rerank`` already returns ``[0, 1]`` probabilities rather
#: than raw logits. Applying ``sigmoid`` a second time compresses scores into
#: ``[0.50, 0.731]``.
_NORMALIZED_RERANK_ARCHES = frozenset({"qwen3", "qwen3vl"})


def rerank_scores_are_normalized(arch: str | None, model_id: str = "") -> bool:
    """Return True when ``llama-server /v1/rerank`` already emits ``[0, 1]`` probabilities."""
    norm_arch = (arch or "").strip().lower()
    if norm_arch:
        return norm_arch in _NORMALIZED_RERANK_ARCHES
    low = (model_id or "").lower()
    return "qwen3" in low and "rerank" in low

_OCR_PROMPTS: dict[str, str] = {
    "lines": (
        "请逐行准确提取图片中的所有文字内容，按从上到下、从左到右的阅读顺序输出，"
        "每行一条纯文本，不要添加多余解释或 Markdown 代码块包裹。"
    ),
    "layout": (
        "请识别图片中的完整文档内容与版面结构，使用标准 Markdown 输出："
        "标题使用 #/##，表格使用 Markdown 表格，数学公式使用 LaTeX（$...$ 或 $$...$$），"
        "按自然阅读顺序输出，不要添加多余解释。"
    ),
    "vl": (
        "请精确识别图片中的文档版面、段落、表格（保留完整行列结构）与数学公式，"
        "以标准 Markdown 格式按阅读顺序输出，不要添加多余说明。"
    ),
    "table": (
        "请识别图片中的表格并输出为标准 Markdown 表格（保留所有表头与合并单元格语义），"
        "不要添加多余说明。"
    ),
    "formula": (
        "请识别图片中的数学公式并输出为标准 LaTeX 格式（使用 $$...$$ 包裹），"
        "不要添加多余说明。"
    ),
}


def _detect_image_meta(blob: bytes) -> tuple[int, int, str]:
    """Validate image bytes and return ``(width, height, mime_type)``."""
    try:
        from PIL import Image
    except ImportError:
        # Fallback minimal PNG/JPEG header check
        if blob[:8] == b"\x89PNG\r\n\x1a\n" and len(blob) >= 24:
            import struct
            w, h = struct.unpack(">II", blob[16:24])
            return int(w), int(h), "image/png"
        return 0, 0, "image/jpeg"

    try:
        with Image.open(io.BytesIO(blob)) as im:
            im.verify()
        with Image.open(io.BytesIO(blob)) as im:
            w, h = im.size
            fmt = (im.format or "PNG").upper()
    except Exception as exc:
        raise AuxRequestError(f"无法解码图片：{exc}") from None

    if w < 2 or h < 2:
        raise AuxRequestError(f"图片太小：{w}x{h}")
    mime = {
        "PNG": "image/png",
        "JPEG": "image/jpeg",
        "JPG": "image/jpeg",
        "WEBP": "image/webp",
        "BMP": "image/bmp",
    }.get(fmt, "image/png")
    return int(w), int(h), mime


def _parse_markdown_blocks(markdown: str, width: int, height: int) -> tuple[list[OcrLine], list[dict]]:
    """Convert VLM-OCR Markdown output into flat ``OcrLine``s and typed ``OcrBlock``s."""
    raw = markdown.strip()
    if not raw:
        return [], []

    paragraphs = [p.strip() for p in re.split(r"\n\s*\n", raw) if p.strip()]
    blocks: list[dict] = []
    flat_lines: list[OcrLine] = []
    total = max(1, len(paragraphs))
    margin_x = max(2, int(width * 0.04)) if width else 0
    step_y = max(1, height // total) if height else 100

    for idx, para in enumerate(paragraphs):
        first_line = para.splitlines()[0].strip()
        if first_line.startswith("#"):
            btype, label, task = "title", "doc_title", "OCR:"
        elif "|" in para and any(re.match(r"^\s*\|?[\s:-]+\|", ln) for ln in para.splitlines()):
            btype, label, task = "table", "table", "Table Recognition:"
        elif para.startswith("$$") or (para.startswith("\\[") and para.endswith("\\]")):
            btype, label, task = "formula", "display_formula", "Formula Recognition:"
        else:
            btype, label, task = "text", "text", "OCR:"

        y0 = idx * step_y
        y1 = min(height, (idx + 1) * step_y) if height else (idx + 1) * step_y
        box = [margin_x, y0, max(margin_x + 1, width - margin_x), max(y0 + 1, y1)]

        plines: list[OcrLine] = []
        for ln in para.splitlines():
            clean = ln.strip()
            if not clean:
                continue
            line_obj = OcrLine(
                text=clean,
                score=0.98,
                box=(
                    (float(box[0]), float(box[1])),
                    (float(box[2]), float(box[1])),
                    (float(box[2]), float(box[3])),
                    (float(box[0]), float(box[3])),
                ) if width and height else None,
            )
            plines.append(line_obj)
            flat_lines.append(line_obj)

        blocks.append({
            "index": idx,
            "type": btype,
            "label": label,
            "score": 0.98,
            "box": box,
            "text": para,
            "lines": plines,
            "task": task,
        })
    return flat_lines, blocks


class GgufBackend(AsrStreaming):
    """Process-supervised GGUF / Whisper backend for a single loaded model."""

    def __init__(
        self,
        model_id: str,
        model_path: str,
        *,
        model_kind: str = "chat",
        max_concurrent: int = 2,
        max_queue: int = 16,
        context_length: int | None = None,
        dev_id: int = 0,
        core_list: CoreList = None,
        multi_mode: str = "none",
        multi_devices: MultiDevices = None,
        pp_split: str | None = None,
    ) -> None:
        super().__init__(max_queue=max_queue)
        self._model_id = model_id
        self._model_path = Path(model_path)
        bundle = inspect_gguf_dir(
            self._model_path if self._model_path.is_dir() else self._model_path.parent
        )
        if bundle is None:
            raise ValueError(f"在 {model_path} 中未找到可加载的 .gguf 或 Whisper 模型文件")
        if bundle.missing_shards:
            raise ValueError(
                f"分片 GGUF 模型不完整，缺少：{', '.join(bundle.missing_shards)}"
            )
        self.bundle: GgufBundle = bundle
        self.kind = model_kind or bundle.kind
        self.runtime_plugin = bundle.runtime_plugin
        self.max_concurrent = max(1, int(max_concurrent or 1))
        self._dev_id = dev_id
        self._core_list = core_list
        self._multi_mode = multi_mode
        self._multi_devices = multi_devices
        self._pp_split = pp_split

        plugin = get_plugin(bundle.runtime_plugin)
        self._port = alloc_local_port()
        self.spec = plugin.build_launch_spec(
            bundle,
            port=self._port,
            max_concurrent=self.max_concurrent,
            context_length=context_length,
            dev_id=dev_id,
            core_list=core_list,
            multi_mode=multi_mode,
            multi_devices=multi_devices,
            pp_split=pp_split,
        )
        self.supervisor = ProcessSupervisor(self.spec)
        self._http: httpx.AsyncClient | None = None
        self._inflight_tasks: dict[str, asyncio.Task] = {}
        self._sem = asyncio.Semaphore(self.max_concurrent)
        self._active_reqs = 0
        self._queued_reqs = 0
        self._total_cached_tokens = 0
        self._total_prompt_tokens = 0
        self._hidden_size: int | None = bundle.hidden_size
        self._context_length: int = self.spec.context_length
        self._mem_runtime_budget_bytes: int | None = None
        self._mem_static_bytes: int | None = None

    @property
    def model_id(self) -> str:
        return self._model_id

    @property
    def context_length(self) -> int:
        return self._context_length

    @property
    def hidden_size(self) -> int | None:
        return self._hidden_size

    @property
    def supports_vision(self) -> bool:
        return self.bundle.supports_vision

    @property
    def supports_audio(self) -> bool:
        return self.bundle.supports_audio

    @property
    def supports_sampling(self) -> bool:
        return True

    @property
    def inflight(self) -> int:
        return self._active_reqs + self._queued_reqs + super().inflight

    async def start(self) -> None:
        await self.supervisor.start()
        self._http = httpx.AsyncClient(
            base_url=self.spec.base_url,
            timeout=httpx.Timeout(connect=10.0, read=1800.0, write=120.0, pool=10.0),
        )
        await self._probe_props()

    async def _probe_props(self) -> None:
        """Query llama-server ``/props`` for live context & embedding dimensions."""
        if self._http is None or self.runtime_plugin != "llama_server":
            return
        try:
            resp = await self._http.get("/props", timeout=5.0)
            if resp.status_code == 200:
                data = resp.json()
                default_gen = data.get("default_generation_settings") or {}
                n_ctx = default_gen.get("n_ctx")
                if isinstance(n_ctx, int) and n_ctx > 0:
                    self._context_length = n_ctx
                n_embd = data.get("n_embd") or (data.get("model_meta") or {}).get("n_embd")
                if isinstance(n_embd, int) and n_embd > 0:
                    self._hidden_size = n_embd
        except Exception:
            pass
        # Probe embedding dim once if still unknown on an embedding model
        if self.kind == "embedding" and not self._hidden_size:
            try:
                r = await self._http.post(
                    "/v1/embeddings",
                    json={"input": ["dim probe"], "encoding_format": "float"},
                    timeout=30.0,
                )
                if r.status_code == 200:
                    d = r.json()
                    vecs = d.get("data") or []
                    if vecs and isinstance(vecs[0].get("embedding"), list):
                        self._hidden_size = len(vecs[0]["embedding"])
            except Exception:
                pass

    def _require_http(self) -> httpx.AsyncClient:
        if self._http is None or not self.supervisor.alive:
            raise RuntimeError(f"{self.runtime_plugin} 子进程未运行，请重新加载模型")
        return self._http

    def cancel(self, req_id: str) -> None:
        super().cancel(req_id)
        task = self._inflight_tasks.get(req_id)
        if task is not None and not task.done():
            task.cancel()

    def stats(self) -> dict[str, Any]:
        return {
            "active": self._active_reqs,
            "queued": self._queued_reqs,
            "inflight": self.inflight,
            "max_concurrent": self.max_concurrent,
            "max_queue": self.max_queue,
            "supports_sampling": True,
            "supports_vision": self.supports_vision,
            "supports_audio": self.supports_audio,
            "context_length": self._context_length,
            "hidden_size": self._hidden_size,
            "runtime_plugin": self.runtime_plugin,
            "child_pid": self.supervisor.pid,
            "child_alive": self.supervisor.alive,
            "architecture": self.bundle.architecture,
            "quant": self.bundle.quant,
            "core_list": list(self._core_list) if self._core_list else None,
            "multi_mode": self._multi_mode,
            "multi_devices": list(self._multi_devices) if self._multi_devices else None,
            "kv_used_bytes": 0,
            "mem_runtime_budget_bytes": self._mem_runtime_budget_bytes,
            "cache": {
                "enabled": self.kind in ("chat", "ocr"),
                "location": "device",
                "entries": 0,
                "bytes": 0,
                "max_bytes": self._mem_runtime_budget_bytes or 0,
                "tokens_reused": self._total_cached_tokens,
                "tokens_prompted": self._total_prompt_tokens,
                "hit_rate": (
                    self._total_cached_tokens
                    / max(1, self._total_cached_tokens + self._total_prompt_tokens)
                ),
            },
        }

    def configure(self, msg: dict[str, Any]) -> dict[str, Any]:
        if msg.get("max_queue") is not None:
            self.max_queue = max(0, int(msg["max_queue"]))
        if msg.get("mem_limit_mb") is not None:
            limit_bytes = int(msg["mem_limit_mb"]) << 20
            static = msg.get("mem_static_bytes")
            if static is None:
                static = int(msg.get("mem_static_mb") or 0) << 20
            self._mem_static_bytes = int(static)
            self._mem_runtime_budget_bytes = max(0, limit_bytes - int(static))
        return {
            "max_concurrent": self.max_concurrent,
            "max_queue": self.max_queue,
            "mem_runtime_budget_bytes": self._mem_runtime_budget_bytes,
            "kv_budget_bytes": self._mem_runtime_budget_bytes,
            "cache_max_bytes": self._mem_runtime_budget_bytes,
            "cache_entries": msg.get("cache_entries", 32),
            "cache_ttl_s": float(msg.get("cache_ttl_min", 120)) * 60.0,
        }

    # ------------------------------------------------------------------
    # Chat / VLM generation (streaming via llama-server /v1/chat/completions)
    # ------------------------------------------------------------------
    async def generate_stream(
        self,
        req_id: str,
        *,
        messages: list[dict[str, Any]] | None = None,
        prompt: str = "",
        images: list[str] | None = None,
        params: dict[str, Any] | None = None,
        tools: list[dict[str, Any]] | None = None,
        tool_choice: Any = None,
        enable_thinking: bool = False,
    ) -> AsyncIterator[dict[str, Any]]:
        if self._queued_reqs >= self.max_queue and self._active_reqs >= self.max_concurrent:
            raise AuxBusy(f"队列已满（最大排队 {self.max_queue}）")

        http = self._require_http()
        p = dict(params or {})

        # Build OpenAI messages payload for llama-server.
        if messages is not None:
            wire_messages = _normalize_wire_messages(messages)
        else:
            if images:
                parts: list[dict[str, Any]] = [
                    {
                        "type": "image_url",
                        "image_url": {
                            "url": img if img.startswith("data:") else f"data:image/jpeg;base64,{img}"
                        },
                    }
                    for img in images
                ]
                if prompt:
                    parts.append({"type": "text", "text": prompt})
                wire_messages = [{"role": "user", "content": parts}]
            else:
                wire_messages = [{"role": "user", "content": prompt}]

        payload: dict[str, Any] = {
            "model": self._model_id,
            "messages": wire_messages,
            "stream": True,
            "stream_options": {"include_usage": True},
            "max_tokens": int(p.get("max_tokens") or 512),
            "temperature": float(p["temperature"]) if p.get("temperature") is not None else 0.8,
            "top_p": float(p["top_p"]) if p.get("top_p") is not None else 0.8,
        }
        if p.get("top_k") is not None:
            payload["top_k"] = int(p["top_k"])
        if p.get("repetition_penalty") is not None:
            payload["repeat_penalty"] = float(p["repetition_penalty"])
        if p.get("presence_penalty") is not None:
            payload["presence_penalty"] = float(p["presence_penalty"])
        if p.get("frequency_penalty") is not None:
            payload["frequency_penalty"] = float(p["frequency_penalty"])
        if p.get("seed") is not None:
            payload["seed"] = int(p["seed"])
        if p.get("stop"):
            payload["stop"] = list(p["stop"]) if isinstance(p["stop"], (list, tuple)) else [str(p["stop"])]
        if tools:
            payload["tools"] = tools
            if tool_choice is not None:
                payload["tool_choice"] = tool_choice
        payload["chat_template_kwargs"] = {"enable_thinking": bool(enable_thinking)}

        self._queued_reqs += 1
        current_task = asyncio.current_task()
        if current_task is not None:
            self._inflight_tasks[req_id] = current_task

        acquired = False
        try:
            await self._sem.acquire()
            acquired = True
            self._queued_reqs = max(0, self._queued_reqs - 1)
            self._active_reqs += 1

            t0 = time.monotonic()
            t_first: float | None = None
            prompt_tokens = 0
            completion_tokens = 0
            cached_tokens = 0
            decode_tps: float | None = None
            finish_reason = "stop"
            meta_sent = False
            tool_calls_acc: dict[int, dict[str, Any]] = {}
            reasoning_parts: list[str] = []

            async with http.stream("POST", "/v1/chat/completions", json=payload) as resp:
                if resp.status_code != 200:
                    body = (await resp.aread()).decode("utf-8", errors="replace")
                    kind = "invalid_request" if 400 <= resp.status_code < 500 else "server"
                    try:
                        err_obj = json.loads(body)
                        msg = (err_obj.get("error") or {}).get("message") or body
                    except Exception:
                        msg = body
                    raise AuxRequestError(msg.strip() or f"llama-server HTTP {resp.status_code}", kind=kind)

                async for raw_line in resp.aiter_lines():
                    if not raw_line:
                        continue
                    if not raw_line.startswith("data:"):
                        continue
                    data_str = raw_line[5:].strip()
                    if not data_str or data_str == "[DONE]":
                        continue
                    try:
                        chunk = json.loads(data_str)
                    except json.JSONDecodeError:
                        continue

                    if "error" in chunk:
                        err_msg = (chunk["error"].get("message")
                                   if isinstance(chunk["error"], dict) else str(chunk["error"]))
                        raise AuxRequestError(err_msg or "llama-server stream error", kind="server")

                    usage = chunk.get("usage")
                    if isinstance(usage, dict):
                        prompt_tokens = int(usage.get("prompt_tokens") or prompt_tokens)
                        completion_tokens = int(usage.get("completion_tokens") or completion_tokens)
                        ptd = usage.get("prompt_tokens_details") or {}
                        if isinstance(ptd, dict) and ptd.get("cached_tokens") is not None:
                            cached_tokens = int(ptd["cached_tokens"])

                    timings = chunk.get("timings")
                    if isinstance(timings, dict):
                        if timings.get("cache_n") is not None:
                            cached_tokens = max(cached_tokens, int(timings["cache_n"]))
                        if timings.get("prompt_n") is not None and not prompt_tokens:
                            prompt_tokens = int(timings["prompt_n"]) + int(timings.get("cache_n") or 0)
                        if timings.get("predicted_n") is not None and not completion_tokens:
                            completion_tokens = int(timings["predicted_n"])
                        if timings.get("predicted_per_second"):
                            decode_tps = float(timings["predicted_per_second"])

                    choices = chunk.get("choices") or []
                    if not choices:
                        continue
                    c0 = choices[0]
                    if c0.get("finish_reason"):
                        finish_reason = str(c0["finish_reason"])
                    delta = c0.get("delta") or {}

                    rc = delta.get("reasoning_content")
                    if rc:
                        if t_first is None:
                            t_first = time.monotonic()
                        if not meta_sent:
                            meta_sent = True
                            yield {
                                "op": "meta",
                                "req_id": req_id,
                                "prompt_tokens": prompt_tokens,
                                "cached_tokens": cached_tokens,
                            }
                        reasoning_parts.append(rc)
                        yield {"op": "delta", "req_id": req_id, "text": "", "reasoning_content": rc}

                    content = delta.get("content")
                    if content:
                        if t_first is None:
                            t_first = time.monotonic()
                        if not meta_sent:
                            meta_sent = True
                            yield {
                                "op": "meta",
                                "req_id": req_id,
                                "prompt_tokens": prompt_tokens,
                                "cached_tokens": cached_tokens,
                            }
                        yield {"op": "delta", "req_id": req_id, "text": content}

                    tcs = delta.get("tool_calls")
                    if isinstance(tcs, list):
                        if t_first is None:
                            t_first = time.monotonic()
                        for tc in tcs:
                            idx = int(tc.get("index", 0))
                            acc = tool_calls_acc.setdefault(idx, {
                                "id": tc.get("id") or f"call_{req_id[:8]}_{idx}",
                                "type": "function",
                                "function": {"name": "", "arguments": ""},
                            })
                            if tc.get("id"):
                                acc["id"] = tc["id"]
                            fn = tc.get("function") or {}
                            if fn.get("name"):
                                acc["function"]["name"] += fn["name"]
                            if fn.get("arguments"):
                                acc["function"]["arguments"] += fn["arguments"]

            t_end = time.monotonic()
            ftl = (t_first - t0) if t_first is not None else (t_end - t0)
            if decode_tps is None and completion_tokens > 0:
                gen_s = (t_end - t_first) if t_first is not None else (t_end - t0)
                if gen_s > 0.001:
                    decode_tps = completion_tokens / gen_s

            self._total_cached_tokens += cached_tokens
            self._total_prompt_tokens += prompt_tokens

            tool_calls_out = [tool_calls_acc[k] for k in sorted(tool_calls_acc)] or None
            if tool_calls_out and finish_reason == "stop":
                finish_reason = "tool_calls"

            yield {
                "op": "done",
                "req_id": req_id,
                "finish_reason": finish_reason,
                "prompt_tokens": prompt_tokens,
                "completion_tokens": completion_tokens,
                "cached_tokens": cached_tokens,
                "first_token_latency_s": round(ftl, 4),
                "decode_tps": round(decode_tps, 2) if decode_tps is not None else None,
                "reasoning_content": "".join(reasoning_parts) or None,
                "tool_calls": tool_calls_out,
                "structured": True,
            }
        finally:
            self._inflight_tasks.pop(req_id, None)
            if acquired:
                self._active_reqs = max(0, self._active_reqs - 1)
                self._sem.release()
            else:
                self._queued_reqs = max(0, self._queued_reqs - 1)

    # ------------------------------------------------------------------
    # Embeddings (text + multimodal WeMM-Embedding-Omni)
    # ------------------------------------------------------------------
    async def embed(
        self,
        texts: list[str],
        *,
        dimensions: int | None = None,
    ) -> tuple[list[list[float]], list[int]]:
        http = self._require_http()
        self._active_reqs += 1
        try:
            resp = await http.post(
                "/v1/embeddings",
                json={"model": self._model_id, "input": texts, "encoding_format": "float"},
            )
            if resp.status_code != 200:
                kind = "invalid_request" if 400 <= resp.status_code < 500 else "server"
                raise AuxRequestError(resp.text.strip() or f"embeddings HTTP {resp.status_code}", kind=kind)
            data = resp.json()
            rows = sorted(data.get("data") or [], key=lambda r: int(r.get("index", 0)))
            vectors = [truncate_and_normalize([float(x) for x in r["embedding"]], dimensions) for r in rows]
            if vectors and not self._hidden_size:
                self._hidden_size = len(rows[0]["embedding"])
            total_tok = int((data.get("usage") or {}).get("prompt_tokens") or 0)
            per = max(1, total_tok // max(1, len(texts))) if total_tok else 1
            counts = [per] * len(vectors)
            return vectors, counts
        finally:
            self._active_reqs = max(0, self._active_reqs - 1)

    async def embed_multimodal(
        self,
        items: list[dict[str, Any]],
        *,
        dimensions: int | None = None,
        instruction: str | None = None,
    ) -> tuple[list[list[float]], list[int]]:
        http = self._require_http()
        self._active_reqs += 1
        try:
            vectors: list[list[float]] = []
            counts: list[int] = []
            for item in items:
                text = item.get("text") or ""
                image = item.get("image")
                if image:
                    # llama-server multimodal /embedding accepts content + image_data
                    b64_payload = image.split(",", 1)[1] if "," in image else image
                    prefix = f"{instruction}\n" if instruction else ""
                    prompt = f"{prefix}<__media__>{text}" if text else f"{prefix}<__media__>"
                    resp = await http.post(
                        "/embedding",
                        json={"content": prompt, "image_data": [{"data": b64_payload, "id": 1}]},
                    )
                    if resp.status_code != 200:
                        # Fallback to /v1/embeddings with OpenAI multimodal input
                        parts: list[dict[str, Any]] = [{"type": "image_url", "image_url": {"url": image}}]
                        if text:
                            parts.append({"type": "text", "text": f"{prefix}{text}"})
                        resp = await http.post(
                            "/v1/embeddings",
                            json={"model": self._model_id, "input": [{"content": parts}], "encoding_format": "float"},
                        )
                    if resp.status_code != 200:
                        kind = "invalid_request" if 400 <= resp.status_code < 500 else "server"
                        raise AuxRequestError(
                            resp.text.strip() or f"multimodal embedding HTTP {resp.status_code}",
                            kind=kind,
                        )
                    body = resp.json()
                    vec = _extract_embedding_vector(body)
                    vectors.append(truncate_and_normalize(vec, dimensions))
                    counts.append(max(1, len(text) // 4 + 64))
                else:
                    wire_text = f"{instruction}{text}" if instruction else text
                    vs, cs = await self.embed([wire_text], dimensions=dimensions)
                    vectors.extend(vs)
                    counts.extend(cs)
            return vectors, counts
        finally:
            self._active_reqs = max(0, self._active_reqs - 1)

    # ------------------------------------------------------------------
    # Rerank (llama-server --embeddings --pooling rank -> /v1/rerank)
    # ------------------------------------------------------------------
    @property
    def rerank_scores_normalized(self) -> bool:
        return rerank_scores_are_normalized(self.bundle.architecture, self._model_id)

    async def rerank(self, query: str, documents: list[str]) -> tuple[list[float], list[int]]:
        http = self._require_http()
        self._active_reqs += 1
        try:
            resp = await http.post(
                "/v1/rerank",
                json={"model": self._model_id, "query": query, "documents": documents},
            )
            if resp.status_code != 200:
                kind = "invalid_request" if 400 <= resp.status_code < 500 else "server"
                raise AuxRequestError(resp.text.strip() or f"rerank HTTP {resp.status_code}", kind=kind)
            data = resp.json()
            results = data.get("results") or []
            scores = [0.0] * len(documents)
            for item in results:
                idx = int(item["index"])
                if 0 <= idx < len(documents):
                    scores[idx] = float(item["relevance_score"])
            total_tok = int((data.get("usage") or {}).get("prompt_tokens") or 0)
            per = max(1, total_tok // max(1, len(documents))) if total_tok else 1
            return scores, [per] * len(documents)
        finally:
            self._active_reqs = max(0, self._active_reqs - 1)

    # ------------------------------------------------------------------
    # ASR (Qwen3-ASR via llama-server input_audio OR Whisper via whisper-server)
    # ------------------------------------------------------------------
    async def iter_transcribe(
        self,
        audio_bytes: bytes,
        *,
        req_id: str = "",
        filename: str | None = None,
        language: str | None = None,
        prompt: str = "",
    ) -> AsyncIterator[dict[str, Any]]:
        if self._queued_reqs >= self.max_queue and self._active_reqs >= self.max_concurrent:
            raise AuxBusy(f"队列已满（最大排队 {self.max_queue}）")

        norm_lang = normalize_language(language) if language else None
        try:
            decoded = await asyncio.to_thread(decode_audio, audio_bytes, filename)
            waveform, duration = decoded if isinstance(decoded, tuple) else (decoded, len(decoded) / float(SAMPLE_RATE))
        except UnsupportedAudio as exc:
            raise AuxRequestError(str(exc), kind="unsupported_audio") from None

        chunks = _chunk_waveform(waveform)
        yield {
            "op": "meta",
            "req_id": req_id,
            "duration": round(duration, 3),
            "segments_total": len(chunks),
            "segment_seconds": CHUNK_LENGTH_S,
            "language": norm_lang,
        }

        self._active_reqs += 1
        t_all = time.monotonic()
        segments_out: list[dict[str, Any]] = []
        detected_lang: str | None = norm_lang
        total_pt = 0
        total_ct = 0
        try:
            for idx, (start_s, end_s, seg_wave) in enumerate(chunks):
                if self.is_cancelled(req_id):
                    break
                wav_blob = encode_wav_pcm16(seg_wave, SAMPLE_RATE)
                t0 = time.monotonic()
                if self.runtime_plugin == "whisper":
                    seg_text, sub_segs, lang_got = await self._whisper_transcribe_chunk(
                        wav_blob, start_s=start_s, language=norm_lang, prompt=prompt,
                    )
                    pt, ct = 0, max(1, len(seg_text) // 2) if seg_text else 0
                else:
                    seg_text, lang_got, pt, ct = await self._qwen3_asr_chunk(
                        wav_blob, language=norm_lang, prompt=prompt,
                    )
                    sub_segs = None

                infer_ms = round((time.monotonic() - t0) * 1000.0, 2)
                if lang_got and not detected_lang:
                    detected_lang = lang_got
                total_pt += pt
                total_ct += ct

                if sub_segs:
                    for sub in sub_segs:
                        seg_entry = {
                            "id": len(segments_out),
                            "start": round(sub["start"], 3),
                            "end": round(sub["end"], 3),
                            "text": sub["text"],
                            "infer_ms": infer_ms,
                        }
                        segments_out.append(seg_entry)
                        yield {"op": "segment", "req_id": req_id, **seg_entry}
                else:
                    seg_entry = {
                        "id": idx,
                        "start": round(start_s, 3),
                        "end": round(end_s, 3),
                        "text": seg_text,
                        "infer_ms": infer_ms,
                    }
                    segments_out.append(seg_entry)
                    yield {"op": "segment", "req_id": req_id, **seg_entry}

            full_text = join_transcript_segments([s["text"] for s in segments_out])
            yield {
                "op": "done",
                "req_id": req_id,
                "text": full_text,
                "segments": segments_out,
                "language": detected_lang,
                "duration": round(duration, 3),
                "prompt_tokens": total_pt,
                "completion_tokens": total_ct,
                "infer_seconds": round(time.monotonic() - t_all, 3),
            }
        finally:
            self.clear_cancelled(req_id)
            self._active_reqs = max(0, self._active_reqs - 1)

    async def _whisper_transcribe_chunk(
        self,
        wav_blob: bytes,
        *,
        start_s: float,
        language: str | None,
        prompt: str,
    ) -> tuple[str, list[dict[str, Any]] | None, str | None]:
        http = self._require_http()
        data: dict[str, str] = {
            "response_format": "verbose_json",
            "temperature": "0.0",
        }
        if language:
            data["language"] = _whisper_lang_code(language)
        if prompt:
            data["prompt"] = prompt
        files = {"file": ("chunk.wav", wav_blob, "audio/wav")}
        resp = await http.post("/inference", data=data, files=files)
        if resp.status_code != 200:
            kind = "invalid_request" if 400 <= resp.status_code < 500 else "server"
            raise AuxRequestError(resp.text.strip() or f"whisper-server HTTP {resp.status_code}", kind=kind)
        body = resp.json()
        text = str(body.get("text") or "").strip()
        lang = body.get("language") or language
        raw_segs = body.get("segments")
        parsed_segs: list[dict[str, Any]] | None = None
        if isinstance(raw_segs, list) and raw_segs:
            parsed_segs = []
            for s in raw_segs:
                st = str(s.get("text") or "").strip()
                if not st:
                    continue
                parsed_segs.append({
                    "start": start_s + float(s.get("start") or 0.0),
                    "end": start_s + float(s.get("end") or 0.0),
                    "text": st,
                })
        return text, parsed_segs or None, lang

    async def _qwen3_asr_chunk(
        self,
        wav_blob: bytes,
        *,
        language: str | None,
        prompt: str,
    ) -> tuple[str, str | None, int, int]:
        http = self._require_http()
        wav_b64 = base64.b64encode(wav_blob).decode("ascii")
        user_parts: list[dict[str, Any]] = [
            {"type": "input_audio", "input_audio": {"data": wav_b64, "format": "wav"}}
        ]
        hint_parts: list[str] = []
        if prompt:
            hint_parts.append(prompt)
        if language:
            hint_parts.append(f"language {language}")
        if hint_parts:
            user_parts.append({"type": "text", "text": "\n".join(hint_parts)})
        payload = {
            "model": self._model_id,
            "messages": [{"role": "user", "content": user_parts}],
            "temperature": 0.0,
            "max_tokens": 512,
            "stream": False,
        }
        resp = await http.post("/v1/chat/completions", json=payload)
        if resp.status_code != 200:
            kind = "invalid_request" if 400 <= resp.status_code < 500 else "server"
            raise AuxRequestError(resp.text.strip() or f"Qwen3-ASR HTTP {resp.status_code}", kind=kind)
        body = resp.json()
        raw_text = (((body.get("choices") or [{}])[0].get("message") or {}).get("content") or "").strip()
        detected = language
        m = _ASR_TAG_RE.match(raw_text)
        if m:
            detected = m.group(1).strip() or detected
            raw_text = m.group(2).strip()
        usage = body.get("usage") or {}
        return raw_text, detected, int(usage.get("prompt_tokens") or 0), int(usage.get("completion_tokens") or 0)

    # ------------------------------------------------------------------
    # OCR (VLM GGUF unified vision pipeline -> /v1/ocr)
    # ------------------------------------------------------------------
    async def recognise_ocr(self, image_bytes: bytes, mode: str = "lines") -> OcrResult:
        mode = check_ocr_mode(mode)
        if not self.supports_vision:
            raise AuxRequestError(
                f"模型 {self._model_id} 未配备视觉 mmproj，无法执行图片 OCR 识别"
            )
        width, height, mime = _detect_image_meta(image_bytes)
        http = self._require_http()
        image_b64 = base64.b64encode(image_bytes).decode("ascii")
        instruction = _OCR_PROMPTS.get(mode, _OCR_PROMPTS["lines"])

        self._active_reqs += 1
        t0 = time.monotonic()
        try:
            payload = {
                "model": self._model_id,
                "messages": [
                    {
                        "role": "user",
                        "content": [
                            {"type": "image_url", "image_url": {"url": f"data:{mime};base64,{image_b64}"}},
                            {"type": "text", "text": instruction},
                        ],
                    }
                ],
                "temperature": 0.0,
                "max_tokens": 2048,
                "stream": False,
                "chat_template_kwargs": {"enable_thinking": False},
            }
            resp = await http.post("/v1/chat/completions", json=payload)
            if resp.status_code != 200:
                kind = "invalid_request" if 400 <= resp.status_code < 500 else "server"
                raise AuxRequestError(resp.text.strip() or f"VLM-OCR HTTP {resp.status_code}", kind=kind)
            body = resp.json()
            elapsed_ms = (time.monotonic() - t0) * 1000.0
            raw_text = (((body.get("choices") or [{}])[0].get("message") or {}).get("content") or "").strip()
            usage = body.get("usage") or {}
            vl_tokens = int(usage.get("completion_tokens") or 0)

            if mode in ("layout", "vl", "table", "formula"):
                flat_lines, blocks = _parse_markdown_blocks(raw_text, width, height)
                return OcrResult(
                    text=raw_text,
                    lines=flat_lines,
                    det_ms=0.0,
                    rec_ms=round(elapsed_ms, 2),
                    width=width,
                    height=height,
                    mode=mode,
                    blocks=tuple(blocks),
                    layout_ms=0.0,
                    vl_ms=round(elapsed_ms, 2),
                    vl_tokens=vl_tokens,
                )

            raw_lines = [ln.strip() for ln in raw_text.splitlines() if ln.strip()]
            lines = [OcrLine(text=ln, score=0.98, box=None) for ln in raw_lines]
            return OcrResult(
                text="\n".join(raw_lines),
                lines=lines,
                det_ms=0.0,
                rec_ms=round(elapsed_ms, 2),
                width=width,
                height=height,
                mode="lines",
                vl_ms=round(elapsed_ms, 2),
                vl_tokens=vl_tokens,
            )
        finally:
            self._active_reqs = max(0, self._active_reqs - 1)

    async def close(self) -> None:
        for task in list(self._inflight_tasks.values()):
            if not task.done():
                task.cancel()
        self._inflight_tasks.clear()
        if self._http is not None:
            try:
                await self._http.aclose()
            except Exception:
                pass
            self._http = None
        await self.supervisor.stop()


def _normalize_wire_messages(messages: list[dict[str, Any]]) -> list[dict[str, Any]]:
    """Ensure OpenAI message dicts are JSON-clean for llama-server."""
    out: list[dict[str, Any]] = []
    for m in messages:
        entry: dict[str, Any] = {"role": m["role"]}
        content = m.get("content")
        if content is not None:
            entry["content"] = content
        elif m.get("tool_calls"):
            entry["content"] = None
        else:
            entry["content"] = ""
        if m.get("name"):
            entry["name"] = m["name"]
        if m.get("tool_calls"):
            entry["tool_calls"] = m["tool_calls"]
        if m.get("tool_call_id"):
            entry["tool_call_id"] = m["tool_call_id"]
        out.append(entry)
    return out


def _extract_embedding_vector(body: Any) -> list[float]:
    if isinstance(body, list) and body:
        item = body[0]
        if isinstance(item, dict) and "embedding" in item:
            emb = item["embedding"]
            if isinstance(emb, list) and emb and isinstance(emb[0], list):
                return [float(x) for x in emb[0]]
            return [float(x) for x in emb]
    if isinstance(body, dict):
        if "data" in body and body["data"]:
            return [float(x) for x in body["data"][0]["embedding"]]
        if "embedding" in body:
            emb = body["embedding"]
            if isinstance(emb, list) and emb and isinstance(emb[0], list):
                return [float(x) for x in emb[0]]
            return [float(x) for x in emb]
    raise AuxRequestError("llama-server 未返回有效向量")


def _chunk_waveform(waveform):
    """Split 16 kHz mono audio into ≤30 s segments."""
    n = len(waveform)
    step = CHUNK_LENGTH_S * SAMPLE_RATE
    if n <= step:
        return [(0.0, n / float(SAMPLE_RATE), waveform)]
    out = []
    pos = 0
    while pos < n:
        end = min(n, pos + step)
        out.append((pos / float(SAMPLE_RATE), end / float(SAMPLE_RATE), waveform[pos:end]))
        pos = end
    return out


def _whisper_lang_code(lang: str) -> str:
    low = lang.strip().lower()
    mapping = {
        "chinese": "zh",
        "english": "en",
        "cantonese": "yue",
        "japanese": "ja",
        "korean": "ko",
        "french": "fr",
        "german": "de",
        "spanish": "es",
        "russian": "ru",
    }
    return mapping.get(low, low[:2] if len(low) > 2 else low)
