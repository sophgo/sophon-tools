"""Dump the official compiler's exact compiled row for each reference case.

Reimplementing `compiler.py` invites silent divergence (one token of difference
and the board answers a different question than the reference). So instead of
guessing, this runs the checkpoint's own `Compiler` and saves what it produced:
input ids, per-token segment ids, prefix length and every readout position.

The board plan is then built *from this file*, not from a reimplementation.
"""

import json
import os
import sys

import numpy as np

MODEL_DIR = os.environ.get("VALEN_MODEL_DIR", "/w/refmodel")
ROOT = os.environ.get("VALEN_ROOT", "/w")


def _level_labels(request, qid):
    """The level labels the public request declared for this question."""
    for question in request.get("questions", []):
        if question.get("name", "") == qid:
            return [level["label"] for level in question.get("levels", [])]
    return []


def main():
    import torch
    from transformers import AutoProcessor


    # The checkpoint's modules are a package (relative imports), so go through
    # the model's own runtime module rather than importing them piecemeal.
    from transformers.dynamic_module_utils import get_class_from_dynamic_module

    Compiler = get_class_from_dynamic_module(
        "compiler.Compiler", MODEL_DIR, trust_remote_code=True)
    to_internal = get_class_from_dynamic_module(
        "decisions.to_internal", MODEL_DIR, trust_remote_code=True)

    processor = AutoProcessor.from_pretrained(MODEL_DIR, trust_remote_code=True)
    config = json.load(open(os.path.join(MODEL_DIR, "config.json")))
    compiler = Compiler(processor, ROOT, config["valen_max_length"],
                        config["valen_media_kwargs"], execution=config["qwen_execution"])

    reference = json.load(open(os.path.join(ROOT, "refrun/reference.json")))
    out = {}
    for name, case in reference["cases"].items():
        internal = to_internal(case["request"], allow_video=True)
        state = compiler.compile({"request": internal})
        if state.inputs is None:
            raise SystemExit(f"{name}: compiler produced no shared inputs")
        ids = state.inputs["input_ids"][0].numpy().astype(np.int64)
        segments = state.questions[0].branches[0].segments.numpy().astype(np.int64)
        questions = []
        for question in state.questions:
            branch = question.branches[0]
            questions.append({
                "qid": question.qid,
                "kind": question.kind,
                "keys": list(question.keys),
                # Score questions carry the level *labels* (none/low/medium/high)
                # from the request; the board must echo the label, not the index,
                # or the comparison cannot check the mapping.
                "labels": _level_labels(case["request"], question.qid),
                "readout": int(branch.decision_position),
                "context_span": list(branch.context_span),
                "instruction_span": list(branch.instruction_span),
                "candidate_spans": [list(s) for s in (branch.candidate_spans or [])],
                "image_positions": (
                    branch.image_positions.numpy().astype(np.int64).tolist()
                    if branch.image_positions is not None else None),
                "image_grid": list(branch.image_grid) if branch.image_grid else None,
                "bbox_segments": list(branch.bbox_segments or []),
            })
        out[name] = {
            "input_ids": ids.tolist(),
            "segments": segments.tolist(),
            "prefix": int(questions[0]["context_span"][1]),
            "length": int(len(ids)),
            "questions": questions,
            "bbox_segments": list(state.questions[0].branches[0].bbox_segments or ()),
            # The board must decide whether to run the vit from the request's
            # media, not from whether a question happens to carry a bbox readout.
            "has_image": bool(state.media),
            "usage": {"input_tokens": state.logical_tokens,
                      "compute_tokens": state.compute_tokens},
            "answers": case["answers"],
        }
        print(f"{name}: L={len(ids)} prefix={out[name]['prefix']} "
              f"{len(questions)} qs logical={state.logical_tokens}")

    json.dump(out, open(os.path.join(ROOT, "official_plans.json"), "w"), ensure_ascii=False)
    print("wrote official_plans.json")


if __name__ == "__main__":
    main()
