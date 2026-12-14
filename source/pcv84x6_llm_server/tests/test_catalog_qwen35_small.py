"""The three dense Qwen3.5 catalogue entries (MYS-2754).

A one-click download is only as good as its catalogue entry: every field the
downloader, the console and the update path read has to be present *and* right,
and the entry is written once by hand and then never touched again. These tests
pin the parts that would fail silently rather than loudly:

* a missing ``dflag`` or ``dfss`` would make the entry undownloadable -- the
  console would offer a card that cannot be installed;
* a wrong ``kind`` would show a chat model under the wrong endpoint;
* ``context`` drives what ``/v1/models`` reports, so an entry that claims less
  than the build supports would have agents truncate prompts for no reason;
* ``vision`` is what keeps the attachment button enabled on a model whose file
  name says nothing about images (``tests/test_agent_model_matrix.py`` relies
  on this for every chat entry).
"""

from __future__ import annotations

import re

import pytest

from app.agents.spec import url_filename
from app.core.downloader import (
    CATALOG,
    QWEN35_4B_128K_ARTIFACTS,
    QWEN35_9B_128K_ARTIFACTS,
    REQUIRED_FILES,
    catalog_entry,
)
from app.core.models import KIND_CONFIG_MARKER, kind_of_bmodel

#: The three ids MYS-2754 adds, with the facts the builds were compiled to.
NEW_ENTRIES = {
    "qwen3.5-9b-128k": {"quant": "w4", "vision": True},
    "qwen3.5-4b-128k": {"quant": "w4", "vision": True},
}

#: An md5 in the catalogue is either the real digest or a placeholder standing
#: in for one the release owner has not uploaded yet. A placeholder is allowed
#: to exist in the source tree but must be recognisable, so this test can tell
#: "not filled in yet" from "filled in wrongly" -- and ``test_the_digest_is_set``
#: below fails loudly on the former at release time.
_PLACEHOLDER = re.compile(r"^PENDING-[A-Z0-9-]+$")
_MD5 = re.compile(r"^[0-9a-f]{32}$")


@pytest.mark.parametrize("model_id", sorted(NEW_ENTRIES))
def test_every_required_field_is_present(model_id):
    entry = catalog_entry(model_id)
    assert entry is not None, model_id
    for field in ("id", "kind", "title", "dfss", "files", "required_files",
                  "size_bytes", "vision", "verified", "context", "prefix_cache"):
        assert field in entry, (model_id, field)


@pytest.mark.parametrize("model_id", sorted(NEW_ENTRIES))
def test_the_kind_is_chat(model_id):
    """The issue's explicit acceptance criterion: these are conversational.

    Both halves matter -- the declared ``kind`` (what the console labels before
    the file exists) and the one the bmodel name implies (what the scan derives
    after). The catalogue test in ``test_model_kind.py`` checks they agree; this
    one checks the value they agree *on*.
    """
    entry = catalog_entry(model_id)
    assert entry["kind"] == "chat"
    assert kind_of_bmodel(url_filename(entry["dfss"])) == "chat"


@pytest.mark.parametrize("model_id", sorted(NEW_ENTRIES))
def test_the_bmodel_name_carries_the_facts_the_entry_claims(model_id):
    """128k, 4 core static fused, and vision, all visible in the entry."""
    entry = catalog_entry(model_id)
    name = url_filename(entry["dfss"]).lower()
    assert entry["context"] == 131072
    assert f"_seq{entry['context']}_" in name
    assert "4core_fused4" in name
    assert entry["vision"] is True


@pytest.mark.parametrize("model_id", sorted(NEW_ENTRIES))
def test_the_quantisation_in_the_name_matches_the_title(model_id):
    """``w4bf16`` in the name, "int4" in the title, ``bf16`` for the bf16 build.

    The user reads the title in the console; the name is what lands on disk and
    what the precision report is about. The two disagreeing is how a w4 build
    gets mistaken for the from-float reference.
    """
    entry = catalog_entry(model_id)
    name = url_filename(entry["dfss"]).lower()
    spec = NEW_ENTRIES[model_id]
    if spec["quant"] == "w4":
        assert "_w4bf16_" in name, name
        assert "int4" in entry["title"], entry["title"]
    else:
        assert "_bf16_" in name, name
        assert "_w4bf16_" not in name
        assert "bf16" in entry["title"], entry["title"]


@pytest.mark.parametrize("model_id", sorted(NEW_ENTRIES))
def test_the_bundle_declares_required_files_and_valid_digests(model_id):
    """Every multi-file fused4 artifact carries exact size, valid MD5 and required_files."""
    entry = catalog_entry(model_id)
    assert entry["dfss"].startswith(
        f"open@sophgo.com:/tools/cv84x6_llm_server/{model_id}/"), entry["dfss"]
    files = entry["files"]
    expected = (
        QWEN35_9B_128K_ARTIFACTS if model_id == "qwen3.5-9b-128k"
        else QWEN35_4B_128K_ARTIFACTS
    )
    assert len(files) == len(expected) == 8
    install_paths = [f["install_as"] for f in files]
    assert entry["required_files"] == list(REQUIRED_FILES[model_id]) == install_paths
    for required in ("embed_bf16.bin", "model-manifest.json", "config/config.json", "config/tokenizer.json"):
        assert required in install_paths
    for f in files:
        assert f["dfss"].startswith(
            f"open@sophgo.com:/tools/cv84x6_llm_server/{model_id}/"), f
        assert _MD5.match(f["md5"] or ""), (model_id, f)
        assert f["size_bytes"] > 0, (model_id, f)
    assert entry["size_bytes"] == sum(f["size_bytes"] for f in files)


def test_the_chat_config_marker_exists_for_these_entries():
    """A chat download has no ``config/`` of its own, so the bundled one serves.

    ``config_dir_for`` falls back to it, and a kind whose marker file is missing
    gives the worker an empty ``--config-path``. The marker name is the contract
    between the catalogue entry's kind and what the release ships.
    """
    assert KIND_CONFIG_MARKER["chat"] == "tokenizer.json"


def test_the_4b_bf16_build_is_no_longer_offered():
    """Dropped in v0.6.32 (user decision): same memory as the 9B w4, half its speed."""
    assert "qwen3.5-4b-bf16-128k" not in {m["id"] for m in CATALOG}
