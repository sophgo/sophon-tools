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


def _image_size(source):
    """``(width, height)`` of an image given as a path *or* as its bytes."""
    from PIL import Image
    import io

    stream = io.BytesIO(source) if isinstance(source, (bytes, bytearray)) else source
    with Image.open(stream) as image:
        return image.size


def image_token_count(path, patch_size=16, merge_size=2,
                      min_pixels=65536, max_pixels=1638400):
    """How many <|image_pad|> tokens the processor will emit for this image."""
    width, height = _image_size(path)
    resized_h, resized_w = smart_resize(height, width, patch_size * merge_size,
                                        min_pixels, max_pixels)
    return (resized_h // patch_size) * (resized_w // patch_size) // (merge_size ** 2)


def image_media(path, patch_size=16, merge_size=2, grid=None,
                min_pixels=65536, max_pixels=1638400):
    """One image's vit geometry, the way both the encoder and the head need it.

    `grid` is `(grid_t, grid_h, grid_w)` in *patch* units -- what the vit graph
    consumes -- and `merged` is `(rows, cols)` in merged-token units, which is
    the grid the Grounding head scores. The `<|image_pad|>` count is
    `t * rows * cols`, so a request's prompt length follows from its own media.
    """
    width, height = _image_size(path)
    resized_h, resized_w = smart_resize(height, width, patch_size * merge_size,
                                        min_pixels, max_pixels)
    if grid is None:
        grid = (1, resized_h // patch_size, resized_w // patch_size)
    grid_t, grid_h, grid_w = (int(v) for v in grid)
    rows, cols = grid_h // merge_size, grid_w // merge_size
    return {"path": path, "grid": [grid_t, grid_h, grid_w], "merged": [rows, cols],
            "patches": grid_t * grid_h * grid_w, "pad": grid_t * rows * cols}


def _offsets(tokenizer, text, ids, span):
    """Character offsets for `ids` inside `text`, aligned to `span`.

    `tokenizers` reports offsets only for the full string it encodes, so this
    walks the two boundaries the caller actually needs: it encodes the text and
    reads the per-token offsets, falling back to reconstructing them from the
    decoded pieces when the fast tokenizer is not available. Only the tokens
    around `span` matter, so the walk stops once it can no longer overlap.
    """
    encoded = tokenizer.encode(text, add_special_tokens=False)
    getter = getattr(encoded, "offsets", None)
    if getter is not None and len(getter) == len(ids):
        return list(getter)
    # Fallback: decode progressively. Slower but exact enough for the handful
    # of blocks a request has, and this path only runs without offsets support.
    offsets, cursor = [], 0
    for i in range(len(ids)):
        end = len(tokenizer.decode(ids[:i + 1], skip_special_tokens=False))
        offsets.append((cursor, end))
        cursor = end
    return offsets


def compile_request(tokenizer, request, media=None):
    """Return the compiled row for one public `{input, questions}` request.

    `media` describes the request's images in the order they appear, one
    `image_media(...)` dict each. It is what decides the `<|image_pad|>` count,
    the readout positions of a bbox question and the grid the grounding head
    scores -- so it must come from the *same* preprocessing the vit runs, not
    from a global flag. Callers that only need the token layout (the pinned
    tests) may leave it out and let each part declare `_image_pad_count`.

    Passing `media` (even an empty list) means "these are all the images"; a
    request that carries more is a caller error rather than something to guess
    at, because guessing gives it a prompt length the vit output cannot fill.
    """
    source = request["input"]
    ids = list(tokenizer.encode("<|im_start|>user\n", add_special_tokens=False).ids)
    media_given = media is not None
    media = list(media or ())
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
                    # vision tokens, exactly as the processor lays it out. The
                    # count comes from this image's own preprocessing; when the
                    # media is not on this machine the request may state it
                    # directly (`_image_pad_count`), which is what the pinned
                    # tests use.
                    declared = part.get("_image_pad_count")
                    path = part.get("image_url") or part.get("image") or part.get("path")
                    if images < len(media) and media[images].get("pad"):
                        pad = int(media[images]["pad"])
                    elif media_given:
                        raise ValueError(
                            f"request carries more images than the {len(media)} prepared")
                    elif declared:
                        pad = int(declared)
                    elif path:
                        pad = image_token_count(path)
                    else:
                        pad = 1
                    images += 1
                    ids += list(tokenizer.encode(VISION_START, add_special_tokens=False).ids)
                    ids += list(tokenizer.encode(IMAGE_TOKEN, add_special_tokens=False).ids) * pad
                    ids += list(tokenizer.encode(VISION_END, add_special_tokens=False).ids)
    if media_given and len(media) != images:
        raise ValueError(f"request carries {images} image(s) but {len(media)} were prepared")
    ids += list(tokenizer.encode("<|im_end|>\n", add_special_tokens=False).ids)
    base = len(ids)
    segments = [-1] * base

    suffix, questions = [], []

    def append(text, segment, span=None):
        """Append `text`; return the token range covering character `span`.

        The official compiler tokenises the whole block with offset mapping and
        keeps every token that *overlaps* the character span:

            encoded = tokenizer(text, return_offsets_mapping=True)
            indices = [i for i, (a, b) in enumerate(encoded["offset_mapping"])
                       if a < span[1] and b > span[0]]

        Re-encoding a text prefix instead gives a different answer wherever the
        boundary falls inside a token: a word-leading " Is" token starts one
        character *before* the space-separated prefix ends, so the official
        span includes it and a prefix cut does not. That shifts which hidden
        rows the Mixer pools and moves the answer by ~0.01, so this reproduces
        the overlap rule rather than approximating it.
        """
        start = base + len(suffix)
        encoded = tokenizer.encode(text, add_special_tokens=False)
        suffix.extend(encoded.ids)
        segments.extend([segment] * len(encoded.ids))
        if span is None:
            return start, start + len(encoded.ids)
        offsets = _offsets(tokenizer, text, encoded.ids, span)
        indices = [i for i, (a, b) in enumerate(offsets) if a < span[1] and b > span[0]]
        if not indices:
            raise ValueError(f"empty token span for {text[:span[0]]!r}")
        return start + indices[0], start + indices[-1] + 1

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
                # The pool covers the description only, not the `key: ` lead --
                # the official compiler passes `(len(prefix), len(prefix) +
                # len(description))` for exactly that reason.
                spans.append(append(lead + description, block,
                                    (len(lead), len(lead) + len(description))))
                append("\n", block)
        # Internal kind: a predicate is `noul`, matching the official
        # decisions.to_internal mapping and the public response shape.
        questions.append({"qid": question.get("name", str(index)),
                          "kind": "noul" if kind == "predicate" else kind,
                          # Which image a bbox question localizes: it decides
                          # whose rows the grounding head scores.
                          "image": int(question.get("image", 0) or 0),
                          "keys": [key for key, _ in pairs], "candidate_spans": spans,
                          "instruction_span": list(instruction_span)})
    append("<|im_end|>\n<|im_start|>assistant\n", 0)
    for index, question in enumerate(questions):
        append(f"Question {index + 1} Decision:", index + 1)
        question["readout"] = base + len(suffix) - 1
        append("\n", index + 1)

    bbox_segments = [index + 1 for index, question in enumerate(questions) if question["kind"] == "bbox"]
    # Where each image's pad rows sit: the grounding head scores the rows of the
    # image *its own question* points at, not of every image in the request, so
    # a request with two images gives each bbox question a different slice. The
    # pad tokens of one image are contiguous after its <|vision_start|>.
    pad_id = tokenizer.token_to_id(IMAGE_TOKEN)
    flat_ids = ids + suffix
    runs, previous = [], False
    for position, token in enumerate(flat_ids):
        if token != pad_id:
            previous = False
            continue
        if previous:
            runs[-1].append(position)
        else:
            runs.append([position])
            previous = True
    if media_given and len(runs) != len(media):
        raise ValueError(f"prompt lays out {len(runs)} image block(s) but "
                         f"{len(media)} image(s) were prepared")
    # Two images written back to back with nothing between them form one run of
    # pad tokens, so the run split alone cannot tell them apart; the declared
    # pad counts can. Split by those counts, falling back to the run starts.
    per_image = []
    if media and sum(int(im.get("pad") or 0) for im in media) == sum(len(r) for r in runs):
        flat = [position for run in runs for position in run]
        cursor = 0
        for image in media:
            take = int(image.get("pad") or 0)
            per_image.append((flat[cursor:cursor + take], image.get("merged")))
            cursor += take
    else:
        per_image = [(run, image.get("merged")) for run, image in zip(runs, media)]
        if not media:
            # No media description: the blocks are known but no grid is, and a
            # bbox question without a grid would be scored against a made-up one.
            per_image = [(run, None) for run in runs]

    def media_for(question):
        if question["kind"] != "bbox" or not per_image:
            return None, None
        index = question.get("image", 0) or 0
        if index >= len(per_image):
            raise ValueError(f"{question['qid']}: bbox refers to image {index}, "
                             f"request carries {len(per_image)}")
        return per_image[index]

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
                 image_positions=media_for(question)[0],
                 image_grid=media_for(question)[1])
            for index, question in enumerate(questions)
        ],
        "bbox_segments": bbox_segments,
        "has_image": images > 0,
        "usage": {"input_tokens": len(ids) + len(suffix), "compute_tokens": len(ids) + len(suffix)},
    }


def load_tokenizer(model_dir):
    from tokenizers import Tokenizer
    path = model_dir if model_dir.endswith(".json") else os.path.join(model_dir, "tokenizer.json")
    return Tokenizer.from_file(path)


def verify(tokenizer, request, official_plan, media=None):
    """Compare this compiler against the official compiler's own row.

    With `media` supplied the image geometry is checked too: the pad rows, the
    merged grid a bbox question scores and the readout positions must all be the
    ones the official compiler recorded, not merely self-consistent.
    """
    mine = compile_request(tokenizer, request, media)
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
    for got, want in zip(mine["questions"], official_plan["questions"]):
        if got.get("image_positions") != want.get("image_positions"):
            problems.append(f"{got['qid']}: image positions differ")
        # The role spans decide which hidden rows the Mixer pools, so a span
        # that is off by one token changes the answer without changing the
        # prompt. Compare them, not just the row count.
        for key in ("readout", "instruction_span", "candidate_spans", "context_span"):
            a, b = got.get(key), want.get(key)
            if key == "candidate_spans":
                a = [list(s) for s in (a or ())]
                b = [list(s) for s in (b or ())]
            elif key in ("instruction_span", "context_span") and a is not None:
                a = list(a)
            if a != b:
                problems.append(f"{got['qid']}: {key} {a} != {b}")
        # The merged grid is a property of the image, so it can only be compared
        # when this call was given the media. Without it the board supplies the
        # grid from its own preprocessing and prints it for the record.
        if media and got.get("image_grid") != want.get("image_grid"):
            problems.append(f"{got['qid']}: image grid {got.get('image_grid')} != "
                            f"{want.get('image_grid')}")
    if bool(mine["has_image"]) != bool(official_plan.get("has_image")):
        problems.append(f"has_image {mine['has_image']} != {official_plan.get('has_image')}")
    return problems
