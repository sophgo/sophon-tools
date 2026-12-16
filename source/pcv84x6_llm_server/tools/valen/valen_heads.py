"""numpy implementation of Valen's Mixer and Grounding heads.

The board runs these on the CPU: they are a few thousand FLOPs over a handful of
hidden rows, so putting them on the NPU would cost more in transfers than it
saves. Kept numerically faithful to the checkpoint's `heads.py` / `grounding.py`.
"""

import ctypes
import math

import numpy as np

_INV_SQRT2 = 1.0 / math.sqrt(2.0)
_NATIVE_GELU = None


def set_native_gelu(fn) -> None:
    """Register an optional C ABI `cv_valen_gelu_f32(dst, src, n)` accelerator."""
    global _NATIVE_GELU
    _NATIVE_GELU = fn


def _gelu_f32(x: np.ndarray) -> np.ndarray:
    """Exact erf-based nn.GELU() keeping float32 dtype (never promoting to float64)."""
    arr = np.ascontiguousarray(x, dtype=np.float32)
    if _NATIVE_GELU is not None and arr.size > 0:
        out = np.empty_like(arr)
        _NATIVE_GELU(
            out.ctypes.data_as(ctypes.POINTER(ctypes.c_float)),
            arr.ctypes.data_as(ctypes.POINTER(ctypes.c_float)),
            int(arr.size),
        )
        return out
    erf = math.erf
    inv_sqrt2 = _INV_SQRT2
    flat = [0.5 * v * (1.0 + erf(v * inv_sqrt2)) for v in arr.ravel().tolist()]
    return np.asarray(flat, dtype=np.float32).reshape(arr.shape)


class MixerHead:
    def __init__(self, w):
        self.w = w
        self.layers = len([k for k in w if k.startswith("head.blocks.") and k.endswith("channel_norm.weight")])
        self.width = w["head.projection.weight"].shape[0]

    def features(self, hidden, spans):
        """[C, 4, H] role features: context, instruction, candidate, decision."""
        def pool(span):
            start, end = span
            return hidden[start:end].astype(np.float32).mean(axis=0)

        context, instruction = pool(spans["context"]), pool(spans["instruction"])
        decision = hidden[spans["decision"]].astype(np.float32)
        return np.stack([np.stack([context, instruction, pool(s), decision])
                         for s in spans["candidates"]])

    @staticmethod
    def _layer_norm(x, weight, bias, eps=1e-5):
        mean = x.mean(axis=-1, keepdims=True)
        var = x.var(axis=-1, keepdims=True)
        return (x - mean) / np.sqrt(var + np.float32(eps)) * weight + bias

    @staticmethod
    def _linear(x, weight, bias):
        return x @ weight.T + bias

    @staticmethod
    def _gelu(x):
        # nn.GELU() default is the exact erf form.
        return _gelu_f32(x)

    def forward(self, features):
        """input_norm -> projection -> + roles -> mixer blocks -> read role 2."""
        w = self.w
        x = self._layer_norm(features, w["head.input_norm.weight"], w["head.input_norm.bias"])
        x = self._linear(x, w["head.projection.weight"], w["head.projection.bias"])
        x = x + w["head.roles"].reshape(1, 4, -1)
        for i in range(self.layers):
            p = f"head.blocks.{i}."
            # token mixing: LayerNorm over the 4-role axis, MLP 4 -> token_hidden -> 4
            t = self._layer_norm(x, w[p + "token_norm.weight"], w[p + "token_norm.bias"])
            t = self._linear(t.transpose(0, 2, 1), w[p + "token_mlp.0.weight"], w[p + "token_mlp.0.bias"])
            t = self._gelu(t)
            t = self._linear(t, w[p + "token_mlp.2.weight"], w[p + "token_mlp.2.bias"])
            x = x + t.transpose(0, 2, 1)
            # channel mixing
            c = self._layer_norm(x, w[p + "channel_norm.weight"], w[p + "channel_norm.bias"])
            c = self._linear(c, w[p + "channel_mlp.0.weight"], w[p + "channel_mlp.0.bias"])
            c = self._gelu(c)
            c = self._linear(c, w[p + "channel_mlp.2.weight"], w[p + "channel_mlp.2.bias"])
            x = x + c
        out = self._layer_norm(x[:, 2], w["head.output.0.weight"], w["head.output.0.bias"])
        return self._linear(out, w["head.output.1.weight"], w["head.output.1.bias"]).reshape(-1)


class GroundingHead:
    def __init__(self, w, width=512):
        self.w = w
        self.width = width
        self.scale = math.sqrt(width)

    @staticmethod
    def _layer_norm(x, weight, bias, eps=1e-5):
        mean = x.mean(axis=-1, keepdims=True)
        var = x.var(axis=-1, keepdims=True)
        return (x - mean) / np.sqrt(var + np.float32(eps)) * weight + bias

    @staticmethod
    def _linear(x, weight, bias):
        return x @ weight.T + bias

    @staticmethod
    def _gelu(x):
        return _gelu_f32(x)

    def forward(self, decision, tokens, grid):
        w = self.w
        d = self._layer_norm(decision.astype(np.float32),
                             w["grounding.decision_norm.weight"], w["grounding.decision_norm.bias"])
        t = self._layer_norm(tokens.astype(np.float32),
                             w["grounding.token_norm.weight"], w["grounding.token_norm.bias"])
        q = self._linear(d, w["grounding.query.0.weight"], w["grounding.query.0.bias"])
        q = self._gelu(q)
        q = self._linear(q, w["grounding.query.2.weight"], w["grounding.query.2.bias"])
        k = self._linear(t, w["grounding.key.weight"], w["grounding.key.bias"])
        logits = (k @ q) / self.scale
        gate = 1.0 / (1.0 + np.exp(-self._linear(d, w["grounding.gate.weight"], w["grounding.gate.bias"])))
        reg = k * gate
        reg = self._layer_norm(reg, w["grounding.regress.0.weight"], w["grounding.regress.0.bias"])
        reg = self._linear(reg, w["grounding.regress.1.weight"], w["grounding.regress.1.bias"])
        reg = self._gelu(reg)
        raw = self._linear(reg, w["grounding.regress.3.weight"], w["grounding.regress.3.bias"])
        distances = np.log1p(np.exp(raw)) + 0.5      # softplus
        rows, cols = grid
        cx = (np.arange(cols) + 0.5) / cols
        cy = (np.arange(rows) + 0.5) / rows
        gx, gy = np.meshgrid(cx, cy, indexing="xy")
        cx, cy = gx.reshape(-1), gy.reshape(-1)
        cell = np.array([1.0 / cols, 1.0 / rows, 1.0 / cols, 1.0 / rows])
        dcell = distances * cell
        boxes = np.stack([cx - dcell[:, 0], cy - dcell[:, 1],
                          cx + dcell[:, 2], cy + dcell[:, 3]], axis=-1)
        boxes = np.clip(boxes, 0.0, 1.0)
        return logits, boxes

    @staticmethod
    def decode(logits, boxes, grid):
        probs = np.exp(logits - logits.max())
        probs = probs / probs.sum()
        index = int(probs.argmax())
        box = boxes[index]
        rows, cols = grid
        cx = (np.arange(cols) + 0.5) / cols
        cy = (np.arange(rows) + 0.5) / rows
        gx, gy = np.meshgrid(cx, cy, indexing="xy")
        gx, gy = gx.reshape(-1), gy.reshape(-1)
        inside = (gx >= box[0]) & (gx <= box[2]) & (gy >= box[1]) & (gy <= box[3])
        confidence = float(probs[inside].sum()) if inside.any() else float(probs[index])
        x1, y1, x2, y2 = (round(float(v), 4) for v in box)
        return {"bbox": [x1, y1, x2, y2],
                "point": [round((x1 + x2) / 2, 4), round((y1 + y2) / 2, 4)],
                "confidence": round(min(max(confidence, 0.0), 1.0), 4)}


def load(path):
    with np.load(path) as data:
        return {k: data[k] for k in data.files}
