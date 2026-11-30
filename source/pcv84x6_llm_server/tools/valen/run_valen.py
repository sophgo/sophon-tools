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
import math
import os
import sys
import time

import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)

import valen_heads as vh  # noqa: E402

NEGATIVE = -1.0e9


def visibility(segments, prefix):
    """Boolean [L, L] mask, same rule as tools/valen_mask.py / block_attention."""
    segs = np.asarray(segments, dtype=np.int64)
    order = np.arange(len(segs))
    query_prefix = order[:, None] < prefix
    key_prefix = order[None, :] < prefix
    suffix = key_prefix | (segs[None, :] == 0) | (segs[None, :] == segs[:, None])
    return np.where(query_prefix, key_prefix, suffix)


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
    """Preprocess one image on the board; returns (pixels, grid, pos tables)."""
    data = open(path, "rb").read()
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
    return {"pixels": pixels_np, "grid": (grid_t, grid_h, grid_w), "patches": patches,
            "width": width, "pos_ids": pos_ids_np, "pos_idx": pos_idx_np,
            "pos_weight": pos_weight_np, "n_pixels": total}


def rope_positions(lib, ids, grids):
    """M-RoPE [3, n] for the prompt, given one {t,h,w} per image."""
    n = len(ids)
    ids_c = (ctypes.c_int * n)(*ids)
    grids_c = (ctypes.c_int * (len(grids) * 3))(*[v for g in grids for v in g])
    pos3 = (ctypes.c_int * (3 * n))()
    message = ctypes.c_char_p()
    rc = lib.llm_vision_rope(ids_c, ctypes.c_int(n), grids_c, ctypes.c_int(len(grids)),
                             ctypes.c_int(248053), ctypes.c_int(248056),
                             ctypes.c_int(2), pos3, ctypes.byref(message))
    if rc != 0:
        raise RuntimeError("vision rope: " + err(message))
    return pos3


def err(msg):
    return msg.value.decode() if msg.value else "unknown error"


def run_case(lib, engine, plan, heads, vocab, hidden, image=None, vit_patches=0):
    """Prefill one compiled row with its own visibility mask; return hidden rows."""
    message = ctypes.c_char_p()
    session = lib.llm_session_new(engine, ctypes.byref(message))
    if not session:
        raise RuntimeError("session: " + err(message))
    try:
        ids = np.asarray(plan["input_ids"], dtype=np.int32)
        # Pad the prompt up to a 64-row multiple so *every* token the model
        # reads goes through the prefill graph.
        #
        # The engine runs a dynamic prefill on the aligned head and replays the
        # tail through the decode graphs, which see K/V slot by slot in causal
        # order. Valen's block mask is bidirectional *within a block*, so a
        # readout row must see later tokens of its own block -- tokens a
        # replay has not written yet. Padding with image-pad tokens is
        # semantically free here (every readout is its own "Question N
        # Decision:" row, and the pad rows sit after the last readout), and it
        # keeps the readouts inside the prefill where the real mask applies.
        pad = (-len(ids)) % 64
        ids = np.asarray(list(plan["input_ids"]) + [248056] * pad, dtype=np.int32)
        # Pad rows join the shared glue block (segment 0): visible to suffix
        # rows, outside the state prefix, and they carry the trailing answer
        # rows (`Question N Decision:`) so every readout inside the block stays
        # visible to every other.
        segments = list(plan["segments"]) + [0] * pad
        graph_len = len(ids)
        visible = visibility(segments, plan["prefix"])
        flat = np.ascontiguousarray(visible.astype(np.uint8).reshape(-1))
        rc = lib.llm_session_set_prefill_visibility(
            engine, session, flat.ctypes.data_as(ctypes.c_char_p),
            ctypes.c_int(visible.shape[0]), ctypes.byref(message))
        if rc != 0:
            raise RuntimeError("set_prefill_visibility: " + err(message))

        begin = time.monotonic()
        int_p = ctypes.POINTER(ctypes.c_int)
        null_ints = ctypes.cast(None, int_p)
        pos3 = None
        n_images = 0
        offsets = patches_c = None
        # Typed nulls: the four per-image buffers are arrays of pointers.
        null_fpp = ctypes.cast(None, ctypes.POINTER(ctypes.POINTER(ctypes.c_float)))
        null_ipp = ctypes.cast(None, ctypes.POINTER(ctypes.POINTER(ctypes.c_int)))
        pixels = pos_weight_c = null_fpp
        pos_ids_c = pos_idx_c = null_ipp
        if image is not None:
            # One image, spliced at its first <|image_pad|>; the engine runs the
            # vit graph and copies the visual rows into the embedding matrix.
            grids = [list(image["grid"])]
            pos3 = rope_positions(lib, plan["input_ids"], grids)
            first_pad = plan["input_ids"].index(248056)
            offsets = (ctypes.c_int * 1)(first_pad)
            patches_c = (ctypes.c_int * 1)(image["patches"])
            # Arrays of one pointer each, matching `const T* const*`.
            float_p = ctypes.POINTER(ctypes.c_float)
            pix = image["pixels"].ctypes.data_as(float_p)
            pixels = ctypes.cast(ctypes.byref(pix), ctypes.POINTER(float_p))
            pids = image["pos_ids"].ctypes.data_as(int_p)
            pos_ids_c = ctypes.cast(ctypes.byref(pids), ctypes.POINTER(int_p))
            pidx = image["pos_idx"].ctypes.data_as(int_p)
            pos_idx_c = ctypes.cast(ctypes.byref(pidx), ctypes.POINTER(int_p))
            pw = image["pos_weight"].ctypes.data_as(float_p)
            pos_weight_c = ctypes.cast(ctypes.byref(pw), ctypes.POINTER(float_p))
            n_images = 1
        print(f"  [plan] L={len(ids)} graph_len={graph_len} images={n_images} "
              f"mask={visible.shape[0]}x{visible.shape[1]}", flush=True)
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


def evaluate(plan, hidden_rows, heads):
    """Run the Mixer/Grounding heads over the board's hidden states."""
    mixer = vh.MixerHead(heads)
    ground = vh.GroundingHead(heads)
    out = {}
    for question in plan["questions"]:
        spans = {"context": tuple(question["context_span"]),
                 "instruction": tuple(question["instruction_span"]),
                 "candidates": [tuple(s) for s in question["candidate_spans"]],
                 "decision": question["readout"]}
        if question["kind"] == "bbox":
            positions = question["image_positions"]
            grid = question["image_grid"]
            logits, boxes = ground.forward(hidden_rows[question["readout"]],
                                           hidden_rows[positions], grid)
            decoded = ground.decode(logits, boxes, grid)
            out[question["qid"]] = {"type": "bbox", **decoded}
            continue
        features = mixer.features(hidden_rows, spans)
        logits = mixer.forward(features)
        scores = logits.astype(np.float64)
        probs = np.exp(scores - scores.max())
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
            # Resolve media against --media-root so image_token_count can size it.
            resolved = json.loads(json.dumps(body))
            source = resolved.get("input")
            if isinstance(source, list):
                for message in source:
                    content = message.get("content")
                    if not isinstance(content, list):
                        continue
                    for part in content:
                        if part.get("type") in ("input_image", "image_url"):
                            path = part.get("image_url") or part.get("image")
                            if isinstance(path, str) and not os.path.isabs(path):
                                path = os.path.join(args.media_root, path)
                            part["image_url"] = path
            plans[name] = rq.compile_request(tokenizer, resolved)
            plans[name]["answers"] = {}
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

    prepared = None
    if args.image:
        prepared = prepare_image(lib, args.image, args.vit_patches,
                                 min_pixels=args.min_pixels, max_pixels=args.max_pixels)
        print(f"image: grid={prepared['grid']} patches={prepared['patches']}")

    out = {"bmodel": os.path.basename(args.bmodel), "load_seconds": load_seconds, "cases": {}}
    for name, entry in plans.items():
        try:
            # Whether to run the vit depends on whether the *request* carries an
            # image, not on whether some question happens to need a bbox readout.
            # A predicate-only question about an image still has 576 image_pad
            # tokens in the prompt, and those rows must be filled from the vit.
            needs_image = bool(entry.get("has_image"))
            rows, elapsed = run_case(lib, engine, entry, heads, args.vocab, args.hidden,
                                     image=prepared if needs_image else None,
                                     vit_patches=args.vit_patches)
            if rows is None or rows.shape[0] < entry["length"]:
                raise RuntimeError(f"hidden rows too short: "
                                   f"{0 if rows is None else rows.shape[0]} < {entry['length']}")
            hidden_rows = bf16_to_float(rows)
            internal = evaluate(entry, hidden_rows, heads)
            answers = public(entry, internal)
            out["cases"][name] = {"answers": answers, "seconds": elapsed,
                                  "usage": entry["usage"]}
            print(f"{name}: {elapsed*1000:.0f} ms -> {json.dumps(answers, ensure_ascii=False)}")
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
