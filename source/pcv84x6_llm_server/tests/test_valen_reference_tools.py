"""The reference checker and delta reporter must reject bad input, not just print.

These tools exist to gate a delivery, so a checker that reports PASS on a
broken file is worse than no checker: it certifies nothing. Each test here
starts from a document that must pass, breaks it in one specific way, and
asserts the exact failure kind comes back.

Everything runs on fixed in-memory documents — no model, board or network.
"""

from __future__ import annotations

import json
import sys
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parent.parent
TOOLS = ROOT / "tools" / "valen"
sys.path.insert(0, str(TOOLS))

import check_reference as cr  # noqa: E402
import compare  # noqa: E402
import reference_delta as rd  # noqa: E402

REQUESTS = [
    {"name": "text_case", "request": {
        "input": "Please send my order to my new address.",
        "questions": [
            {"name": "change", "type": "predicate", "instructions": "Address change?"},
            {"name": "intent", "type": "choice", "instructions": "Primary intent?",
             "choices": [{"value": "billing", "description": "Money."},
                         {"value": "delivery", "description": "Shipping."}]},
            {"name": "urgency", "type": "score", "instructions": "How urgent?",
             "levels": [{"label": "low", "description": "Later."},
                        {"label": "high", "description": "Now."}]},
        ]}},
    {"name": "image_case", "request": {
        "input": [{"role": "user", "content": [
            {"type": "input_image", "image_url": "scene.png"}]}],
        "questions": [{"name": "mug", "type": "bbox", "instructions": "The mug.", "image": 0}]}},
]


def _document(cases):
    return {"cases": cases}


def _answers_for(request_case):
    answers = {}
    for question in request_case["questions"]:
        name, kind = question["name"], question["type"]
        if kind == "predicate":
            answers[f"{name}.probability"] = 0.25
        elif kind == "choice":
            answers[f"{name}.probabilities"] = [
                {"value": c["value"], "probability": 0.5} for c in question["choices"]]
            answers[f"{name}.choice"] = question["choices"][0]["value"]
            answers[f"{name}.confidence"] = 0.5
        elif kind == "score":
            answers[f"{name}.probabilities"] = [
                {"label": level["label"], "value": index, "probability": 0.5}
                for index, level in enumerate(question["levels"])]
            answers[f"{name}.score"] = 0.5
            answers[f"{name}.confidence"] = 0.5
        elif kind == "bbox":
            answers[f"{name}.bbox"] = [0.1, 0.2, 0.3, 0.4]
            answers[f"{name}.point"] = [0.2, 0.3]
            answers[f"{name}.confidence"] = 0.8
    return answers


@pytest.fixture()
def good():
    return _document({case["name"]: {"answers": _answers_for(case["request"])}
                      for case in REQUESTS})


def _kinds(failures):
    return {item["kind"] for item in failures}


# --- checker ---------------------------------------------------------------

def test_a_complete_document_passes(good):
    checked, failures = cr.check(good, REQUESTS)
    assert checked == len(REQUESTS)
    assert failures == []


def test_every_numeric_value_is_carried_into_the_file(good):
    # The control document must not be passing because whole question types are
    # unchecked: one answer field of each kind is removed in turn.
    for case in REQUESTS:
        for question in case["request"]["questions"]:
            for field in cr.expected_fields(question):
                document = json.loads(json.dumps(good))
                document["cases"][case["name"]]["answers"].pop(field)
                _, failures = cr.check(document, REQUESTS)
                assert "missing_field" in _kinds(failures), f"{field} removal went unnoticed"


def test_a_missing_case_is_reported(good):
    document = json.loads(json.dumps(good))
    document["cases"].pop("image_case")
    _, failures = cr.check(document, REQUESTS)
    assert "missing_case" in _kinds(failures)


def test_an_empty_document_is_not_an_empty_success(good):
    _, failures = cr.check({"cases": {}}, REQUESTS)
    assert "missing_cases" in _kinds(failures)


@pytest.mark.parametrize("value", [float("nan"), float("inf"), float("-inf")])
def test_non_finite_numbers_fail(good, value):
    document = json.loads(json.dumps(good))
    document["cases"]["text_case"]["answers"]["change.probability"] = value
    _, failures = cr.check(document, REQUESTS)
    assert "non_finite" in _kinds(failures)


def test_a_shuffled_score_scale_is_reported(good):
    # None/low/medium/high is an ordered scale: the same numbers in a different
    # order describe a different answer.
    document = json.loads(json.dumps(good))
    document["cases"]["text_case"]["answers"]["urgency.probabilities"].reverse()
    _, failures = cr.check(document, REQUESTS)
    assert "candidate_order_or_label" in _kinds(failures)


def test_an_undeclared_choice_is_reported(good):
    document = json.loads(json.dumps(good))
    document["cases"]["text_case"]["answers"]["intent.choice"] = "refund"
    _, failures = cr.check(document, REQUESTS)
    assert "choice_label" in _kinds(failures)


def test_a_distribution_that_does_not_sum_to_one_is_reported(good):
    document = json.loads(json.dumps(good))
    document["cases"]["text_case"]["answers"]["intent.probabilities"][0]["probability"] = 0.9
    _, failures = cr.check(document, REQUESTS)
    assert "probability_sum" in _kinds(failures)


def test_an_inverted_box_is_reported(good):
    document = json.loads(json.dumps(good))
    document["cases"]["image_case"]["answers"]["mug.bbox"] = [0.4, 0.2, 0.1, 0.3]
    document["cases"]["image_case"]["answers"]["mug.point"] = [0.25, 0.25]
    _, failures = cr.check(document, REQUESTS)
    assert "bbox_order" in _kinds(failures)


def test_a_point_off_the_box_centre_is_reported(good):
    document = json.loads(json.dumps(good))
    document["cases"]["image_case"]["answers"]["mug.point"] = [0.9, 0.9]
    _, failures = cr.check(document, REQUESTS)
    assert "point_not_centre" in _kinds(failures)


def test_a_probability_outside_the_unit_interval_is_reported(good):
    document = json.loads(json.dumps(good))
    document["cases"]["text_case"]["answers"]["change.probability"] = 1.5
    _, failures = cr.check(document, REQUESTS)
    assert "probability_range" in _kinds(failures)


def test_the_self_test_proves_every_mutation(good):
    assert cr.self_test(REQUESTS) == 0


# --- tolerance comparison --------------------------------------------------

def _reference_and_actual():
    answers = {"predicate.probability": 0.9, "score.score": 2.0,
               "score.confidence": 0.5, "choice.choice": "billing",
               "choice.confidence": 0.5,
               "choice.probabilities": [{"value": "a", "probability": 0.5},
                                        {"value": "b", "probability": 0.5}],
               "box.bbox": [0.1, 0.1, 0.5, 0.5], "box.point": [0.3, 0.3],
               "box.confidence": 0.7}
    reference = {"cases": {"c": {"answers": answers}}}
    return reference, json.loads(json.dumps(reference))


def test_nan_matches_are_failures_not_passes():
    # `nan > tolerance` is False, so an unguarded comparison reports a NaN as
    # within tolerance. This is the regression that mattered on the board.
    reference, actual = _reference_and_actual()
    actual["cases"]["c"]["answers"]["predicate.probability"] = float("nan")
    _, failures = compare.compare(reference, actual)
    assert [f["kind"] for f in failures] == ["predicate"]


def test_inf_is_a_failure():
    reference, actual = _reference_and_actual()
    actual["cases"]["c"]["answers"]["score.score"] = float("inf")
    _, failures = compare.compare(reference, actual)
    assert [f["kind"] for f in failures] == ["score"]


def test_nan_inside_a_distribution_is_a_failure():
    reference, actual = _reference_and_actual()
    actual["cases"]["c"]["answers"]["choice.probabilities"][0]["probability"] = float("nan")
    _, failures = compare.compare(reference, actual)
    assert "choice_probs" in {f["kind"] for f in failures}


def test_a_missing_answer_is_a_failure():
    reference, actual = _reference_and_actual()
    actual["cases"]["c"]["answers"].pop("predicate.probability")
    _, failures = compare.compare(reference, actual)
    assert "missing_answer" in {f["kind"] for f in failures}


# --- reference-to-reference delta ------------------------------------------

def test_an_identical_file_has_zero_delta():
    reference, actual = _reference_and_actual()
    rows, missing = rd.rows(reference, actual)
    assert missing == []
    # IoU is a similarity, so "unchanged" is 1 there and 0 everywhere else.
    assert all(delta == (1.0 if unit == "iou" else 0.0)
               for _, _, _, _, delta, unit in rows)


def test_a_changed_number_shows_up_as_a_delta():
    reference, actual = _reference_and_actual()
    actual["cases"]["c"]["answers"]["predicate.probability"] = 0.8
    rows, _ = rd.rows(reference, actual)
    deltas = {field: delta for _, field, _, _, delta, _ in rows}
    assert deltas["predicate.probability"] == pytest.approx(0.1)


def test_an_unpaired_case_is_reported():
    reference, actual = _reference_and_actual()
    actual["cases"]["other"] = {"answers": {}}
    _, missing = rd.rows(reference, actual)
    assert any(item["case"] == "other" for item in missing)


def test_iou_is_one_for_an_unchanged_box():
    reference, actual = _reference_and_actual()
    rows, _ = rd.rows(reference, actual)
    ious = [delta for _, field, _, _, delta, unit in rows if unit == "iou"]
    assert ious == [pytest.approx(1.0)]


def test_a_label_change_is_counted_separately():
    reference, actual = _reference_and_actual()
    actual["cases"]["c"]["answers"]["choice.choice"] = "other"
    rows, _ = rd.rows(reference, actual)
    stats = rd.summary(rows)
    assert stats["label_mismatches"] == [{"case": "c", "field": "choice.choice"}]


# --- first-round review: each reported defect, one test per error ----------
#
# The reviewer found four behaviors that let a wrong file through. Each case
# below reproduces the exact shape reported, so a regression brings the report
# back rather than a vague failure.

def test_a_null_required_field_is_reported(good):
    # `answers.get(field)` treated "missing" and "present but null" alike, so a
    # null skipped every check and the file passed.
    document = json.loads(json.dumps(good))
    document["cases"]["text_case"]["answers"]["change.probability"] = None
    _, failures = cr.check(document, REQUESTS)
    assert "null_value" in _kinds(failures)
    assert any(item["path"] == "text_case.change.probability" for item in failures)


def test_a_null_candidate_probability_is_reported(good):
    document = json.loads(json.dumps(good))
    document["cases"]["text_case"]["answers"]["intent.probabilities"][0]["probability"] = None
    _, failures = cr.check(document, REQUESTS)
    assert "null_value" in _kinds(failures)


def test_a_null_confidence_is_reported(good):
    document = json.loads(json.dumps(good))
    document["cases"]["text_case"]["answers"]["urgency.confidence"] = None
    _, failures = cr.check(document, REQUESTS)
    assert "null_value" in _kinds(failures)


def test_an_absent_field_still_reports_missing_not_null(good):
    # The two kinds stay distinct so the fix is obvious from the message.
    document = json.loads(json.dumps(good))
    document["cases"]["text_case"]["answers"].pop("change.probability")
    _, failures = cr.check(document, REQUESTS)
    assert _kinds(failures) == {"missing_field"}


def test_a_wrongly_typed_choice_is_reported(good):
    document = json.loads(json.dumps(good))
    document["cases"]["text_case"]["answers"]["intent.choice"] = 1
    _, failures = cr.check(document, REQUESTS)
    assert "non_numeric" in _kinds(failures)


def test_a_nan_confidence_fails_the_comparison():
    # confidence used to land in the metadata branch and never fail.
    reference, actual = _reference_and_actual()
    actual["cases"]["c"]["answers"]["score.confidence"] = float("nan")
    _, failures = compare.compare(reference, actual)
    assert [f["kind"] for f in failures] == ["confidence"]


def test_an_infinite_confidence_fails_the_comparison():
    reference, actual = _reference_and_actual()
    actual["cases"]["c"]["answers"]["score.confidence"] = float("inf")
    _, failures = compare.compare(reference, actual)
    assert [f["kind"] for f in failures] == ["confidence"]


def test_a_null_confidence_fails_the_comparison():
    reference, actual = _reference_and_actual()
    actual["cases"]["c"]["answers"]["score.confidence"] = None
    _, failures = compare.compare(reference, actual)
    assert [f["kind"] for f in failures] == ["null_answer"]


def test_an_absent_answer_and_a_null_answer_are_distinct():
    # Presence and value are different defects; collapsing them hides one.
    reference, actual = _reference_and_actual()
    actual["cases"]["c"]["answers"].pop("score.confidence")
    _, failures = compare.compare(reference, actual)
    assert [f["kind"] for f in failures] == ["missing_answer"]


def test_a_valid_confidence_is_not_gated():
    # The reviewer asked to keep the existing rule: only presence and finiteness
    # are new, a legal number is not compared against a threshold.
    reference, actual = _reference_and_actual()
    actual["cases"]["c"]["answers"]["score.confidence"] = 0.01
    _, failures = compare.compare(reference, actual)
    assert failures == []


def test_a_score_over_tolerance_fails_over():
    # `--fail-over` only looked at probability and IoU rows; score expectations
    # (the exact example reported) went unchecked.
    reference, actual = _reference_and_actual()
    actual["cases"]["c"]["answers"]["score.score"] = 2.0 + 0.16
    rows, _ = rd.rows(reference, actual)
    over = rd.tolerance_failures(rows)
    assert [item["field"] for item in over] == ["score.score"]


def test_a_predicate_over_tolerance_fails_over():
    reference, actual = _reference_and_actual()
    actual["cases"]["c"]["answers"]["predicate.probability"] = 0.9 - 0.06
    rows, _ = rd.rows(reference, actual)
    over = rd.tolerance_failures(rows)
    assert [item["field"] for item in over] == ["predicate.probability"]


def test_predicate_rows_are_classified_as_probability():
    # They used to be `number`, so no probability budget applied to them.
    reference, actual = _reference_and_actual()
    rows, _ = rd.rows(reference, actual)
    units = {field: unit for _, field, _, _, _, unit in rows}
    assert units["predicate.probability"] == "probability"
    assert units["score.score"] == "score"


def test_a_non_finite_delta_fails_over():
    reference, actual = _reference_and_actual()
    actual["cases"]["c"]["answers"]["score.score"] = float("nan")
    rows, _ = rd.rows(reference, actual)
    over = rd.tolerance_failures(rows)
    assert [item["field"] for item in over] == ["score.score"]


def test_a_non_finite_candidate_probability_fails_over():
    reference, actual = _reference_and_actual()
    actual["cases"]["c"]["answers"]["choice.probabilities"][0]["probability"] = float("inf")
    rows, _ = rd.rows(reference, actual)
    over = rd.tolerance_failures(rows)
    assert [item["field"] for item in over] == ["choice.probabilities[a]"]


def test_the_summary_counts_are_recomputable():
    # "max" and "mean" must be derivable from the printed rows: n counts every
    # row of that class, with unusable deltas reported separately.
    reference, actual = _reference_and_actual()
    actual["cases"]["c"]["answers"]["score.score"] = float("nan")
    actual["cases"]["c"]["answers"]["predicate.probability"] = 0.8
    rows, _ = rd.rows(reference, actual)
    stats = rd.summary(rows)
    assert stats["probability"]["count"] == 1 + 2   # predicate + two candidates
    assert stats["probability"]["compared"] == 1 + 2
    assert stats["score"]["count"] == 1
    assert stats["score"]["invalid"] == 1
    assert stats["score"]["max"] is None
    assert stats["probability"]["max"] == pytest.approx(0.1)


def test_a_clean_pair_has_no_tolerance_failure():
    reference, actual = _reference_and_actual()
    rows, _ = rd.rows(reference, actual)
    assert rd.tolerance_failures(rows) == []


# --- media resolution: never substitute a different image ------------------

def _image_request(name):
    return {"input": [{"role": "user", "content": [
        {"type": "input_image", "image_url": name}]}],
        "questions": [{"name": "mug", "type": "predicate", "instructions": "A mug?"}]}


def test_a_missing_image_is_reported_not_substituted(tmp_path):
    """Answering a different picture is how a one-image case once 'passed'.

    The request names an image that does not exist; resolution must fail with
    the case name and the path instead of quietly using the default scene.
    """
    import run_onnx_reference as ror

    scene = tmp_path / "scene.png"
    scene.write_bytes(b"\x89PNG\r\n\x1a\n" + b"sentinel")
    requests_path = tmp_path / "requests.json"
    requests_path.write_text(json.dumps([{"name": "pic", "request": _image_request("absent.png")}]))

    with pytest.raises(ror.MissingMedia) as caught:
        ror.load_requests(str(requests_path), str(scene))
    assert caught.value.missing == [
        {"case": "pic", "path": "absent.png",
         "tried": [str(tmp_path / "absent.png"), str(Path.cwd() / "absent.png")],
         "error": "image not found"}
    ]


def test_two_different_images_keep_their_own_bytes(tmp_path):
    # Two requests, two pictures: each must resolve to its own file and hash.
    import run_onnx_reference as ror

    scene = tmp_path / "scene.png"
    scene.write_bytes(b"scene-bytes")
    other = tmp_path / "other.png"
    other.write_bytes(b"other-bytes")
    requests_path = tmp_path / "requests.json"
    requests_path.write_text(json.dumps([
        {"name": "a", "request": _image_request("scene.png")},
        {"name": "b", "request": _image_request("other.png")},
    ]))

    cases = ror.load_requests(str(requests_path), str(scene))
    assert [c["images"][0]["path"] for c in cases] == [str(scene), str(other)]
    assert cases[0]["images"][0]["sha256"] != cases[1]["images"][0]["sha256"]


def test_an_existing_image_that_is_not_the_default_is_used(tmp_path):
    # The regression in one line: the named file exists, so it wins.
    import run_onnx_reference as ror

    scene = tmp_path / "scene.png"
    scene.write_bytes(b"scene-bytes")
    named = tmp_path / "named.png"
    named.write_bytes(b"named-bytes")
    requests_path = tmp_path / "requests.json"
    requests_path.write_text(json.dumps([{"name": "a", "request": _image_request("named.png")}]))

    cases = ror.load_requests(str(requests_path), str(scene))
    assert cases[0]["images"][0]["path"] == str(named)


def test_the_media_error_names_every_missing_case(tmp_path):
    import run_onnx_reference as ror

    scene = tmp_path / "scene.png"
    scene.write_bytes(b"scene")
    requests_path = tmp_path / "requests.json"
    requests_path.write_text(json.dumps([
        {"name": "first", "request": _image_request("nope-1.png")},
        {"name": "second", "request": _image_request("nope-2.png")},
    ]))

    with pytest.raises(ror.MissingMedia) as caught:
        ror.load_requests(str(requests_path), str(scene))
    assert [item["case"] for item in caught.value.missing] == ["first", "second"]
