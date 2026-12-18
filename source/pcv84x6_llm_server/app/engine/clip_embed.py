"""Bounded, cancellation-safe service backend for dual-tower CLIP / SigLIP 2 embeddings."""
from __future__ import annotations

import base64

from .aux_backend import (
    AUX_TEXT_MAX_QUEUE,
    AuxRequestError,
    _default_lib_path,
    _run_whole,
    _Serialised,
)
from .clip_native import ClipEmbedder
from .cores import CoreList, core_kwargs
from .vl_embed import validate_items

DUAL_TOWER_MIXED_ITEM_ERROR = (
    "CLIP/SigLIP 双塔模型不支持单条输入同时包含图片与文本，"
    "请拆分为独立的文本项与图片项分别编码"
)


def validate_clip_items(items) -> list[dict]:
    """Validate batch inputs for a dual-tower CLIP/SigLIP model.

    Accepts pure text lists, pure image lists, or heterogeneous lists mixing
    text-only items and image-only items. Rejects any single item that carries
    both non-empty text and an image.
    """
    validated = validate_items(items)
    for item in validated:
        if item.get("text") and item.get("image") is not None:
            raise ValueError(DUAL_TOWER_MIXED_ITEM_ERROR)
    return validated


class ClipEmbedBackend:
    kind = "embedding"
    supports_vision = True

    def __init__(self, model_path, config_dir, model_id, lib_path=None, dev_id=0, max_queue=16,
                 *, core_list: CoreList = None):
        self._model_id = model_id
        self._engine = ClipEmbedder(
            model_path, config_dir, lib_path or _default_lib_path(), dev_id,
            **core_kwargs(core_list),
        )
        self._gate = _Serialised(min(max_queue, AUX_TEXT_MAX_QUEUE))
        self.hidden = self._engine.hidden
        self.seq_len = self._engine.seq_len
        self.scoring = self._engine.scoring

    @property
    def model_id(self) -> str:
        return self._model_id

    @property
    def max_prompt_length(self) -> int:
        return self.seq_len

    def input_tokens(self, text: str, instruction: str = "") -> int:
        return self._engine.input_tokens(text)

    @property
    def fault(self) -> bool:
        return self._engine.fault

    async def embed(self, texts, dimensions=None):
        return await self.embed_multimodal([{"text": t} for t in texts], dimensions)

    async def embed_multimodal(self, items, dimensions=None, instruction=None):
        try:
            validated = validate_clip_items(items)
            if dimensions is not None and dimensions != self.hidden:
                raise ValueError(
                    f"CLIP/SigLIP 双塔模型不支持维度截断（固定输出维度 {self.hidden}）"
                )
            return await _run_whole(self._gate, self._batch, validated)
        except ValueError as exc:
            raise AuxRequestError(str(exc)) from exc

    def _batch(self, items: list[dict]) -> tuple[list[list[float]], list[int]]:
        text_pos: list[int] = []
        texts: list[str] = []
        img_pos: list[int] = []
        img_blobs: list[bytes] = []

        for idx, item in enumerate(items):
            image = item.get("image")
            if image is not None:
                blob = base64.b64decode(image.partition(",")[2], validate=True)
                img_pos.append(idx)
                img_blobs.append(blob)
            else:
                text_pos.append(idx)
                texts.append(item["text"])

        # Validate all texts before any NPU launch so bad inputs fail fast.
        for s in texts:
            self._engine.tokenize(s)

        vectors: list[list[float] | None] = [None] * len(items)
        counts: list[int] = [0] * len(items)

        if img_blobs:
            img_vecs, _ = self._engine.encode_images(img_blobs)
            for pos, vec in zip(img_pos, img_vecs):
                vectors[pos] = vec
                counts[pos] = 0

        if texts:
            txt_vecs, txt_lens, _ = self._engine.encode_texts(texts)
            for pos, vec, tok_len in zip(text_pos, txt_vecs, txt_lens):
                vectors[pos] = vec
                counts[pos] = tok_len

        return [v for v in vectors if v is not None], counts

    async def close(self) -> None:
        self._engine.close()
