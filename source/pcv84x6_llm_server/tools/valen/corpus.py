"""Official-reference harness for Valen-Decision-1.5-0.8B.

Runs the model owners' own code path (`model.predict`) on CPU in FP32 and dumps
every number the port must reproduce: predicate probabilities, choice
distributions, score expectations and bbox geometry.

This module is imported both by the x86 reference runner and by the board-side
comparison, so the request corpus is defined exactly once.
"""

import json
import os
import sys

# The checkpoint ships its own modelling code at the top level of the repo.
MODEL_DIR = os.environ.get("VALEN_MODEL_DIR", "/w/model")


def text_cases():
    """Text-only decisions covering predicate, choice and score questions."""
    return [
        {
            "name": "address_change",
            "input": "Please send my order to my new address.",
            "questions": [
                {
                    "name": "change_address",
                    "type": "predicate",
                    "instructions": "Is the customer requesting a delivery address change?",
                }
            ],
        },
        {
            "name": "mixed_intents",
            "input": "I was charged twice for order 88213 and I want a refund, but keep the subscription active.",
            "questions": [
                {
                    "name": "refund",
                    "type": "predicate",
                    "instructions": "Is the customer asking for a refund?",
                },
                {
                    "name": "cancel",
                    "type": "predicate",
                    "instructions": "Is the customer cancelling the subscription?",
                },
                {
                    "name": "intent",
                    "type": "choice",
                    "instructions": "What is the customer's primary intent?",
                    "choices": [
                        {"value": "billing", "description": "Payment, invoice or refund issues."},
                        {"value": "delivery", "description": "Shipping, tracking or address issues."},
                        {"value": "account", "description": "Login, profile or subscription changes."},
                    ],
                },
            ],
        },
        {
            "name": "urgency_score",
            "input": "Your service has been down for three days. Our production line is stopped and we are losing money every hour.",
            "questions": [
                {
                    "name": "urgency",
                    "type": "score",
                    "instructions": "How urgent is this request?",
                    "levels": [
                        {"label": "none", "description": "No time pressure."},
                        {"label": "low", "description": "Can wait a week."},
                        {"label": "medium", "description": "Should be handled in a few days."},
                        {"label": "high", "description": "Needs attention today."},
                    ],
                }
            ],
        },
        {
            "name": "chinese_ticket",
            "input": "我昨天买的手机屏幕有裂纹，开机就黑屏，想退货。",
            "questions": [
                {
                    "name": "退货",
                    "type": "predicate",
                    "instructions": "客户是否要求退货？",
                },
                {
                    "name": "破损",
                    "type": "predicate",
                    "instructions": "客户是否反映产品有物理损坏？",
                },
            ],
        },
    ]


def image_cases():
    """Image decisions: a synthetic scene with a known, locatable object."""
    return [
        {
            "name": "scene_box_and_checks",
            "image": "assets/scene.png",
            "questions": [
                {
                    "name": "mug",
                    "type": "bbox",
                    "instructions": "The red mug.",
                    "image": 0,
                },
                {
                    "name": "has_mug",
                    "type": "predicate",
                    "instructions": "Is there a mug on the table?",
                },
                {
                    "name": "scene_type",
                    "type": "choice",
                    "instructions": "What kind of scene is this?",
                    "choices": [
                        {"value": "indoor", "description": "An indoor scene."},
                        {"value": "outdoor", "description": "An outdoor scene."},
                    ],
                },
            ],
        },
        {
            # Predicate only, no bbox question: the prompt still carries 576
            # image tokens, so this is the case that proves the board fills the
            # vit rows from the request's media rather than from a bbox readout.
            "name": "scene_predicate_only",
            "image": "assets/scene.png",
            "questions": [
                {
                    "name": "has_mug",
                    "type": "predicate",
                    "instructions": "Is there a mug on the table?",
                }
            ],
        },
    ]


def build_messages(case, image_paths):
    """Wrap a case into the public `input` field, attaching media when present."""
    if "image" not in case:
        return case["input"]
    content = [{"type": "input_text", "text": case["input"]}] if "input" in case else []
    content.append({"type": "input_image", "image_url": image_paths[case["image"]]})
    return [{"role": "user", "content": content}]


def to_request(case, image_paths):
    return {
        "input": build_messages(case, image_paths),
        "questions": case["questions"],
    }


def flatten(result):
    """JSON-safe dict of every answer, keyed by `<case>.<question>.<field>`."""
    out = {}
    for answer in result["answers"]:
        base = answer["name"]
        for key, value in answer.items():
            if key in ("name", "type"):
                continue
            out[f"{base}.{key}"] = value
    return out


def main():
    import torch
    from transformers import AutoModel, AutoProcessor

    torch.set_grad_enabled(False)
    torch.set_float32_matmul_precision("highest")

    model = AutoModel.from_pretrained(
        MODEL_DIR, trust_remote_code=True, dtype="float32", attn_implementation="sdpa"
    ).eval()
    processor = AutoProcessor.from_pretrained(MODEL_DIR, trust_remote_code=True)

    results = {}
    for case in text_cases() + image_cases():
        request = to_request(case, {})
        output = model.predict(request, processor=processor)
        results[case["name"]] = {"request": request, "answers": flatten(output)}
    json.dump(results, open(sys.argv[1], "w"), ensure_ascii=False, indent=1)
    print("wrote", sys.argv[1], "cases", len(results))


if __name__ == "__main__":
    main()
