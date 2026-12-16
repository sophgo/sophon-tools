"""Ctypes wrapper for the native static fused MiniCPM-V-4.7 fast engine (cv_mc47_*)."""
from __future__ import annotations

import ctypes as C
import logging
from pathlib import Path
import threading

import numpy as np

from ..fused_volume import FusedVolume
from .layout import external_weight_files, minicpmv47_external_memory_plan

logger = logging.getLogger(__name__)


class MiniCPMV47Volume(FusedVolume):
    prefix = "cv_mc47_"

    def __init__(self, path: str | Path, library: str | Path, dev_id: int, config: dict, manifest: dict, *, core_list=None):
        self.config = config
        self.text = config["text_config"]
        self.capacity = int(manifest["capacity"])
        self.vocab_size = int(self.text["vocab_size"])
        eos = self.text.get("eos_token_id")
        if eos is None:
            eos = 248044
        self.eos_id = int(eos[0] if isinstance(eos, list) else eos)
        self._lock = threading.Lock()

        self.lib = C.CDLL(str(library))
        ptr = C.c_void_p
        i32 = C.c_int
        i32p = C.POINTER(C.c_int32)
        u8p = C.POINTER(C.c_uint8)
        f32p = C.POINTER(C.c_float)
        sz = C.c_size_t

        c = self.lib
        c.cv_mc47_open.argtypes = [C.c_char_p, i32, i32, i32]
        c.cv_mc47_open.restype = ptr
        c.cv_mc47_close.argtypes = [ptr]
        c.cv_mc47_close.restype = None
        c.cv_mc47_net_count.argtypes = [ptr]
        c.cv_mc47_net_count.restype = i32
        c.cv_mc47_net_name.argtypes = [ptr, i32]
        c.cv_mc47_net_name.restype = C.c_char_p
        c.cv_mc47_vit_max_patches.argtypes = [ptr]
        c.cv_mc47_vit_max_patches.restype = i32
        c.cv_mc47_reset.argtypes = [ptr]
        c.cv_mc47_reset.restype = C.c_bool
        c.cv_mc47_length.argtypes = [ptr]
        c.cv_mc47_length.restype = i32
        c.cv_mc47_max_pos.argtypes = [ptr]
        c.cv_mc47_max_pos.restype = i32
        c.cv_mc47_vit_forward.argtypes = [ptr, i32, i32, f32p, i32p, i32p, i32p, f32p]
        c.cv_mc47_vit_forward.restype = C.c_bool
        c.cv_mc47_append.argtypes = [ptr, i32p, i32, i32p, i32p, f32p, i32, C.POINTER(i32), f32p]
        c.cv_mc47_append.restype = C.c_bool
        c.cv_mc47_snapshot_size.argtypes = [ptr]
        c.cv_mc47_snapshot_size.restype = sz
        c.cv_mc47_snapshot_save.argtypes = [ptr, u8p, sz, C.POINTER(sz)]
        c.cv_mc47_snapshot_save.restype = C.c_bool
        c.cv_mc47_snapshot_restore.argtypes = [ptr, u8p, sz]
        c.cv_mc47_snapshot_restore.restype = C.c_bool
        c.cv_mc47_session_create.argtypes = [ptr]
        c.cv_mc47_session_create.restype = i32
        c.cv_mc47_session_destroy.argtypes = [ptr, i32]
        c.cv_mc47_session_destroy.restype = C.c_bool
        c.cv_mc47_session_select.argtypes = [ptr, i32]
        c.cv_mc47_session_select.restype = C.c_bool
        c.cv_mc47_session_state_bytes.argtypes = [ptr]
        c.cv_mc47_session_state_bytes.restype = sz
        c.cv_mc47_kv_bytes_per_token.argtypes = [ptr]
        c.cv_mc47_kv_bytes_per_token.restype = sz
        c.cv_mc47_linear_state_bytes.argtypes = [ptr]
        c.cv_mc47_linear_state_bytes.restype = sz

        model_path = Path(path)
        missing_ext = [p.name for p in external_weight_files(manifest, model_path.parent) if not p.is_file()]
        if missing_ext:
            raise FileNotFoundError(
                f"Missing MiniCPM-V-4.7 external weight file(s) beside {model_path.name}: {', '.join(missing_ext)}"
            )
        plan = minicpmv47_external_memory_plan(model_path)
        if plan is not None:
            logger.info(
                "Opening MiniCPM-V-4.7 volume %s (host_embed=%.1f MiB)",
                model_path.name,
                plan["host_bytes"] / 2**20,
            )

        self._tok1 = C.c_int32(0)
        self._next1 = C.c_int(0)
        self._open(model_path, dev_id, manifest, core_list)
        if not self.handle:
            raise RuntimeError(f"BMRuntime could not load MiniCPM-V-4.7 model {path} on device {dev_id}")
        try:
            self.networks = {
                c.cv_mc47_net_name(self.handle, i).decode()
                for i in range(c.cv_mc47_net_count(self.handle))
            }
            self.vit_max_patches = int(c.cv_mc47_vit_max_patches(self.handle))
            self.session_state_bytes = int(c.cv_mc47_session_state_bytes(self.handle))
            self.kv_bytes_per_token = int(c.cv_mc47_kv_bytes_per_token(self.handle))
            self.linear_state_bytes = int(c.cv_mc47_linear_state_bytes(self.handle))
            self.supports_multi_slot = True
            self.supports_batch = False
            self.max_batch = 1
            if "minicpmv47_cb_fa" in self.networks:
                c.cv_mc47_supports_batch.argtypes = [ptr]
                c.cv_mc47_supports_batch.restype = C.c_bool
                c.cv_mc47_step_batch.argtypes = [ptr, i32p, i32p, i32, i32p]
                c.cv_mc47_step_batch.restype = C.c_bool
                self.supports_batch = bool(c.cv_mc47_supports_batch(self.handle))
                if self.supports_batch:
                    if hasattr(c, "cv_mc47_max_batch"):
                        c.cv_mc47_max_batch.argtypes = [ptr]
                        c.cv_mc47_max_batch.restype = i32
                        self.max_batch = max(1, int(c.cv_mc47_max_batch(self.handle)))
                    else:
                        self.max_batch = 4
        except BaseException:
            self.close()
            raise

    def close(self) -> None:
        with self._lock:
            if self.handle:
                self.lib.cv_mc47_close(self.handle)
                self.handle = None

    def _select_locked(self, slot_id: int | None) -> None:
        if slot_id is None:
            return
        if not self.handle or not self.lib.cv_mc47_session_select(self.handle, int(slot_id)):
            raise RuntimeError(f"Could not select MiniCPM-V-4.7 session slot {slot_id}")

    def step_batch(self, slots, tokens):
        n = len(slots)
        if not self.supports_batch or not 1 <= n <= self.max_batch or len(tokens) != n or len(set(slots)) != n:
            raise ValueError("Invalid decode batch")
        array = C.c_int32 * n
        result = array()
        with self._lock:
            if not self.handle or not self.lib.cv_mc47_step_batch(
                self.handle, array(*slots), array(*tokens), n, result
            ):
                raise RuntimeError("MiniCPM-V-4.7 batch decode failed")
        return list(result)

    def create_session(self) -> int:
        with self._lock:
            if not self.handle:
                raise RuntimeError("MiniCPM-V-4.7 volume is closed")
            sid = int(self.lib.cv_mc47_session_create(self.handle))
            if sid < 0:
                raise RuntimeError("Could not allocate MiniCPM-V-4.7 ION session slot")
            return sid

    def destroy_session(self, slot_id: int | None) -> None:
        with self._lock:
            if self.handle and slot_id is not None and int(slot_id) > 0:
                self.lib.cv_mc47_session_destroy(self.handle, int(slot_id))

    def reset_slot(self, slot_id: int | None = None) -> None:
        with self._lock:
            if not self.handle:
                raise RuntimeError("MiniCPM-V-4.7 volume is closed")
            self._select_locked(slot_id)
            if not self.lib.cv_mc47_reset(self.handle):
                raise RuntimeError("Could not reset MiniCPM-V-4.7 session state")

    def slot_length(self, slot_id: int | None = None) -> int:
        with self._lock:
            if not self.handle:
                return 0
            self._select_locked(slot_id)
            return int(self.lib.cv_mc47_length(self.handle))

    def slot_max_pos(self, slot_id: int | None = None) -> int:
        with self._lock:
            if not self.handle:
                return -1
            self._select_locked(slot_id)
            return int(self.lib.cv_mc47_max_pos(self.handle))

    def vit_forward(
        self,
        *,
        mode: int,
        pixel_values: np.ndarray,
        pos_ids: np.ndarray,
        reorder_index: np.ndarray,
        window_index: np.ndarray | None,
    ) -> np.ndarray:
        pix = np.ascontiguousarray(pixel_values, dtype=np.float32)
        if pix.ndim == 4 and pix.shape[0] == 1:
            pix = np.ascontiguousarray(pix[0], dtype=np.float32)
        pos = np.ascontiguousarray(pos_ids, dtype=np.int32)
        reo = np.ascontiguousarray(reorder_index, dtype=np.int32)
        valid_patches = int(pos.shape[0])
        if valid_patches <= 0 or (mode == 16 and valid_patches % 16 != 0) or (mode == 4 and valid_patches % 4 != 0):
            raise ValueError(f"Invalid ViT patch count {valid_patches} for mode={mode}")
        if pix.shape != (3, 14, valid_patches * 14):
            raise ValueError(f"Expected pixel_values shape (3, 14, {valid_patches * 14}), got {pix.shape}")
        win_ptr = None
        win = None
        if mode == 16:
            if window_index is None:
                raise ValueError("window_index is required for 16x ViT mode")
            win = np.ascontiguousarray(window_index, dtype=np.int32)
            win_ptr = win.ctypes.data_as(C.POINTER(C.c_int32))
        out_tokens = valid_patches // mode
        out = np.empty((out_tokens, 2048), dtype=np.float32)
        with self._lock:
            if not self.handle or not self.lib.cv_mc47_vit_forward(
                self.handle,
                int(mode),
                valid_patches,
                pix.ctypes.data_as(C.POINTER(C.c_float)),
                pos.ctypes.data_as(C.POINTER(C.c_int32)),
                reo.ctypes.data_as(C.POINTER(C.c_int32)),
                win_ptr,
                out.ctypes.data_as(C.POINTER(C.c_float)),
            ):
                raise RuntimeError(f"BMRuntime MiniCPM-V-4.7 ViT forward failed (mode={mode}, patches={valid_patches})")
        return out

    def append_slot(
        self,
        slot_id: int | None,
        ids,
        *,
        pos3: np.ndarray | None = None,
        img_row_idx: np.ndarray | None = None,
        image_embeds: np.ndarray | None = None,
        return_logits: bool = False,
    ):
        with self._lock:
            if not self.handle:
                raise RuntimeError("MiniCPM-V-4.7 volume is closed")
            self._select_locked(slot_id)
            if pos3 is None and img_row_idx is None and image_embeds is None and not return_logits and len(ids) == 1:
                tok = int(ids[0])
                if tok < 0 or tok >= self.vocab_size:
                    raise ValueError(f"Invalid token id {tok}")
                self._tok1.value = tok
                if not self.lib.cv_mc47_append(
                    self.handle,
                    C.byref(self._tok1),
                    1,
                    None,
                    None,
                    None,
                    0,
                    C.byref(self._next1),
                    None,
                ):
                    cur_len = int(self.lib.cv_mc47_length(self.handle))
                    if cur_len + 1 > self.capacity:
                        raise ValueError("MiniCPM-V-4.7 context length exceeded")
                    raise RuntimeError("BMRuntime MiniCPM-V-4.7 decode step failed")
                return int(self._next1.value)

            toks = np.ascontiguousarray(ids, dtype=np.int32)
            n = int(toks.shape[0])
            cur_len = int(self.lib.cv_mc47_length(self.handle))
            if n <= 0 or cur_len + n > self.capacity:
                raise ValueError(f"Invalid MiniCPM-V-4.7 append length {n} at cur_len={cur_len} (cap={self.capacity})")
            if int(toks.min()) < 0 or int(toks.max()) >= self.vocab_size:
                raise ValueError("Token id out of vocabulary bounds")

            pos_ptr = None
            pos_arr = None
            if pos3 is not None:
                pos_arr = np.ascontiguousarray(pos3, dtype=np.int32)
                if pos_arr.shape != (3, n):
                    raise ValueError(f"Expected pos3 shape (3, {n}), got {pos_arr.shape}")
                pos_ptr = pos_arr.ctypes.data_as(C.POINTER(C.c_int32))

            idx_ptr = None
            idx_arr = None
            if img_row_idx is not None:
                idx_arr = np.ascontiguousarray(img_row_idx, dtype=np.int32)
                if idx_arr.shape != (n,):
                    raise ValueError(f"Expected img_row_idx shape ({n},), got {idx_arr.shape}")
                idx_ptr = idx_arr.ctypes.data_as(C.POINTER(C.c_int32))

            emb_ptr = None
            emb_arr = None
            num_img_rows = 0
            if image_embeds is not None and len(image_embeds) > 0:
                emb_arr = np.ascontiguousarray(image_embeds, dtype=np.float32)
                if emb_arr.ndim != 2 or emb_arr.shape[1] != 2048:
                    raise ValueError(f"Expected image_embeds shape (R, 2048), got {emb_arr.shape}")
                num_img_rows = int(emb_arr.shape[0])
                emb_ptr = emb_arr.ctypes.data_as(C.POINTER(C.c_float))

            logits_arr = np.empty(self.vocab_size, dtype=np.float32) if return_logits else None
            logits_ptr = logits_arr.ctypes.data_as(C.POINTER(C.c_float)) if logits_arr is not None else None
            next_tok = C.c_int(0)
            ok = self.lib.cv_mc47_append(
                self.handle,
                toks.ctypes.data_as(C.POINTER(C.c_int32)),
                n,
                pos_ptr,
                idx_ptr,
                emb_ptr,
                num_img_rows,
                C.byref(next_tok),
                logits_ptr,
            )
            if not ok:
                raise RuntimeError("BMRuntime MiniCPM-V-4.7 append failed")
            if return_logits:
                return int(next_tok.value), logits_arr
            return int(next_tok.value)

    def snapshot_slot(self, slot_id: int | None, limit: int) -> tuple[memoryview, int]:
        with self._lock:
            if not self.handle:
                raise RuntimeError("MiniCPM-V-4.7 volume is closed")
            self._select_locked(slot_id)
            size = int(self.lib.cv_mc47_snapshot_size(self.handle))
            if size <= 0 or size > limit:
                raise ValueError("MiniCPM-V-4.7 snapshot exceeds the host cache budget")
            buf = np.empty(size, dtype=np.uint8)
            written = C.c_size_t(0)
            if not self.lib.cv_mc47_snapshot_save(
                self.handle,
                buf.ctypes.data_as(C.POINTER(C.c_uint8)),
                size,
                C.byref(written),
            ):
                raise RuntimeError("Could not capture MiniCPM-V-4.7 snapshot")
        n = int(written.value)
        view = buf if n == size else buf[:n].copy()
        view.setflags(write=False)
        return memoryview(view), n

    def restore_slot(self, slot_id: int | None, blob) -> None:
        arr = np.frombuffer(blob, dtype=np.uint8)
        with self._lock:
            if not self.handle:
                raise RuntimeError("MiniCPM-V-4.7 volume is closed")
            self._select_locked(slot_id)
            if not self.lib.cv_mc47_snapshot_restore(
                self.handle,
                arr.ctypes.data_as(C.POINTER(C.c_uint8)),
                len(arr),
            ):
                raise RuntimeError("Could not restore MiniCPM-V-4.7 snapshot")
