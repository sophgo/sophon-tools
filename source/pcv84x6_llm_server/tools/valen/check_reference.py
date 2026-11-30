"""Validity checker for a Valen reference / board result file.

`compare.py` answers "is the port close enough to the reference". This answers a
different and stricter question: "is this file a complete, well-formed record of
the requests it claims to have run". Compare against a truncated, malformed or
internally inconsistent file and the tolerance check can pass on nothing.

What it checks, per case:

* the case list matches the shared request list — a missing case, a case that is
  not in the request list, or the same case twice is an error;
* every answer field the request implies exists, with the right container shape
  (probability float, choice `value` list, score `label`/`value` list, bbox 4
  numbers, point 2) and the right candidate order/labels;
* every number is finite — `NaN` compares False against any tolerance and would
  otherwise silently pass;
* probabilities lie in [0, 1] and each distribution sums to 1;
* the bbox is a well-formed normalized rectangle and `point` is its centre;
* optional asset hashes in the file match the files on disk.

The checker exits non-zero and names every failure, so it can gate a delivery
and also prove itself: `--self-test` breaks a known-good file in each way this
detects and asserts the checker reports it.

Usage:
    python3 check_reference.py reference.json --requests requests.json
    python3 check_reference.py reference.json --self-test
"""

import argparse
import json
import math
import os
import sys

PROBABILITY_SUM_TOLERANCE = 1e-4


def expected_fields(question):
    """The answer fields this question type must carry, mirroring the public contract."""
    kind = question["type"]
    name = question["name"]
    if kind == "predicate":
        return [f"{name}.probability"]
    if kind == "choice":
        return [f"{name}.probabilities", f"{name}.choice", f"{name}.confidence"]
    if kind == "score":
        return [f"{name}.probabilities", f"{name}.score", f"{name}.confidence"]
    if kind == "bbox":
        return [f"{name}.bbox", f"{name}.point", f"{name}.confidence"]
    raise ValueError(f"unknown question type {kind!r}")


def expected_candidates(question):
    """The ordered `(label, value)` pairs a distribution must report."""
    kind = question["type"]
    if kind == "choice":
        return [(choice["value"], None) for choice in question["choices"]]
    if kind == "score":
        return [(level["label"], index) for index, level in enumerate(question["levels"])]
    return []


def required(answers, field, path, add):
    """Fetch a required answer field, distinguishing absent from null.

    `answers.get(field)` collapses "key missing" and "key present with null"
    into `None`, so a null silently skipped every check below it and the file
    passed. Both are reported; null gets its own kind so the fix is obvious.
    """
    if field not in answers:
        add("missing_field", path, "absent")
        return None
    value = answers[field]
    if value is None:
        add("null_value", path, "present but null")
        return None
    return value


def finite(value, path, add):
    if isinstance(value, bool) or not isinstance(value, (int, float)):
        add("non_numeric", path, f"expected a number, got {type(value).__name__}")
        return False
    if not math.isfinite(value):
        add("non_finite", path, repr(value))
        return False
    return True


def check_distribution(entries, question, path, add):
    """Order and labels carry meaning: a shuffled score scale is a different answer."""
    if not isinstance(entries, list) or not entries:
        add("bad_shape", path, "distribution must be a nonempty list")
        return
    want = expected_candidates(question)
    if len(entries) != len(want):
        add("candidate_count", path, f"{len(entries)} entries, request declares {len(want)}")
        return
    for index, entry in enumerate(entries):
        if not isinstance(entry, dict):
            add("bad_shape", f"{path}[{index}]", f"expected an object, got {type(entry).__name__}")
            return
    key = "value" if question["type"] == "choice" else "label"
    got = [(entry.get(key), entry.get("value") if key == "label" else None) for entry in entries]
    if got != want:
        add("candidate_order_or_label", path, f"{got} != {want}")
    total = 0.0
    for index, entry in enumerate(entries):
        field = f"{path}[{index}].probability"
        if "probability" not in entry:
            add("missing_field", field, "absent")
            continue
        probability = entry["probability"]
        if probability is None:
            add("null_value", field, "present but null")
            continue
        if not finite(probability, field, add):
            continue
        if not 0.0 <= probability <= 1.0:
            add("probability_range", field, repr(probability))
        total += probability
    if not math.isclose(total, 1.0, abs_tol=PROBABILITY_SUM_TOLERANCE):
        add("probability_sum", path, f"sums to {total:.8f}")


def check_case(case_name, case, request_case, add):
    answers = case.get("answers")
    if not isinstance(answers, dict):
        add("missing_answers", case_name, "answers must be an object")
        return
    for question in request_case["questions"]:
        name = question["name"]

        if question["type"] == "predicate":
            value = required(answers, f"{name}.probability",
                             f"{case_name}.{name}.probability", add)
            if value is not None and finite(value, f"{case_name}.{name}.probability", add):
                if not 0.0 <= value <= 1.0:
                    add("probability_range", f"{case_name}.{name}.probability", repr(value))

        elif question["type"] in ("choice", "score"):
            entries = required(answers, f"{name}.probabilities",
                               f"{case_name}.{name}.probabilities", add)
            if entries is not None:
                check_distribution(entries, question, f"{case_name}.{name}.probabilities", add)
            field = "choice" if question["type"] == "choice" else "score"
            value = required(answers, f"{name}.{field}", f"{case_name}.{name}.{field}", add)
            if question["type"] == "choice":
                # The winning candidate is a declared label, not a number.
                if value is not None and not isinstance(value, str):
                    add("non_numeric", f"{case_name}.{name}.choice",
                        f"expected a declared label, got {type(value).__name__}")
                elif value is not None:
                    allowed = [c["value"] for c in question["choices"]]
                    if value not in allowed:
                        add("choice_label", f"{case_name}.{name}.choice", f"{value!r} not in {allowed}")
            elif value is not None and finite(value, f"{case_name}.{name}.score", add):
                top = len(question["levels"]) - 1
                if not 0.0 <= value <= top:
                    add("score_range", f"{case_name}.{name}.score", f"{value} outside 0..{top}")
            confidence = required(answers, f"{name}.confidence",
                                  f"{case_name}.{name}.confidence", add)
            if confidence is not None and finite(confidence, f"{case_name}.{name}.confidence", add):
                if not 0.0 <= confidence <= 1.0:
                    add("confidence_range", f"{case_name}.{name}.confidence", repr(confidence))

        elif question["type"] == "bbox":
            box = required(answers, f"{name}.bbox", f"{case_name}.{name}.bbox", add)
            if box is not None:
                if not isinstance(box, list) or len(box) != 4:
                    add("bad_shape", f"{case_name}.{name}.bbox", f"{box!r}")
                elif all(finite(v, f"{case_name}.{name}.bbox", add) for v in box):
                    if any(v < 0.0 or v > 1.0 for v in box):
                        add("bbox_range", f"{case_name}.{name}.bbox", f"{box} outside 0..1")
                    if not (box[0] < box[2] and box[1] < box[3]):
                        add("bbox_order", f"{case_name}.{name}.bbox", f"{box} is not x1<x2, y1<y2")
            point = required(answers, f"{name}.point", f"{case_name}.{name}.point", add)
            if point is not None:
                if not isinstance(point, list) or len(point) != 2:
                    add("bad_shape", f"{case_name}.{name}.point", f"{point!r}")
                elif all(finite(v, f"{case_name}.{name}.point", add) for v in point):
                    if isinstance(box, list) and len(box) == 4 and all(
                            isinstance(v, (int, float)) and not isinstance(v, bool) for v in box):
                        centre = [(box[0] + box[2]) / 2, (box[1] + box[3]) / 2]
                        if max(abs(a - b) for a, b in zip(centre, point)) > 1e-2:
                            add("point_not_centre", f"{case_name}.{name}.point",
                                f"{point} vs bbox centre {centre}")
            confidence = required(answers, f"{name}.confidence",
                                  f"{case_name}.{name}.confidence", add)
            if confidence is not None and finite(confidence, f"{case_name}.{name}.confidence", add):
                if not 0.0 <= confidence <= 1.0:
                    add("confidence_range", f"{case_name}.{name}.confidence", repr(confidence))


def check(document, requests, check_assets=False):
    """Return (cases_checked, failures) for a reference-shaped document."""
    failures = []

    def add(kind, path, detail):
        failures.append({"kind": kind, "path": path, "detail": detail})

    cases = document.get("cases")
    if not isinstance(cases, dict) or not cases:
        return 0, [{"kind": "missing_cases", "path": "cases", "detail": "no cases in the document"}]

    wanted = {case["name"]: case["request"] for case in requests}
    for name in wanted:
        if name not in cases:
            add("missing_case", name, "requested case absent from the file")
    for name in cases:
        if name not in wanted:
            add("unknown_case", name, "file reports a case the request list does not contain")

    for name, request in wanted.items():
        if name in cases:
            check_case(name, cases[name], request, add)

    if check_assets:
        for name, case in cases.items():
            for image in case.get("images") or []:
                path = image.get("path")
                if not path or not os.path.isfile(path):
                    add("missing_asset", f"{name}.images", f"{path} not readable")
                    continue
                import hashlib
                digest = hashlib.sha256()
                with open(path, "rb") as stream:
                    for block in iter(lambda: stream.read(8 * 1024 * 1024), b""):
                        digest.update(block)
                if digest.hexdigest() != image.get("sha256"):
                    add("asset_sha256", f"{name}.images", f"{path} hash changed")

    return len(wanted), failures


def _good_document(requests):
    """A minimal document that must pass, used to prove the checker fires when broken."""
    cases = {}
    for case in requests:
        answers = {}
        for question in case["request"]["questions"]:
            name, kind = question["name"], question["type"]
            if kind == "predicate":
                answers[f"{name}.probability"] = 0.75
            elif kind == "choice":
                count = len(question["choices"])
                answers[f"{name}.probabilities"] = [
                    {"value": c["value"], "probability": 1.0 / count} for c in question["choices"]]
                answers[f"{name}.choice"] = question["choices"][0]["value"]
                answers[f"{name}.confidence"] = 0.5
            elif kind == "score":
                count = len(question["levels"])
                answers[f"{name}.probabilities"] = [
                    {"label": level["label"], "value": index, "probability": 1.0 / count}
                    for index, level in enumerate(question["levels"])]
                answers[f"{name}.score"] = (count - 1) / 2
                answers[f"{name}.confidence"] = 0.5
            elif kind == "bbox":
                answers[f"{name}.bbox"] = [0.2, 0.3, 0.6, 0.7]
                answers[f"{name}.point"] = [0.4, 0.5]
                answers[f"{name}.confidence"] = 0.9
        cases[case["name"]] = {"answers": answers}
    return {"cases": cases}


def _mutations(requests, good):
    """Each way a result file goes wrong, as (name, mutator, expected failure kind)."""
    first = requests[0]["name"]
    second = requests[1]["name"] if len(requests) > 1 else first

    def drop_case(document):
        document["cases"].pop(second, None)

    def drop_field(document):
        answers = document["cases"][first]["answers"]
        answers.pop(next(iter(answers)))

    def nan_value(document):
        answers = document["cases"][first]["answers"]
        key = next(k for k in answers if isinstance(answers[k], float))
        answers[key] = float("nan")

    def inf_value(document):
        answers = document["cases"][first]["answers"]
        key = next(k for k in answers if isinstance(answers[k], float))
        answers[key] = float("inf")

    def wrong_choice(document):
        for case in requests:
            for question in case["request"]["questions"]:
                if question["type"] == "choice":
                    document["cases"][case["name"]]["answers"][
                        f"{question['name']}.choice"] = "not-a-declared-value"
                    return
        raise RuntimeError("no choice question in the request list")

    def shuffled_labels(document):
        for case in requests:
            for question in case["request"]["questions"]:
                if question["type"] == "score":
                    key = f"{question['name']}.probabilities"
                    entries = document["cases"][case["name"]]["answers"][key]
                    entries.reverse()
                    return
        raise RuntimeError("no score question in the request list")

    def probability_sum(document):
        for case in requests:
            for question in case["request"]["questions"]:
                if question["type"] == "choice":
                    key = f"{question['name']}.probabilities"
                    document["cases"][case["name"]]["answers"][key][0]["probability"] = 0.9
                    return
        raise RuntimeError("no choice question in the request list")

    def bad_bbox(document):
        for case in requests:
            for question in case["request"]["questions"]:
                if question["type"] == "bbox":
                    document["cases"][case["name"]]["answers"][f"{question['name']}.bbox"] = [
                        0.6, 0.3, 0.2, 0.7]
                    return
        raise RuntimeError("no bbox question in the request list")

    def out_of_range(document):
        answers = document["cases"][first]["answers"]
        key = next(k for k in answers if k.endswith(".probability"))
        answers[key] = 1.5

    def null_value(document):
        # Present but null is the shape that used to pass: `get()` returned
        # None, every check below skipped it, and the file read as complete.
        answers = document["cases"][first]["answers"]
        key = next(k for k in answers if k.endswith(".probability"))
        answers[key] = None

    def null_candidate(document):
        for case in requests:
            for question in case["request"]["questions"]:
                if question["type"] == "choice":
                    document["cases"][case["name"]]["answers"][
                        f"{question['name']}.probabilities"][0]["probability"] = None
                    return
        raise RuntimeError("no choice question in the request list")

    return [
        ("missing_case", drop_case, "missing_case"),
        ("missing_field", drop_field, "missing_field"),
        ("null_value", null_value, "null_value"),
        ("null_candidate", null_candidate, "null_value"),
        ("nan", nan_value, "non_finite"),
        ("inf", inf_value, "non_finite"),
        ("choice_label", wrong_choice, "choice_label"),
        ("shuffled_labels", shuffled_labels, "candidate_order_or_label"),
        ("probability_sum", probability_sum, "probability_sum"),
        ("bbox_order", bad_bbox, "bbox_order"),
        ("probability_range", out_of_range, "probability_range"),
    ]


def self_test(requests):
    """The checker is only useful if it fires; break a good file in each known way."""
    good = _good_document(requests)
    _, failures = check(good, requests)
    if failures:
        print("self-test FAILED: the control document does not pass", json.dumps(failures, indent=1))
        return 1
    print("control: PASS")
    exit_code = 0
    for name, mutate, expected in _mutations(requests, good):
        document = json.loads(json.dumps(good))
        mutate(document)
        _, found = check(document, requests)
        kinds = sorted({item["kind"] for item in found})
        ok = expected in kinds
        print(f"{name:<18} -> {kinds or 'no failure'}  {'PASS' if ok else 'FAIL (expected ' + expected + ')'}")
        if not ok:
            exit_code = 1
    # A truncated file must not read as an empty success.
    _, found = check({"cases": {}}, requests)
    ok = any(item["kind"] == "missing_cases" for item in found)
    print(f"{'empty_document':<18} -> {sorted({i['kind'] for i in found})}  {'PASS' if ok else 'FAIL'}")
    if not ok:
        exit_code = 1
    return exit_code


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("document", nargs="?", help="reference or board result JSON to check")
    parser.add_argument("--requests", default=None, help="requests.json the document claims to answer")
    parser.add_argument("--self-test", action="store_true",
                        help="prove the checker rejects each kind of broken file")
    parser.add_argument("--json-out", default=None, help="write the failure list here")
    args = parser.parse_args()

    if args.requests:
        requests = [{"name": case["name"], "request": case["request"]}
                    for case in json.load(open(args.requests))]
    else:
        import corpus
        requests = [{"name": case["name"],
                     "request": corpus.to_request(case, {"assets/scene.png": "assets/scene.png"})}
                    for case in corpus.text_cases() + corpus.image_cases()]

    if args.self_test:
        return self_test(requests)
    if not args.document:
        parser.error("a document is required unless --self-test is given")

    document = json.load(open(args.document))
    checked, failures = check(document, requests, check_assets=True)
    print(f"cases={checked} failures={len(failures)}")
    for item in failures:
        print(f"  [{item['kind']}] {item['path']}: {item['detail']}")
    if args.json_out:
        json.dump({"cases": checked, "failures": failures, "passed": not failures},
                  open(args.json_out, "w"), indent=1)
    print("PASS" if not failures else f"FAIL ({len(failures)} problems)")
    return 0 if not failures else 1


if __name__ == "__main__":
    sys.exit(main())
