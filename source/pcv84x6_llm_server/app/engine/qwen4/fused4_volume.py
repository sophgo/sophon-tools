"""Ctypes wrapper for the native 4-core static fused Qwen4 fast engine (cv_q4f_*)."""
import ctypes as C
import logging
from pathlib import Path

import numpy as np

from .layout import external_weight_files, qwen4_external_memory_plan

logger = logging.getLogger(__name__)


class Fused4Volume:
    def __init__(self, path, library, dev_id, config, manifest):
        self.config = config
        self.text = config["text_config"]
        self.capacity = manifest["capacity"]
        self.grid = tuple(manifest["grid"])
        eos = self.text["eos_token_id"]
        self.eos_id = int(eos[0] if isinstance(eos, list) else eos)

        self.lib = C.CDLL(str(library))
        ptr, i32, u8p, f32p, sz = C.c_void_p, C.c_int, C.POINTER(C.c_uint8), C.POINTER(C.c_float), C.c_size_t
        i32p = C.POINTER(C.c_int32)
        self.lib.cv_q4f_open.argtypes = [C.c_char_p, i32, i32, i32]
        self.lib.cv_q4f_open.restype = ptr
        self.lib.cv_q4f_close.argtypes = [ptr]
        self.lib.cv_q4f_close.restype = None
        self.lib.cv_q4f_net_count.argtypes = [ptr]
        self.lib.cv_q4f_net_count.restype = i32
        self.lib.cv_q4f_net_name.argtypes = [ptr, i32]
        self.lib.cv_q4f_net_name.restype = C.c_char_p
        self.lib.cv_q4f_reset.argtypes = [ptr]
        self.lib.cv_q4f_reset.restype = C.c_bool
        self.lib.cv_q4f_length.argtypes = [ptr]
        self.lib.cv_q4f_length.restype = i32
        self.lib.cv_q4f_image.argtypes = [ptr, f32p, f32p]
        self.lib.cv_q4f_image.restype = C.c_bool
        self.lib.cv_q4f_append.argtypes = [ptr, i32p, i32, i32p, f32p, i32, C.POINTER(i32), f32p]
        self.lib.cv_q4f_append.restype = C.c_bool
        self.lib.cv_q4f_snapshot_size.argtypes = [ptr]
        self.lib.cv_q4f_snapshot_size.restype = sz
        self.lib.cv_q4f_snapshot_save.argtypes = [ptr, u8p, sz, C.POINTER(sz)]
        self.lib.cv_q4f_snapshot_save.restype = C.c_bool
        self.lib.cv_q4f_snapshot_restore.argtypes = [ptr, u8p, sz]
        self.lib.cv_q4f_snapshot_restore.restype = C.c_bool

        model_path = Path(path)
        missing_ext = [p.name for p in external_weight_files(manifest, model_path.parent) if not p.is_file()]
        if missing_ext:
            raise FileNotFoundError(f"Missing Qwen4 external weight file(s) beside {model_path.name}: {', '.join(missing_ext)}")
        plan = qwen4_external_memory_plan(model_path)
        if plan is not None:
            logger.info(
                "Opening Qwen4 CPU-PLE volume %s (ple_mem=%s, host_weights=%.1f MiB, ion_extra=%.1f MiB)",
                model_path.name, plan["mode"],
                plan["host_bytes"] / 2**20, plan["ion_extra_bytes"] / 2**20,
            )

        self.vocab_size = int(self.text["vocab_size"])
        self._tok1 = C.c_int32(0)
        self._patch1 = C.c_int32(-1)
        self._next1 = C.c_int(0)
        self.handle = self.lib.cv_q4f_open(bytes(model_path), int(dev_id), self.eos_id, int(self.capacity))
        if not self.handle:
            raise RuntimeError(f"BMRuntime could not load fused4 Qwen4 model {path} on device {dev_id}")
        try:
            self.networks = {
                self.lib.cv_q4f_net_name(self.handle, i).decode()
                for i in range(self.lib.cv_q4f_net_count(self.handle))
            }
        except BaseException:
            self.close()
            raise

    def close(self):
        if self.handle:
            self.lib.cv_q4f_close(self.handle)
            self.handle = None

    def reset(self):
        if not self.handle or not self.lib.cv_q4f_reset(self.handle):
            raise RuntimeError("Could not reset fused4 Qwen4 session state")

    @property
    def length(self):
        return int(self.lib.cv_q4f_length(self.handle)) if self.handle else 0

    def image(self, pixels):
        arr = np.ascontiguousarray(pixels, dtype=np.float32)
        if arr.shape != (256, 1536):
            raise ValueError(f"Expected (256, 1536) vision pixels, got {arr.shape}")
        out = np.empty((64, 2048), dtype=np.float32)
        if not self.lib.cv_q4f_image(
            self.handle,
            arr.ctypes.data_as(C.POINTER(C.c_float)),
            out.ctypes.data_as(C.POINTER(C.c_float)),
        ):
            raise RuntimeError("BMRuntime vision forward failed in fused4 Qwen4 engine")
        return out

    def append(self, ids, images=()):
        if not images and len(ids) == 1:
            tok = int(ids[0])
            if tok < 0 or tok >= self.vocab_size:
                raise ValueError("Invalid Qwen4 tokens or context length")
            self._tok1.value = tok
            ok = self.lib.cv_q4f_append(
                self.handle,
                C.byref(self._tok1),
                1,
                C.byref(self._patch1),
                None,
                0,
                C.byref(self._next1),
                None,
            )
            if not ok:
                if self.length + 1 > self.capacity:
                    raise ValueError("Invalid Qwen4 tokens or context length")
                raise RuntimeError("BMRuntime fused4 Qwen4 append failed")
            return int(self._next1.value)

        ids_list = list(ids)
        vocab = self.vocab_size
        if not ids_list or len(ids_list) + self.length > self.capacity or any(
            t < 0 or t >= vocab for t in ids_list
        ):
            raise ValueError("Invalid Qwen4 tokens or context length")

        tokens_arr = np.ascontiguousarray(ids_list, dtype=np.int32)
        patches_arr = np.full(len(ids_list), -1, dtype=np.int32)
        img_flat = None
        num_img_rows = 0

        if images:
            merge = self.config["vision_config"]["spatial_merge_size"]
            h, w = self.grid
            count = (h // merge) * (w // merge)
            image_id = self.config["image_token_id"]
            at = 0
            stacked = []
            for feats in images:
                try:
                    at = ids_list.index(image_id, at)
                except ValueError:
                    raise ValueError("Extra image features") from None
                end = at + count
                if len(feats) != count or ids_list[at:end] != [image_id] * count:
                    raise ValueError("Image features and placeholders differ")
                patches_arr[at:end] = np.arange(count, dtype=np.int32)
                stacked.append(np.ascontiguousarray(feats, dtype=np.float32))
                at = end
            if image_id in ids_list[at:]:
                raise ValueError("Image features and placeholders differ")
            img_flat = np.ascontiguousarray(np.concatenate(stacked, axis=0), dtype=np.float32)
            num_img_rows = int(img_flat.shape[0])

        next_tok = C.c_int(0)
        ok = self.lib.cv_q4f_append(
            self.handle,
            tokens_arr.ctypes.data_as(C.POINTER(C.c_int32)),
            len(ids_list),
            patches_arr.ctypes.data_as(C.POINTER(C.c_int32)),
            img_flat.ctypes.data_as(C.POINTER(C.c_float)) if img_flat is not None else None,
            num_img_rows,
            C.byref(next_tok),
            None,
        )
        if not ok:
            raise RuntimeError("BMRuntime fused4 Qwen4 append failed")
        return int(next_tok.value)

    def snapshot(self, limit):
        size = int(self.lib.cv_q4f_snapshot_size(self.handle))
        if size <= 0 or size > limit:
            raise ValueError("Qwen4 snapshot exceeds the host cache budget")
        buf = np.empty(size, dtype=np.uint8)
        written = C.c_size_t(0)
        if not self.lib.cv_q4f_snapshot_save(
            self.handle,
            buf.ctypes.data_as(C.POINTER(C.c_uint8)),
            size,
            C.byref(written),
        ):
            raise RuntimeError("Could not capture fused4 Qwen4 snapshot")
        n = int(written.value)
        view = buf if n == size else buf[:n].copy()
        view.setflags(write=False)
        return memoryview(view), n

    def restore(self, blob):
        arr = np.frombuffer(blob, dtype=np.uint8)
        if not self.lib.cv_q4f_snapshot_restore(
            self.handle,
            arr.ctypes.data_as(C.POINTER(C.c_uint8)),
            len(arr),
        ):
            raise RuntimeError("Could not restore fused4 Qwen4 snapshot")
