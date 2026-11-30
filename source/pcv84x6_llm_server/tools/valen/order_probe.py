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
    parser.add_argument("--image", default="scene.png")
    parser.add_argument("--out", required=True)
    parser.add_argument("--hidden", type=int, default=1024)
    args = parser.parse_args()
    os.environ.setdefault("LLM_DEBUG_HIDDEN", "2")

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
    prepared = bv.prepare_image(lib, args.image, 2304, min_pixels=65536, max_pixels=589824)

    def run(name):
        entry = plans[name]
        needs_image = bool(entry.get("has_image"))
        rows, _ = bv.run_case(lib, engine, entry, heads, 248320, args.hidden,
                              image=prepared if needs_image else None,
                              vit_patches=2304)
        hidden = bv.bf16_to_float(rows)
        return bv.public(entry, bv.evaluate(entry, hidden, heads))

    # The reviewer's exact interleaving, then one repeat of the first plan.
    order = ["urgency_score", "scene_predicate_only", "scene_box_and_checks",
             "urgency_score"]
    trace = []
    for index, name in enumerate(order):
        answers = run(name)
        score = answers.get("urgency.score")
        high = None
        for item in answers.get("urgency.probabilities", []):
            if str(item.get("label")) == "3":
                high = item["probability"]
        trace.append({"step": index, "case": name, "urgency.score": score,
                      "urgency.p3": high,
                      "has_mug": answers.get("has_mug.probability")})
        print(f"{index} {name:<24} score={score} p3={high} "
              f"has_mug={answers.get('has_mug.probability')}", flush=True)

    baseline = [t for t in trace if t["case"] == "urgency_score"]
    spread = (max(t["urgency.score"] for t in baseline)
              - min(t["urgency.score"] for t in baseline))
    print(f"\nurgency spread across the interleaving: {spread:.6f}")
    json.dump({"trace": trace, "urgency_spread": spread}, open(args.out, "w"), indent=1)
    lib.llm_engine_free(engine)


if __name__ == "__main__":
    main()
