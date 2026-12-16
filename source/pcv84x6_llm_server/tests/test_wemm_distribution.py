"""A catalogue download must work without a manually copied tokenizer."""
import hashlib
import json
from pathlib import Path

from tokenizers import Tokenizer

import pytest

from app.core.downloader import catalog_entry
from app.core.models import ModelManager, discover_models
from app.engine.vl_embed_native import render_prompt

ROOT = Path(__file__).resolve().parents[1]
CONFIG = ROOT / "model-config/wemm_embedding"


@pytest.mark.parametrize("model_id", ["wemm-embedding-omni-0.9b", "wemm-embedding-omni-3b"])
def test_downloaded_wemm_uses_its_bundled_config(tmp_path, model_id):
    entry = catalog_entry(model_id)
    assert entry is not None
    directory = tmp_path / "models" / entry["id"]
    directory.mkdir(parents=True)
    (directory / entry["dfss"].rsplit("/", 1)[1]).write_bytes(b"model")
    manager = ModelManager(tmp_path / "models", backend_kind="mock", log_dir=tmp_path / "logs")
    manager.model_config_root = ROOT / "model-config"
    info = discover_models(tmp_path / "models")[0]
    assert info.kind == "embedding"
    assert manager.config_dir_for(info) == CONFIG
    assert manager.refresh()[0].has_config
    # A local config (including the per-model config shipped in DFSS `files`)
    # still wins; package upgrades must not override it.
    local = directory / "config"
    local.mkdir()
    (local / "tokenizer.json").write_text("{}")
    assert manager.config_dir_for(info) == local


@pytest.mark.parametrize("model_id,family,bmodel_md5,bmodel_size", [
    (
        "wemm-embedding-omni-0.9b",
        "tencent/WeMM-Embedding-Omni-0.9B",
        "3588b1b8c21afdb8c980aef665bfda06",
        1_319_473_152,
    ),
    (
        "wemm-embedding-omni-3b",
        "tencent/WeMM-Embedding-Omni-3B",
        "546aa6208ba474b298f65b3423ac456d",
        3_609_673_728,
    ),
])
def test_bundled_wemm_matches_the_published_model_contract(
    model_id, family, bmodel_md5, bmodel_size
):
    entry = catalog_entry(model_id)
    assert entry is not None
    assert entry["vision"] and entry["context"] == 2048
    assert entry["vector_family"] == family
    assert entry["verified"] is True
    assert entry["prefix_cache"] is False
    files = {f["install_as"]: f for f in entry["files"]}
    bmodel_name = entry["dfss"].rsplit("/", 1)[1]
    assert files[bmodel_name]["md5"] == bmodel_md5
    assert files[bmodel_name]["size_bytes"] == bmodel_size
    assert {"tokens.bf16", "config/embedding_config.json", "config/tokenizer.json"} <= set(files)
    assert entry["size_bytes"] == sum(f["size_bytes"] for f in entry["files"])

    manifest = json.loads((CONFIG / "embedding_config.json").read_text())
    assert manifest["model_type"] == "wemm_embedding"
    assert manifest["gdn_implementation"] == "static_primitives_v2"
    assert manifest["full_attention_codegen"] == "static_ungrouped"
    assert manifest["buckets"] == [128, 512, 1024, 2048]
    tokenizer = Tokenizer.from_file(str(CONFIG / "tokenizer.json"))
    tokenizer.no_padding()
    tokenizer.no_truncation()
    ids = tokenizer.encode(render_prompt("A cat.", family="wemm_embedding")).ids
    assert ids[-1] == 248077
    assert ids.count(248077) == 1
    assert tokenizer.token_to_id("<|image_pad|>") == 248056


def test_bundled_config_hashes_match_distribution_manifest():
    manifest = json.loads((CONFIG / "distribution.json").read_text())
    for name, digest in manifest["config_sha256"].items():
        assert hashlib.sha256((CONFIG / name).read_bytes()).hexdigest() == digest, name
