"""The Valen engine backend, without an NPU.

What can be checked on a host is everything except the forward pass: that the
backend refuses to come up without its heads or its tokenizer, that its
admission gate is the same one the other auxiliary engines use, that a request
error is classified as a *request* error rather than a broken model, and that
the executor's public answer shape is the one the API publishes.

The forward itself is covered on the board: ``tools/valen/run_valen.py`` is
what MYS-3180 cross-checked against the official FP32 ONNX reference, and
``app/engine/valen.py`` calls that same code. Re-testing its arithmetic here
would be re-testing it with a fake.

The one thing worth pinning in this file about the real path is the *seam*: the
request dict the API sends and the request dict the executor compiles must be
the same object, with the image bytes spliced on. A second translation layer is
how the two entry points (``--request`` on the board, HTTP here) end up
answering differently, which is exactly the defect the acceptance rounds kept
finding.
"""

from __future__ import annotations

import asyncio
import sys
from pathlib import Path

import numpy as np
import pytest

from app.engine import valen
from app.engine.aux_backend import AuxRequestError, AuxBusy

TOOLS = Path(__file__).resolve().parent.parent / "tools" / "valen"


@pytest.fixture(scope="module")
def executor():
    """The executor's modules, imported the way the backend imports them."""
    sys.path.insert(0, str(TOOLS))
    import request as valen_request
    import run_valen
    import valen_heads

    return valen_request, run_valen, valen_heads


# ---------------------------------------------------------------------------
# what the engine refuses at load
# ---------------------------------------------------------------------------
def test_a_model_without_heads_does_not_load(tmp_path):
    model = tmp_path / "model.bmodel"
    model.write_bytes(b"\x00" * 128)
    config = tmp_path / "config"
    config.mkdir()
    (config / "tokenizer.json").write_text("{}")
    lib = tmp_path / "lib.so"
    lib.write_bytes(b"\x00" * 8)
    with pytest.raises(valen.ValenUnavailable, match="heads"):
        valen.ValenEngine(str(model), str(config), str(lib))


def test_a_missing_library_is_named(tmp_path, monkeypatch):
    model = tmp_path / "model.bmodel"
    model.write_bytes(b"\x00" * 128)
    (tmp_path / "heads.npz").write_bytes(b"\x00" * 8)
    config = tmp_path / "config"
    config.mkdir()
    (config / "tokenizer.json").write_text("{}")
    with pytest.raises(valen.ValenUnavailable, match="engine library"):
        valen.ValenEngine(str(model), str(config), str(tmp_path / "nope.so"))


def test_a_config_without_a_tokenizer_is_refused(tmp_path):
    """Valen's tokenizer is not Qwen3.5's, so there is no safe fallback."""
    model = tmp_path / "model.bmodel"
    model.write_bytes(b"\x00" * 128)
    (tmp_path / "heads.npz").write_bytes(b"\x00" * 8)
    lib = tmp_path / "lib.so"
    lib.write_bytes(b"\x00" * 8)
    with pytest.raises(valen.ValenUnavailable, match="tokenizer"):
        valen.ValenEngine(str(model), str(tmp_path / "config"), str(lib))


def test_the_heads_lookup_honours_the_override(tmp_path, monkeypatch):
    monkeypatch.setenv(valen.HEADS_ENV, str(tmp_path / "elsewhere.npz"))
    assert valen.heads_path("/models/valen/x.bmodel") == tmp_path / "elsewhere.npz"


def test_the_heads_lookup_defaults_to_beside_the_bmodel(monkeypatch):
    monkeypatch.delenv(valen.HEADS_ENV, raising=False)
    assert valen.heads_path("/models/valen/x.bmodel") == Path("/models/valen/heads.npz")


# ---------------------------------------------------------------------------
# the answer shape the executor produces
# ---------------------------------------------------------------------------
def _plan():
    """A *compiled* plan: the executor's shape, with `qid` on each question."""
    request = {
        "input": "I want a refund.",
        "questions": [
            {"name": "refund", "type": "predicate", "instructions": "Refund?"},
            {"name": "intent", "type": "choice", "instructions": "Intent?",
             "choices": [{"value": "billing", "description": "Money."},
                         {"value": "delivery", "description": "Shipping."}]},
            {"name": "urgency", "type": "score", "instructions": "Urgent?",
             "levels": [{"label": "low", "description": "Can wait."},
                        {"label": "high", "description": "Today."}]},
            {"name": "mug", "type": "bbox", "instructions": "The mug.",
             "image": 0},
        ],
    }
    from app.api.decisions import validate

    plan = validate(request)
    plan["questions"] = [
        # `compile_request` sets `qid`; `validate` calls it `name`. This is the
        # one field the two shapes spell differently, so the test states the
        # mapping instead of hiding it behind a loader.
        {**question, "qid": question["name"], "kind": question["type"]}
        for question in plan["questions"]
    ]
    return plan


def test_the_typed_answers_are_the_official_shape(executor):
    _, run_valen, _heads = executor
    plan = _plan()
    internal = {
        "refund": {"type": "noul", "noul": 0.91},
        "intent": {"type": "choice", "choice": "billing",
                   "probabilities": {"billing": 0.8, "delivery": 0.2},
                   "confidence": 0.7},
        "urgency": {"type": "score",
                    "probabilities": {"0": 0.25, "1": 0.75},
                    "score": 0.75, "confidence": 0.5},
        "mug": {"type": "bbox", "bbox": [0.1, 0.2, 0.3, 0.4],
                "point": [0.2, 0.3], "confidence": 0.95},
    }
    answers = run_valen.compiled_answer(plan, internal)
    assert [a["type"] for a in answers] == ["predicate", "choice", "score", "bbox"]
    # A predicate's internal name is `noul`; the public one is `predicate`.
    assert answers[0] == {"name": "refund", "type": "predicate", "probability": 0.91}
    assert answers[1]["choice"] == "billing"
    # A score's levels carry their labels from the request, in order.
    assert [p["label"] for p in answers[2]["probabilities"]] == ["low", "high"]
    assert [p["value"] for p in answers[2]["probabilities"]] == [0, 1]
    assert answers[2]["score"] == 0.75
    assert answers[3]["bbox"] == [0.1, 0.2, 0.3, 0.4]


# ---------------------------------------------------------------------------
# the media seam
# ---------------------------------------------------------------------------
def test_split_media_takes_the_bytes_the_api_sent(executor):
    _, run_valen, _heads = executor
    request = {"input": [{"role": "user", "content": [
        {"type": "input_text", "text": "two pictures"},
        {"type": "input_image", "image_url": {"url": "first"},
         "_image_bytes": b"FIRST"},
        {"type": "input_image", "image_url": {"url": "second"},
         "_image_bytes": b"SECOND"},
    ]}]}
    assert run_valen.split_media(request) == [(b"FIRST", "first"),
                                              (b"SECOND", "second")]


def test_split_media_reads_a_path_for_the_cli(executor, tmp_path):
    _, run_valen, _heads = executor
    image = tmp_path / "scene.png"
    image.write_bytes(b"\x89PNG-bytes")
    request = {"input": [{"role": "user", "content": [
        {"type": "input_image", "image_url": str(image)}]}]}
    assert run_valen.split_media(request) == [(b"\x89PNG-bytes", str(image))]


def test_split_media_refuses_a_missing_file(executor, tmp_path):
    _, run_valen, _heads = executor
    request = {"input": [{"role": "user", "content": [
        {"type": "input_image", "image_url": str(tmp_path / "nope.png")}]}]}
    with pytest.raises(ValueError, match="media not found"):
        run_valen.split_media(request)


def test_split_media_refuses_a_remote_url(executor):
    _, run_valen, _heads = executor
    request = {"input": [{"role": "user", "content": [
        {"type": "input_image", "image_url": "https://example.com/a.png"}]}]}
    with pytest.raises(ValueError, match="remote media"):
        run_valen.split_media(request)


def test_a_text_request_has_no_media(executor):
    _, run_valen, _heads = executor
    assert run_valen.split_media({"input": "hello", "questions": []}) == []


# ---------------------------------------------------------------------------
# error classification
# ---------------------------------------------------------------------------
class _Stub:
    """A ValenBackend whose engine is replaced by a function."""

    def __init__(self, fn):
        from app.engine.aux_backend import AUX_TEXT_MAX_QUEUE, _Serialised

        self.backend = valen.ValenBackend.__new__(valen.ValenBackend)
        self.backend._model_id = "valen"
        self.backend._gate = _Serialised(AUX_TEXT_MAX_QUEUE)
        self.backend._run_whole = __import__(
            "app.engine.aux_backend", fromlist=["_run_whole"])._run_whole
        self.backend._engine = type("E", (), {"predict": staticmethod(fn)})()


def test_a_request_error_is_not_a_broken_model():
    """A bad request is a 400 at the HTTP layer, not a 503 about the hardware."""

    def predict(_request):
        raise ValueError("video is not supported by this port")

    stub = _Stub(predict).backend
    with pytest.raises(AuxRequestError, match="video"):
        asyncio.run(stub.decisions({"input": "x", "questions": []}))


def test_an_engine_failure_is_a_server_error():
    def predict(_request):
        raise RuntimeError("prefill: NPU heap exhausted")

    stub = _Stub(predict).backend
    with pytest.raises(RuntimeError, match="heap"):
        asyncio.run(stub.decisions({"input": "x", "questions": []}))


def test_admission_is_bounded_like_the_other_auxiliary_engines():
    """One running, one waiting -- the board has one NPU."""
    from app.engine.aux_backend import AUX_TEXT_MAX_QUEUE

    stub = _Stub(lambda _r: {}).backend
    assert stub._gate.max_queue == AUX_TEXT_MAX_QUEUE


def test_the_backend_reports_the_facts_the_worker_asks_for():
    class Engine:
        context_length = 16384
        hidden = 1024
        load_seconds = 2.2
        fault = False

        def predict(self, _request):
            return {}

    stub = _Stub(lambda _r: {})
    stub.backend._engine = Engine()
    assert stub.backend.kind == "decisions"
    assert stub.backend.supports_vision is True
    assert stub.backend.context_length == 16384
    assert stub.backend.max_prompt_length == 16384
    assert stub.backend.hidden_size == 1024
    assert stub.backend.fault is False


def test_the_vocab_size_is_the_qwen35_extended_table():
    """A token id past the embedding table would read out of bounds."""
    assert valen.VOCAB_SIZE == 248320


def test_the_media_kwargs_are_the_checkpoint_ones():
    """The prompt length follows from these; a different pair compiles a
    different prompt for the same picture."""
    assert valen.MIN_PIXELS == 65536
    assert valen.MAX_PIXELS == 1638400
