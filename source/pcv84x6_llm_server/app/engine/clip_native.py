"""Pure-bmrt dual-tower CLIP / Chinese-CLIP / SigLIP 2 encoder wrapper.

Uses stdlib + Rust `tokenizers` + C++ `libcv84x6_llm.so` (zero Torch, SAIL,
transformers, or Pillow dependencies on the board).
"""
from __future__ import annotations

import ctypes as C
import json
import threading
import time
from pathlib import Path

from .cores import CoreList, open_aux


class ClipEmbedder:
    def __init__(self, model: str, config: str, library: str, device: int = 0,
                 *, core_list: CoreList = None):
        from tokenizers import Tokenizer

        root = Path(config)
        cfg_path = root / "clip_config.json"
        if not cfg_path.is_file():
            raise ValueError(f"missing clip_config.json in {root}")
        self.config = json.loads(cfg_path.read_text())
        if self.config.get("model_type") != "clip_dual_tower":
            raise ValueError("clip_config.json model_type must be 'clip_dual_tower'")

        self.family = str(self.config["clip_family"])
        self.scoring = dict(self.config.get("scoring") or {})
        text_cfg = self.config["text"]
        self.pad_token_id = int(text_cfg.get("pad_token_id", 0))
        self.eos_token_id = text_cfg.get("eos_token_id")
        self.add_eos_token = bool(text_cfg.get("add_eos_token", False))
        self.pad_to_max_length = bool(text_cfg.get("pad_to_max_length", False))

        self.tokenizer = Tokenizer.from_file(str(root / "tokenizer.json"))
        # Refuse over-length prompts cleanly instead of silently truncating.
        self.tokenizer.no_truncation()
        self.tokenizer.no_padding()

        self._lock = threading.RLock()
        self._handle = None
        self.lib = c = C.CDLL(library)
        ptr = C.c_void_p
        p_int = C.POINTER(C.c_int)
        p_flt = C.POINTER(C.c_float)
        p_dbl = C.POINTER(C.c_double)
        p_err = C.POINTER(C.c_char_p)

        c.cv_clip_create.argtypes = [C.c_char_p, C.c_char_p, C.c_int, p_err]
        c.cv_clip_create.restype = ptr
        c.cv_clip_create_with_cores.argtypes = [
            C.c_char_p, C.c_char_p, C.c_int, p_err, p_int, C.c_int, C.c_int
        ]
        c.cv_clip_create_with_cores.restype = ptr
        c.cv_clip_destroy.argtypes = [ptr]
        c.cv_clip_destroy.restype = None
        c.cv_clip_fault.argtypes = [ptr]
        c.cv_clip_fault.restype = C.c_int
        c.cv_clip_info.argtypes = [ptr, p_int, p_int, p_int, p_int, p_int, p_int]
        c.cv_clip_info.restype = C.c_int
        c.cv_clip_preprocess_image.argtypes = [ptr, C.c_char_p, C.c_int, p_flt, p_err]
        c.cv_clip_preprocess_image.restype = C.c_int
        c.cv_clip_encode_images.argtypes = [ptr, p_flt, C.c_int, p_flt, p_dbl, p_err]
        c.cv_clip_encode_images.restype = C.c_int
        c.cv_clip_encode_texts.argtypes = [ptr, p_int, p_int, C.c_int, p_flt, p_dbl, p_err]
        c.cv_clip_encode_texts.restype = C.c_int

        err = C.c_char_p()
        self._handle = open_aux(
            c, "cv_clip_create", core_list,
            str(model).encode(), str(root).encode(), device, C.byref(err),
        )
        if not self._handle:
            raise RuntimeError(self._error(err))

        try:
            ed, isz, msl, mvb, mtb, nc = (C.c_int() for _ in range(6))
            if c.cv_clip_info(self._handle, C.byref(ed), C.byref(isz), C.byref(msl),
                              C.byref(mvb), C.byref(mtb), C.byref(nc)):
                raise RuntimeError("cannot read CLIP encoder metadata")
            self.hidden = ed.value
            self.image_size = isz.value
            self.seq_len = msl.value
            self.max_vision_batch = mvb.value
            self.max_text_batch = mtb.value
            self.num_cores = nc.value
        except BaseException:
            self.close()
            raise

    @staticmethod
    def _error(err) -> str:
        return err.value.decode("utf-8", "replace") if err.value else "clip encoder failed"

    @property
    def fault(self) -> bool:
        return not self._handle or bool(self.lib.cv_clip_fault(self._handle))

    def tokenize(self, text: str) -> tuple[list[int], int]:
        """Encode text into padded [seq_len] IDs and valid length, matching HF AutoProcessor."""
        if not isinstance(text, str) or not text:
            raise ValueError("文本输入不能为空")
        ids = list(self.tokenizer.encode(text, add_special_tokens=True).ids)
        if self.add_eos_token and self.eos_token_id is not None:
            if not ids or ids[-1] != self.eos_token_id:
                ids.append(int(self.eos_token_id))
        if not ids:
            raise ValueError("文本分词结果为空")
        if len(ids) > self.seq_len:
            raise ValueError(f"输入编码后为 {len(ids)} 个 token，超过该模型上限 {self.seq_len}")
        valid_len = len(ids)
        if valid_len < self.seq_len:
            ids.extend([self.pad_token_id] * (self.seq_len - valid_len))
        return ids, valid_len

    def input_tokens(self, text: str) -> int:
        _, valid_len = self.tokenize(text)
        return valid_len

    def preprocess_image(self, image_bytes: bytes) -> C.Array:
        """Decode & preprocess one JPEG/PNG into a C float buffer [3 * H * W]."""
        if not image_bytes:
            raise ValueError("图片内容为空")
        buf = (C.c_float * (3 * self.image_size * self.image_size))()
        err = C.c_char_p()
        rc = self.lib.cv_clip_preprocess_image(
            self._handle, image_bytes, len(image_bytes), buf, C.byref(err)
        )
        if rc != 0:
            raise ValueError(self._error(err))
        return buf

    def encode_images(self, image_blobs: list[bytes]) -> tuple[list[list[float]], dict]:
        if not image_blobs:
            return [], {"preprocess_ms": 0.0, "vision_ms": 0.0}
        t0 = time.perf_counter()
        n = len(image_blobs)
        img_elems = 3 * self.image_size * self.image_size
        pixels = (C.c_float * (n * img_elems))()
        err = C.c_char_p()
        for i, blob in enumerate(image_blobs):
            if not blob:
                raise ValueError("图片内容为空")
            dst = C.cast(C.byref(pixels, i * img_elems * C.sizeof(C.c_float)), C.POINTER(C.c_float))
            if self.lib.cv_clip_preprocess_image(self._handle, blob, len(blob), dst, C.byref(err)):
                raise ValueError(self._error(err))
        pre_ms = (time.perf_counter() - t0) * 1000.0

        out = (C.c_float * (n * self.hidden))()
        vision_ms = C.c_double(0.0)
        with self._lock:
            if not self._handle:
                raise RuntimeError("encoder is closed")
            if self.lib.cv_clip_encode_images(
                self._handle, pixels, n, out, C.byref(vision_ms), C.byref(err)
            ):
                raise RuntimeError(self._error(err))

        d = self.hidden
        vectors = [list(out[i * d:(i + 1) * d]) for i in range(n)]
        return vectors, {"preprocess_ms": pre_ms, "vision_ms": vision_ms.value}

    def encode_texts(self, texts: list[str]) -> tuple[list[list[float]], list[int], dict]:
        if not texts:
            return [], [], {"tokenize_ms": 0.0, "text_ms": 0.0}
        t0 = time.perf_counter()
        n = len(texts)
        flat_ids: list[int] = []
        lengths: list[int] = []
        for s in texts:
            padded, vlen = self.tokenize(s)
            flat_ids.extend(padded)
            lengths.append(vlen)
        tok_ms = (time.perf_counter() - t0) * 1000.0

        ids_arr = (C.c_int * len(flat_ids))(*flat_ids)
        len_arr = (C.c_int * n)(*lengths)
        out = (C.c_float * (n * self.hidden))()
        text_ms = C.c_double(0.0)
        err = C.c_char_p()
        with self._lock:
            if not self._handle:
                raise RuntimeError("encoder is closed")
            if self.lib.cv_clip_encode_texts(
                self._handle, ids_arr, len_arr, n, out, C.byref(text_ms), C.byref(err)
            ):
                raise RuntimeError(self._error(err))

        d = self.hidden
        vectors = [list(out[i * d:(i + 1) * d]) for i in range(n)]
        return vectors, lengths, {"tokenize_ms": tok_ms, "text_ms": text_ms.value}

    def close(self) -> None:
        with self._lock:
            if self._handle:
                self.lib.cv_clip_destroy(self._handle)
                self._handle = None

    def __enter__(self):
        return self

    def __exit__(self, *args):
        self.close()
