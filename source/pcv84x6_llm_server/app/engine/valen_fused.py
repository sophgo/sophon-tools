"""Valen static prefill. Reuse the service prompt, mask and head weights."""

import ctypes as c
import time

import numpy as np

from .cores import CoreList, core_kwargs
from .embed_fused import ERROR, F32, I32, FusedSession, check

U8 = c.POINTER(c.c_uint8)
U16 = c.POINTER(c.c_uint16)
MAX_PATCHES = 2304
PATCH_WIDTH = 1536


class Image(c.Structure):
    _fields_ = [("offset", c.c_int), ("patches", c.c_int), ("pixels", F32),
                ("positions", I32), ("indices", I32), ("weights", F32)]


def prepare_image(lib, data, min_pixels, max_pixels):
    """Decode once into NumPy storage. The native decoder enforces max_patches."""
    grid = (c.c_int * 5)()
    error = c.c_char_p()
    pixels = np.empty(MAX_PATCHES * PATCH_WIDTH, np.float32)
    size = lib.llm_image_preprocess(data, len(data), MAX_PATCHES, 16, 2, 2,
                                    min_pixels, max_pixels, grid, pixels.ctypes.data_as(F32),
                                    c.byref(error))
    if size < 0:
        raise ValueError("image preprocess failed: " + (error.value or b"").decode(errors="replace"))
    t, h, w, n, width = grid
    if (t != 1 or h <= 0 or w <= 0 or h % 2 or w % 2 or h*w != n or n > MAX_PATCHES
            or width != PATCH_WIDTH or size != n * width):
        raise ValueError("invalid image grid")
    positions = np.empty(n * 2, np.int32)
    indices = np.empty(n * 4, np.int32)
    weights = np.empty(n * 4, np.float32)
    lib.llm_vision_pos_tables(t, h, w, 48, positions.ctypes.data_as(I32),
                              indices.ctypes.data_as(I32), weights.ctypes.data_as(F32))
    return dict(grid=(t, h, w), merged=(h//2, w//2), pad=n//4, patches=n,
                pixels=pixels[:size], positions=positions, indices=indices, weights=weights)


def ground_best(head, decision, tokens, grid):
    """Score the whole grid, regress just the one box consumed by decode.

    The winning index is a function of the query and keys alone. Keeping
    all logits preserves the mass inside the box used for confidence.
    """
    height, width = grid
    if height <= 0 or width <= 0 or len(tokens) != height * width:
        raise ValueError("invalid grounding token grid")

    def apply(fn, x, name):
        prefix = f"grounding.{name}."
        return fn(x, head.w[prefix + "weight"], head.w[prefix + "bias"])

    d = apply(head._layer_norm, decision, "decision_norm")
    t = apply(head._layer_norm, tokens, "token_norm")
    q = apply(head._linear, head._gelu(apply(head._linear, d, "query.0")), "query.2")
    keys = apply(head._linear, t, "key")
    logits = (keys @ q) / head.scale
    best = int(logits.argmax())
    gate = 1.0 / (1.0 + np.exp(-apply(head._linear, d, "gate")))
    reg = apply(head._layer_norm, keys[best:best+1] * gate, "regress.0")
    reg = head._gelu(apply(head._linear, reg, "regress.1"))
    raw = apply(head._linear, reg, "regress.3")[0]
    distances = np.log1p(np.exp(raw)) + 0.5
    row, col = divmod(best, width)
    cx, cy = (col + 0.5) / width, (row + 0.5) / height
    box = np.clip([cx - distances[0] / width, cy - distances[1] / height,
                   cx + distances[2] / width, cy + distances[3] / height], 0, 1)
    return head.decode(logits, np.broadcast_to(box, (len(tokens), 4)), grid)


def evaluate(runner, plan, rows, heads, temperature):
    questions = plan["questions"]
    text = [q for q in questions if q["kind"] != "bbox"]
    result = runner.evaluate({**plan, "questions": text}, rows, heads, temperature=temperature)
    if len(text) != len(questions):
        ground = runner.vh.GroundingHead(heads)
        for q in questions:
            if q["kind"] == "bbox":
                box = ground_best(ground, rows[q["readout"]], rows[q["image_positions"]],
                                  q["image_grid"])
                result[q["qid"]] = {"type": "bbox", **box}
    return result



class FusedValen(FusedSession):
    def __init__(self, lib, model_path, dev_id, tokenizer, heads, rq, runner,
                 min_pixels, max_pixels, *, core_list: CoreList = None):
        self.tokenizer, self.heads = tokenizer, heads
        self.rq, self.runner = rq, runner
        self.min_pixels, self.max_pixels = min_pixels, max_pixels
        lib.cv_fused_decide.argtypes = [c.c_void_p, I32, c.c_int, I32, U8,
                                        c.POINTER(Image), c.c_int, U16, ERROR]
        lib.cv_fused_decide.restype = c.c_int
        gelu_fn = getattr(lib, "cv_valen_gelu_f32", None)
        if gelu_fn is not None:
            gelu_fn.argtypes = [F32, F32, c.c_int]
            gelu_fn.restype = None
            if hasattr(runner, "vh") and hasattr(runner.vh, "set_native_gelu"):
                runner.vh.set_native_gelu(gelu_fn)
        super().__init__(lib, model_path, dev_id, True, **core_kwargs(core_list))

    def forward(self, plan, media):
        ids = plan["input_ids"]
        n = len(ids)
        if not 0 < n <= 2048 or any(i < 0 or i >= 248320 for i in ids):
            raise ValueError("Valen requires 1..2048 valid prompt tokens")
        tokens = np.ascontiguousarray(ids, dtype=np.int32)
        mask = self.runner.visibility(plan["segments"], plan["prefix"],
                                      plan.get("bbox_segments") or ())
        if mask.shape != (n, n):
            raise ValueError("invalid Valen visibility mask")
        visible = np.ascontiguousarray(mask, dtype=np.uint8)
        images = (Image * len(media))()
        stop = 0
        for i, item in enumerate(media):
            start = ids.index(self.runner.PAD_TOKEN, stop)
            stop = start + item["pad"]
            images[i] = Image(start, item["patches"], item["pixels"].ctypes.data_as(F32),
                              item["positions"].ctypes.data_as(I32),
                              item["indices"].ctypes.data_as(I32),
                              item["weights"].ctypes.data_as(F32))
        pos_arr = None
        if media:
            pos = self.runner.rope_positions(self.lib, ids, [im["grid"] for im in media])
        else:
            pos_arr = np.tile(np.arange(n, dtype=np.int32), 3)
            pos = pos_arr.ctypes.data_as(I32)
        rows = np.empty((n, 1024), np.uint16)
        error = c.c_char_p()
        if self.lib.cv_fused_decide(self.handle, tokens.ctypes.data_as(I32), n, pos,
                                    visible.ctypes.data_as(U8), images, len(media),
                                    rows.ctypes.data_as(U16), c.byref(error)):
            check(error)
        return self.runner.bf16_to_float(rows)

    def predict(self, request):
        images = self.runner.split_media(request)
        media = [prepare_image(self.lib, blob, self.min_pixels, self.max_pixels)
                 for blob, _ in images]
        plan = self.rq.compile_request(self.tokenizer, request, media)
        begin = time.monotonic()
        rows = self.forward(plan, media)
        elapsed = time.monotonic() - begin
        internal = evaluate(self.runner, plan, rows, self.heads,
                            temperature=float(request.get("temperature", 1.0)))
        return {
            "answers": self.runner.compiled_answer(plan, internal),
            "usage": {"input_tokens": plan["usage"]["input_tokens"], "output_tokens": 0},
            "internal_usage": {"compute_tokens": plan["usage"]["compute_tokens"]},
            "seconds": elapsed, "images": len(media),
            "media": [{"name": name, "grid": list(im["grid"]), "merged": list(im["merged"]),
                       "pad": im["pad"], "bytes": len(blob)}
                      for (blob, name), im in zip(images, media)],
        }
