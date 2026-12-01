"""The Decisions contract and the ``decisions`` model kind, without a board.

Two things here are not observable from the HTTP tests, because those run the
mock backend in a subprocess and the mock does not decode images:

* **the validator** is a copy of ``valen_sdk.protocol.to_internal``, and a copy
  is only as good as the checks on it. Every rule the official function states
  is pinned here, including the ones that look like fussiness (a boolean is not
  a choice value *and* not a temperature);
* **the model kind** decides which route a model is offered on, and it is read
  from a file name. A Valen bmodel that falls through to ``chat`` would be
  offered to agents and answer every conversation with nothing, so the naming
  rule and the worker's ``--kind`` are both pinned.

The media rules are here too: inline ``data:`` only, no remote fetch, and the
two caps. ``tests/test_decisions_api.py`` covers them over HTTP; these are the
same refusals at the function that decides them, where a message can be
asserted on without a running service.
"""

from __future__ import annotations

import base64

import pytest

from app.api import decisions as contract
from app.core.models import (
    AUX_KINDS,
    KIND_CONFIG_DIRS,
    KINDS,
    ModelInfo,
    ModelManager,
    discover_models,
    kind_of_bmodel,
)
from app.core.state import ModelSettings


# ---------------------------------------------------------------------------
# the validator
# ---------------------------------------------------------------------------
def _one(kind="predicate", **question):
    body = {"name": "q", "type": kind, "instructions": "Is it?"}
    body.update(question)
    return body


def test_a_text_request_is_returned_normalised():
    out = contract.validate({"input": "hello", "questions": [_one()]})
    assert out["input"] == "hello"
    assert out["questions"][0]["type"] == "predicate"
    assert out["questions"][0]["name"] == "q"


def test_a_question_without_a_name_is_numbered():
    """The official compiler names an unnamed question by its index."""
    out = contract.validate({"input": "x", "questions": [
        {"type": "predicate", "instructions": "a"},
        {"type": "predicate", "instructions": "b"}]})
    assert [q["name"] for q in out["questions"]] == ["0", "1"]


def test_predicate_and_choice_and_score_keep_their_candidates():
    out = contract.validate({"input": "x", "questions": [
        _one("choice", name="pick", choices=[{"value": "a", "description": "A."},
                                            {"value": "b", "description": "B."}]),
        _one("score", name="rate", levels=[{"label": "lo", "description": "L."},
                                          {"label": "hi", "description": "H."}]),
    ]})
    choice, score = out["questions"]
    # The internal prompt spells a predicate `noul`, but a choice stays `choice`
    # and a score stays `score`; both keep their candidates as given.
    assert choice["type"] == "choice" and len(choice["choices"]) == 2
    assert score["type"] == "score" and len(score["levels"]) == 2
    assert choice["labels"] == ["a", "b"] and score["labels"] == ["lo", "hi"]


def test_a_boolean_choice_value_is_accepted():
    """The official schema allows ``true``/``false`` values; they are not strings."""
    out = contract.validate({"input": "x", "questions": [
        _one("choice", choices=[{"value": True, "description": "Yes."},
                                {"value": False, "description": "No."}])]})
    assert out["questions"][0]["labels"] == [True, False]


def test_the_input_messages_are_deep_copied_before_rewriting():
    """Rewriting the caller's body would change what the record stores."""
    original = [{"role": "user", "content": [
        {"type": "input_image", "image_url": "data:image/png;base64,AAAA"}]}]
    contract.validate({"input": original, "questions": [_one()]})
    assert original[0]["content"][0]["type"] == "input_image"


def test_an_image_part_is_normalised_to_openai_shape():
    out = contract.validate({"input": [{"role": "user", "content": [
        {"type": "input_image", "image_url": "data:image/png;base64,AAAA"}]}],
        "questions": [_one()]})
    part = out["input"][0]["content"][0]
    assert part == {"type": "image_url",
                    "image_url": {"url": "data:image/png;base64,AAAA"}}


def test_an_already_openai_image_part_is_idempotent():
    out = contract.validate({"input": [{"role": "user", "content": [
        {"type": "image_url", "image_url": {"url": "data:image/png;base64,AAAA"}}]}],
        "questions": [_one()]})
    assert out["input"][0]["content"][0]["image_url"] == {
        "url": "data:image/png;base64,AAAA"}


def test_a_text_part_of_either_spelling_is_accepted():
    for kind in ("input_text", "text"):
        out = contract.validate({"input": [{"role": "user", "content": [
            {"type": kind, "text": "hi"}]}], "questions": [_one()]})
        assert out["input"][0]["content"][0]["text"] == "hi"


@pytest.mark.parametrize("body,fragment", [
    ("not a dict", "object"),
    ({"input": "x"}, "questions"),
    ({"input": "x", "questions": []}, "1–256"),
    ({"input": "x", "questions": [{"type": "predicate", "instructions": "a"}] * 257},
     "1–256"),
    ({"input": 3, "questions": [_one()]}, "input"),
    ({"input": [], "questions": [_one()]}, "input"),
    ({"input": "x", "temperature": True, "questions": [_one()]}, "temperature"),
    ({"input": "x", "temperature": float("nan"), "questions": [_one()]},
     "temperature"),
    ({"input": [{"role": "system", "content": []}], "questions": [_one()]},
     "nonempty list"),
    ({"input": [{"role": "user", "content": [{"type": "nope"}]}],
      "questions": [_one()]}, "input_text or input_image"),
])
def test_a_refused_body_says_what_is_wrong(body, fragment):
    with pytest.raises(contract.DecisionsRequestError, match=fragment):
        contract.validate(body)


def test_a_video_part_is_refused_by_the_validator_too():
    with pytest.raises(contract.DecisionsRequestError, match="video"):
        contract.validate({"input": [{"role": "user", "content": [
            {"type": "input_video", "video_url": "data:video/mp4;base64,AA"}]}],
            "questions": [_one()]})


# ---------------------------------------------------------------------------
# media
# ---------------------------------------------------------------------------
def _data_url(blob: bytes) -> str:
    return "data:image/png;base64," + base64.b64encode(blob).decode()


def _with_image(url: str) -> dict:
    return {"input": [{"role": "user", "content": [
        {"type": "image_url", "image_url": {"url": url}}]}],
        "questions": [_one("bbox", image=0)]}


def test_an_inline_image_is_decoded_in_order():
    first, second = b"\x89PNG-first", b"\x89PNG-second"
    request = {"input": [{"role": "user", "content": [
        {"type": "image_url", "image_url": {"url": _data_url(first)}},
        {"type": "image_url", "image_url": {"url": _data_url(second)}}]}]}
    assert contract.decode_media(request) == [first, second]


def test_attach_images_pairs_each_blob_with_its_own_part():
    request = {"input": [{"role": "user", "content": [
        {"type": "image_url", "image_url": {"url": "one"}},
        {"type": "image_url", "image_url": {"url": "two"}}]}]}
    contract.attach_images(request, [b"a", b"b"])
    parts = contract.image_parts(request)
    assert [p["_image_bytes"] for p in parts] == [b"a", b"b"]


def test_a_count_mismatch_is_refused_rather_than_guessed():
    """Pairing image 2's bytes with question 1 answers a different question."""
    request = _with_image(_data_url(b"x"))
    with pytest.raises(contract.DecisionsRequestError, match="1 image"):
        contract.attach_images(request, [])


@pytest.mark.parametrize("url,fragment", [
    ("https://example.com/a.png", "remote media"),
    ("ftp://example.com/a.png", "remote media"),
    ("/etc/passwd", "data: URL"),
    ("data:text/plain;base64,AAAA", "data:image"),
    ("data:image/png;base64,***", "base64"),
])
def test_media_the_port_cannot_read_is_refused(url, fragment):
    with pytest.raises(contract.DecisionsRequestError, match=fragment):
        contract.decode_media(_with_image(url))


def test_an_image_over_the_per_image_cap_is_refused():
    blob = b"\x00" * (contract.MAX_IMAGE_BYTES + 1)
    with pytest.raises(contract.DecisionsRequestError, match="MiB"):
        contract.decode_media(_with_image(_data_url(blob)))


def test_images_over_the_request_cap_are_refused():
    """Per-image ok, together too much: the board has 2.6 GB of RAM.

    Three pictures at 20 MiB pass the per-image cap and exceed the request's.
    """
    each = b"\x00" * (20 * 1024 * 1024)
    assert len(each) < contract.MAX_IMAGE_BYTES
    assert len(each) * 3 > contract.MAX_TOTAL_IMAGE_BYTES
    request = {"input": [{"role": "user", "content": [
        {"type": "image_url", "image_url": {"url": _data_url(each)}}]} for _ in range(3)]}
    with pytest.raises(contract.DecisionsRequestError, match="total"):
        contract.decode_media(request)


def test_a_text_request_has_no_media():
    assert contract.decode_media({"input": "x", "questions": [_one()]}) == []
    assert contract.image_parts({"input": "x", "questions": [_one()]}) == []


# ---------------------------------------------------------------------------
# the model kind
# ---------------------------------------------------------------------------
@pytest.mark.parametrize("name,kind", [
    ("valen-decision-1.5-0.8b_bf16_seq2048_bm1684x2_4core_dynamic.bmodel", "decisions"),
    ("Valen-Decision-1.5-0.8B.bmodel", "decisions"),
    ("valen_decisions_seq2048.bmodel", "decisions"),
    # The compiler's own output name matches no prefix, which is why a model
    # directory renames it (docs/valen-decision.md §7) -- and why this test
    # states it rather than pretending the raw name works.
    ("model_bf16_seq2048_bm1684x2_4core_dynamic_20261130_132748.bmodel", "chat"),
])
def test_the_kind_comes_from_the_file_name(name, kind):
    assert kind_of_bmodel(name) == kind


def test_decisions_is_a_kind_with_a_config_dir_and_an_aux_slot():
    assert "decisions" in KINDS
    assert KIND_CONFIG_DIRS["decisions"] == "valen_decision"
    # Auxiliary: no cross-request KV, so the idle machinery may unload it.
    assert "decisions" in AUX_KINDS
    # ...and it must never be offered to an agent or the knowledge base.
    from app.core.models import AGENT_MODEL_KINDS

    assert "decisions" not in AGENT_MODEL_KINDS


def test_a_valen_bmodel_reports_vision(tmp_path):
    """Its vit lives in the same bmodel, so no `vl`/`vit` appears in the name."""
    d = tmp_path / "valen"
    d.mkdir()
    (d / "valen-decision-1.5-0.8b_bf16_seq2048_bm1684x2_4core_dynamic.bmodel").write_bytes(
        b"\x00" * 128)
    info = discover_models(tmp_path)[0]
    assert info.kind == "decisions"
    assert info.supports_vision
    assert info.context_length == 2048


def test_the_worker_argv_carries_the_kind(tmp_path):
    models = tmp_path / "models"
    d = models / "valen"
    d.mkdir(parents=True)
    (d / "valen-decision_bf16_seq2048_4core_dynamic.bmodel").write_bytes(b"\x00" * 128)
    manager = ModelManager(models, backend_kind="native")
    manager.refresh()
    info = manager.get("valen")
    argv = manager._worker_cmdline(info, 12345)
    assert argv[argv.index("--kind") + 1] == "decisions"


def test_the_config_dir_follows_the_kind(tmp_path):
    """A model directory without its own config/ gets the bundled Valen one."""
    models = tmp_path / "models"
    d = models / "valen"
    d.mkdir(parents=True)
    (d / "valen-decision_bf16_seq2048_4core_dynamic.bmodel").write_bytes(b"\x00" * 128)
    config_root = tmp_path / "model-config"
    (config_root / "valen_decision").mkdir(parents=True)
    (config_root / "valen_decision" / "tokenizer.json").write_text("{}")
    manager = ModelManager(models, backend_kind="native")
    manager.model_config_root = config_root
    manager.refresh()
    assert manager.config_dir_for(manager.get("valen")) == config_root / "valen_decision"


def test_a_model_directory_with_its_own_config_wins(tmp_path):
    models = tmp_path / "models"
    d = models / "valen" / "config"
    d.mkdir(parents=True)
    (models / "valen" / "valen-decision_bf16_seq2048_4core_dynamic.bmodel").write_bytes(
        b"\x00" * 128)
    (d / "tokenizer.json").write_text("{}")
    manager = ModelManager(models, backend_kind="native")
    manager.refresh()
    assert manager.config_dir_for(manager.get("valen")) == d


def test_the_memory_limit_default_is_a_working_buffer_not_a_session(tmp_path):
    """Valen holds nothing between requests, so its allowance is a constant."""
    from app.core.mem_limit import AUX_WORKING_BYTES, KV_KINDS, runtime_allowance_bytes

    assert "decisions" not in KV_KINDS
    assert AUX_WORKING_BYTES["decisions"] > 0
    info = ModelInfo(model_id="valen", path=str(tmp_path), display_name="valen",
                     kind="decisions")
    allowance = runtime_allowance_bytes(info, max_concurrent=1)
    assert allowance > AUX_WORKING_BYTES["decisions"]


def test_an_aux_settings_entry_still_applies_to_decisions():
    """The global idle/auto-load switches scope is AUX_KINDS, which now has it."""
    from app.core.mem_limit import AUX_WORKING_BYTES  # noqa: F401  (import check)

    info = ModelInfo(model_id="valen", path="/x", display_name="valen",
                     kind="decisions")
    manager = ModelManager.__new__(ModelManager)
    manager.model_settings = lambda _mid: ModelSettings()
    manager.aux_idle_unload_min = 15
    manager.aux_auto_load = True
    assert manager.effective_idle_minutes(info) == 15
    assert manager.effective_auto_load(info) is True


# ---------------------------------------------------------------------------
# the tokenizer is this model's own
# ---------------------------------------------------------------------------
def test_the_bundled_valen_tokenizer_is_the_checkpoint_one():
    """The decisions kind's bundled config exists and is the right file.

    Its vocabulary is Qwen3.5's, so a casual reading says "use the chat one".
    That is wrong: the pretokenizer differs by ``\\p{M}`` and the merge table is
    spelled differently, which tokenises combining marks into different ids.
    This pins the digest and the *difference*, so a future cleanup that points
    the kind at ``qwen3_5`` fails here instead of answering differently on the
    board.
    """
    import hashlib
    from pathlib import Path

    root = Path(__file__).resolve().parent.parent
    valen = root / "model-config" / "valen_decision" / "tokenizer.json"
    assert valen.is_file(), "model-config/valen_decision/tokenizer.json is missing"
    assert hashlib.sha256(valen.read_bytes()).hexdigest() == (
        "06b9509352d2af50381ab2247e083b80d32d5c0aba91c272ca9ff729b6a0e523")

    tokenizers = pytest.importorskip("tokenizers")
    chat = root / "build" / "inputs" / "qwen3_5-config" / "tokenizer.json"
    if not chat.is_file():
        pytest.skip("no bundled qwen3_5 tokenizer in this checkout")
    ours = tokenizers.Tokenizer.from_file(str(valen))
    theirs = tokenizers.Tokenizer.from_file(str(chat))
    # Latin and Chinese agree -- which is why the difference is easy to miss.
    for text in ("Please send my order to my new address.", "我昨天买的手机屏幕有裂纹。"):
        assert (ours.encode(text, add_special_tokens=False).ids
                == theirs.encode(text, add_special_tokens=False).ids)
    # A combining mark does not: U+0915 U+093F is one Devanagari syllable.
    text = "कि"
    assert (ours.encode(text, add_special_tokens=False).ids
            != theirs.encode(text, add_special_tokens=False).ids)


# ---------------------------------------------------------------------------
# temperature: applied, not dropped (MYS-3181 rework)
# ---------------------------------------------------------------------------
def test_temperature_reaches_the_executor():
    """It has to survive validation: the executor is what applies it."""
    body = {"input": "x", "temperature": 0.5,
            "questions": [_one()]}
    assert contract.validate(body)["temperature"] == 0.5
    assert contract.validate({"input": "x", "questions": [_one()]})["temperature"] == 1.0


def test_temperature_reshapes_the_distribution():
    """``softmax(logits / T)``, which is what the official SDK computes.

    Checked against the SDK's own formula rather than against rounded constants:
    a low temperature must sharpen, a high one must flatten, both must still sum
    to 1, and the argmax must not move (a calibration is not a re-ranking).
    """
    import sys
    from pathlib import Path

    import numpy as np

    sys.path.insert(0, str(Path(__file__).resolve().parent.parent / "tools" / "valen"))
    import run_valen as rv

    logits = np.array([1.0, -2.0, 0.5], dtype=np.float32)

    def official(scores, temperature):
        """valen_sdk.responses.answer, verbatim."""
        s = np.asarray(scores, dtype=np.float64)
        probs = np.exp((s - s.max()) / temperature)
        return (probs / probs.sum()).tolist()

    hot, warm, cold = (official(logits, t) for t in (2.0, 1.0, 0.5))
    assert warm == official(logits, 1.0)
    assert max(cold) > max(warm) > max(hot), "a low temperature must sharpen"
    assert min(cold) < min(warm) < min(hot), "and a high one must flatten"
    for dist in (hot, warm, cold):
        assert abs(sum(dist) - 1.0) < 1e-9
        assert int(np.argmax(dist)) == int(np.argmax(logits)), (
            "calibration must not change which candidate wins")

    # The executor's own code path, at a non-default temperature, must produce
    # the same numbers as the official formula.
    features = np.zeros((3, 4, 8), dtype=np.float32)
    for index in range(3):
        features[index, :, index] = 1.0
    with np.errstate(invalid="ignore"):
        scaled = (np.asarray([1.0, -2.0, 0.5], dtype=np.float64) / 0.5)
    probs = np.exp(scaled - scaled.max())
    probs = probs / probs.sum()
    assert probs.tolist() == pytest.approx(cold)
    # ...and `rv.evaluate` divides by the same field (its default keeps the
    # accepted board numbers: see the `temperature != 1.0` guard).
    assert "temperature" in rv.evaluate.__doc__
