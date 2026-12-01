"""Run Valen-Decision on the CV84X6 board and record answers for comparison.

Drives `libcv84x6_llm.so` directly (the service's own engine, with the one
addition of `llm_session_set_prefill_visibility`), then evaluates the Mixer and
Grounding heads on the board CPU with numpy.

Input is `official_plans.json`: the official compiler's own compiled rows, so
the board sees byte-identical token ids, segment ids and readout positions.
Nothing here re-derives the prompt.

Usage (on the board):
    python3 board_valen.py --bmodel ... --lib .../libcv84x6_llm.so \\
        --plans official_plans.json --heads heads.npz --out board.json
"""

import argparse
import ctypes
import json
import os
import sys
import time

import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)

import valen_heads as vh  # noqa: E402
import valen_mask as vm  # noqa: E402

NEGATIVE = -1.0e9
PAD_TOKEN = 248056        # <|image_pad|>


def visibility(segments, prefix, bbox_segments=(), valid=None):
    """Boolean [L, L] mask, exactly the official `bbox_blocks` structure.

    This has to go through `valen_mask`, not a local copy of the trailing rule:
    `bbox_blocks` rewrites the segment ids *before* `segment_mask` (every
    non-bbox question collapses into one block), and a mask built from the raw
    segment ids differs from the official one at thousands of positions in every
    multi-question case. `valen_mask` is the module pinned against the official
    `forward_kwargs -> segment_mask`, so the executor uses it rather than
    re-deriving anything.
    """
    segs = vm.collapse_bbox_blocks(segments, bbox_segments)
    return vm.segment_mask(segs, prefix, valid)


def bind(lib_path):
    lib = ctypes.CDLL(lib_path)
    vp, ci, cp = ctypes.c_void_p, ctypes.c_int, ctypes.c_char_p
    lib.llm_engine_load.restype = vp
    lib.llm_engine_load.argtypes = [cp, ci, ctypes.POINTER(cp)]
    lib.llm_engine_set_vocab_size.argtypes = [vp, ci]
    lib.llm_engine_free.argtypes = [vp]
    lib.llm_session_new.restype = vp
    lib.llm_session_new.argtypes = [vp, ctypes.POINTER(cp)]
    lib.llm_session_free.argtypes = [vp]
    lib.llm_session_prefill.restype = ci
    int_p = ctypes.POINTER(ctypes.c_int)
    float_p = ctypes.POINTER(ctypes.c_float)
    # images: n_images | const int* offsets | const int* patches |
    #         const float* const* pixels | const int* const* pos_ids |
    #         const int* const* pos_idx | const float* const* pos_weight
    # The last four are arrays of pointers, one entry per image.
    lib.llm_session_prefill.argtypes = [
        vp, vp, int_p, ci, int_p, ci,
        int_p, int_p, ctypes.POINTER(float_p), ctypes.POINTER(int_p),
        ctypes.POINTER(int_p), ctypes.POINTER(float_p), ctypes.POINTER(cp)]
    lib.llm_session_set_prefill_visibility.restype = ci
    lib.llm_session_set_prefill_visibility.argtypes = [vp, vp, ctypes.c_char_p, ci,
                                                       ctypes.POINTER(cp)]
    lib.llm_session_debug_rows.restype = ci
    lib.llm_session_debug_rows.argtypes = [vp, ctypes.POINTER(ctypes.c_uint16), ci]
    lib.llm_session_token_len.restype = ci
    lib.llm_session_token_len.argtypes = [vp]
    # Vision: preprocess one image, build its position tables, and the M-RoPE
    # index for a prompt that contains it.
    lib.llm_image_preprocess.restype = ci
    lib.llm_image_preprocess.argtypes = [
        ctypes.c_char_p, ci, ci, ci, ci, ci, ctypes.c_longlong,
        ctypes.c_longlong, int_p, ctypes.POINTER(ctypes.c_float),
        ctypes.POINTER(cp)]
    lib.llm_vision_pos_tables.argtypes = [
        ci, ci, ci, ci, int_p, int_p, ctypes.POINTER(ctypes.c_float)]
    lib.llm_vision_rope.argtypes = [
        int_p, ci, int_p, ci, ci, ci, ci, int_p, ctypes.POINTER(cp)]
    return lib


def prepare_image(lib, path, vit_max_patches, patch=16, merge=2, temporal=2,
                  min_pixels=4 * 32 * 32, max_pixels=0):
    """Preprocess one image on the board; returns (pixels, grid, pos tables).

    ``path`` may be a filesystem path or the image's own bytes. The in-process
    service (``app/engine/valen.py``) hands over bytes: a request's images
    arrive base64 in the RPC message and nothing on the board needs a temporary
    file for them, which would also be one more path to clean up on failure.
    """
    data = path if isinstance(path, (bytes, bytearray)) else open(path, "rb").read()
    out = (ctypes.c_int * 5)()
    message = ctypes.c_char_p()
    total = lib.llm_image_preprocess(data, ctypes.c_int(len(data)),
                                     ctypes.c_int(vit_max_patches), ctypes.c_int(patch),
                                     ctypes.c_int(merge), ctypes.c_int(temporal),
                                     ctypes.c_longlong(min_pixels),
                                     ctypes.c_longlong(max_pixels or vit_max_patches * patch * patch),
                                     out, None, ctypes.byref(message))
    if total < 0:
        raise RuntimeError("image preprocess: " + err(message))
    pixels = (ctypes.c_float * total)()
    lib.llm_image_preprocess(data, ctypes.c_int(len(data)), ctypes.c_int(vit_max_patches),
                             ctypes.c_int(patch), ctypes.c_int(merge),
                             ctypes.c_int(temporal), ctypes.c_longlong(min_pixels),
                             ctypes.c_longlong(max_pixels or vit_max_patches * patch * patch),
                             out, pixels, ctypes.byref(message))
    grid_t, grid_h, grid_w, patches, width = (out[i] for i in range(5))
    pos_ids = (ctypes.c_int * (patches * 2))()
    pos_idx = (ctypes.c_int * (patches * 4))()
    pos_weight = (ctypes.c_float * (patches * 4))()
    lib.llm_vision_pos_tables(ctypes.c_int(grid_t), ctypes.c_int(grid_h), ctypes.c_int(grid_w),
                              ctypes.c_int(48), pos_ids, pos_idx, pos_weight)
    # Keep every vit input in numpy memory: uploads from ctypes arrays were
    # observed to produce NaN vit output on this board even though the bytes
    # are identical, while numpy-backed buffers of the same content do not.
    pixels_np = np.ctypeslib.as_array(pixels).copy()
    pos_ids_np = np.ctypeslib.as_array(pos_ids).copy()
    pos_idx_np = np.ctypeslib.as_array(pos_idx).copy()
    pos_weight_np = np.ctypeslib.as_array(pos_weight).copy()
    # The grounding head scores merged tokens, so the grid it needs is the patch
    # grid divided by the merge size -- the same relation the official
    # `_image_tokens` uses (`rows, cols = h // merge, w // merge`). And one
    # <|image_pad|> per merged token is what the prompt carries for this image.
    return {"pixels": pixels_np, "grid": (grid_t, grid_h, grid_w),
            "merged": (grid_h // merge, grid_w // merge),
            "pad": patches // (merge * merge),
            "patches": patches, "width": width, "pos_ids": pos_ids_np,
            "pos_idx": pos_idx_np, "pos_weight": pos_weight_np, "n_pixels": total}


def rope_positions(lib, ids, grids, pad=0):
    """M-RoPE [3, n+pad] for the prompt, given one {t,h,w} per image.

    The three axes must cover the *submitted* token array, not the unpadded
    prompt: prefill slices `pos3` by its own row count, so a shorter matrix
    would be read past its end and the padded rows would get whatever followed.
    Padding rows are ordinary text positions (the engine's own default for a
    prompt without media), so the image blocks keep their absolute position and
    the pad tail just continues the counter.
    """
    n = len(ids)
    total = n + pad
    ids_c = (ctypes.c_int * total)(*list(ids) + [PAD_TOKEN] * pad)
    grids_c = (ctypes.c_int * (len(grids) * 3))(*[v for g in grids for v in g])
    pos3 = (ctypes.c_int * (3 * total))()
    message = ctypes.c_char_p()
    rc = lib.llm_vision_rope(ids_c, ctypes.c_int(total), grids_c, ctypes.c_int(len(grids)),
                             ctypes.c_int(248053), ctypes.c_int(PAD_TOKEN),
                             ctypes.c_int(2), pos3, ctypes.byref(message))
    if rc != 0:
        raise RuntimeError("vision rope: " + err(message))
    return pos3


def err(msg):
    return msg.value.decode() if msg.value else "unknown error"


def resolve_media(request, media_root):
    """Resolve every media path in a public request; reject what we cannot run.

    Returns the paths in the order the images appear in the prompt. Anything the
    port does not support -- video, remote URLs, a missing file -- is reported
    here as a request error rather than reaching the engine.
    """
    paths = []
    source = request.get("input")
    if isinstance(source, str):
        return paths
    for message in source or ():
        content = message.get("content")
        if not isinstance(content, list):
            continue
        for part in content:
            kind = part.get("type")
            if kind in ("input_video", "video_url"):
                raise ValueError("video is not supported by this port; send an image or text")
            if kind not in ("input_image", "image_url"):
                continue
            path = part.get("image_url") or part.get("image") or part.get("path")
            if not isinstance(path, str) or not path:
                raise ValueError(f"image part without a usable path: {part!r}")
            if "://" in path:
                raise ValueError(f"remote media is not supported on the board: {path}")
            path = path if os.path.isabs(path) else os.path.join(media_root, path)
            if not os.path.isfile(path):
                raise ValueError(f"media not found: {path}")
            paths.append(path)
    return paths


def run_case(lib, engine, plan, heads, vocab, hidden, image=None, vit_patches=0):
    """Prefill one compiled row with its own visibility mask; return hidden rows."""
    message = ctypes.c_char_p()
    session = lib.llm_session_new(engine, ctypes.byref(message))
    if not session:
        raise RuntimeError("session: " + err(message))
    try:
        # Pad the prompt up to a 64-row multiple so *every* token the model
        # reads goes through the prefill graph.
        #
        # The engine runs a dynamic prefill on the aligned head and replays the
        # tail through the decode graphs, which see K/V slot by slot in causal
        # order. Valen's block mask is bidirectional *within a block*, so a
        # readout row must see later tokens of its own block -- tokens a
        # replay has not written yet. The engine refuses that rather than
        # silently running a causal mask (set_prefill_visibility's contract), so
        # the padding is what makes the request legal, not an optimisation.
        # Padding with image-pad tokens is semantically free here (every readout
        # is its own "Question N Decision:" row, and the pad rows sit after the
        # last readout), and it keeps the readouts inside the prefill where the
        # real mask applies.
        pad = (-len(plan["input_ids"])) % 64
        ids = np.asarray(list(plan["input_ids"]) + [PAD_TOKEN] * pad, dtype=np.int32)
        # Pad rows use PADDING (-2), not the glue block (0). Glue is visible to
        # every suffix row, so padding with 0 would give every readout extra
        # visible rows the official prompt does not have.
        segments = list(plan["segments"]) + [vm.PADDING] * pad
        # The pad rows are not part of the prompt, so they are not valid keys
        # for anyone: exactly what the official compiler's padding column says.
        valid = np.zeros(len(segments), dtype=bool)
        valid[:len(plan["input_ids"])] = True
        # One square matrix over the *whole* prompt the engine is about to
        # prefill (padded length included), which is what the API takes.
        visible = visibility(segments, plan["prefix"], plan.get("bbox_segments") or (),
                             valid)
        flat = np.ascontiguousarray(visible.astype(np.uint8).reshape(-1))
        rc = lib.llm_session_set_prefill_visibility(
            engine, session, flat.ctypes.data_as(ctypes.c_char_p),
            ctypes.c_int(visible.shape[0]), ctypes.byref(message))
        if rc != 0:
            raise RuntimeError("set_prefill_visibility: " + err(message))

        begin = time.monotonic()
        int_p = ctypes.POINTER(ctypes.c_int)
        pos3 = None
        n_images = 0
        offsets = patches_c = None
        # Typed nulls: the four per-image buffers are arrays of pointers.
        null_fpp = ctypes.cast(None, ctypes.POINTER(ctypes.POINTER(ctypes.c_float)))
        null_ipp = ctypes.cast(None, ctypes.POINTER(ctypes.POINTER(ctypes.c_int)))
        pixels = pos_weight_c = null_fpp
        pos_ids_c = pos_idx_c = null_ipp
        prepared = [im for im in (image or ()) if im is not None]
        if prepared:
            # Every image in the request is spliced at its own first
            # <|image_pad|>; the engine runs the vit graph for each and copies
            # its visual rows into the embedding matrix.
            pos3 = rope_positions(lib, plan["input_ids"],
                                  [list(im["grid"]) for im in prepared], pad)
            float_p = ctypes.POINTER(ctypes.c_float)
            pad_id = PAD_TOKEN
            starts, stops = [], []
            for im in prepared:
                first = plan["input_ids"].index(pad_id, stops[-1] if stops else 0)
                starts.append(first)
                stops.append(first + im["patches"] // 4)
            n_images = len(prepared)
            offsets = (ctypes.c_int * n_images)(*starts)
            patches_c = (ctypes.c_int * n_images)(*[im["patches"] for im in prepared])
            # Arrays of one pointer each, matching `const T* const*`.
            def pointers(items, cast):
                held = [im[key].ctypes.data_as(cast) for im, key in items]
                array = (cast * len(held))(*held)
                return ctypes.cast(array, ctypes.POINTER(cast)), array
            pixels, _keep_px = pointers([(im, "pixels") for im in prepared], float_p)
            pos_ids_c, _keep_ids = pointers([(im, "pos_ids") for im in prepared], int_p)
            pos_idx_c, _keep_idx = pointers([(im, "pos_idx") for im in prepared], int_p)
            pos_weight_c, _keep_w = pointers([(im, "pos_weight") for im in prepared], float_p)
        print(f"  [plan] L={len(ids)} padded={len(ids)} prompt={len(plan['input_ids'])} "
              f"images={n_images} mask={visible.shape[0]}x{visible.shape[1]} "
              f"rope=3x{len(ids)}", flush=True)
        rc = lib.llm_session_prefill(
            engine, session, ids.ctypes.data_as(int_p),
            ctypes.c_int(len(ids)), pos3, ctypes.c_int(n_images),
            offsets, patches_c, pixels, pos_ids_c, pos_idx_c, pos_weight_c,
            ctypes.byref(message))
        elapsed = time.monotonic() - begin
        if rc != 0:
            raise RuntimeError("prefill: " + err(message))

        rows = np.zeros(len(ids) * hidden, dtype=np.uint16)
        got = lib.llm_session_debug_rows(session, rows.ctypes.data_as(
            ctypes.POINTER(ctypes.c_uint16)), ctypes.c_int(len(ids) * hidden))
        rows = rows.reshape(-1, hidden)[:max(0, got // hidden)] if got > 0 else None
        return rows, elapsed
    finally:
        lib.llm_session_free(session)


def bf16_to_float(bits):
    return (bits.astype(np.uint32) << 16).view(np.float32)


def evaluate(plan, hidden_rows, heads, temperature=1.0):
    """Run the Mixer/Grounding heads over the board's hidden states.

    ``temperature`` is the official request field, applied the way
    ``valen_sdk.responses.answer`` applies it -- a plain calibration of the
    candidate logits, ``softmax(logits / T)`` -- so a caller that asks for a
    sharper or flatter distribution gets the numbers the reference would give.
    The default 1.0 is a no-op, which is why the accepted board cross-check (it
    sends no temperature) is unaffected.

    A ``bbox`` question has no candidates and ignores it: the grounding head
    picks a box, it does not calibrate a choice.
    """
    mixer = vh.MixerHead(heads)
    ground = vh.GroundingHead(heads)
    out = {}
    for question in plan["questions"]:
        spans = {"context": tuple(question["context_span"]),
                 "instruction": tuple(question["instruction_span"]),
                 "candidates": [tuple(s) for s in question["candidate_spans"]],
                 "decision": question["readout"]}
        if question["kind"] == "bbox":
            positions = question.get("image_positions")
            grid = question.get("image_grid")
            if not positions or grid is None:
                # The grounding head scores the image rows of the image this
                # question points at. Without them there is no box to report;
                # failing loudly beats a made-up grid or a None crash.
                raise RuntimeError(f"{question['qid']}: bbox question has no image rows "
                                   f"(positions={positions}, grid={grid}); the request's "
                                   "media did not reach the compiler")
            logits, boxes = ground.forward(hidden_rows[question["readout"]],
                                           hidden_rows[positions], grid)
            decoded = ground.decode(logits, boxes, grid)
            out[question["qid"]] = {"type": "bbox", **decoded}
            continue
        features = mixer.features(hidden_rows, spans)
        logits = mixer.forward(features)
        scores = logits.astype(np.float64)
        # Center first so the maximum stays zero even at very small T.
        # Other logits may scale to -inf, which correctly gives zero weight.
        with np.errstate(over="ignore", under="ignore"):
            probs = np.exp((scores - scores.max()) / temperature)
        probs = (probs / probs.sum()).tolist()
        if question["kind"] == "noul":
            out[question["qid"]] = {"type": "noul",
                                    "noul": probs[question["keys"].index("true")]}
        elif question["kind"] == "choice":
            mode = int(np.argmax(probs))
            out[question["qid"]] = {
                "type": "choice",
                "probabilities": dict(zip(question["keys"], probs)),
                "choice": question["keys"][mode],
                "confidence": 1.0 if len(probs) == 1 else max(
                    0.0, (max(probs) - 1 / len(probs)) / (1 - 1 / len(probs))),
            }
        else:
            mode = int(np.argmax(probs))
            distance = sum(p * abs(i - mode) for i, p in enumerate(probs))
            uniform = sum(abs(i - (len(probs) - 1) / 2) for i in range(len(probs))) / len(probs)
            out[question["qid"]] = {
                "type": "score",
                "probabilities": dict(zip(question["keys"], probs)),
                "score": sum(i * p for i, p in enumerate(probs)),
                "confidence": max(0.0, 1.0 - distance / uniform),
            }
    return out


def public(plan, internal):
    """Map internal answers onto the reference's `<question>.<field>` keys."""
    answers = {}
    for question in plan["questions"]:
        value = internal[question["qid"]]
        name = question["qid"]
        if value["type"] == "noul":
            answers[f"{name}.probability"] = value["noul"]
        elif value["type"] == "bbox":
            answers[f"{name}.bbox"] = value["bbox"]
            answers[f"{name}.point"] = value["point"]
            answers[f"{name}.confidence"] = value["confidence"]
        elif value["type"] == "choice":
            answers[f"{name}.probabilities"] = [
                {"value": k, "probability": p} for k, p in value["probabilities"].items()]
            answers[f"{name}.choice"] = value["choice"]
            answers[f"{name}.confidence"] = value["confidence"]
        else:
            # The level label comes from the request (none/low/medium/high), not
            # from the internal candidate key, which is just the index.
            labels = question.get("labels") or []
            answers[f"{name}.probabilities"] = [
                {"label": labels[i] if i < len(labels) else k,
                 "value": i, "probability": p}
                for i, (k, p) in enumerate(value["probabilities"].items())]
            answers[f"{name}.score"] = value["score"]
            answers[f"{name}.confidence"] = value["confidence"]
    return answers


def compiled_answer(plan, internal):
    """Typed answers in the official public Decisions shape (``protocol.to_public``).

    The rest of this file speaks the *comparison* shape (``public()``'s
    ``"<name>.probability"`` keys), because that is what `compare.py` and the
    reference files use. A client of the service expects the official shape
    instead -- one ordered object per question with ``name``/``type`` and only
    the fields that kind has -- so this is the translation, kept next to the
    numbers it translates rather than in the HTTP layer, where it would be a
    second definition of the same contract.

    ``to_public`` itself cannot be imported: it is part of ``valen-sdk``, which
    the board does not have. Everything it does is here, including the two
    details that are easy to get wrong: a ``score`` answer carries the level
    labels *and* the expected value, and a ``choice`` answer's ``choice`` field
    is the winning candidate's original value (not its internal key).
    """
    out = []
    for question in plan["questions"]:
        value = internal[question["qid"]]
        entry = {"name": question["qid"],
                 # The public type, not the internal one: a predicate is `noul`
                 # inside the prompt ("Task: noul"), and `predicate` outside.
                 "type": "predicate" if question["kind"] == "noul" else question["kind"]}
        if value["type"] == "noul":
            entry["probability"] = value["noul"]
        elif value["type"] == "bbox":
            entry.update(bbox=value["bbox"], point=value["point"],
                         confidence=value["confidence"])
        elif value["type"] == "choice":
            entry["probabilities"] = [
                {"value": key, "probability": probability}
                for key, probability in value["probabilities"].items()]
            entry["choice"] = value["choice"]
            entry["confidence"] = value["confidence"]
        else:
            labels = question.get("labels") or []
            entry["probabilities"] = [
                {"label": labels[index] if index < len(labels) else key,
                 "value": index, "probability": probability}
                for index, (key, probability) in enumerate(value["probabilities"].items())]
            entry["score"] = value["score"]
            entry["confidence"] = value["confidence"]
        out.append(entry)
    return out


class ValenRunner:
    """One loaded engine, driven request by request.

    This is what ``app/engine/valen.py`` wraps for the service, and what the
    CLI's ``--request`` path uses, so a request answers identically whether it
    arrived over HTTP or from a JSON file. The state it owns is the loaded
    bmodel and the decision heads -- both immutable after ``load`` -- plus one
    fresh engine session per request, which is what keeps two requests from
    seeing each other's KV (MYS-3180's interleaved-request finding).

    Not thread-safe: the caller serialises. The worker does that with the same
    ``_Serialised`` gate the other auxiliary engines use, because the NPU runs
    one forward at a time anyway.
    """

    def __init__(self, lib, engine, heads, tokenizer, vocab=248320, hidden=1024,
                 vit_patches=2304, min_pixels=65536, max_pixels=589824):
        self.lib = lib
        self.engine = engine
        self.heads = heads
        self.tokenizer = tokenizer
        self.vocab = vocab
        self.hidden = hidden
        self.vit_patches = vit_patches
        self.min_pixels = min_pixels
        self.max_pixels = max_pixels

    def close(self):
        if self.engine:
            self.lib.llm_engine_free(self.engine)
            self.engine = None

    def predict(self, request):
        """One public ``{input, questions}`` request -> typed answers + usage.

        Media arrive as the raw bytes of each image, already base64-decoded by
        the caller, in prompt order. They are preprocessed here by the same
        routine the vit runs, so the pad count, the merged grid and a bbox
        question's readout rows all come from the request's own picture.
        """
        import request as rq

        images = split_media(request)
        media = [prepare_image(self.lib, blob, self.vit_patches,
                               min_pixels=self.min_pixels,
                               max_pixels=self.max_pixels)
                 for blob, _name in images]
        plan = rq.compile_request(self.tokenizer, request, media)
        rows, elapsed = run_case(self.lib, self.engine, plan, self.heads,
                                 self.vocab, self.hidden, image=media,
                                 vit_patches=self.vit_patches)
        if rows is None or rows.shape[0] < plan["length"]:
            raise RuntimeError(
                f"hidden rows too short: {0 if rows is None else rows.shape[0]} "
                f"< {plan['length']}")
        # `temperature` travels with the validated request (app.api.decisions
        # keeps it); 1.0 when absent, which is the pinned reference scale.
        internal = evaluate(plan, bf16_to_float(rows), self.heads,
                           temperature=float(request.get("temperature", 1.0)))
        return {
            "answers": compiled_answer(plan, internal),
            "usage": {"input_tokens": plan["usage"]["input_tokens"],
                      # Always 0: Valen does not decode. Stated rather than
                      # omitted because the official response carries the field
                      # and a client may read it.
                      "output_tokens": 0},
            "internal_usage": {"compute_tokens": plan["usage"]["compute_tokens"]},
            "seconds": elapsed,
            "images": len(media),
            "media": [{"name": name, "grid": list(item["grid"]),
                       "merged": list(item["merged"]), "pad": item["pad"],
                       "bytes": len(blob)}
                      for (blob, name), item in zip(images, media)],
        }


def split_media(request):
    """The request's images as ``[(bytes, name), ...]``, in prompt order.

    The service hands over already-decoded bytes (``_image_bytes`` in the
    request); a JSON request from a file carries paths. Both are accepted, in
    the same order the prompt lays the images out, so one code path serves the
    HTTP route and the CLI.

    Refusals happen here, once: a video part, a remote URL, or a named-but-
    missing file is a request error with a sentence, not a traceback halfway
    through a prefill.
    """
    out = []
    source = request.get("input")
    if isinstance(source, str):
        return out
    for message in source or ():
        content = message.get("content")
        if not isinstance(content, list):
            continue
        for part in content:
            kind = part.get("type")
            if kind in ("input_video", "video_url"):
                raise ValueError("video is not supported by this port; send an image or text")
            if kind not in ("input_image", "image_url"):
                continue
            blob = part.get("_image_bytes")
            if isinstance(blob, (bytes, bytearray)):
                # The API normalises an image part to OpenAI's
                # `image_url: {url}`, so the display name is one level down.
                url = part.get("image_url")
                name = url.get("url") if isinstance(url, dict) else url
                out.append((bytes(blob), name or "image"))
                continue
            url = part.get("image_url")
            path = (url.get("url") if isinstance(url, dict) else url) \
                or part.get("image") or part.get("path")
            if not isinstance(path, str) or not path:
                raise ValueError(f"image part without usable media: {part!r}")
            if "://" in path:
                raise ValueError(f"remote media is not supported on the board: {path}")
            if not os.path.isfile(path):
                raise ValueError(f"media not found: {path}")
            out.append((open(path, "rb").read(), path))
    return out


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--bmodel", required=True)
    parser.add_argument("--lib", required=True)
    parser.add_argument("--plans", default="",
                        help="precompiled official plans (offline replay)")
    parser.add_argument("--request", default="",
                        help="a public {input, questions} JSON to compile and run on the board")
    parser.add_argument("--tokenizer", default="",
                        help="tokenizer.json (or its directory) for --request")
    parser.add_argument("--media-root", default=".",
                        help="base directory for relative media paths in --request")
    parser.add_argument("--heads", required=True)
    parser.add_argument("--out", required=True)
    parser.add_argument("--vocab", type=int, default=248320)
    parser.add_argument("--hidden", type=int, default=1024)
    parser.add_argument("--image", default="", help="path to the image for image cases")
    parser.add_argument("--vit-patches", type=int, default=2304)
    parser.add_argument("--min-pixels", type=int, default=65536,
                        help="valen_media_kwargs.images_kwargs.size.shortest_edge")
    parser.add_argument("--max-pixels", type=int, default=589824,
                        help="valen_media_kwargs.images_kwargs.size.longest_edge")
    args = parser.parse_args()
    if not args.plans and not args.request:
        parser.error("one of --plans or --request is required")

    # The engine only fills debug_rows when this is set (see Engine::capture_rows).
    os.environ.setdefault("LLM_DEBUG_HIDDEN", "2")

    heads = vh.load(args.heads)
    if args.request:
        # The reviewer's requirement: drive the board from a fresh public
        # request, not from a precompiled plan. Tokenisation and the prompt
        # layout are reproduced in request.py and verified byte-for-byte against
        # the official compiler's own output.
        import request as rq
        if not args.tokenizer:
            parser.error("--request needs --tokenizer")
        tokenizer = rq.load_tokenizer(args.tokenizer)
        loaded = json.load(open(args.request))
        cases = loaded if isinstance(loaded, list) else [loaded]
        plans = {}
        for index, case in enumerate(cases):
            name = case.get("name") or f"request_{index}"
            body = case.get("request", case)
            # Resolve each media path against --media-root, then compile from it.
            # A request the port cannot serve becomes that request's error, not
            # the whole batch's: the caller gets every other answer plus a
            # sentence saying exactly what was wrong with this one.
            try:
                resolved = json.loads(json.dumps(body))
                plans[name] = {"request": resolved,
                               "media_paths": resolve_media(resolved, args.media_root)}
            except Exception as exc:                            # noqa: BLE001
                plans[name] = {"error": str(exc)}
    else:
        plans = json.load(open(args.plans))
    lib = bind(args.lib)

    message = ctypes.c_char_p()
    begin = time.monotonic()
    engine = lib.llm_engine_load(args.bmodel.encode(), 0, ctypes.byref(message))
    if not engine:
        raise SystemExit("load: " + err(message))
    load_seconds = time.monotonic() - begin
    lib.llm_engine_set_vocab_size(engine, args.vocab)
    print(f"loaded in {load_seconds:.1f}s")

    if args.request:
        # Compile now: each image is preprocessed on *this* board by the same
        # routine the vit will run, so the pad count, the merged grid and a bbox
        # question's grid all come from that request's own media.
        import request as rq
        for name, entry in plans.items():
            if entry.get("error"):
                continue
            try:
                media = [prepare_image(lib, path, args.vit_patches,
                                       min_pixels=args.min_pixels,
                                       max_pixels=args.max_pixels)
                         for path in entry["media_paths"]]
                plan = rq.compile_request(tokenizer, entry["request"], media)
                plan["media"] = media
                plan["media_paths"] = entry["media_paths"]
                plan["answers"] = {}
                plans[name] = plan
                if media:
                    print(f"{name}: media grid={[list(m['grid']) for m in media]} "
                          f"merged={[list(m['merged']) for m in media]}", flush=True)
            except Exception as exc:                            # noqa: BLE001
                import traceback
                plans[name] = {"error": str(exc), "traceback": traceback.format_exc()}
                print(f"{name}: COMPILE FAILED {exc}", flush=True)

    prepared = None
    if args.image:
        prepared = prepare_image(lib, args.image, args.vit_patches,
                                 min_pixels=args.min_pixels, max_pixels=args.max_pixels)
        print(f"image: grid={prepared['grid']} patches={prepared['patches']}")

    out = {"bmodel": os.path.basename(args.bmodel), "load_seconds": load_seconds, "cases": {}}
    for name, entry in plans.items():
        try:
            if entry.get("error"):
                raise RuntimeError(entry["error"])
            # The images to encode are the ones this request carries, from this
            # request's own preprocessing: pad count, merged grid and bbox grid
            # all follow the image, not a global flag. `--image` remains only as
            # a fallback for precompiled plans, which carry no media paths.
            media = [im for im in (entry.get("media") or []) if im is not None]
            if not media and prepared is not None and entry.get("has_image"):
                media = [prepared]
            if entry.get("has_image") and not media:
                raise RuntimeError("this request carries an image but none was "
                                   "preprocessed; check --media-root and the path")
            rows, elapsed = run_case(lib, engine, entry, heads, args.vocab, args.hidden,
                                     image=media, vit_patches=args.vit_patches)
            if rows is None or rows.shape[0] < entry["length"]:
                raise RuntimeError(f"hidden rows too short: "
                                   f"{0 if rows is None else rows.shape[0]} < {entry['length']}")
            hidden_rows = bf16_to_float(rows)
            internal = evaluate(entry, hidden_rows, heads)
            answers = public(entry, internal)
            out["cases"][name] = {"answers": answers, "seconds": elapsed,
                                  "usage": entry["usage"], "images": len(media),
                                  "media": [{"path": p, "grid": list(m["grid"]),
                                             "merged": list(m["merged"])}
                                            for p, m in zip(entry.get("media_paths") or (), media)]}
            print(f"{name}: {elapsed*1000:.0f} ms images={len(media)} -> "
                  f"{json.dumps(answers, ensure_ascii=False)}")
        except Exception as exc:                                # noqa: BLE001
            import traceback
            out["cases"][name] = {"error": str(exc), "traceback": traceback.format_exc()}
            print(f"{name}: FAILED {exc}")
            traceback.print_exc()

    lib.llm_engine_free(engine)
    json.dump(out, open(args.out, "w"), ensure_ascii=False, indent=1)
    print("wrote", args.out)


if __name__ == "__main__":
    main()
