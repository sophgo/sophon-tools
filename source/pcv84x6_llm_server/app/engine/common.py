"""Shared engine primitives used by both the GGUF and mock backends."""

from __future__ import annotations

import asyncio
import base64
import contextlib
import math
import re
import struct
from dataclasses import dataclass
from typing import Any, AsyncIterator

MAX_MULTIMODAL_EMBED_ITEMS = 64
MAX_MULTIMODAL_IMAGE_BYTES = 4 * 1024 * 1024
MAX_MULTIMODAL_BATCH_IMAGE_BYTES = 16 * 1024 * 1024
MAX_MULTIMODAL_BATCH_IMAGES = 16

OCR_MODES = ("lines", "layout", "vl", "table", "formula")

_DATA_IMAGE_RE = re.compile(
    r"^data:(?P<mime>image/(?:jpeg|jpg|png|webp));base64,(?P<data>.+)$",
    re.IGNORECASE | re.DOTALL,
)


class AuxBusy(RuntimeError):
    """Queue full on an auxiliary worker (HTTP 429)."""


class AuxRequestError(ValueError):
    """Client input rejected by an auxiliary worker (HTTP 400 / 415)."""

    def __init__(self, message: str, kind: str = "invalid_request") -> None:
        super().__init__(message)
        self.kind = kind


def check_ocr_mode(mode: str | None) -> str:
    val = (mode or "lines").strip().lower()
    if val not in OCR_MODES:
        raise AuxRequestError(
            f'mode 只能是 {" / ".join(repr(m) for m in OCR_MODES)}（收到 {mode!r}）'
        )
    return val


@dataclass(frozen=True)
class OcrLine:
    text: str
    score: float
    box: tuple[tuple[float, float], ...] | None = None
    width_tier: int = 0


@dataclass(frozen=True)
class OcrResult:
    text: str
    lines: list[OcrLine]
    det_ms: float
    rec_ms: float
    width: int
    height: int
    mode: str = "lines"
    blocks: tuple[dict, ...] | None = None
    layout_ms: float = 0.0
    vl_ms: float | None = None
    vl_tokens: int | None = None


def sigmoid(x: float) -> float:
    """Numerically stable logistic sigmoid."""
    if x >= 0:
        z = math.exp(-x)
        return 1.0 / (1.0 + z)
    z = math.exp(x)
    return z / (1.0 + z)


def l2_normalize(vec: list[float]) -> list[float]:
    """L2-normalise a vector; leaves an all-zero vector unchanged."""
    norm = math.sqrt(sum(v * v for v in vec))
    if norm <= 0.0 or not math.isfinite(norm):
        return list(vec)
    return [v / norm for v in vec]


def truncate_and_normalize(vec: list[float], dimensions: int | None) -> list[float]:
    """Apply optional MRL truncation followed by L2 re-normalisation."""
    if dimensions is not None and 0 < dimensions < len(vec):
        vec = vec[:dimensions]
    return l2_normalize(vec)


def encode_wav_pcm16(samples, sample_rate: int = 16000) -> bytes:
    """Encode 1-D float32 samples in [-1, 1] into a 16-bit mono RIFF/WAVE blob."""
    import numpy as np

    arr = np.asarray(samples, dtype=np.float32).ravel()
    clipped = np.clip(arr, -1.0, 1.0)
    pcm = (clipped * 32767.0).astype("<i2").tobytes()
    n_bytes = len(pcm)
    header = struct.pack(
        "<4sI4s4sIHHIIHH4sI",
        b"RIFF",
        36 + n_bytes,
        b"WAVE",
        b"fmt ",
        16,           # PCM fmt chunk size
        1,            # WAVE_FORMAT_PCM
        1,            # mono
        sample_rate,
        sample_rate * 2,
        2,            # block align
        16,           # bits per sample
        b"data",
        n_bytes,
    )
    return header + pcm


def validate_multimodal_embed_items(raw: list[Any]) -> list[dict]:
    """Validate structured multimodal embedding inputs (text and/or data-URL image)."""
    if not isinstance(raw, list) or not raw:
        raise ValueError("input 必须是非空数组")
    if len(raw) > MAX_MULTIMODAL_EMBED_ITEMS:
        raise ValueError(f"一次最多 {MAX_MULTIMODAL_EMBED_ITEMS} 条输入，收到 {len(raw)} 条")
    out: list[dict] = []
    img_count = 0
    img_bytes_total = 0
    for idx, item in enumerate(raw):
        if isinstance(item, str):
            if not item:
                raise ValueError(f"第 {idx + 1} 条输入不能为空字符串")
            out.append({"text": item})
            continue
        if not isinstance(item, dict):
            raise ValueError(f"第 {idx + 1} 条输入必须是字符串或 {{text, image}} 对象")
        extra_keys = sorted(set(item.keys()) - {"text", "image"})
        if extra_keys:
            raise ValueError(
                f"第 {idx + 1} 条输入只支持 text 与 image 字段，不支持：{', '.join(extra_keys)}"
            )
        text = item.get("text")
        image = item.get("image")
        if text is not None and not isinstance(text, str):
            raise ValueError(f"第 {idx + 1} 条的 text 必须是字符串")
        if image is not None and not isinstance(image, str):
            raise ValueError(f"第 {idx + 1} 条的 image 必须是 data:image/...;base64,... 字符串")
        text_s = text or ""
        if not text_s and not image:
            raise ValueError(f"第 {idx + 1} 条输入至少需要 text 或 image 之一")
        entry: dict[str, Any] = {"text": text_s}
        if image:
            m = _DATA_IMAGE_RE.match(image.strip())
            if not m:
                raise ValueError(
                    f"第 {idx + 1} 条的 image 必须是 data:image/jpeg;base64,... 或 data:image/png;base64,..."
                )
            try:
                blob = base64.b64decode(m.group("data"), validate=True)
            except (ValueError, TypeError) as exc:
                raise ValueError(f"第 {idx + 1} 条的 image base64 无效：{exc}") from None
            if not blob:
                raise ValueError(f"第 {idx + 1} 条的 image 内容为空")
            if len(blob) > MAX_MULTIMODAL_IMAGE_BYTES:
                raise ValueError(
                    f"第 {idx + 1} 条图片超过单张上限 {MAX_MULTIMODAL_IMAGE_BYTES >> 20} MiB"
                )
            img_count += 1
            img_bytes_total += len(blob)
            if img_count > MAX_MULTIMODAL_BATCH_IMAGES:
                raise ValueError(f"每批最多 {MAX_MULTIMODAL_BATCH_IMAGES} 张图片")
            if img_bytes_total > MAX_MULTIMODAL_BATCH_IMAGE_BYTES:
                raise ValueError(
                    f"每批图片总计超过上限 {MAX_MULTIMODAL_BATCH_IMAGE_BYTES >> 20} MiB"
                )
            entry["image"] = image.strip()
        out.append(entry)
    return out


def join_transcript_segments(texts: list[str]) -> str:
    """Join segment transcripts cleanly across CJK and Latin scripts."""
    cleaned = [t.strip() for t in texts if t and t.strip()]
    if not cleaned:
        return ""
    out = cleaned[0]
    for nxt in cleaned[1:]:
        if out and nxt and out[-1].isascii() and out[-1].isalnum() and nxt[0].isascii() and nxt[0].isalnum():
            out = f"{out} {nxt}"
        else:
            out = f"{out}{nxt}"
    return out


class _Serialised:
    """One NPU, one call at a time, with a bounded queue."""

    def __init__(self, max_queue: int) -> None:
        self._lock = asyncio.Lock()
        self.max_queue = max(0, int(max_queue))
        self._waiting = 0

    @property
    def active(self) -> int:
        return self._waiting

    @property
    def lock(self) -> asyncio.Lock:
        return self._lock

    @contextlib.asynccontextmanager
    async def slot(self) -> AsyncIterator[None]:
        if self._waiting >= self.max_queue:
            raise AuxBusy(
                f"worker 队列已满（排队 {self._waiting}，上限 {self.max_queue}）；请稍后重试"
            )
        self._waiting += 1
        try:
            yield
        finally:
            self._waiting -= 1

    async def run(self, fn, *args):
        async with self.slot():
            return await self.step(fn, *args)

    async def step(self, fn, *args):
        return await _run_uninterruptible(self, fn, *args)


async def _run_uninterruptible(gate: _Serialised, fn, *args):
    """Run one blocking call under ``gate.lock`` without abandoning a live thread on cancel."""
    lock = gate.lock
    await lock.acquire()
    cancelled = False
    try:
        task = asyncio.create_task(asyncio.to_thread(fn, *args))
        while not task.done():
            try:
                await asyncio.wait([task])
            except asyncio.CancelledError:
                cancelled = True
    finally:
        lock.release()
    if cancelled:
        with contextlib.suppress(BaseException):
            task.result()
        raise asyncio.CancelledError()
    return task.result()


class AsrStreaming:
    """Base contract for segment-streaming ASR backends (GGUF and mock)."""

    def __init__(self, max_queue: int = 16) -> None:
        self.max_queue = max(0, int(max_queue))
        self._cancelled: set[str] = set()
        self._active = 0
        self._queued = 0
        self._lock = asyncio.Lock()

    def cancel(self, req_id: str) -> None:
        self._cancelled.add(req_id)

    def is_cancelled(self, req_id: str) -> bool:
        return req_id in self._cancelled

    def clear_cancelled(self, req_id: str) -> None:
        self._cancelled.discard(req_id)

    @property
    def inflight(self) -> int:
        return self._active + self._queued
