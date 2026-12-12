"""The Valen catalogue entry: three pieces, one click, and honest failure.

This is the rework half of MYS-3181. Valen is the first catalogue model whose
artifacts are not all bmodels and do not all live flat in the model directory:

    models/valen-decision-1.5-0.8b/
        valen-decision-1.5-0.8b_bf16_seq2048_…_dynamic_….bmodel
        heads.npz                       <- the Mixer/Grounding pair
        config/tokenizer.json           <- the checkpoint's own tokenizer

Three things have to be true, and each of them was wrong before this rework:

* the console's ``GET /api/catalog`` lists it at all (it listed 11 rows and
  Valen was not one of them);
* one click installs **all three, in that layout** -- a tokenizer beside the
  bmodel is a model ``ModelManager.config_dir_for`` cannot configure, so the
  console would report "installed" and the load would refuse;
* a run that lands two of three pieces, or a digest that does not match, never
  reports the model as installed, and a plain retry recovers.

The transports are driven through their real code paths with the transfer
faked (a real bmodel is 1.6 GB): `run_dfss` writes the payloads a real
download would, and everything after it -- digest verification, the install,
the completeness check, the catalogue row -- is the production code.
"""

from __future__ import annotations

import hashlib
import os
import time
from pathlib import Path

import pytest
from fastapi.testclient import TestClient

from app.core import downloader as dl
from app.core.models import discover_models
from app.main import create_app

MODEL_ID = "valen-decision-1.5-0.8b"
BMODEL = ("valen-decision-1.5-0.8b_bf16_seq2048_bm1684x2_4core_dynamic_"
          "20261130_132748.bmodel")


# ---------------------------------------------------------------------------
# fixtures
# ---------------------------------------------------------------------------
def _payloads():
    """Fake bytes per remote file name, with the digests the entry must carry."""
    return {
        BMODEL: b"bmodel" * 1000,
        "heads.npz": b"heads" * 100,
        "tokenizer.json": b"tokenizer" * 100,
    }


@pytest.fixture()
def entry(monkeypatch):
    """The real catalogue entry, with its digests matched to fake payloads.

    Everything but ``md5``/``size_bytes`` is the committed entry -- including
    ``install_as``, which is what the layout assertions are about. The real
    digests cannot be reproduced from a few KB of stand-in bytes, and a test
    that downloaded 1.7 GB to check a path would be the wrong test.
    """
    real = dl.catalog_entry(MODEL_ID)
    assert real is not None, "the Valen catalogue entry is missing"
    payloads = _payloads()
    files = []
    for item in real["files"]:
        name = item["dfss"].rsplit("/", 1)[-1]
        files.append({**item,
                      "md5": hashlib.md5(payloads[name]).hexdigest(),
                      "size_bytes": len(payloads[name])})
    patched = {**real, "files": files,
               "size_bytes": sum(len(v) for v in payloads.values())}
    index = dl.CATALOG.index(real)
    original = dl.CATALOG[index]
    dl.CATALOG[index] = patched
    try:
        yield patched, payloads
    finally:
        dl.CATALOG[index] = original


@pytest.fixture()
def app(tmp_path):
    models = tmp_path / "models"
    models.mkdir()
    application = create_app(data_dir=tmp_path / "data", models_dir=models,
                             backend_kind="mock", web_dir=tmp_path / "web")
    yield application
    application.state.audit.close()
    application.state.inference_log.close()


@pytest.fixture()
def client(app):
    with TestClient(app) as c:
        assert c.post("/api/login", json={"password": "admin"}).status_code == 200
        yield c


def _fake_transport(monkeypatch, payloads, *, corrupt: set[str] = frozenset(),
                    skip: set[str] = frozenset()):
    """Make the dfss transfer write ``payloads`` (minus ``skip``) into staging.

    ``corrupt`` files are written with a wrong body, which is what a truncated
    download or a swapped build looks like at the digest check.
    """

    async def fake_ensure(on_line=None, **_kw):
        return None

    async def fake_run(target, dest_dir, on_line=None, bootstrap=True):
        name = target.rsplit("/", 1)[-1]
        if name in skip:
            return 1, [f"ERROR {name}: connection reset"]
        body = b"wrong bytes" if name in corrupt else payloads[name]
        Path(dest_dir, name).write_bytes(body)
        return 0, ["INFO Download completed."]

    monkeypatch.setattr(dl, "ensure_dfss", fake_ensure)
    monkeypatch.setattr(dl, "run_dfss", fake_run)


def _download(client, entry, *, expect_state="done"):
    response = client.post("/api/downloads", json={
        "url": entry["dfss"], "name": entry["id"], "kind": "dfss",
        "expected_bytes": entry["size_bytes"]})
    assert response.status_code == 200, response.text
    job_id = response.json()["job"]["id"]
    for _ in range(500):
        jobs = {j["id"]: j for j in client.get("/api/downloads").json()["jobs"]}
        job = jobs[job_id]
        if job["state"] in ("done", "error", "cancelled"):
            break
        time.sleep(0.02)
    assert job["state"] == expect_state, job["message"]
    return job


# ---------------------------------------------------------------------------
# the catalogue row
# ---------------------------------------------------------------------------
def test_the_catalogue_lists_valen_as_a_decisions_model(client):
    rows = {row["id"]: row for row in client.get("/api/catalog").json()["models"]}
    assert MODEL_ID in rows, "the console cannot offer a download it does not list"
    row = rows[MODEL_ID]
    assert row["kind"] == "decisions"
    assert row["verified"] is True
    assert row["vision"] is True
    assert row["context"] == 2048
    assert row["prefix_cache"] is False, "one prefill, nothing carried between requests"
    assert row["files"] and len(row["files"]) == 3


def test_the_sizes_and_addresses_are_the_verified_ones(client):
    """The three addresses/digests come from the card, checked by re-download."""
    row = {r["id"]: r for r in client.get("/api/catalog").json()["models"]}[MODEL_ID]
    files = {Path(f["dfss"]).name: f for f in row["files"]}
    assert set(files) == {BMODEL, "heads.npz", "tokenizer.json"}
    assert files[BMODEL]["md5"] == "d322fef9d5de30b2047a05e402466b34"
    assert files[BMODEL]["size_bytes"] == 1532760064
    assert files["heads.npz"]["md5"] == "cf93a8b3f10b91f5a31321282bfc4149"
    assert files["heads.npz"]["size_bytes"] == 17927586
    assert files["tokenizer.json"]["md5"] == "4010c9c068169f29bca5d89c5d8e967c"
    assert files["tokenizer.json"]["size_bytes"] == 19989325
    # The whole set, which is what the disk check and the progress bar use.
    assert row["size_bytes"] == 1532760064 + 17927586 + 19989325
    for item in row["files"]:
        assert item["dfss"].startswith("open@sophgo.com:/tools/cv84x6_llm_server/")


def test_every_required_piece_has_an_install_path():
    """``required_files`` and ``install_as`` cannot disagree about the layout.

    The catalogue's completeness rule is stated twice -- once as where a file
    lands, once as what must be there -- and a model whose two lists disagreed
    would download cleanly and then never report as installed.
    """
    for model_id, required in dl.REQUIRED_FILES.items():
        entry = dl.catalog_entry(model_id)
        assert entry is not None, model_id
        placed = {f["install_as"] for f in dl.catalog_file_set(entry)}
        for rel in required:
            assert rel in placed, (model_id, rel, placed)


def test_an_install_path_cannot_escape_the_model_directory():
    with pytest.raises(ValueError, match="相对路径|绝对路径"):
        dl._clean_file_set([{"dfss": "a/b.bin", "install_as": "../escape"}], "x")
    with pytest.raises(ValueError, match="绝对路径"):
        dl._clean_file_set([{"dfss": "a/b.bin", "install_as": "/etc/passwd"}], "x")
    # ...and an undeclared file has no fixed destination: it lands under the
    # name that actually arrives, which a download tag may have changed.
    cleaned = dl._clean_file_set([{"dfss": "a/b.bin"}], "x")
    assert cleaned[0]["install_as"] is None


# ---------------------------------------------------------------------------
# the download
# ---------------------------------------------------------------------------
def test_one_click_installs_all_three_in_the_loadable_layout(
        client, app, tmp_path, entry, monkeypatch):
    patched, payloads = entry
    _fake_transport(monkeypatch, payloads)
    job = _download(client, patched)
    assert job["file_count"] == 3
    assert job["files_done"] == 3

    root = tmp_path / "models" / MODEL_ID
    assert (root / BMODEL).read_bytes() == payloads[BMODEL]
    assert (root / "heads.npz").read_bytes() == payloads["heads.npz"]
    # The tokenizer goes where ModelManager looks for it, not beside the bmodel.
    assert (root / "config" / "tokenizer.json").read_bytes() == payloads["tokenizer.json"]
    assert not (root / "tokenizer.json").exists()


def test_the_installed_directory_scans_as_a_loadable_decisions_model(
        client, app, tmp_path, entry, monkeypatch):
    """The proof that the layout is right: discovery + config resolution agree."""
    patched, payloads = entry
    _fake_transport(monkeypatch, payloads)
    _download(client, patched)
    # No explicit refresh: a first install must rescan. Without that the
    # catalogue answered `installed: false` immediately after a successful
    # download -- seen on 10184 with the real transfer (MYS-3181).
    info = next(m for m in app.state.models.list() if m.model_id == MODEL_ID)
    assert info.kind == "decisions"
    assert info.supports_vision is True
    assert info.context_length == 2048
    # The worker is started with this directory, and it holds the tokenizer.
    config_dir = app.state.models.config_dir_for(info)
    assert (Path(config_dir) / "tokenizer.json").is_file()
    assert Path(config_dir).parent == Path(info.path)


def test_the_console_reports_it_installed_only_when_all_pieces_are_there(
        client, app, tmp_path, entry, monkeypatch):
    patched, payloads = entry
    root = tmp_path / "models" / MODEL_ID
    root.mkdir(parents=True)
    (root / BMODEL).write_bytes(payloads[BMODEL])

    def row():
        rows = {r["id"]: r for r in client.get("/api/catalog").json()["models"]}
        return rows[MODEL_ID]

    app.state.models.refresh()
    # A bmodel alone scans as a model, and is not one: the heads and the
    # tokenizer are missing, and the row must say so by name.
    assert row()["installed"] is False
    assert sorted(row()["missing_files"]) == ["config/tokenizer.json", "heads.npz"]

    (root / "heads.npz").write_bytes(payloads["heads.npz"])
    app.state.models.refresh()
    assert row()["installed"] is False
    assert row()["missing_files"] == ["config/tokenizer.json"]

    (root / "config").mkdir()
    (root / "config" / "tokenizer.json").write_bytes(payloads["tokenizer.json"])
    app.state.models.refresh()
    assert row()["installed"] is True
    assert row()["missing_files"] is None


def test_a_partial_download_never_reports_success(
        client, app, tmp_path, entry, monkeypatch):
    """One file short: the job says which, and the model is not installed."""
    patched, payloads = entry
    _fake_transport(monkeypatch, payloads, skip={"heads.npz"})
    job = _download(client, patched, expect_state="error")
    assert "heads.npz" in job["message"]
    rows = {r["id"]: r for r in client.get("/api/catalog").json()["models"]}
    assert rows[MODEL_ID]["installed"] is False


def test_a_digest_mismatch_installs_nothing(client, app, tmp_path, entry, monkeypatch):
    patched, payloads = entry
    _fake_transport(monkeypatch, payloads, corrupt={"heads.npz"})
    job = _download(client, patched, expect_state="error")
    assert "md5" in job["message"]
    root = tmp_path / "models" / MODEL_ID
    # The bmodel may have been fetched first; what matters is that the model is
    # not reported as installed and the bad file did not land.
    assert not (root / "heads.npz").exists()
    rows = {r["id"]: r for r in client.get("/api/catalog").json()["models"]}
    assert rows[MODEL_ID]["installed"] is False


def test_a_plain_retry_recovers_after_a_failure(
        client, app, tmp_path, entry, monkeypatch):
    """The failure leaves a resumable state, and the same click fixes it."""
    patched, payloads = entry
    _fake_transport(monkeypatch, payloads, skip={"tokenizer.json"})
    _download(client, patched, expect_state="error")
    rows = {r["id"]: r for r in client.get("/api/catalog").json()["models"]}
    assert rows[MODEL_ID]["installed"] is False

    # The operator presses the same button again; nothing else changes.
    _fake_transport(monkeypatch, payloads)
    job = _download(client, patched)
    assert job["state"] == "done"
    root = tmp_path / "models" / MODEL_ID
    assert (root / "config" / "tokenizer.json").is_file()
    app.state.models.refresh()
    rows = {r["id"]: r for r in client.get("/api/catalog").json()["models"]}
    assert rows[MODEL_ID]["installed"] is True


def test_a_retry_after_a_digest_mismatch_recovers(
        client, app, tmp_path, entry, monkeypatch):
    patched, payloads = entry
    _fake_transport(monkeypatch, payloads, corrupt={BMODEL})
    _download(client, patched, expect_state="error")
    _fake_transport(monkeypatch, payloads)
    _download(client, patched)
    assert (tmp_path / "models" / MODEL_ID / BMODEL).read_bytes() == payloads[BMODEL]


def test_the_other_catalogue_entries_still_install_flat(
        client, app, tmp_path, monkeypatch):
    """The layout change must not move a model that has no layout of its own."""
    real = dl.catalog_entry("ppocrv6-medium")
    names = [f["dfss"].rsplit("/", 1)[-1] for f in real["files"]]
    payloads = {name: f"body-{i}".encode() for i, name in enumerate(names)}
    files = [{**f, "md5": hashlib.md5(payloads[name]).hexdigest(),
              "size_bytes": len(payloads[name])}
             for f, name in zip(real["files"], names)]
    index = dl.CATALOG.index(real)
    original = dl.CATALOG[index]
    dl.CATALOG[index] = {**real, "files": files}
    try:
        _fake_transport(monkeypatch, payloads)
        response = client.post("/api/downloads", json={
            "url": real["dfss"], "name": "ppocrv6-medium", "kind": "dfss",
            "expected_bytes": real["size_bytes"]})
        assert response.status_code == 200, response.text
        job_id = response.json()["job"]["id"]
        for _ in range(500):
            jobs = {j["id"]: j for j in client.get("/api/downloads").json()["jobs"]}
            if jobs[job_id]["state"] in ("done", "error", "cancelled"):
                break
            time.sleep(0.02)
        assert jobs[job_id]["state"] == "done", jobs[job_id]["message"]
        installed = sorted(p.name for p in (tmp_path / "models" / "ppocrv6-medium").iterdir())
        assert installed == sorted(names), "an entry with no install_as stays flat"
    finally:
        dl.CATALOG[index] = original


def test_the_catalogue_reports_installed_immediately_after_the_download(
        client, app, tmp_path, entry, monkeypatch):
    """No sleep, no extra poll: the download's own rescan must be enough.

    The console refreshes the catalogue as soon as a job reports `done`, so a
    row that only becomes `installed` on the next background scan shows the
    operator a successful download beside a "dfss 下载" button -- and clicking
    it again starts a second 1.75 GB transfer.
    """
    patched, payloads = entry
    _fake_transport(monkeypatch, payloads)
    _download(client, patched)
    rows = {r["id"]: r for r in client.get("/api/catalog").json()["models"]}
    assert rows[MODEL_ID]["installed"] is True
    assert rows[MODEL_ID]["missing_files"] is None


def test_the_job_reports_the_three_files_so_the_console_can_show_progress(
        client, app, tmp_path, entry, monkeypatch):
    patched, payloads = entry
    _fake_transport(monkeypatch, payloads)
    job = _download(client, patched)
    assert job["file_count"] == 3
    assert job["total_bytes"] == patched["size_bytes"]


def test_discovery_takes_the_kind_from_the_directory_when_the_file_says_nothing(
        tmp_path):
    """The downloaded bmodel keeps the compiler's name; the directory gives it."""
    root = tmp_path / "models" / MODEL_ID
    (root / "config").mkdir(parents=True)
    (root / BMODEL).write_bytes(b"\x00" * 64)
    info = discover_models(tmp_path / "models")[0]
    assert info.kind == "decisions"
    # ...and a directory whose name says nothing still uses the file's kind, so
    # every layout that existed before this change is unaffected.
    other = tmp_path / "models" / "operator-copy"
    other.mkdir()
    (other / "ppocrv6-medium-det_f16_736_bm1684x2_static.bmodel").write_bytes(b"\x00" * 64)
    kinds = {m.model_id: m.kind for m in discover_models(tmp_path / "models")}
    assert kinds["operator-copy"] == "ocr"

@pytest.mark.parametrize("rel", [BMODEL, "heads.npz", "config/tokenizer.json"])
def test_existing_install_detects_same_size_damage_and_repairs_from_catalog(
        client, app, tmp_path, entry, monkeypatch, rel):
    patched, payloads = entry
    root = tmp_path / "models" / MODEL_ID
    (root / "config").mkdir(parents=True)
    for name in (BMODEL, "heads.npz", "config/tokenizer.json"):
        (root / name).write_bytes(payloads[Path(name).name])
    app.state.models.refresh()

    reads = []
    md5_file = dl._md5_file

    def counted(path, *args):
        reads.append(path)
        return md5_file(path, *args)

    monkeypatch.setattr(dl, "_md5_file", counted)

    def row():
        return next(r for r in client.get("/api/catalog").json()["models"] if r["id"] == MODEL_ID)

    for _ in range(3):
        assert row()["installed"]
    assert len(reads) == 3
    path = root / rel
    before = path.stat()
    with path.open("r+b") as handle:
        byte = handle.read(1)[0]
        handle.seek(0)
        handle.write(bytes([byte ^ 1]))
    os.utime(path, ns=(before.st_atime_ns, before.st_mtime_ns))
    for _ in range(3):
        result = row()
        assert not result["installed"] and result["invalid_files"] == [rel]
    assert reads[3:] == [path]

    # A fresh service also detects the damage, with no download history.
    restarted = dl.DownloadManager(root.parent)
    assert restarted.check_catalog_bundle(patched, root) == ([], [rel])
    _fake_transport(monkeypatch, payloads)
    _download(client, patched)
    result = row()
    assert result["installed"] and not result["invalid_files"]
    assert path.read_bytes() == payloads[path.name]
