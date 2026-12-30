"""Tests for GGUF header metadata parsing, 5-modality kind detection, and legacy .bmodel warnings."""

from __future__ import annotations

import struct
from pathlib import Path

from app.core.models import (
    AUX_KINDS,
    KINDS,
    discover_legacy_bmodels,
    discover_models,
)
from app.engine.gguf_meta import (
    LEGACY_BMODEL_WARNING,
    inspect_gguf_dir,
    read_gguf_metadata,
)


def write_fake_gguf(path: Path, kv: dict[str, object] | None = None, *, pad: int = 128) -> None:
    """Write a minimal valid GGUF v3 file with the given KV metadata."""
    kv = kv or {}
    buf = bytearray()
    buf += b"GGUF"
    buf += struct.pack("<IQQ", 3, 0, len(kv))
    for k, v in kv.items():
        kb = k.encode("utf-8")
        buf += struct.pack("<Q", len(kb)) + kb
        if isinstance(v, str):
            vb = v.encode("utf-8")
            buf += struct.pack("<IQ", 8, len(vb)) + vb
        elif isinstance(v, bool):
            buf += struct.pack("<I?", 7, v)
        elif isinstance(v, int):
            buf += struct.pack("<II", 4, v)
    buf += b"\x00" * pad
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(bytes(buf))


def test_five_pure_gguf_kinds():
    assert KINDS == ("chat", "embedding", "rerank", "asr", "ocr")
    assert AUX_KINDS == ("embedding", "rerank", "asr", "ocr")


def test_gguf_header_metadata_and_vlm_discovery(tmp_path: Path):
    d = tmp_path / "qwen3.5-9b-vl"
    write_fake_gguf(
        d / "Qwen3.5-9B-Q4_K_M.gguf",
        {
            "general.architecture": "qwen35",
            "qwen35.context_length": 32768,
            "qwen35.embedding_length": 4096,
        },
    )
    write_fake_gguf(d / "mmproj-Qwen3.5-9B-BF16.gguf", {"general.architecture": "clip", "clip.has_vision_encoder": True})

    meta = read_gguf_metadata(d / "Qwen3.5-9B-Q4_K_M.gguf")
    assert meta["general.architecture"] == "qwen35"
    assert meta["qwen35.context_length"] == 32768

    bundle = inspect_gguf_dir(d)
    assert bundle is not None
    assert bundle.kind == "chat"
    assert bundle.supports_vision is True
    assert bundle.mmproj is not None and bundle.mmproj.name == "mmproj-Qwen3.5-9B-BF16.gguf"
    assert bundle.context_length == 32768
    assert bundle.quant == "Q4_K_M"


def test_sharded_gguf_missing_shard_detection(tmp_path: Path):
    d = tmp_path / "qwen3.5-35b"
    write_fake_gguf(d / "model-00001-of-00003.gguf", {"general.architecture": "qwen35moe"})
    write_fake_gguf(d / "model-00003-of-00003.gguf", {"general.architecture": "qwen35moe"})
    bundle = inspect_gguf_dir(d)
    assert bundle is not None
    assert bundle.shard_count == 3
    assert len(bundle.missing_shards) == 1
    assert "00002-of-00003" in bundle.missing_shards[0]

    models = discover_models(tmp_path)
    assert len(models) == 1
    assert models[0].has_config is False


def test_all_five_modalities_and_whisper_bin_discovery(tmp_path: Path):
    write_fake_gguf(tmp_path / "chat-m" / "Qwen3.5-4B-Q4_K_M.gguf", {"general.architecture": "qwen35"})
    write_fake_gguf(tmp_path / "emb-m" / "Qwen3-Embedding-0.6B-f16.gguf", {"general.architecture": "qwen3", "qwen3.embedding_length": 1024})
    write_fake_gguf(tmp_path / "rerank-m" / "Qwen3-Reranker-0.6B-bf16.gguf", {"general.architecture": "qwen3"})
    write_fake_gguf(tmp_path / "ocr-m" / "PaddleOCR-VL-0.9B-Q8_0.gguf", {"general.architecture": "qwen2vl"})
    write_fake_gguf(tmp_path / "ocr-m" / "mmproj-PaddleOCR-VL-BF16.gguf", {"general.architecture": "clip", "clip.has_vision_encoder": True})
    (tmp_path / "whisper-m").mkdir()
    (tmp_path / "whisper-m" / "ggml-tiny.bin").write_bytes(b"tjgg" + b"\x00" * 64)

    by_id = {m.model_id: m for m in discover_models(tmp_path)}
    assert by_id["chat-m"].kind == "chat"
    assert by_id["emb-m"].kind == "embedding"
    assert by_id["rerank-m"].kind == "rerank"
    assert by_id["ocr-m"].kind == "ocr"
    assert by_id["ocr-m"].supports_vision is True
    assert by_id["whisper-m"].kind == "asr"
    assert by_id["whisper-m"].runtime_plugin == "whisper"


def test_legacy_bmodel_detected_readonly_and_never_deleted(tmp_path: Path):
    legacy = tmp_path / "qwen4-35b-a3b-128k"
    legacy.mkdir()
    bm = legacy / "qwen4_seq128k.bmodel"
    bm.write_bytes(b"\x00" * 4096)

    assert discover_models(tmp_path) == []
    found = discover_legacy_bmodels(tmp_path)
    assert len(found) == 1
    assert found[0]["id"] == "qwen4-35b-a3b-128k"
    assert found[0]["message"] == LEGACY_BMODEL_WARNING
    assert found[0]["bmodel_files"] == ["qwen4_seq128k.bmodel"]
    # File must still exist untouched.
    assert bm.is_file() and bm.stat().st_size == 4096
