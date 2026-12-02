import hashlib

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
    assert len(files) == 11
    required = set()
    for item in files:
        relative = item["target"].removeprefix(
            f"open@sophgo.com:/tools/cv84x6_llm_server/{model}/")
        assert relative == (item["install_as"] or item["name"])
        assert item["size_bytes"] > 0 and len(item["md5"]) == 32
        assert not item["dflag"]
        required.add(relative)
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
        payloads[name] = body
        files.append({**item, "md5": hashlib.md5(body).hexdigest(), "size_bytes": len(body)})
    entry = {**original, "files": files, "size_bytes": sum(map(len, payloads.values()))}
    monkeypatch.setattr(dl, "CATALOG", [entry if e is original else e for e in dl.CATALOG])
    _fake_transport(monkeypatch, payloads, corrupt={"config.json"})
    assert "md5" in _download(client, entry, expect_state="error")["message"]
    _fake_transport(monkeypatch, payloads)
    assert _download(client, entry)["files_done"] == 11
    rows = client.get("/api/catalog").json()["models"]
    assert next(row for row in rows if row["id"] == model)["installed"]
    directory = tmp_path / "models" / model
    stray = directory / "previous-build.bmodel"
    stray.write_bytes(b"obsolete")
    info, = discover_models(directory.parent)
    assert info.bmodel_files == [files[0]["install_as"]]
    assert client.post(f"/api/models/{model}/load").status_code == 200
    key = client.post("/api/keys", json={"name": "huihui-test"}).json()["key"]
    response = client.post("/v1/chat/completions", headers={"Authorization": f"Bearer {key}"},
                           json={"model": model, "messages": [{"role": "user", "content": "hello"}],
                                 "max_tokens": 4})
    assert response.status_code == 200, response.text
    assert response.json()["choices"][0]["message"]["role"] == "assistant"
    assert client.post(f"/api/models/{model}/unload").status_code == 200
    template = directory / "config" / "chat_template.json"
    template.write_bytes(b"[]")  # same size as the verified configuration
    refusal = client.post(f"/api/models/{model}/load")
    assert refusal.status_code == 409 and "chat_template.json" in refusal.text
    template.unlink()
    rows = client.get("/api/catalog").json()["models"]
    assert not next(row for row in rows if row["id"] == model)["installed"]
    refusal = client.post(f"/api/models/{model}/load")
    assert refusal.status_code == 409 and "chat_template.json" in refusal.text
