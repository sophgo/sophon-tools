"""Tests for dual-tower CLIP / Chinese-CLIP / SigLIP 2 recognition, routing & API."""
from __future__ import annotations

import base64
import json
import struct
import zlib
from pathlib import Path
from unittest.mock import MagicMock, patch

import pytest

from app.core.models import (
    ModelManager,
    is_clip_embedding,
    is_vl_embedding,
    kind_of_bmodel,
    read_bmodel_meta,
)
from app.engine.aux_backend import AuxRequestError
from app.engine.clip_embed import (
    DUAL_TOWER_MIXED_ITEM_ERROR,
    ClipEmbedBackend,
    validate_clip_items,
)
from app.engine.mock import MockClipEmbedBackend
from app.engine.worker import _build_aux_backend


def _make_png_data_url(w: int = 8, h: int = 8) -> str:
    def chunk(ctype: bytes, data: bytes) -> bytes:
        return (
            struct.pack(">I", len(data))
            + ctype
            + data
            + struct.pack(">I", zlib.crc32(ctype + data) & 0xFFFFFFFF)
        )

    ihdr = struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0)
    raw = b"".join(b"\x00" + b"\x40\x80\xc0" * w for _ in range(h))
    png = (
        b"\x89PNG\r\n\x1a\n"
        + chunk(b"IHDR", ihdr)
        + chunk(b"IDAT", zlib.compress(raw))
        + chunk(b"IEND", b"")
    )
    return "data:image/png;base64," + base64.b64encode(png).decode("ascii")


CLIP_FILENAMES = [
    "siglip2-base-patch16-224-bf16-4core.bmodel",
    "siglip2-so400m-patch14-384-bf16-4core.bmodel",
    "chinese-clip-vit-base-patch16-bf16-4core.bmodel",
    "clip-vit-large-patch14-bf16-4core.bmodel",
    "clip-vit-base-patch32-bf16-4core.bmodel",
    "siglip2_base_patch16_224.bmodel",
    "chinese_clip_vit_base_patch16.bmodel",
    "clip_vit_base_patch32.bmodel",
]


@pytest.mark.parametrize("filename", CLIP_FILENAMES)
def test_clip_model_kind_and_vision_detection(filename: str) -> None:
    assert kind_of_bmodel(filename) == "embedding"
    assert is_clip_embedding(filename) is True
    assert is_vl_embedding(filename) is False
    meta = read_bmodel_meta(Path(filename))
    assert meta["supports_vision"] is True


def test_existing_models_unaffected_by_clip_prefixes() -> None:
    assert kind_of_bmodel("qwen3-embedding-0.6b-fused4.bmodel") == "embedding"
    assert is_clip_embedding("qwen3-embedding-0.6b-fused4.bmodel") is False
    assert is_vl_embedding("wemm-embedding-omni-0.9b-fused4.bmodel") is True
    assert is_clip_embedding("wemm-embedding-omni-0.9b-fused4.bmodel") is False
    assert kind_of_bmodel("qwen3.5-4b-int4_w4bf16_seq131072_cv84x6_4core_fused4.bmodel") == "chat"
    assert kind_of_bmodel("qwen3-reranker-0.6b-fused4.bmodel") == "rerank"
    assert kind_of_bmodel("qwen3-asr-1.7b-fused4.bmodel") == "asr"
    assert kind_of_bmodel("ppocrv6-medium-det_bf16.bmodel") == "ocr"
    assert kind_of_bmodel("paddleocr-vl-1.8-fused4.bmodel") == "ocr_vl"
    assert kind_of_bmodel("valen-decision-1.5-fused4.bmodel") == "decisions"


def test_clip_config_dir_does_not_fallback_to_qwen3(tmp_path: Path) -> None:
    models_root = tmp_path / "models"
    model_dir = models_root / "siglip2-base-patch16-224"
    (model_dir / "config").mkdir(parents=True)
    (model_dir / "siglip2-base-patch16-224-bf16-4core.bmodel").write_bytes(b"fake")
    (model_dir / "config" / "tokenizer.json").write_text("{}")
    (model_dir / "config" / "clip_config.json").write_text(json.dumps({"model_type": "clip_dual_tower"}))

    bundled_root = tmp_path / "model-config"
    (bundled_root / "qwen3-embedding").mkdir(parents=True)
    (bundled_root / "qwen3-embedding" / "tokenizer.json").write_text("{}")

    mgr = ModelManager(models_root=models_root)
    mgr.model_config_root = bundled_root
    models = mgr.refresh()
    assert len(models) == 1
    info = models[0]
    assert info.kind == "embedding"
    assert info.supports_vision is True
    assert mgr.config_dir_for(info) == model_dir / "config"


def test_validate_clip_items_allows_separate_and_rejects_combined() -> None:
    img = _make_png_data_url()
    ok = validate_clip_items(["a cat", {"image": img}, {"text": "a dog"}])
    assert len(ok) == 3
    assert ok[0] == {"text": "a cat"}
    assert ok[1]["image"] == img and ok[1]["text"] == ""
    assert ok[2] == {"text": "a dog"}

    with pytest.raises(ValueError, match="双塔模型"):
        validate_clip_items([{"text": "a cat", "image": img}])


@pytest.mark.asyncio
async def test_mock_clip_backend_routing_and_400_errors() -> None:
    backend = MockClipEmbedBackend("siglip2-base-patch16-224", hidden=768, seq_len=64)
    img = _make_png_data_url()

    # Pure text
    vecs, toks = await backend.embed(["hello", "world"])
    assert len(vecs) == 2 and len(vecs[0]) == 768
    assert all(t > 0 for t in toks)

    # Mixed list of separate text and image items preserves order
    vecs_m, toks_m = await backend.embed_multimodal(["cat", {"image": img}, {"text": "dog"}])
    assert len(vecs_m) == 3
    assert toks_m[0] > 0 and toks_m[1] == 0 and toks_m[2] > 0

    # Single item combining text + image must fail with AuxRequestError (HTTP 400)
    with pytest.raises(AuxRequestError, match="双塔模型"):
        await backend.embed_multimodal([{"text": "cat", "image": img}])

    # Dimension truncation rejected
    with pytest.raises(AuxRequestError, match="维度截断"):
        await backend.embed(["hello"], dimensions=128)


@pytest.mark.asyncio
async def test_clip_embed_backend_preserves_mixed_batch_order() -> None:
    fake_engine = MagicMock()
    fake_engine.hidden = 4
    fake_engine.seq_len = 64
    fake_engine.scoring = {"mode": "sigmoid", "logit_scale": 100.0, "logit_bias": -10.0}
    fake_engine.fault = False
    fake_engine.tokenize.side_effect = lambda s: ([1, 2] + [0] * 62, 2)
    fake_engine.encode_images.return_value = ([[0.0, 1.0, 0.0, 0.0]], {"vision_ms": 1.0})
    fake_engine.encode_texts.return_value = (
        [[1.0, 0.0, 0.0, 0.0], [0.0, 0.0, 1.0, 0.0]],
        [3, 5],
        {"text_ms": 1.0},
    )

    with patch("app.engine.clip_embed.ClipEmbedder", return_value=fake_engine):
        backend = ClipEmbedBackend("m.bmodel", "cfg", "siglip2-base-patch16-224", lib_path="fake.so")
        img = _make_png_data_url()
        vecs, counts = await backend.embed_multimodal([
            {"text": "first"},
            {"image": img},
            {"text": "second"},
        ])
        assert vecs == [
            [1.0, 0.0, 0.0, 0.0],
            [0.0, 1.0, 0.0, 0.0],
            [0.0, 0.0, 1.0, 0.0],
        ]
        assert counts == [3, 0, 5]
        fake_engine.encode_images.assert_called_once()
        fake_engine.encode_texts.assert_called_once_with(["first", "second"])

        with pytest.raises(AuxRequestError) as exc_info:
            await backend.embed_multimodal([{"text": "bad", "image": img}])
        assert DUAL_TOWER_MIXED_ITEM_ERROR in str(exc_info.value)


def test_worker_dispatches_clip_models_to_clip_backend() -> None:
    b = _build_aux_backend(
        kind="mock",
        model_kind="embedding",
        model_id="siglip2-base",
        model_path="/models/siglip2-base/siglip2-base-patch16-224-bf16-4core.bmodel",
        config_path="/models/siglip2-base/config",
        dev_id=0,
        lib_path="",
        max_queue=4,
        context_length=64,
    )
    assert isinstance(b, MockClipEmbedBackend)


def test_clip_http_embeddings_e2e_mock(tmp_path: Path) -> None:
    from fastapi.testclient import TestClient

    from app.main import create_app

    models = tmp_path / "models"
    d = models / "siglip2-base"
    (d / "config").mkdir(parents=True)
    (d / "siglip2-base-patch16-224-bf16-4core.bmodel").write_bytes(b"fake")
    (d / "config" / "tokenizer.json").write_text("{}")
    (d / "config" / "clip_config.json").write_text(json.dumps({"model_type": "clip_dual_tower"}))

    app = create_app(
        data_dir=tmp_path / "state",
        models_dir=models,
        backend_kind="mock",
        web_dir=tmp_path / "web",
    )
    img = _make_png_data_url()
    with TestClient(app) as client:
        assert client.post("/api/login", json={"password": "admin"}).status_code == 200
        assert client.post("/api/models/siglip2-base/load").status_code == 200
        key = client.post("/api/keys", json={"name": "clip-test"}).json()["key"]
        headers = {"Authorization": f"Bearer {key}"}

        # 1. Pure text
        r_txt = client.post("/v1/embeddings", json={
            "model": "siglip2-base",
            "input": ["a photo of a cat", "一只橘猫"],
        }, headers=headers)
        assert r_txt.status_code == 200, r_txt.text
        data_txt = r_txt.json()["data"]
        assert [x["index"] for x in data_txt] == [0, 1]
        assert sum(v * v for v in data_txt[0]["embedding"]) == pytest.approx(1.0)

        # 2. Pure image
        r_img = client.post("/v1/embeddings", json={
            "model": "siglip2-base",
            "input": [{"image": img}],
        }, headers=headers)
        assert r_img.status_code == 200, r_img.text
        assert len(r_img.json()["data"]) == 1

        # 3. Mixed list (text + image + text) preserves order
        r_mix = client.post("/v1/embeddings", json={
            "model": "siglip2-base",
            "input": ["a cat", {"image": img}, {"text": "a dog"}],
        }, headers=headers)
        assert r_mix.status_code == 200, r_mix.text
        data_mix = r_mix.json()["data"]
        assert [x["index"] for x in data_mix] == [0, 1, 2]
        assert data_mix[1]["embedding"] == r_img.json()["data"][0]["embedding"]

        # 4. Single item containing BOTH text and image -> HTTP 400
        r_bad = client.post("/v1/embeddings", json={
            "model": "siglip2-base",
            "input": [{"text": "cat", "image": img}],
        }, headers=headers)
        assert r_bad.status_code == 400, r_bad.text
        assert "双塔模型" in r_bad.text

        # 5. Chat endpoint rejects embedding model -> HTTP 400
        r_chat = client.post("/v1/chat/completions", json={
            "model": "siglip2-base",
            "messages": [{"role": "user", "content": "hi"}],
        }, headers=headers)
        assert r_chat.status_code == 400


def test_clip_five_models_registered_in_catalog() -> None:
    from app.core.downloader import CATALOG, REQUIRED_FILES, catalog_entry

    expected_ids = (
        "siglip2-base-patch16-224",
        "siglip2-so400m-patch14-384",
        "chinese-clip-vit-base-patch16",
        "clip-vit-large-patch14",
        "clip-vit-base-patch32",
    )
    assert len(CATALOG) == 23
    for mid in expected_ids:
        entry = catalog_entry(mid)
        assert entry is not None, mid
        assert entry["kind"] == "embedding"
        assert entry["vision"] is True
        assert entry["verified"] is True
        install_paths = [f["install_as"] for f in entry["files"]]
        for req in REQUIRED_FILES[mid]:
            assert req in install_paths, (mid, req)
        assert entry["required_files"] == list(REQUIRED_FILES[mid])
