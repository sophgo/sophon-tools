"""End-to-end v1.0.0 pure-GGUF platform contract tests."""

from __future__ import annotations

import struct
from pathlib import Path

import pytest
from fastapi.testclient import TestClient

from app import __version__
from app.core.gguf_catalog import CATALOG
from app.engine.gguf_meta import LEGACY_BMODEL_WARNING
from app.engine.supervisor import PLUGIN_REGISTRY, list_reserved_plugins
from app.main import create_app


def _write_gguf(path: Path, kv: dict[str, object] | None = None) -> None:
    kv = kv or {}
    buf = bytearray(b"GGUF")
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
    buf += b"\x00" * 512
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(bytes(buf))


@pytest.fixture()
def v100_client(tmp_path: Path):
    models = tmp_path / "models"
    # 1. Chat + VLM GGUF
    _write_gguf(
        models / "qwen3.5-9b" / "Qwen3.5-9B-Q4_K_M.gguf",
        {"general.architecture": "qwen35", "qwen35.context_length": 32768},
    )
    _write_gguf(
        models / "qwen3.5-9b" / "mmproj-Qwen3.5-9B-BF16.gguf",
        {"general.architecture": "clip", "clip.has_vision_encoder": True},
    )
    # 2. Legacy .bmodel directory (must be reported read-only, never deleted)
    legacy = models / "qwen4-35b-a3b-128k"
    legacy.mkdir(parents=True)
    (legacy / "qwen4_seq128k.bmodel").write_bytes(b"\x00" * 4096)

    app = create_app(data_root=tmp_path, backend_kind="mock", web_dir=tmp_path / "web")
    with TestClient(app) as client:
        assert client.post("/api/login", json={"password": "admin"}).status_code == 200
        yield client, models


def test_version_and_dfss_gguf_catalog_integrity():
    assert __version__ == "1.0.0"
    assert len(CATALOG) == 29
    total_files = sum(len(entry["files"]) for entry in CATALOG)
    assert total_files == 48
    for entry in CATALOG:
        assert entry["dfss"].startswith("open@sophgo.com:/ext_model_information/LLM/GGUF/")
        assert entry["size_bytes"] == sum(f["size_bytes"] for f in entry["files"])
        for f in entry["files"]:
            assert len(f["sha256"]) == 64


def test_supervisor_plugin_registry_and_reserved_slots():
    assert "llama_server" in PLUGIN_REGISTRY
    assert "whisper" in PLUGIN_REGISTRY
    assert "audio_cpp" in PLUGIN_REGISTRY
    assert "stable_diffusion_cpp" in PLUGIN_REGISTRY
    reserved = list_reserved_plugins()
    endpoints = {p["endpoint"] for p in reserved}
    assert endpoints == {"/v1/audio/speech", "/v1/images/generations"}


def test_legacy_bmodels_readonly_warning_and_load_refusal(v100_client):
    client, models = v100_client
    r = client.get("/api/models")
    assert r.status_code == 200
    body = r.json()
    assert [m["id"] for m in body["models"]] == ["qwen3.5-9b"]
    assert len(body["legacy_bmodels"]) == 1
    leg = body["legacy_bmodels"][0]
    assert leg["id"] == "qwen4-35b-a3b-128k"
    assert leg["message"] == LEGACY_BMODEL_WARNING
    assert len(body["reserved_plugins"]) == 2

    # Attempting to load legacy .bmodel returns 409 and never deletes user file
    r_load = client.post("/api/models/qwen4-35b-a3b-128k/load")
    assert r_load.status_code == 409
    assert "GGUF" in r_load.json()["detail"]
    assert (models / "qwen4-35b-a3b-128k" / "qwen4_seq128k.bmodel").is_file()


def test_per_model_core_list_and_multi_chip_settings_and_load(v100_client):
    client, _ = v100_client
    r = client.put(
        "/api/models/qwen3.5-9b/settings",
        json={
            "core_list": [2, 3],
            "multi_mode": "tp",
            "multi_devices": [0, 1],
            "context_length": 16384,
        },
    )
    assert r.status_code == 200, r.text
    eff = r.json()["effective"]
    assert eff["core_list"] == [2, 3]
    assert eff["multi_mode"] == "tp"
    assert eff["multi_devices"] == [0, 1]
    assert eff["context_length"] == 16384

    r_load = client.post("/api/models/qwen3.5-9b/load")
    assert r_load.status_code == 200, r_load.text
    m = r_load.json()["model"]
    assert m["loaded"] is True
    assert m["core_list"] == [2, 3]
    assert m["multi_mode"] == "tp"
    assert m["multi_devices"] == [0, 1]
    assert m["supports_sampling"] is True
    assert m["supports_vision"] is True

    # Reset back to single chip and unload cleanly
    assert client.post("/api/models/qwen3.5-9b/unload").status_code == 200


def test_reserved_v1_endpoints_return_501_and_stats_exposes_topology(v100_client):
    client, _ = v100_client
    key = client.post("/api/keys", json={"name": "k"}).json()["key"]
    h = {"Authorization": f"Bearer {key}"}

    r_tts = client.post("/v1/audio/speech", headers=h, json={"model": "x", "input": "hi"})
    assert r_tts.status_code == 501
    assert r_tts.json()["error"]["code"] == "plugin_reserved"

    r_img = client.post("/v1/images/generations", headers=h, json={"model": "x", "prompt": "cat"})
    assert r_img.status_code == 501
    assert r_img.json()["error"]["code"] == "plugin_reserved"

    r_stats = client.get("/api/stats")
    assert r_stats.status_code == 200
    topo = r_stats.json()["device"]["topology"]
    assert topo["chip_count"] >= 1
    assert "llama.cpp" in topo["runtime"]
    assert [0, 1, 2, 3] in topo["core_presets"]


def test_rerank_skips_double_sigmoid_for_qwen3_normalized_scores(tmp_path):
    """Qwen3/Qwen3-VL rerankers already softmax in llama.cpp; BERT/RoBERTa raw logits still take sigmoid."""
    from app.engine.common import sigmoid
    from app.engine.gguf_backend import rerank_scores_are_normalized

    assert rerank_scores_are_normalized("qwen3", "Qwen3-Reranker-0.6B") is True
    assert rerank_scores_are_normalized("qwen3vl", "Qwen3-VL-Reranker") is True
    assert rerank_scores_are_normalized("bert", "bge-reranker-base") is False
    assert rerank_scores_are_normalized("xlmroberta", "bge-reranker-v2-m3") is False
    assert rerank_scores_are_normalized("", "Qwen3-Reranker-0.6B") is True
    assert rerank_scores_are_normalized("", "bge-reranker-v2-m3") is False

    models = tmp_path / "models"
    d = models / "qwen3-reranker"
    d.mkdir(parents=True)
    (d / "Qwen3-Reranker-0.6B-bf16.gguf").write_bytes(b"GGUF\x03\x00\x00\x00" + b"\x00" * 512)

    app = create_app(data_dir=tmp_path / "data", models_dir=models, backend_kind="mock")

    class _FakeRerankClient:
        def __init__(self, scores, normalized):
            self._scores = scores
            self._normalized = normalized

        async def rerank(self, req_id, query, documents):
            return {
                "op": "scores",
                "req_id": req_id,
                "logits": self._scores,
                "tokens": [8] * len(documents),
                "scores_normalized": self._normalized,
            }

        async def close(self):
            pass

    with TestClient(app) as client:
        assert client.post("/api/login", json={"password": "admin"}).status_code == 200
        key = client.post("/api/keys", json={"name": "rr"}).json()["key"]
        h = {"Authorization": f"Bearer {key}"}
        assert client.post("/api/models/qwen3-reranker/load").status_code == 200

        # Case A: llama.cpp Qwen3 reranker already emits [0, 1] probabilities -> NO second sigmoid!
        app.state.clients["qwen3-reranker"] = _FakeRerankClient([0.97, 0.03], normalized=True)
        r_norm = client.post("/v1/rerank", headers=h, json={
            "model": "qwen3-reranker", "query": "CV84X6", "documents": ["relevant", "irrelevant"],
        })
        assert r_norm.status_code == 200, r_norm.text
        res_norm = {x["index"]: x["relevance_score"] for x in r_norm.json()["results"]}
        assert res_norm[0] == pytest.approx(0.97, abs=1e-6)
        assert res_norm[1] == pytest.approx(0.03, abs=1e-6)

        # Case B: BERT/RoBERTa reranker emits raw logits -> apply sigmoid!
        app.state.clients["qwen3-reranker"] = _FakeRerankClient([2.5, -2.5], normalized=False)
        r_raw = client.post("/v1/rerank", headers=h, json={
            "model": "qwen3-reranker", "query": "CV84X6", "documents": ["relevant", "irrelevant"],
        })
        assert r_raw.status_code == 200, r_raw.text
        res_raw = {x["index"]: x["relevance_score"] for x in r_raw.json()["results"]}
        assert res_raw[0] == pytest.approx(sigmoid(2.5), abs=1e-6)
        assert res_raw[1] == pytest.approx(sigmoid(-2.5), abs=1e-6)


def test_runtime_plugin_naming_unified_and_whisper_recognized(tmp_path):
    """Backend ModelInfo default, gguf_meta, and Web Models.tsx all agree on llama_server / whisper."""
    from app.core.models import ModelInfo, discover_models

    assert ModelInfo(model_id="x", path="/tmp/x", display_name="x").runtime_plugin == "llama_server"

    models = tmp_path / "models"
    (models / "whisper-tiny").mkdir(parents=True)
    (models / "whisper-tiny" / "ggml-tiny.bin").write_bytes(b"lmgg" + b"\x00" * 512)
    (models / "qwen3-asr").mkdir(parents=True)
    (models / "qwen3-asr" / "Qwen3-ASR-1.7B-Q8_0.gguf").write_bytes(b"GGUF\x03\x00\x00\x00" + b"\x00" * 512)

    by_id = {m.model_id: m for m in discover_models(models)}
    assert by_id["whisper-tiny"].runtime_plugin == "whisper"
    assert by_id["qwen3-asr"].runtime_plugin == "llama_server"

    models_tsx = (Path(__file__).resolve().parent.parent / "web" / "src" / "pages" / "Models.tsx").read_text("utf-8")
    assert "m.runtime_plugin === 'whisper'" in models_tsx
    assert "whisper-server" not in models_tsx


def test_chip_topology_reads_runtime_version_dynamically(tmp_path, monkeypatch):
    """monitor.chip_topology() reads runtime/VERSION dynamically with zero hardcoded v1.4.0."""
    from app.core import monitor

    inst = tmp_path / "install"
    (inst / "runtime").mkdir(parents=True)
    (inst / "runtime" / "VERSION").write_text("1.4.1\n", encoding="utf-8")
    monkeypatch.setenv("CV84X6_INSTALL_DIR", str(inst))
    topo = monitor.chip_topology()
    assert topo["gguf_jit_version"] == "1.4.1"
    assert topo["runtime"] == "llama.cpp + libggml-cv84x6.so (v1.4.1)"

    (inst / "runtime" / "VERSION").unlink()
    topo_no_ver = monitor.chip_topology()
    assert topo_no_ver["gguf_jit_version"] is None
    assert topo_no_ver["runtime"] == "llama.cpp + libggml-cv84x6.so"


def test_packaging_and_deb_scripts_have_no_private_paths_or_stale_bmodel_checks():
    """package.sh, package_deb.sh, and test_deb.sh carry no private host paths, v1.4.0 hardcodes, or libcv84x6_llm checks."""
    root = Path(__file__).resolve().parent.parent
    for name in ("package.sh", "package_deb.sh"):
        src = (root / "scripts" / name).read_text("utf-8")
        assert "/mnt/sda3" not in src, f"private host path leaked into scripts/{name}"
        assert "1.4.0" not in src, f"hardcoded 1.4.0 version in scripts/{name}"
        assert "CV84X6_GGUF_JIT_DEB" in src

    test_deb = (root / "scripts" / "test_deb.sh").read_text("utf-8")
    assert "runtime/libexec/llama/bin/llama-server" in test_deb
    assert "runtime/libexec/llama/lib/libggml-cv84x6.so" in test_deb
    assert "runtime/libexec/whisper/bin/whisper-server" in test_deb
    assert "runtime/VERSION" in test_deb
    assert 'check "engine library is in place"' not in test_deb
