import hashlib
import json

from app.core import downloader as dl
from app.core.models import discover_models
from tests.test_valen_download import app, client, _download, _fake_transport
from app.core.downloader import catalog_entry, catalog_files, missing_required


def test_huihui_download_card_requests_complete_pinned_bundle(tmp_path):
    model = "huihui-qwen3.6-35b-a3b-128k-r10"
    entry = catalog_entry(model)
    assert entry is not None
    assert entry["context"] == 131072 and entry["vision"] and entry["prefix_cache"]
    files = catalog_files(model, entry["dfss"])
    assert len(files) == 10
    assert files[0]["install_as"].endswith("_4core_fused4.bmodel")
    required = set()
    for item in files:
        relative = item["target"].removeprefix(
            f"open@sophgo.com:/tools/cv84x6_llm_server/{model}/")
        assert relative == (item["install_as"] or item["name"])
        assert item["size_bytes"] > 0 and len(item["md5"]) == 32
        assert not item["dflag"]
        required.add(relative)
    assert {"model-manifest.json", "embed_bf16.bin", "config/chat_template.jinja",
            "config/tokenizer.json", "config/processor_config.json"} <= required
    assert set(missing_required(model, tmp_path)) == required
    assert entry["size_bytes"] == sum(item["size_bytes"] for item in files)


def test_huihui_download_retry_and_chat(client, tmp_path, monkeypatch):
    model = "huihui-qwen3.6-35b-a3b-128k-r10"
    original = catalog_entry(model)
    assert original is not None
    files = []
    payloads = {}
    for item in original["files"]:
        name = item["install_as"].split("/")[-1]
        body = b"{}" if name.endswith(".json") else name.encode()
        if name == "embed_bf16.bin":
            body = b"EMBF" + bytes(12)
        elif name == "config.json":
            body = json.dumps({"model_type": "qwen3_5_moe"}).encode()
        elif name == "model-manifest.json":
            body = json.dumps({
                "indexer": "qwen36-moe-fused4", "model": original["files"][0]["install_as"],
                "capacity": 131072, "network_count": 101, "hidden_size": 2048,
                "num_layers": 40, "has_vit": True, "embed_file": "embed_bf16.bin",
                "embed_layout": "cpu_bf16",
            }).encode()
        payloads[name] = body
        files.append({**item, "md5": hashlib.md5(body).hexdigest(), "size_bytes": len(body)})
    entry = {**original, "files": files, "size_bytes": sum(map(len, payloads.values()))}
    monkeypatch.setattr(dl, "CATALOG", [entry if e is original else e for e in dl.CATALOG])
    _fake_transport(monkeypatch, payloads, corrupt={"config.json"})
    assert "md5" in _download(client, entry, expect_state="error")["message"]
    _fake_transport(monkeypatch, payloads)
    assert _download(client, entry)["files_done"] == 10
    rows = client.get("/api/catalog").json()["models"]
    assert next(row for row in rows if row["id"] == model)["installed"]
    directory = tmp_path / "models" / model
    stray = directory / "previous-build.bmodel"
    stray.write_bytes(b"obsolete")
    info, = discover_models(directory.parent)
    assert info.bmodel_files == [files[0]["install_as"]]
    assert info.qwen36_volume and info.has_config and info.supports_vision
    assert not info.supports_sampling and info.context_length == 131072
    assert client.post(f"/api/models/{model}/load").status_code == 200
    key = client.post("/api/keys", json={"name": "huihui-test"}).json()["key"]
    response = client.post("/v1/chat/completions", headers={"Authorization": f"Bearer {key}"},
                           json={"model": model, "messages": [{"role": "user", "content": "hello"}],
                                 "max_tokens": 4})
    assert response.status_code == 200, response.text
    assert response.json()["choices"][0]["message"]["role"] == "assistant"
    assert client.post(f"/api/models/{model}/unload").status_code == 200
    embed = directory / "embed_bf16.bin"
    embed.write_bytes(b"!" * embed.stat().st_size)  # same size as the verified embedding
    refusal = client.post(f"/api/models/{model}/load")
    assert refusal.status_code == 409 and "embed_bf16.bin" in refusal.text
    embed.unlink()
    rows = client.get("/api/catalog").json()["models"]
    assert not next(row for row in rows if row["id"] == model)["installed"]
    refusal = client.post(f"/api/models/{model}/load")
    assert refusal.status_code == 409 and "embed_bf16.bin" in refusal.text


def test_huihui_embedding_header_is_model_specific(tmp_path):
    name = "embed_w8.bin"
    directory = tmp_path / dl.HUIHUI_ID
    directory.mkdir()
    for header, owner, other in (
        (b"EMW8", dl.HUIHUI_ID, dl.QWEN4_128K_ID),
        (b"EMW8", dl.QWEN36_128K_ID, dl.HUIHUI_QWEN4_128K_ID),
        (b"EMW8", dl.QWEN35_9B_128K_ID, dl.MINICPMV47_128K_ID),
        (b"EMW8", dl.QWEN35_4B_128K_ID, dl.QWEN4_128K_ID),
        (b"8BME", dl.QWEN4_128K_ID, dl.HUIHUI_ID),
        (b"8BME", dl.HUIHUI_QWEN4_128K_ID, dl.QWEN36_128K_ID),
        (b"8BME", dl.MINICPMV47_128K_ID, dl.QWEN35_9B_128K_ID),
    ):
        (directory / name).write_bytes(header)
        files = [{"dfss": f"x/{name}", "install_as": name, "size_bytes": len(header),
                  "md5": hashlib.md5(header).hexdigest()}]
        manager = dl.DownloadManager(tmp_path)
        assert manager.check_catalog_bundle({"id": owner, "files": files}, directory) == ([], [])
        # A matching MD5 and a saved stamp for a different format cannot override the header.
        other_entry = {"id": other, "files": files}
        assert manager.check_catalog_bundle(other_entry, directory) == ([], [name])
        assert dl.DownloadManager(tmp_path).check_catalog_bundle(other_entry, directory) == ([], [name])
