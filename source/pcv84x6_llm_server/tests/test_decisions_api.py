"""``POST /v1/decisions`` end to end, on the mock engine.

Driven through real worker subprocesses, so what is exercised is the production
path: the API's validation of the official contract, the inference key, the
record log, the worker's ``op: decisions``, and the response shape.

What the mock invents is the *numbers*; it does not invent the contract. These
tests therefore assert on the contract:

* one answer per question, in the order the questions were asked, with only the
  fields that kind has;
* a choice/score distribution that sums to 1 and whose argmax is the reported
  ``choice`` / whose expectation is the reported ``score``;
* ``output_tokens`` is 0 -- Valen does not decode, and a client that sums it
  must add nothing;
* the refusals: video, a duplicate question name, a bbox question with no image
  index, an unreadable image, the wrong model kind, and a missing key.

The media cap and the "images travel as bytes, not paths" rule are pinned in
``tests/test_decisions_contract.py``; here the request goes over HTTP.
"""

from __future__ import annotations

import base64
import json
import struct
import zlib

import pytest
from fastapi.testclient import TestClient

from app.main import create_app

MODEL = "valen-decision-1.5-0.8b"

TEXT_QUESTIONS = [
    {"name": "refund", "type": "predicate",
     "instructions": "Is the customer asking for a refund?"},
    {"name": "intent", "type": "choice",
     "instructions": "What is the customer's primary intent?",
     "choices": [
         {"value": "billing", "description": "Payment, invoice or refund issues."},
         {"value": "delivery", "description": "Shipping, tracking or address issues."},
     ]},
    {"name": "urgency", "type": "score", "instructions": "How urgent is this?",
     "levels": [{"label": "low", "description": "Can wait a week."},
                {"label": "high", "description": "Needs attention today."}]},
]


def _png(width: int = 64, height: int = 48) -> bytes:
    """A real, decodable PNG (no Pillow): the header is what the mock reads."""

    def chunk(kind: bytes, payload: bytes) -> bytes:
        return (struct.pack(">I", len(payload)) + kind + payload
                + struct.pack(">I", zlib.crc32(kind + payload) & 0xFFFFFFFF))

    raw = b"".join(b"\x00" + b"\x7f\x7f\x7f" * width for _ in range(height))
    return (b"\x89PNG\r\n\x1a\n"
            + chunk(b"IHDR", struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0))
            + chunk(b"IDAT", zlib.compress(raw))
            + chunk(b"IEND", b""))


def _data_url(blob: bytes | None = None) -> str:
    return "data:image/png;base64," + base64.b64encode(blob or _png()).decode()


@pytest.fixture()
def app(tmp_path):
    models = tmp_path / "models"
    d = models / MODEL / "config"
    d.mkdir(parents=True)
    (models / MODEL / f"{MODEL}_bf16_seq2048_bm1684x2_4core_dynamic.bmodel").write_bytes(
        b"\x00" * 4096)
    # The decisions kind's config marker is tokenizer.json; the mock never reads
    # it, but `discover_models` uses it to decide the directory is complete.
    (d / "tokenizer.json").write_text("{}")
    return create_app(data_dir=tmp_path / "data", models_dir=models,
                      backend_kind="mock", web_dir=tmp_path / "web")


@pytest.fixture()
def client(app):
    with TestClient(app) as c:
        yield c


@pytest.fixture()
def key(client) -> dict:
    assert client.post("/api/login", json={"password": "admin"}).status_code == 200
    raw = client.post("/api/keys", json={"name": "decisions"}).json()["key"]
    assert client.post(f"/api/models/{MODEL}/load").status_code == 200
    return {"Authorization": f"Bearer {raw}"}


def _ask(client, key, **body):
    payload = {"model": MODEL, "input": "I was charged twice for order 88213.",
               "questions": TEXT_QUESTIONS}
    payload.update(body)
    return client.post("/v1/decisions", headers=key, json=payload)


# ---------------------------------------------------------------------------
# the answer
# ---------------------------------------------------------------------------
def test_one_ordered_answer_per_question(client, key):
    r = _ask(client, key)
    assert r.status_code == 200, r.text
    body = r.json()
    assert body["model"] == MODEL
    assert body["object"] == "decisions"
    assert [a["name"] for a in body["answers"]] == ["refund", "intent", "urgency"]
    # The public type names, not the internal `noul` the prompt spells.
    assert [a["type"] for a in body["answers"]] == ["predicate", "choice", "score"]


def test_each_answer_carries_only_its_own_fields(client, key):
    answers = {a["name"]: a for a in _ask(client, key).json()["answers"]}
    assert set(answers["refund"]) == {"name", "type", "probability"}
    assert set(answers["intent"]) == {"name", "type", "probabilities", "choice",
                                      "confidence"}
    assert set(answers["urgency"]) == {"name", "type", "probabilities", "score",
                                       "confidence"}
    # A predicate's probability is a probability, not a label.
    assert 0.0 <= answers["refund"]["probability"] <= 1.0


def test_a_choice_distribution_sums_to_one_and_brackets_its_argmax(client, key):
    answer = {a["name"]: a for a in _ask(client, key).json()["answers"]}["intent"]
    probs = [p["probability"] for p in answer["probabilities"]]
    assert [p["value"] for p in answer["probabilities"]] == ["billing", "delivery"]
    assert abs(sum(probs) - 1.0) < 1e-6
    best = answer["probabilities"][probs.index(max(probs))]["value"]
    assert answer["choice"] == best


def test_a_score_is_the_expectation_over_its_labelled_levels(client, key):
    answer = {a["name"]: a for a in _ask(client, key).json()["answers"]}["urgency"]
    probs = [p["probability"] for p in answer["probabilities"]]
    assert [p["label"] for p in answer["probabilities"]] == ["low", "high"]
    assert [p["value"] for p in answer["probabilities"]] == [0, 1]
    assert abs(sum(probs) - 1.0) < 1e-6
    assert answer["score"] == pytest.approx(probs[1], abs=1e-5)
    assert 0.0 <= answer["confidence"] <= 1.0


def test_valen_produces_no_tokens(client, key):
    """The whole point of its own route: no completion, and usage says so."""
    usage = _ask(client, key).json()["usage"]
    assert usage["input_tokens"] > 0
    assert usage["output_tokens"] == 0


def test_a_question_name_is_the_key_not_the_position(client, key):
    questions = [{**TEXT_QUESTIONS[0], "name": "退款"},
                 {**TEXT_QUESTIONS[0], "name": "破损"}]
    r = _ask(client, key, questions=questions)
    assert r.status_code == 200, r.text
    assert [a["name"] for a in r.json()["answers"]] == ["退款", "破损"]


def test_the_same_request_answers_the_same_way_twice(client, key):
    first = _ask(client, key).json()["answers"]
    second = _ask(client, key).json()["answers"]
    assert first == second


# ---------------------------------------------------------------------------
# images
# ---------------------------------------------------------------------------
def test_an_image_request_gets_a_box_and_its_predicate(client, key):
    questions = [{"name": "mug", "type": "bbox", "instructions": "The red mug.",
                  "image": 0},
                 {"name": "has_mug", "type": "predicate",
                  "instructions": "Is there a mug on the table?"}]
    body = {"input": [{"role": "user", "content": [
        {"type": "input_text", "text": "The mug on the table."},
        {"type": "input_image", "image_url": _data_url()},
    ]}], "questions": questions}
    r = _ask(client, key, **body)
    assert r.status_code == 200, r.text
    answer = {a["name"]: a for a in r.json()["answers"]}["mug"]
    assert answer["type"] == "bbox"
    x1, y1, x2, y2 = answer["bbox"]
    assert 0.0 <= x1 < x2 <= 1.0 and 0.0 <= y1 < y2 <= 1.0
    assert answer["point"] == pytest.approx([(x1 + x2) / 2, (y1 + y2) / 2], abs=1e-4)


def test_a_video_part_is_refused_by_name(client, key):
    body = {"input": [{"role": "user", "content": [
        {"type": "input_video", "video_url": "data:video/mp4;base64,AAAA"},
    ]}], "questions": TEXT_QUESTIONS[:1]}
    r = _ask(client, key, **body)
    assert r.status_code == 400
    assert "video" in r.json()["detail"]


def test_a_remote_image_is_refused_rather_than_fetched(client, key):
    """The board is offline; making the *service* fetch a caller's URL is SSRF."""
    body = {"input": [{"role": "user", "content": [
        {"type": "input_image", "image_url": "https://example.com/a.png"},
    ]}], "questions": TEXT_QUESTIONS[:1]}
    r = _ask(client, key, **body)
    assert r.status_code == 400
    assert "remote media" in r.json()["detail"]


def test_a_path_image_is_refused_with_the_alternative(client, key):
    body = {"input": [{"role": "user", "content": [
        {"type": "input_image", "image_url": "/tmp/scene.png"},
    ]}], "questions": TEXT_QUESTIONS[:1]}
    r = _ask(client, key, **body)
    assert r.status_code == 400
    assert "data: URL" in r.json()["detail"]


# ---------------------------------------------------------------------------
# refusals the contract defines
# ---------------------------------------------------------------------------
@pytest.mark.parametrize("questions,detail", [
    ([], "1–256"),
    ("not a list", "1–256"),
    ([{"name": "a", "type": "predicate", "instructions": ""}], "instructions"),
    ([{"name": "a", "type": "unknown", "instructions": "x"}], "question type"),
    ([{"name": "a", "type": "predicate", "instructions": "x"},
      {"name": "a", "type": "predicate", "instructions": "y"}], "duplicate"),
    ([{"name": "", "type": "predicate", "instructions": "x"}], "nonempty"),
    ([{"name": "a", "type": "choice", "instructions": "x", "choices": []}], "1–255"),
    ([{"name": "a", "type": "choice", "instructions": "x",
       "choices": [{"value": "v", "description": ""}]}], "description"),
    ([{"name": "a", "type": "score", "instructions": "x",
       "levels": [{"label": "only", "description": "d"}]}], "2–255"),
    ([{"name": "a", "type": "bbox", "instructions": "x", "image": -1}], "image index"),
])
def test_an_invalid_question_is_a_400_that_says_which(client, key, questions, detail):
    r = _ask(client, key, questions=questions)
    assert r.status_code == 400, r.text
    assert detail in r.json()["detail"]


@pytest.mark.parametrize("body,detail", [
    ({"input": []}, "input"),
    ({"input": 42}, "input"),
    ({"input": "x", "temperature": 0}, "temperature"),
    ({"input": "x", "temperature": -1}, "temperature"),
])
def test_an_invalid_input_is_a_400(client, key, body, detail):
    r = _ask(client, key, **body)
    assert r.status_code == 400, r.text
    assert detail in r.json()["detail"]


def test_an_empty_input_string_is_accepted_like_the_official_contract(client, key):
    """``to_internal`` accepts any string, and an empty one is a string.

    Pinned rather than "fixed": the question is what the reference does, and a
    port that refused a body the official server answers would be the one that
    is wrong. The prompt is then just the template plus the questions, which is
    a legitimate (if degenerate) request.
    """
    r = _ask(client, key, input="")
    assert r.status_code == 200, r.text
    assert len(r.json()["answers"]) == len(TEXT_QUESTIONS)


def test_an_image_part_without_a_url_is_a_400(client, key):
    body = {"input": [{"role": "user", "content": [{"type": "input_image"}]}],
            "questions": TEXT_QUESTIONS[:1]}
    r = _ask(client, key, **body)
    assert r.status_code == 400
    assert "image_url" in r.json()["detail"]


def test_a_role_outside_the_contract_is_a_400(client, key):
    body = {"input": [{"role": "tool", "content": "x"}], "questions": TEXT_QUESTIONS[:1]}
    r = _ask(client, key, **body)
    assert r.status_code == 400
    assert "role" in r.json()["detail"]


def test_an_oversize_image_is_refused_before_the_worker(client, key):
    blob = b"\x89PNG\r\n\x1a\n" + b"\x00" * (25 * 1024 * 1024)
    body = {"input": [{"role": "user", "content": [
        {"type": "input_image", "image_url": _data_url(blob)},
    ]}], "questions": TEXT_QUESTIONS[:1]}
    r = _ask(client, key, **body)
    assert r.status_code == 400
    assert "MiB" in r.json()["detail"]


# ---------------------------------------------------------------------------
# routing and credentials
# ---------------------------------------------------------------------------
def test_the_route_needs_an_inference_key(client):
    assert client.post("/v1/decisions", json={"model": MODEL}).status_code == 401


def test_another_kind_is_refused_with_the_right_route(tmp_path):
    """A chat model on this route is a 400 naming /v1/chat/completions."""
    models = tmp_path / "models"
    d = models / "qwen3.5-4b"
    d.mkdir(parents=True)
    (d / "qwen3.5-4b-int4_w4bf16_seq2048_4core_dynamic.bmodel").write_bytes(b"\x00" * 4096)
    app = create_app(data_dir=tmp_path / "data", models_dir=models,
                     backend_kind="mock", web_dir=tmp_path / "web")
    with TestClient(app) as c:
        c.post("/api/login", json={"password": "admin"})
        raw = c.post("/api/keys", json={"name": "k"}).json()["key"]
        r = c.post("/v1/decisions", headers={"Authorization": f"Bearer {raw}"},
                   json={"model": "qwen3.5-4b", "input": "x",
                         "questions": TEXT_QUESTIONS[:1]})
        assert r.status_code == 400
        assert "chat/completions" in r.json()["detail"]


def test_an_unloaded_model_can_be_loaded_on_demand(client):
    """``decisions`` is an auxiliary kind, so a request may bring it up.

    On demand is opt-in (``aux_auto_load``, off by default), which is why this
    turns the setting on first: what is being pinned is that the *kind* is
    eligible for it, not that the default changed.
    """
    client.post("/api/login", json={"password": "admin"})
    raw = client.post("/api/keys", json={"name": "on-demand"}).json()["key"]
    assert client.post("/api/settings", json={"aux_auto_load": True}).status_code == 200
    client.post(f"/api/models/{MODEL}/unload")
    r = client.post("/v1/decisions", headers={"Authorization": f"Bearer {raw}"},
                    json={"model": MODEL, "input": "x",
                          "questions": TEXT_QUESTIONS[:1]})
    assert r.status_code == 200, r.text


# ---------------------------------------------------------------------------
# records and the console's proxy
# ---------------------------------------------------------------------------
def test_the_request_is_recorded_without_its_image_bytes(client, key):
    """A record is what an operator reads; it must not hold the picture."""
    body = {"input": [{"role": "user", "content": [
        {"type": "input_text", "text": "The mug."},
        {"type": "input_image", "image_url": _data_url()},
    ]}], "questions": [{"name": "has_mug", "type": "predicate",
                        "instructions": "Is there a mug?"}]}
    assert _ask(client, key, **body).status_code == 200
    records = client.get("/api/inference-records").json()
    row = next(r for r in records["items"] if r["source"] == "/v1/decisions")
    detail = client.get(f"/api/inference-records/{row['id']}").json()
    text = json.dumps(detail, ensure_ascii=False)
    assert "has_mug" in text
    assert "base64" not in text and "iVBOR" not in text


def test_the_console_proxy_serves_the_same_contract(client):
    """``/api/test/decisions`` runs the /v1 handler behind the admin cookie."""
    assert client.post("/api/login", json={"password": "admin"}).status_code == 200
    assert client.post(f"/api/models/{MODEL}/load").status_code == 200
    r = client.post("/api/test/decisions",
                    json={"model": MODEL, "input": "x", "questions": TEXT_QUESTIONS})
    assert r.status_code == 200, r.text
    assert [a["name"] for a in r.json()["answers"]] == ["refund", "intent", "urgency"]


def test_the_console_proxy_reports_the_same_400(client):
    client.post("/api/login", json={"password": "admin"})
    client.post(f"/api/models/{MODEL}/load")
    r = client.post("/api/test/decisions",
                    json={"model": MODEL, "input": "x", "questions": []})
    assert r.status_code == 400
    assert "1–256" in r.json()["detail"]


def test_the_model_is_listed_with_its_kind(client, key):
    """A client discovers the route from ``kind``; without it a decisions model
    looks like a chat model that answers with an empty string."""
    cards = client.get("/v1/models", headers=key).json()["data"]
    card = next(c for c in cards if c["id"] == MODEL)
    assert card["kind"] == "decisions"
