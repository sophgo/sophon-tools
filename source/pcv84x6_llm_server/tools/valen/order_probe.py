"""Interleaved-request state isolation probe.

Reviewer finding: with one loaded engine, running
`urgency -> single-image predicate -> full image -> urgency again`
moved the score from 2.52405 to 2.62796. That is state leaking between sessions.

This runs a fixed interleaving and prints the score after every step, so a
leak shows up as the same plan producing a different number depending on what
ran before it. `--repeat-urgency` alone (fresh engine) is the control.
"""

import argparse
import ctypes
import json
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)

import run_valen as bv  # noqa: E402
import valen_heads as vh  # noqa: E402


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--bmodel", required=True)
    parser.add_argument("--lib", required=True)
    parser.add_argument("--plans", required=True)
    parser.add_argument("--heads", required=True)
    parser.add_argument("--out", required=True)
    parser.add_argument("--hidden", type=int, default=1024)
    # A fixed, reproducible interleaving: a text-only score, then two questions
    # about the same picture, then the same score again. The two questions in
    # the middle share an image so a per-request media mix-up shows up as a
    # changed `has_mug` as well. `--order`/`--images` let the probe be pointed
    # at other plans without editing it.
    parser.add_argument("--order", nargs="+", default=[
        "urgency_score", "scene_predicate_only", "scene_box_and_checks",
        "urgency_score", "score_repeat"])
    parser.add_argument("--images", nargs="*", default=[],
                        help="one image per --order entry that needs media")
    args = parser.parse_args()
    os.environ.setdefault("LLM_DEBUG_HIDDEN", "2")
    if args.images and len(args.images) != len(args.order):
        parser.error("--images needs one entry per --order entry, or none at all")

    plans = json.load(open(args.plans))
    heads = vh.load(args.heads)
    for name, entry in plans.items():
        entry.setdefault("has_image", any(q.get("image_positions") for q in entry["questions"]))

    lib = bv.bind(args.lib)
    message = ctypes.c_char_p()
    engine = lib.llm_engine_load(args.bmodel.encode(), 0, ctypes.byref(message))
    if not engine:
        raise SystemExit("load: " + bv.err(message))
    lib.llm_engine_set_vocab_size(engine, 248320)
    prepared = {}
    if args.images:
        for name, path in zip(args.order, args.images):
            if path:
                prepared[name] = bv.prepare_image(lib, path, 2304,
                                                  min_pixels=65536, max_pixels=589824)

    def run(name):
        entry = plans[name]
        # Each case gets its own media, exactly as the request entry point does.
        media = [prepared[name]] if name in prepared else []
        rows, _ = bv.run_case(lib, engine, entry, heads, 248320, args.hidden,
                              image=media, vit_patches=2304)
        hidden = bv.bf16_to_float(rows)
        return bv.public(entry, bv.evaluate(entry, hidden, heads))

    # The reviewer's exact interleaving, then one repeat of the first plan.
    trace = []
    for index, name in enumerate(args.order):
        answers = run(name)
        score = answers.get("urgency.score")
        high = None
        for item in answers.get("urgency.probabilities", []):
            if item.get("label") == "high":
                high = item["probability"]
        trace.append({"step": index, "case": name, "urgency.score": score,
                      "urgency.p_high": high,
                      "has_mug": answers.get("has_mug.probability")})
        print(f"{index} {name:<24} score={score} p_high={high} "
              f"has_mug={answers.get('has_mug.probability')}", flush=True)

    baseline = [t for t in trace if t["case"] == "urgency_score"]
    spread = (max(t["urgency.score"] for t in baseline)
              - min(t["urgency.score"] for t in baseline))
    print(f"\nurgency spread across the interleaving: {spread:.6f}")
    json.dump({"trace": trace, "urgency_spread": spread, "order": args.order},
              open(args.out, "w"), indent=1)
    lib.llm_engine_free(engine)


if __name__ == "__main__":
    main()
