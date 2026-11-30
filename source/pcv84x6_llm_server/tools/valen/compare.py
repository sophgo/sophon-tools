"""Compare board NPU results against the official x86 FP32 reference.

Reads `reference.json` (produced by run_reference.py on x86) and a board result
file of the same shape, then reports, per case and question type:

* predicate  -> absolute probability error
* choice     -> whether the argmax choice agrees, plus the probability vector error
* score      -> expectation error (the official 0..n-1 scale)
* bbox       -> IoU against the reference box, plus coordinate error

Exit code is non-zero when a tolerance fails, so this can gate a delivery.
Non-finite numbers are failures rather than silent passes: `nan > tolerance` is
False, so an unguarded `abs(a - b) > tol` would report a NaN result as within
tolerance.
"""

import argparse
import json
import math
import sys

# Tolerances are set from the vendors' own ONNX cross-backend gate
# (valen_onnx.json: probability MAE 4.5e-05, max 0.0032 on CPU FP32). NPU bf16
# plus bmodel quantisation cannot hold that, so the port gets its own budget;
# what matters for a decision model is that the argmax and the ranking survive.
TOLERANCE = {
    "predicate_abs": 0.05,      # absolute probability error
    "choice_prob_abs": 0.05,    # per-candidate probability error
    "score_abs": 0.15,          # expectation on a 0..n-1 scale
    "bbox_iou": 0.70,           # IoU against the reference box
    "bbox_coord_abs": 0.10,     # normalized coordinate error
}


def iou(a, b):
    x1, y1 = max(a[0], b[0]), max(a[1], b[1])
    x2, y2 = min(a[2], b[2]), min(a[3], b[3])
    inter = max(0.0, x2 - x1) * max(0.0, y2 - y1)
    area_a = max(0.0, a[2] - a[0]) * max(0.0, a[3] - a[1])
    area_b = max(0.0, b[2] - b[0]) * max(0.0, b[3] - b[1])
    union = area_a + area_b - inter
    return inter / union if union > 0 else 0.0


def compare(reference, actual):
    rows, failures = [], []

    def fail(kind, case, name, detail):
        failures.append({"kind": kind, "case": case, "question": name, "detail": detail})

    def numeric(value, kind, case, name):
        """Reject non-finite values: every tolerance test is False for NaN."""
        if isinstance(value, (int, float)) and not math.isfinite(value):
            fail(kind, case, name, f"non-finite value {value!r}")
            return False
        return True

    def numeric_or_null(value, kind, case, name):
        """Required numeric fields must be present, numeric and finite.

        `confidence` used to fall into the metadata branch, which recorded a row
        and never failed: a NaN or null confidence passed. These fields are part
        of the public contract, so a missing/non-finite value is a failure, while
        a valid number keeps the existing (unchanged) comparison rule.
        """
        if value is None:
            fail(kind, case, name, "required value is missing or null")
            return False
        if isinstance(value, bool) or not isinstance(value, (int, float)):
            fail(kind, case, name, f"expected a number, got {type(value).__name__}")
            return False
        return numeric(value, kind, case, name)

    for case_name, ref_case in reference["cases"].items():
        act_case = actual["cases"].get(case_name)
        if act_case is None:
            fail("missing_case", case_name, "", "case absent from board output")
            continue
        for key, ref_value in ref_case["answers"].items():
            name, field = key.rsplit(".", 1)
            if key not in act_case["answers"]:
                fail("missing_answer", case_name, name, f"{field} absent")
                continue
            act_value = act_case["answers"][key]
            if act_value is None:
                # Present but null is its own defect: `get()` collapsed it into
                # "absent" and the field then went unchecked.
                fail("null_answer", case_name, name, f"{field} present but null")
                continue
            if field == "probability":
                error = abs(ref_value - act_value)
                rows.append(("predicate", case_name, name, ref_value, act_value, error))
                if not numeric(act_value, "predicate", case_name, name):
                    continue
                if error > TOLERANCE["predicate_abs"]:
                    fail("predicate", case_name, name, f"|dP|={error:.4f}")
            elif field == "score":
                error = abs(ref_value - act_value)
                rows.append(("score", case_name, name, ref_value, act_value, error))
                if not numeric(act_value, "score", case_name, name):
                    continue
                if error > TOLERANCE["score_abs"]:
                    fail("score", case_name, name, f"|dS|={error:.4f}")
            elif field == "choice":
                rows.append(("choice", case_name, name, ref_value, act_value,
                             0.0 if ref_value == act_value else 1.0))
                if ref_value != act_value:
                    fail("choice", case_name, name, f"{ref_value!r} -> {act_value!r}")
            elif field == "bbox":
                if not all(numeric(v, "bbox", case_name, name) for v in act_value):
                    continue
                score = iou(ref_value, act_value)
                worst = max(abs(a - b) for a, b in zip(ref_value, act_value))
                rows.append(("bbox", case_name, name, ref_value, act_value, score))
                if score < TOLERANCE["bbox_iou"]:
                    fail("bbox", case_name, name, f"IoU={score:.3f}")
                if worst > TOLERANCE["bbox_coord_abs"]:
                    fail("bbox_coord", case_name, name, f"max|dcoord|={worst:.4f}")
            elif field in ("probabilities", "point"):
                if field == "probabilities":
                    ref_p = [p["probability"] for p in ref_value]
                    act_p = [p["probability"] for p in act_value]
                    if len(ref_p) != len(act_p):
                        fail("choice_len", case_name, name, f"{len(ref_p)} vs {len(act_p)}")
                        continue
                    # Labels and their order carry meaning (score levels are an
                    # ordered scale); checking only the numbers would let a
                    # shuffled or renamed scale pass.
                    for key in ("label", "value"):
                        ref_k = [(p.get(key) if key in p else p.get("value"))
                                 for p in ref_value]
                        act_k = [(p.get(key) if key in p else p.get("value"))
                                 for p in act_value]
                        if ref_k != act_k:
                            fail(f"probabilities_{key}", case_name, name,
                                 f"{ref_k} != {act_k}")
                    if not all(numeric(p, "choice_probs", case_name, name) for p in act_p):
                        continue
                    worst = max(abs(a - b) for a, b in zip(ref_p, act_p))
                    rows.append(("choice_probs", case_name, name, ref_p, act_p, worst))
                    if worst > TOLERANCE["choice_prob_abs"]:
                        fail("choice_probs", case_name, name, f"max|dP|={worst:.4f}")
                else:
                    if not all(numeric(v, "point", case_name, name) for v in act_value):
                        continue
                    worst = max(abs(a - b) for a, b in zip(ref_value, act_value))
                    rows.append(("point", case_name, name, ref_value, act_value, worst))
            elif field == "confidence":
                # Required number on choice, score and bbox answers. The value
                # itself is not gated (no tolerance was ever specified for it),
                # but it must exist and be finite.
                if numeric_or_null(act_value, "confidence", case_name, name):
                    rows.append(("confidence", case_name, name, ref_value, act_value, 0.0))
            elif field in ("value", "label", "type"):
                rows.append(("meta", case_name, name, ref_value, act_value, 0.0))

    return rows, failures


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("reference")
    parser.add_argument("actual")
    parser.add_argument("--json-out")
    args = parser.parse_args()

    reference = json.load(open(args.reference))
    actual = json.load(open(args.actual))
    rows, failures = compare(reference, actual)

    print(f"{'kind':<14}{'case':<26}{'question':<14}{'reference':>22}{'board':>22}{'metric':>10}")
    for kind, case, name, ref, act, metric in rows:
        def fmt(v):
            if isinstance(v, float):
                return f"{v:.6f}"
            if isinstance(v, list):
                return "[" + ",".join(f"{x:.4f}" if isinstance(x, float) else str(x) for x in v) + "]"
            return str(v)
        print(f"{kind:<14}{case:<26}{name:<14}{fmt(ref):>22}{fmt(act):>22}{metric:>10.5f}")

    print()
    if failures:
        print(f"FAIL ({len(failures)} of {len(rows)} checks)")
        for f in failures:
            print(f"  [{f['kind']}] {f['case']}.{f['question']}: {f['detail']}")
    else:
        print(f"PASS ({len(rows)} checks within tolerance)")

    if args.json_out:
        json.dump({"rows": [list(r) for r in rows], "failures": failures,
                   "tolerance": TOLERANCE, "passed": not failures},
                  open(args.json_out, "w"), indent=1)
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
