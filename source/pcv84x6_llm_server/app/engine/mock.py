"""Deterministic fake backend for all 5 GGUF modalities (x86 CI & Playwright).

Exercises scheduling, prefix caching, cancellation, HTTP, auth, stats and the
Web console off-device with zero NPU or BModel dependencies.
"""

from __future__ import annotations

import asyncio
import hashlib
import math
import struct
import time
from typing import Any, AsyncIterator, Sequence

from .base import EngineBackend, Session, Token
from .common import (
    AsrStreaming,
    AuxBusy,
    AuxRequestError,
    OcrLine,
    OcrResult,
    check_ocr_mode,
    join_transcript_segments,
    validate_multimodal_embed_items,
)

_VOCAB = [
    "the", "board", "runs", "an", "offline", "model", "on", "chip", "which",
    "decode", "token", "cache", "context", "session", "vision", "concurrent",
    "prefix", "layer", "heap", "tensor", "quantized", "schedule", "request",
    "and", "of", "to", "is", "in", "for", "with", "a", "this", "that",
]
_END_TOKEN = -1

MOCK_HIDDEN = 1024
MOCK_SEQ_LEN = 2048
MOCK_RERANK_SEQ_LEN = 2048
MOCK_ASR_MAX_INPUT = 512
MOCK_ASR_SEQ_LEN = 1024
MOCK_ASR_TOKENS_PER_CHUNK = 13
MAX_AUDIO_SECONDS = 30 * 60
MIN_AUDIO_SECONDS = 0.05
SEGMENT_CAP_SECONDS = 30
RESERVED_OUTPUT_TOKENS = 64


def _digest_floats(seed: bytes, count: int) -> list[float]:
    out: list[float] = []
    block = 0
    while len(out) < count:
        raw = hashlib.sha256(seed + block.to_bytes(4, "big")).digest()
        for i in range(0, 32, 4):
            value = struct.unpack(">I", raw[i:i + 4])[0]
            out.append((value / 2**31) - 1.0)
        block += 1
    return out[:count]


def _normalise(vec: Sequence[float]) -> list[float]:
    norm = math.sqrt(sum(x * x for x in vec))
    return [x / norm for x in vec] if norm > 0 else list(vec)


def segment_plan(duration: float, seconds: int) -> list[tuple[float, float]]:
    if duration <= 0:
        return []
    step = max(1, int(seconds))
    out: list[tuple[float, float]] = []
    pos = 0.0
    while pos < duration:
        end = min(duration, pos + step)
        out.append((round(pos, 3), round(end, 3)))
        pos = end
    return out


class MockSession(Session):
    def __init__(self, backend: "MockBackend") -> None:
        self._backend = backend
        self._tokens: list[Token] = []
        self._generated: list[Token] = []

    @property
    def token_len(self) -> int:
        return len(self._tokens)

    async def feed_prompt(self, tokens: Sequence[Token]) -> None:
        await asyncio.sleep(self._backend.prefill_delay_per_token * len(tokens))
        self._tokens.extend(tokens)

    async def step(self) -> Token:
        await asyncio.sleep(self._backend.decode_delay_per_token)
        h = hashlib.sha256(
            b",".join(str(t).encode() for t in self._tokens + self._generated)
        ).digest()
        n = len(self._generated)
        if n >= self._backend.min_tokens and h[0] % 8 == 0:
            token = _END_TOKEN
        else:
            token = h[1] % len(_VOCAB)
        self._generated.append(token)
        self._tokens.append(token)
        return token

    def decode(self, tokens: Sequence[Token]) -> str:
        return " ".join(_VOCAB[t] for t in tokens if t != _END_TOKEN)

    def is_stop_token(self, token: Token) -> bool:
        return token == _END_TOKEN

    async def snapshot(self, token_len: int) -> object:
        return (list(self._tokens[:token_len]),)

    async def restore(self, snap: object) -> None:
        (tokens,) = snap  # type: ignore[misc]
        self._tokens = list(tokens)
        self._generated = []

    async def close(self) -> None:
        self._tokens.clear()
        self._generated.clear()


class MockBackend(EngineBackend):
    def __init__(
        self,
        model_id: str,
        context_length: int = 2048,
        supports_vision: bool = False,
        prefill_delay_per_token: float = 0.0,
        decode_delay_per_token: float = 0.0,
        min_tokens: int = 24,
    ) -> None:
        self._model_id = model_id
        self._context_length = context_length
        self._supports_vision = supports_vision
        self.prefill_delay_per_token = prefill_delay_per_token
        self.decode_delay_per_token = decode_delay_per_token
        self.min_tokens = min_tokens

    @property
    def model_id(self) -> str:
        return self._model_id

    @property
    def context_length(self) -> int:
        return self._context_length

    @property
    def supports_vision(self) -> bool:
        return self._supports_vision

    @property
    def supports_sampling(self) -> bool:
        return True

    CHARS_PER_TOKEN = 4

    async def encode(self, text: str, images: Sequence[bytes] | None = None) -> list[Token]:
        raw = text.encode()
        n = max(1, (len(raw) + self.CHARS_PER_TOKEN - 1) // self.CHARS_PER_TOKEN)
        digest = hashlib.sha256(raw).digest()
        tokens = [16 + digest[i % len(digest)] % 16 for i in range(n)]
        if images:
            tokens = [0] * (len(images) * 16) + tokens
        return tokens

    async def new_session(self) -> Session:
        return MockSession(self)

    async def close(self) -> None:
        return None


class MockEmbedBackend:
    kind = "embedding"
    supports_vision = False

    def __init__(self, model_id: str, hidden: int = MOCK_HIDDEN,
                 seq_len: int = MOCK_SEQ_LEN) -> None:
        self._model_id = model_id
        self.hidden = hidden
        self.seq_len = seq_len

    @property
    def model_id(self) -> str:
        return self._model_id

    @property
    def context_length(self) -> int:
        return self.seq_len

    @property
    def hidden_size(self) -> int:
        return self.hidden

    def input_tokens(self, text: str) -> int:
        return len(text.encode("utf-8"))

    async def embed(self, texts: Sequence[str],
                    dimensions: int | None = None) -> tuple[list[list[float]], list[int]]:
        dim = self.hidden if dimensions is None else int(dimensions)
        vectors: list[list[float]] = []
        counts: list[int] = []
        for text in texts:
            real_len = self.input_tokens(text)
            if real_len > self.seq_len:
                raise AuxRequestError(
                    f"输入编码后为 {real_len} 个 token，超过该模型上限 {self.seq_len}"
                )
            ids = [b % 251 + 1 for b in text.encode("utf-8")[: self.seq_len]]
            seed = hashlib.sha256(b"embed:" + ",".join(str(t) for t in ids).encode()).digest()
            vectors.append(_normalise(_digest_floats(seed, self.hidden)[:dim]))
            counts.append(len(ids))
        return vectors, counts

    async def close(self) -> None:
        return None


class MockVlEmbedBackend(MockEmbedBackend):
    """Protocol fixture for multimodal embedding (e.g. WeMM-Embedding-Omni)."""

    supports_vision = True

    def __init__(self, model_id: str, seq_len: int = 2048, family: str = "wemm_embedding") -> None:
        super().__init__(model_id, hidden=2048, seq_len=seq_len)
        self.family = family

    async def embed_multimodal(self, items, dimensions: int | None = None,
                               instruction: str | None = None):
        try:
            validated = validate_multimodal_embed_items(list(items))
            if dimensions is not None and not 64 <= dimensions <= self.hidden:
                raise ValueError(f"dimensions 必须在 64–{self.hidden} 之间")
            prompts: list[str] = []
            for item in validated:
                text = item["text"]
                if "image" in item:
                    text += " image:" + hashlib.sha256(item["image"].encode()).hexdigest()
                if instruction:
                    text = f"{instruction}\n{text}"
                prompts.append(text or "image")
            return await super().embed(prompts, dimensions)
        except ValueError as exc:
            raise AuxRequestError(str(exc)) from exc

    async def embed(self, texts, dimensions=None):
        return await self.embed_multimodal(list(texts), dimensions)


class MockRerankBackend:
    kind = "rerank"
    supports_vision = False

    def __init__(self, model_id: str, seq_len: int = MOCK_RERANK_SEQ_LEN) -> None:
        self._model_id = model_id
        self.seq_len = seq_len
        self.hidden = MOCK_HIDDEN

    @property
    def model_id(self) -> str:
        return self._model_id

    @property
    def context_length(self) -> int:
        return self.seq_len

    def token_count(self, query: str, document: str) -> int:
        return min(self.seq_len, len(query.encode()) + len(document.encode()) + 4)

    def logit(self, query: str, document: str) -> float:
        q_words = {w for w in query.lower().split() if w}
        d_words = {w for w in document.lower().split() if w}
        overlap = len(q_words & d_words)
        seed = hashlib.sha256(("rerank:" + query + "\x00" + document).encode()).digest()
        return overlap - 4.0 + _digest_floats(seed, 1)[0]

    async def rerank(self, query: str,
                     documents: Sequence[str]) -> tuple[list[float], list[int]]:
        counts = [self.token_count(query, d) for d in documents]
        for doc in documents:
            real_len = len(query.encode()) + len(doc.encode()) + 4
            if real_len > self.seq_len:
                raise AuxRequestError(
                    f"query 与文档拼接后编码为 {real_len} 个 token，超过该模型上限 {self.seq_len}"
                )
        return [self.logit(query, d) for d in documents], counts

    async def close(self) -> None:
        return None


class MockAsrBackend(AsrStreaming):
    """Deterministic ASR mock supporting both Qwen3-ASR and Whisper contracts."""

    kind = "asr"
    supports_vision = False
    supports_audio = True

    def __init__(
        self,
        model_id: str,
        max_input: int = MOCK_ASR_MAX_INPUT,
        seq_len: int = MOCK_ASR_SEQ_LEN,
        tokens_per_chunk: int = MOCK_ASR_TOKENS_PER_CHUNK,
        segment_delay_ms: float = 0.0,
        max_queue: int = 16,
    ) -> None:
        super().__init__(max_queue=max_queue)
        self._model_id = model_id
        self.seq_len = seq_len
        self.max_input_length = max_input
        self.tokens_per_chunk = tokens_per_chunk
        self.segment_delay_ms = max(0.0, float(segment_delay_ms))

    @property
    def model_id(self) -> str:
        return self._model_id

    @property
    def context_length(self) -> int:
        return self.max_input_length

    def segment_seconds(self, language: str | None, context: str = "") -> int:
        skeleton = 15 + (len(context.encode("utf-8")) // 4 if context else 0)
        if language:
            skeleton += 2
        seconds = (self.max_input_length - skeleton - RESERVED_OUTPUT_TOKENS) // self.tokens_per_chunk
        if seconds < 1:
            raise AuxRequestError("提示词过长，无法容纳音频片段")
        return int(min(seconds, SEGMENT_CAP_SECONDS))

    async def iter_transcribe(
        self,
        audio: bytes,
        *,
        req_id: str = "",
        filename: str | None = None,
        language: str | None = None,
        prompt: str = "",
    ) -> AsyncIterator[dict[str, Any]]:
        from .asr_audio import UnsupportedAudio, decode_audio
        from .asr_prompt import normalize_language

        if self.max_queue <= 0 or (self._queued >= self.max_queue and self._active >= 1):
            raise AuxBusy(f"队列已满（最大排队 {self.max_queue}）")

        canonical = normalize_language(language) if language else None
        try:
            waveform, duration = decode_audio(audio, filename)
        except UnsupportedAudio as exc:
            raise AuxRequestError(str(exc), kind="unsupported_audio") from None
        except ValueError as exc:
            raise AuxRequestError(str(exc), kind="unsupported_audio") from None

        if duration > MAX_AUDIO_SECONDS:
            raise AuxRequestError(
                f"音频时长 {duration:.1f} 秒超过上限 {MAX_AUDIO_SECONDS // 60} 分钟"
            )
        if duration < MIN_AUDIO_SECONDS:
            raise AuxRequestError(
                f"音频时长 {duration:.2f} 秒太短（至少 {MIN_AUDIO_SECONDS} 秒）"
            )

        seg_s = self.segment_seconds(canonical, prompt)
        plan = segment_plan(duration, seg_s)

        self._queued += 1
        try:
            async with self._lock:
                self._queued = max(0, self._queued - 1)
                self._active += 1
                try:
                    t0 = time.monotonic()
                    yield {
                        "type": "meta",
                        "req_id": req_id,
                        "duration": round(duration, 3),
                        "segments_total": len(plan),
                        "segment_seconds": seg_s,
                        "language": canonical,
                    }
                    digest = hashlib.sha256(waveform.tobytes()).hexdigest()
                    segments: list[dict[str, Any]] = []
                    total_pt = 0
                    total_ct = 0
                    for idx, (start, end) in enumerate(plan):
                        if req_id and self.is_cancelled(req_id):
                            break
                        if self.segment_delay_ms:
                            await asyncio.sleep(self.segment_delay_ms / 1000.0)
                        text = self._segment_text(digest, idx)
                        pt = 15 + int(round((end - start) * self.tokens_per_chunk))
                        ct = len(text.split())
                        total_pt += pt
                        total_ct += ct
                        seg = {
                            "id": idx,
                            "start": round(start, 3),
                            "end": round(end, 3),
                            "text": text,
                            "infer_ms": self.segment_delay_ms or 1.0,
                        }
                        segments.append(seg)
                        yield {"type": "segment", "req_id": req_id, **seg}

                    full_text = join_transcript_segments([s["text"] for s in segments])
                    yield {
                        "type": "done",
                        "req_id": req_id,
                        "text": full_text,
                        "segments": segments,
                        "language": canonical,
                        "duration": round(duration, 3),
                        "prompt_tokens": total_pt,
                        "completion_tokens": total_ct,
                        "infer_seconds": round(time.monotonic() - t0, 3),
                    }
                finally:
                    if req_id:
                        self.clear_cancelled(req_id)
                    self._active = max(0, self._active - 1)
        except Exception:
            if self._queued > 0 and self._active == 0:
                self._queued = max(0, self._queued - 1)
            raise

    def _segment_text(self, digest: str, index: int) -> str:
        seed = hashlib.sha256(f"asr:{digest}:{index}".encode()).digest()
        words = ["board", "runs", "offline", "model", "on", "chip",
                 "audio", "segment", "transcript", "token"]
        picks = [words[seed[i] % len(words)] for i in range(4)]
        return f"segment {index}: " + " ".join(picks)

    async def close(self) -> None:
        return None


def _mock_image_size(data: bytes) -> tuple[int, int]:
    """Read PNG/JPEG/WEBP/BMP dimensions without requiring OpenCV."""
    try:
        import io
        from PIL import Image

        with Image.open(io.BytesIO(data)) as im:
            return int(im.size[0]), int(im.size[1])
    except Exception:
        pass
    if len(data) >= 24 and data[:8] == b"\x89PNG\r\n\x1a\n":
        w, h = struct.unpack(">II", data[16:24])
        return int(w), int(h)
    if len(data) >= 2 and data[:2] == b"\xff\xd8":
        i = 2
        while i + 9 <= len(data):
            if data[i] != 0xFF:
                break
            marker = data[i + 1]
            if marker in (0xC0, 0xC1, 0xC2):
                h, w = struct.unpack(">HH", data[i + 5:i + 9])
                return int(w), int(h)
            if i + 4 > len(data):
                break
            seg_len = struct.unpack(">H", data[i + 2:i + 4])[0]
            if seg_len < 2:
                break
            i += 2 + seg_len
    raise AuxRequestError("无法解码图片（请上传合法的 PNG 或 JPEG）")


class MockOcrBackend:
    """VLM-OCR mock producing deterministic lines and Markdown layout blocks."""

    kind = "ocr"
    supports_vision = True

    def __init__(self, model_id: str) -> None:
        self._model_id = model_id

    @property
    def model_id(self) -> str:
        return self._model_id

    @property
    def context_length(self) -> int:
        return 8192

    async def recognise(self, image: bytes, mode: str = "lines") -> OcrResult:
        mode = check_ocr_mode(mode)
        width, height = _mock_image_size(image)
        if width < 2 or height < 2:
            raise AuxRequestError(f"图片太小：{width}x{height}")
        digest = hashlib.sha256(image).hexdigest()
        texts = [f"line-{digest[i * 4:(i + 1) * 4]}" for i in range(3)]
        step = max(1, height // 4)
        lines: list[OcrLine] = []
        for i, text in enumerate(texts):
            y0 = step * (i + 1) * 0.5
            y1 = y0 + step * 0.5
            x0 = width * 0.1
            x1 = width * 0.9
            lines.append(OcrLine(
                text=text,
                score=round(0.95 + i * 0.01, 4),
                box=((x0, y0), (x1, y0), (x1, y1), (x0, y1)),
                width_tier=0,
            ))
        if mode in ("layout", "vl", "table", "formula"):
            margin = max(2, int(width * 0.05))
            third = max(1, height // 3)
            blocks = (
                {
                    "index": 0, "type": "title", "label": "doc_title", "score": 0.98,
                    "box": [margin, margin, max(margin + 1, width - margin), max(margin + 1, third - margin)],
                    "text": texts[0], "lines": lines[0:1], "task": "OCR:",
                },
                {
                    "index": 1, "type": "text", "label": "text", "score": 0.98,
                    "box": [margin, third, max(margin + 1, width - margin), max(third + 1, 2 * third - margin)],
                    "text": texts[1], "lines": lines[1:2], "task": "OCR:",
                },
                {
                    "index": 2, "type": "table", "label": "table", "score": 0.98,
                    "box": [margin, 2 * third, max(margin + 1, width - margin), max(2 * third + 1, height - margin)],
                    "text": f"| 列 A | 列 B |\n| --- | --- |\n| {texts[2]} | 100 |",
                    "lines": lines[2:3], "task": "Table Recognition:",
                },
            )
            markdown = f"# {texts[0]}\n\n{texts[1]}\n\n| 列 A | 列 B |\n| --- | --- |\n| {texts[2]} | 100 |"
            return OcrResult(
                text=markdown, lines=lines, det_ms=0.0, rec_ms=2.0,
                width=width, height=height, mode=mode,
                blocks=blocks, layout_ms=0.0, vl_ms=2.0, vl_tokens=32,
            )
        return OcrResult(
            text="\n".join(texts), lines=lines, det_ms=0.0, rec_ms=2.0,
            width=width, height=height, mode="lines", vl_ms=2.0, vl_tokens=16,
        )

    async def close(self) -> None:
        return None
