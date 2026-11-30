"""Item-by-item delta between two Valen reference files.

`compare.py` gates a port against one reference. This reports the difference
between two *references* — the checkpoint's native PyTorch path and the official
FP32 ONNX export — because that difference is the noise floor: a port that
matches the board cannot be expected to sit closer to either number than the
two official paths sit to each other.

Both files answer the same requests through their own official implementation,
so every row is one number on both sides:

* predicate  -> probability delta
* choice/score -> per-candidate probability delta, plus the winner/expectation
* bbox       -> coordinate delta and IoU
* confidence -> delta

Usage:
    python3 reference_delta.py torch.json onnx.json [--json-out delta.json]
"""

import argparse
import json
import math
import sys

TOLERANCE = {
    "probability_abs": 0.05,
    "score_abs": 0.15,
    "bbox_iou": 0.70,
}


def iou(a, b):
    x1, y1 = max(a[0], b[0]), max(a[1], b[1])
    x2, y2 = min(a[2], b[2]), min(a[3], b[3])
    inter = max(0.0, x2 - x1) * max(0.0, y2 - y1)
    area_a = max(0.0, a[2] - a[0]) * max(0.0, a[3] - a[1])
    area_b = max(0.0, b[2] - b[0]) * max(0.0, b[3] - b[1])
    union = area_a + area_b - inter
    return inter / union if union > 0 else 0.0


def difference(a, b):
    """Absolute delta, or None when either side is not a finite number.

    Returning None rather than NaN keeps `delta > tolerance` from silently
    answering False: a non-finite pair has no meaningful delta, and the caller
    reports it as its own failure instead of letting it through.
    """
    for value in (a, b):
        if isinstance(value, bool) or not isinstance(value, (int, float)):
            return None
        if not math.isfinite(value):
            return None
    return abs(a - b)


def unit_for(key):
    """The tolerance class of one answer field.

    The class decides which tolerance applies, so it has to name the field
    rather than lump every scalar into "number": predicate probabilities and
    score expectations each have their own budget.
    """
    if key.endswith(".probability"):
        return "probability"
    if key.endswith(".score"):
        return "score"
    if key.endswith(".confidence"):
        return "confidence"
    return "number"


def rows(left, right):
    """Every comparable field as (case, field, left, right, delta, unit)."""
    out = []
    missing = []
    for case_name, left_case in left["cases"].items():
        right_case = right["cases"].get(case_name)
        if right_case is None:
            missing.append({"case": case_name, "side": "right", "field": "*"})
            continue
        for key, value in left_case["answers"].items():
            other = right_case["answers"].get(key)
            if other is None:
                missing.append({"case": case_name, "side": "right", "field": key})
                continue
            if key.endswith(".probabilities"):
                left_entries = [entry.get("probability") for entry in value]
                right_entries = [entry.get("probability") for entry in other]
                if len(left_entries) != len(right_entries):
                    missing.append({"case": case_name, "side": "len", "field": key})
                    continue
                # Choice candidates carry `value`, score levels carry `label` +
                # `value`. Pair both so a reshuffled scale is not compared as if
                # the same numbers meant the same thing.
                labels_left = [(e.get("label"), e.get("value")) for e in value]
                labels_right = [(e.get("label"), e.get("value")) for e in other]
                if labels_left != labels_right:
                    missing.append({"case": case_name, "side": "label", "field": key})
                    continue
                for index, (a, b) in enumerate(zip(left_entries, right_entries)):
                    name = value[index].get("label") or value[index].get("value")
                    out.append((case_name, f"{key}[{name}]", a, b, difference(a, b), "probability"))
            elif key.endswith(".bbox"):
                if len(value) == 4 and len(other) == 4:
                    out.append((case_name, key, value, other,
                                max((difference(a, b) or 0.0) if difference(a, b) is not None else math.inf
                                    for a, b in zip(value, other)), "coordinate"))
                    out.append((case_name, f"{key}.iou", None, None, iou(value, other), "iou"))
            elif key.endswith(".point"):
                if len(value) == 2 and len(other) == 2:
                    out.append((case_name, key, value, other,
                                max((difference(a, b) or 0.0) if difference(a, b) is not None else math.inf
                                    for a, b in zip(value, other)), "coordinate"))
            elif key.endswith(".choice"):
                out.append((case_name, key, value, other,
                            0.0 if value == other else 1.0, "label"))
            elif isinstance(value, (int, float)) and isinstance(other, (int, float)):
                out.append((case_name, key, value, other, difference(value, other), unit_for(key)))
            else:
                out.append((case_name, key, value, other,
                            0.0 if value == other else 1.0, "label"))
    for case_name in right["cases"]:
        if case_name not in left["cases"]:
            missing.append({"case": case_name, "side": "left", "field": "*"})
    return out, missing


def summary(entries):
    """Per-class counts, max and mean, so the printed numbers can be recomputed.

    Every non-label row lands in its class bucket, including rows whose delta is
    not a finite number: those are counted separately rather than dropped, which
    keeps `count` equal to the number of rows and makes the mean reproducible by
    hand from the table above it.
    """
    by_unit = {}
    for _, _, _, _, delta, unit in entries:
        if unit == "label":
            continue
        bucket = by_unit.setdefault(unit, {"values": [], "invalid": 0})
        if delta is None or not (isinstance(delta, (int, float)) and math.isfinite(delta)):
            bucket["invalid"] += 1
        else:
            bucket["values"].append(delta)
    result = {}
    for unit, bucket in by_unit.items():
        values = bucket["values"]
        result[unit] = {
            "count": len(values) + bucket["invalid"],
            "compared": len(values),
            "invalid": bucket["invalid"],
            "max": max(values) if values else None,
            "mean": (sum(values) / len(values)) if values else None,
        }
    labels = [(case, field) for case, field, a, b, _, unit in entries
              if unit == "label" and a != b]
    result["label_mismatches"] = [{"case": c, "field": f} for c, f in labels]
    return result


def tolerance_failures(entries):
    """Every row that breaks its class budget, or whose delta is unusable."""
    failures = []
    for case, field, left, right, delta, unit in entries:
        if unit == "label":
            continue
        if delta is None or not (isinstance(delta, (int, float)) and math.isfinite(delta)):
            failures.append({"case": case, "field": field, "unit": unit,
                             "detail": f"non-finite or unusable delta ({left!r} vs {right!r})"})
            continue
        if unit == "probability" and delta > TOLERANCE["probability_abs"]:
            failures.append({"case": case, "field": field, "unit": unit,
                             "detail": f"dP={delta:.6f} > {TOLERANCE['probability_abs']}"})
        elif unit == "score" and delta > TOLERANCE["score_abs"]:
            failures.append({"case": case, "field": field, "unit": unit,
                             "detail": f"dS={delta:.6f} > {TOLERANCE['score_abs']}"})
        elif unit == "iou" and delta < TOLERANCE["bbox_iou"]:
            failures.append({"case": case, "field": field, "unit": unit,
                             "detail": f"IoU={delta:.6f} < {TOLERANCE['bbox_iou']}"})
    return failures


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("left", help="reference file (e.g. the PyTorch FP32 path)")
    parser.add_argument("right", help="file to diff against it (e.g. the FP32 ONNX path)")
    parser.add_argument("--json-out", default=None)
    parser.add_argument("--fail-over", action="store_true",
                        help="exit non-zero if any delta exceeds the port tolerance")
    args = parser.parse_args()

    left = json.load(open(args.left))
    right = json.load(open(args.right))
    entries, missing = rows(left, right)
    stats = summary(entries)

    print(f"{'case':<24}{'field':<34}{'left':>13}{'right':>13}{'delta':>12}  unit")
    for case, field, a, b, delta, unit in entries:
        def fmt(v):
            if isinstance(v, list):
                return "[" + ",".join(f"{x:.4f}" for x in v) + "]"
            if isinstance(v, float):
                return f"{v:.6f}"
            return str(v)

        shown = "n/a" if delta is None or not math.isfinite(delta) else f"{delta:.6f}"
        print(f"{case:<24}{field:<34}{fmt(a):>13}{fmt(b):>13}{shown:>12}  {unit}")

    print()
    for unit, values in stats.items():
        if unit == "label_mismatches":
            continue
        worst = "n/a" if values["max"] is None else f"{values['max']:.6f}"
        mean = "n/a" if values["mean"] is None else f"{values['mean']:.6f}"
        note = f" (invalid={values['invalid']})" if values["invalid"] else ""
        print(f"{unit:<12} n={values['count']:<4} max={worst} mean={mean}{note}")
    if stats.get("label_mismatches"):
        print("label mismatches:", json.dumps(stats["label_mismatches"], ensure_ascii=False))
    if missing:
        print("unpaired fields:", json.dumps(missing, ensure_ascii=False))

    over = tolerance_failures(entries)
    if over:
        print(f"OVER TOLERANCE ({len(over)})")
        for item in over:
            print(f"  {item['case']}.{item['field']} [{item['unit']}] {item['detail']}")

    if args.json_out:
        json.dump({"left": args.left, "right": args.right,
                   "rows": [{"case": c, "field": f, "left": a, "right": b,
                             "delta": d, "unit": u} for c, f, a, b, d, u in entries],
                   "summary": stats, "unpaired": missing,
                   "over_tolerance": over, "tolerance": TOLERANCE},
                  open(args.json_out, "w"), ensure_ascii=False, indent=1)
        print(f"wrote {args.json_out}")

    if args.fail_over and (over or missing or stats.get("label_mismatches")):
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
