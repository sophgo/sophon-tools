"""Compile a public Valen request into the row the bmodel consumes.

The board has no torch, so the official `Compiler` cannot run there. This is a
dependency-free reproduction of the parts the bmodel needs, and it is checked
against the official compiler's own output (`dump_official_plan.py`) rather than
trusted: see `--verify-against`.

What it reproduces, from `compiler.py:_compile_shared` and `schema.py`:

* the chat template's user turn, with media rendered as the three vision tokens;
* the shared suffix: a `Question N / Task: type / Question: instructions /
  Candidates:` block per question, then every `Question N Decision:` readout;
* the segment ids (`-1` state prefix, `0` glue, `k` question k) and the bbox ids
  that `bbox_blocks` needs.

Tokenisation uses the checkpoint's `tokenizer.json` through `tokenizers`, which
the service already vendors.
"""

import json
import os

IMAGE_TOKEN = "<|image_pad|>"
VISION_START = "<|vision_start|>"
VISION_END = "<|vision_end|>"

NOUL_CANDIDATES = [("true", "True / 是：满足问题中的条件。"),
                   ("false", "False / 否：不满足问题中的条件。")]


def candidates_for(question):
    """Same rules as schema.candidates, for the public request's question types."""
    kind = question["type"]
    if kind == "predicate":
        return list(NOUL_CANDIDATES)
    if kind == "choice":
        return [(choice["value"], choice["description"]) for choice in question["choices"]]
    if kind == "score":
        return [(str(index), level["description"])
                for index, level in enumerate(question["levels"])]
    if kind == "bbox":
        return []
    raise ValueError(f"unsupported question type {kind!r}")


def level_labels(question):
    return [level["label"] for level in question.get("levels", [])] if question["type"] == "score" else []


def smart_resize(height, width, factor=32, min_pixels=65536, max_pixels=1638400):
    """qwen_vl_utils.smart_resize: the (h, w) the image processor resizes to."""
    import math
    hb = max(factor, round(height / factor) * factor)
    wb = max(factor, round(width / factor) * factor)
    if hb * wb > max_pixels:
        beta = math.sqrt(height * width / max_pixels)
        hb = max(factor, math.floor(height / beta / factor) * factor)
        wb = max(factor, math.floor(width / beta / factor) * factor)
    elif hb * wb < min_pixels:
        beta = math.sqrt(min_pixels / (height * width))
        hb = math.ceil(height * beta / factor) * factor
        wb = math.ceil(width * beta / factor) * factor
    return hb, wb


def image_token_count(path, patch_size=16, merge_size=2,
                      min_pixels=65536, max_pixels=1638400):
    """How many <|image_pad|> tokens the processor will emit for this image."""
    from PIL import Image
    with Image.open(path) as image:
        width, height = image.size
    resized_h, resized_w = smart_resize(height, width, patch_size * merge_size,
                                        min_pixels, max_pixels)
    return (resized_h // patch_size) * (resized_w // patch_size) // (merge_size ** 2)


def compile_request(tokenizer, request, media_count=0, media_paths=()):
    """Return the compiled row for one public `{input, questions}` request."""
    source = request["input"]
    ids = list(tokenizer.encode("<|im_start|>user\n", add_special_tokens=False).ids)
    images = 0
    if isinstance(source, str):
        ids += list(tokenizer.encode(source, add_special_tokens=False).ids)
    else:
        for message in source:
            content = message["content"]
            if isinstance(content, str):
                ids += list(tokenizer.encode(content, add_special_tokens=False).ids)
                continue
            for part in content:
                kind = part["type"]
                if kind in ("input_text", "text"):
                    ids += list(tokenizer.encode(part["text"], add_special_tokens=False).ids)
                elif kind in ("input_image", "image_url"):
                    # One <|image_pad|> per merged visual token, bracketed by the
                    # vision tokens, exactly as the processor lays it out.
                    # The processor sizes the image; when the media is not on
                    # this machine the request may state the count directly
                    # (`_image_pad_count`), which is what the pinned tests use.
                    declared = part.get("_image_pad_count")
                    path = part.get("image_url") or part.get("image") or part.get("path")
                    if declared:
                        pad = int(declared)
                    elif path:
                        pad = image_token_count(path)
                    else:
                        pad = 1
                    images += 1
                    ids += list(tokenizer.encode(VISION_START, add_special_tokens=False).ids)
                    ids += list(tokenizer.encode(IMAGE_TOKEN, add_special_tokens=False).ids) * pad
                    ids += list(tokenizer.encode(VISION_END, add_special_tokens=False).ids)
    ids += list(tokenizer.encode("<|im_end|>\n", add_special_tokens=False).ids)
    base = len(ids)
    segments = [-1] * base

    suffix, questions = [], []

    def append(text, segment, span=None):
        """Append `text`; return its token range, or the sub-range of `span`."""
        start = base + len(suffix)
        encoded = list(tokenizer.encode(text, add_special_tokens=False).ids)
        suffix.extend(encoded)
        segments.extend([segment] * len(encoded))
        if span is None:
            return start, start + len(encoded)
        head = list(tokenizer.encode(text[:span[0]], add_special_tokens=False).ids)
        body = list(tokenizer.encode(text[:span[1]], add_special_tokens=False).ids)
        return start + len(head), start + len(body)

    append("<|im_start|>user\n", 0)
    for index, question in enumerate(request["questions"]):
        block = index + 1
        kind = question["type"]
        pairs = candidates_for(question)
        # The prompt text carries the *internal* type name, which is `noul`
        # for a predicate (see decisions.to_internal), not "predicate".
        internal_kind = "noul" if kind == "predicate" else kind
        prefix = f"Question {index + 1}\nTask: {internal_kind}\nQuestion: "
        spans = []
        instruction_span = []
        if kind == "bbox":
            instruction_span = append(
                prefix + question["instructions"] + f"\nImage: {question.get('image', 0) + 1}\n",
                block, (len(prefix), len(prefix) + len(question["instructions"])))
        else:
            instruction_span = append(
                prefix + question["instructions"] + "\nCandidates:\n",
                block, (len(prefix), len(prefix) + len(question["instructions"])))
            for key, description in pairs:
                lead = key + ": " if kind != "score" else ""
                spans.append(append(lead + description, block))
                append("\n", block)
        # Internal kind: a predicate is `noul`, matching the official
        # decisions.to_internal mapping and the public response shape.
        questions.append({"qid": question.get("name", str(index)),
                          "kind": "noul" if kind == "predicate" else kind,
                          "keys": [key for key, _ in pairs], "candidate_spans": spans,
                          "instruction_span": list(instruction_span)})
    append("<|im_end|>\n<|im_start|>assistant\n", 0)
    for index, question in enumerate(questions):
        append(f"Question {index + 1} Decision:", index + 1)
        question["readout"] = base + len(suffix) - 1
        append("\n", index + 1)

    bbox_segments = [index + 1 for index, question in enumerate(questions) if question["kind"] == "bbox"]
    # Where the image pad rows sit: the grounding head scores every image token,
    # so a bbox question needs their positions. They are contiguous after each
    # <|vision_start|>.
    image_positions, grid = [], None
    flat_ids = ids + suffix
    pad_id = tokenizer.token_to_id(IMAGE_TOKEN)
    for position, token in enumerate(flat_ids):
        if token == pad_id:
            image_positions.append(position)
    if media_count:
        grid = media_count
    return {
        "input_ids": ids + suffix,
        "segments": segments,
        "prefix": base,
        "length": len(ids) + len(suffix),
        "questions": [
            dict(question,
                 context_span=[0, base],
                 instruction_span=question["instruction_span"],
                 bbox_segments=bbox_segments,
                 labels=level_labels(request["questions"][index]),
                 image_positions=image_positions if question["kind"] == "bbox" else None,
                 image_grid=grid if question["kind"] == "bbox" else None)
            for index, question in enumerate(questions)
        ],
        "bbox_segments": bbox_segments,
        "has_image": images > 0 or media_count > 0,
        "usage": {"input_tokens": len(ids) + len(suffix), "compute_tokens": len(ids) + len(suffix)},
    }


def load_tokenizer(model_dir):
    from tokenizers import Tokenizer
    path = model_dir if model_dir.endswith(".json") else os.path.join(model_dir, "tokenizer.json")
    return Tokenizer.from_file(path)


def verify(tokenizer, request, official_plan):
    """Compare this compiler against the official compiler's own row."""
    mine = compile_request(tokenizer, request)
    problems = []
    if mine["input_ids"] != official_plan["input_ids"]:
        first = next((i for i, (a, b) in enumerate(zip(mine["input_ids"], official_plan["input_ids"])) if a != b),
                     min(len(mine["input_ids"]), len(official_plan["input_ids"])))
        problems.append(f"input_ids diverge at {first} "
                        f"(len {len(mine['input_ids'])} vs {len(official_plan['input_ids'])})")
    if mine["segments"] != official_plan["segments"]:
        diff = sum(1 for a, b in zip(mine["segments"], official_plan["segments"]) if a != b)
        problems.append(f"segments differ at {diff} positions")
    mine_reads = [question["readout"] for question in mine["questions"]]
    ref_reads = [question["readout"] for question in official_plan["questions"]]
    if mine_reads != ref_reads:
        problems.append(f"readouts {mine_reads} != {ref_reads}")
    return problems
