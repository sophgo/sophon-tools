"""Ctypes wrapper for the native 4-core static fused Qwen3.8 fast engine (cv_q38f_*)."""
from __future__ import annotations

import ctypes as C
import logging
from pathlib import Path
import threading

import numpy as np

from .layout import external_weight_files

logger = logging.getLogger(__name__)


class Qwen38Fused4Volume:
    def __init__(self, path, library, dev_id: int, config: dict, manifest: dict):
        self.config = config
        self.text = config.get("text_config", config)
        self.manifest = manifest
        self.capacity = int(manifest["capacity"])
        eos = self.text.get("eos_token_id", 248044)
        self.eos_id = int(eos[0] if isinstance(eos, list) else eos)
        self.vocab_size = int(self.text["vocab_size"])
        self.hidden_size = int(self.text["hidden_size"])
        self._lock = threading.Lock()

        self.lib = C.CDLL(str(library))
        ptr, i32, u8p, u16p, f32p, sz = (
            C.c_void_p, C.c_int, C.POINTER(C.c_uint8), C.POINTER(C.c_uint16),
            C.POINTER(C.c_float), C.c_size_t,
        )
        i32p = C.POINTER(C.c_int32)

        self.lib.cv_q38f_open.argtypes = [C.c_char_p, i32, i32, i32]
        self.lib.cv_q38f_open.restype = ptr
        self.lib.cv_q38f_close.argtypes = [ptr]
        self.lib.cv_q38f_close.restype = None
        self.lib.cv_q38f_last_error.argtypes = []
        self.lib.cv_q38f_last_error.restype = C.c_char_p

        self.lib.cv_q38f_net_count.argtypes = [ptr]
        self.lib.cv_q38f_net_count.restype = i32
        self.lib.cv_q38f_net_name.argtypes = [ptr, i32]
        self.lib.cv_q38f_net_name.restype = C.c_char_p
        for sym in ("cv_q38f_hidden_size", "cv_q38f_vocab_size", "cv_q38f_capacity",
                    "cv_q38f_has_vision", "cv_q38f_vit_max_patches", "cv_q38f_length"):
            fn = getattr(self.lib, sym)
            fn.argtypes = [ptr]
            fn.restype = i32

        self.lib.cv_q38f_session_create.argtypes = [ptr]
        self.lib.cv_q38f_session_create.restype = i32
        self.lib.cv_q38f_session_destroy.argtypes = [ptr, i32]
        self.lib.cv_q38f_session_destroy.restype = C.c_bool
        self.lib.cv_q38f_session_select.argtypes = [ptr, i32]
        self.lib.cv_q38f_session_select.restype = C.c_bool
        self.lib.cv_q38f_reset.argtypes = [ptr]
        self.lib.cv_q38f_reset.restype = C.c_bool

        for sym in ("cv_q38f_session_state_bytes", "cv_q38f_kv_bytes_per_token", "cv_q38f_linear_state_bytes"):
            fn = getattr(self.lib, sym)
            fn.argtypes = [ptr]
            fn.restype = sz

        self.lib.cv_q38f_vit.argtypes = [ptr, i32, f32p, i32p, i32p, f32p, u16p]
        self.lib.cv_q38f_vit.restype = C.c_bool
        self.lib.cv_q38f_append.argtypes = [
            ptr, i32p, i32, i32p, i32, i32p, i32p, u16p, C.POINTER(i32), f32p,
        ]
        self.lib.cv_q38f_append.restype = C.c_bool

        self.supports_batch = manifest.get("decode_batches") == [2, 4]
        batch = getattr(self.lib, "cv_q38f_step_batch", None)
        if batch is not None:
            batch.argtypes = [ptr, i32p, i32p, i32, i32p, f32p]
            batch.restype = C.c_bool
        elif self.supports_batch:
            raise RuntimeError("Qwen3.8 batch volume requires cv_q38f_step_batch")

        self.lib.cv_q38f_snapshot_size.argtypes = [ptr]
        self.lib.cv_q38f_snapshot_size.restype = sz
        self.lib.cv_q38f_snapshot_save.argtypes = [ptr, u8p, sz, C.POINTER(sz)]
        self.lib.cv_q38f_snapshot_save.restype = C.c_bool
        self.lib.cv_q38f_snapshot_restore.argtypes = [ptr, u8p, sz]
        self.lib.cv_q38f_snapshot_restore.restype = C.c_bool

        model_path = Path(path)
        missing_ext = [p.name for p in external_weight_files(manifest, model_path.parent) if not p.is_file()]
        if missing_ext:
            raise FileNotFoundError(
                f"Missing Qwen3.8 external weight file(s) beside {model_path.name}: {', '.join(missing_ext)}"
            )
        self.lib.cv_q38f_speculate.argtypes = [ptr, i32, i32, i32p]
        self.lib.cv_q38f_speculate.restype = i32

        self._tok1 = C.c_int32(0)
        self._next1 = C.c_int(0)
        self.handle = self.lib.cv_q38f_open(bytes(model_path), int(dev_id), self.eos_id, self.capacity)
        if not self.handle:
            raise RuntimeError(f"BMRuntime could not load fused4 Qwen3.8 model {path}: {self._last_error()}")
        try:
            self.networks = {
                self.lib.cv_q38f_net_name(self.handle, i).decode()
                for i in range(self.lib.cv_q38f_net_count(self.handle))
            }
            self.hidden_size = int(self.lib.cv_q38f_hidden_size(self.handle))
            self.vocab_size = int(self.lib.cv_q38f_vocab_size(self.handle))
            self.capacity = int(self.lib.cv_q38f_capacity(self.handle))
            self.has_vision = bool(self.lib.cv_q38f_has_vision(self.handle))
            self.vit_max_patches = int(self.lib.cv_q38f_vit_max_patches(self.handle))
            self.session_state_bytes = int(self.lib.cv_q38f_session_state_bytes(self.handle))
            self.kv_bytes_per_token = int(self.lib.cv_q38f_kv_bytes_per_token(self.handle))
            self.linear_state_bytes = int(self.lib.cv_q38f_linear_state_bytes(self.handle))
            self.supports_multi_slot = True
        except BaseException:
            self.close()
            raise

    def _last_error(self) -> str:
        raw = self.lib.cv_q38f_last_error()
        return raw.decode("utf-8", "replace") if raw else "unknown qwen38 error"

    def close(self) -> None:
        with self._lock:
            if self.handle:
                self.lib.cv_q38f_close(self.handle)
                self.handle = None

    def _select_locked(self, slot_id: int | None) -> None:
        if slot_id is None:
            return
        if not self.handle or not self.lib.cv_q38f_session_select(self.handle, int(slot_id)):
            raise RuntimeError(f"Could not select Qwen3.8 session slot {slot_id}: {self._last_error()}")

    def create_session(self) -> int:
        with self._lock:
            if not self.handle:
                raise RuntimeError("Qwen3.8 volume is closed")
            sid = int(self.lib.cv_q38f_session_create(self.handle))
            if sid < 0:
                raise RuntimeError(f"Could not allocate Qwen3.8 ION session slot: {self._last_error()}")
            return sid

    def destroy_session(self, slot_id: int | None) -> None:
        with self._lock:
            if self.handle and slot_id is not None and int(slot_id) > 0:
                self.lib.cv_q38f_session_destroy(self.handle, int(slot_id))

    def reset_slot(self, slot_id: int | None = 0) -> None:
        with self._lock:
            if not self.handle:
                raise RuntimeError("Qwen3.8 volume is closed")
            self._select_locked(slot_id)
            if not self.lib.cv_q38f_reset(self.handle):
                raise RuntimeError(f"Could not reset Qwen3.8 session slot: {self._last_error()}")

    def slot_length(self, slot_id: int | None = 0) -> int:
        with self._lock:
            if not self.handle:
                return 0
            self._select_locked(slot_id)
            return int(self.lib.cv_q38f_length(self.handle))

    def run_vit(self, patches: int, pixels, pos_ids, pos_idx, pos_weight) -> np.ndarray:
        """Execute dynamic 4-core BF16 ViT and return [patches // 4, hidden_size] uint16 BF16 array."""
        merged = patches // 4
        out = np.empty((merged, self.hidden_size), dtype=np.uint16)
        px_p = C.cast(pixels, C.POINTER(C.c_float))
        pid_p = C.cast(pos_ids, C.POINTER(C.c_int32))
        pidx_p = C.cast(pos_idx, C.POINTER(C.c_int32))
        pw_p = C.cast(pos_weight, C.POINTER(C.c_float))
        with self._lock:
            if not self.handle:
                raise RuntimeError("Qwen3.8 volume is closed")
            ok = self.lib.cv_q38f_vit(
                self.handle, int(patches), px_p, pid_p, pidx_p, pw_p,
                out.ctypes.data_as(C.POINTER(C.c_uint16)),
            )
            if not ok:
                raise RuntimeError(f"Qwen3.8 ViT forward failed: {self._last_error()}")
        return out

    def step_batch(self, slots, tokens):
        count = len(slots)
        if not 1 <= count <= 4 or len(tokens) != count:
            raise ValueError("Expected 1..4 slot/token pairs")
        array = C.c_int32 * count
        result = array()
        with self._lock:
            if not self.handle or not self.lib.cv_q38f_step_batch(
                self.handle, array(*slots), array(*tokens), count, result, None
            ):
                raise RuntimeError(f"Qwen3.8 batch failed: {self._last_error()}")
        return list(result)

    def append_slot(self, slot_id: int | None, ids, pos3=None, images=(), return_logits: bool = False):
        """Append tokens (fast L=1 decode or batched prefill with optional M-RoPE & ViT embeddings)."""
        # Ultra-low-overhead single-token pure-text decode fast path
        if not images and pos3 is None and not return_logits and len(ids) == 1:
            tok = int(ids[0])
            if tok < 0 or tok >= self.vocab_size:
                raise ValueError("Invalid Qwen3.8 token id")
            with self._lock:
                if not self.handle:
                    raise RuntimeError("Qwen3.8 volume is closed")
                self._select_locked(slot_id)
                self._tok1.value = tok
                ok = self.lib.cv_q38f_append(
                    self.handle, C.byref(self._tok1), 1, None,
                    0, None, None, None, C.byref(self._next1), None,
                )
                if not ok:
                    raise RuntimeError(f"Qwen3.8 decode failed: {self._last_error()}")
                return int(self._next1.value)

        ids_list = list(ids)
        if not ids_list or any(t < 0 or t >= self.vocab_size for t in ids_list):
            raise ValueError("Invalid Qwen3.8 token ids")

        # Run ViT up front for any raw image inputs before entering append lock
        img_offsets_list: list[int] = []
        img_counts_list: list[int] = []
        img_arrays: list[np.ndarray] = []
        for im in images or ():
            if "embeds_bf16" in im:
                emb = np.ascontiguousarray(im["embeds_bf16"], dtype=np.uint16)
            else:
                emb = self.run_vit(
                    int(im["patches"]), im["pixels"], im["pos_ids"], im["pos_idx"], im["pos_weight"]
                )
            img_offsets_list.append(int(im["offset"]))
            img_counts_list.append(int(emb.shape[0]))
            img_arrays.append(emb)

        tok_arr = np.ascontiguousarray(ids_list, dtype=np.int32)
        pos3_arr = np.ascontiguousarray(pos3, dtype=np.int32) if pos3 is not None else None
        n_imgs = len(img_arrays)
        off_arr = np.ascontiguousarray(img_offsets_list, dtype=np.int32) if n_imgs else None
        cnt_arr = np.ascontiguousarray(img_counts_list, dtype=np.int32) if n_imgs else None
        emb_flat = np.ascontiguousarray(np.concatenate(img_arrays, axis=0), dtype=np.uint16) if n_imgs else None
        logits_arr = np.empty(self.vocab_size, dtype=np.float32) if return_logits else None

        next_tok = C.c_int(0)
        with self._lock:
            if not self.handle:
                raise RuntimeError("Qwen3.8 volume is closed")
            self._select_locked(slot_id)
            ok = self.lib.cv_q38f_append(
                self.handle,
                tok_arr.ctypes.data_as(C.POINTER(C.c_int32)),
                len(ids_list),
                pos3_arr.ctypes.data_as(C.POINTER(C.c_int32)) if pos3_arr is not None else None,
                n_imgs,
                off_arr.ctypes.data_as(C.POINTER(C.c_int32)) if off_arr is not None else None,
                cnt_arr.ctypes.data_as(C.POINTER(C.c_int32)) if cnt_arr is not None else None,
                emb_flat.ctypes.data_as(C.POINTER(C.c_uint16)) if emb_flat is not None else None,
                C.byref(next_tok),
                logits_arr.ctypes.data_as(C.POINTER(C.c_float)) if logits_arr is not None else None,
            )
            if not ok:
                raise RuntimeError(f"Qwen3.8 append failed: {self._last_error()}")
        if return_logits:
            return int(next_tok.value), logits_arr
        return int(next_tok.value)

    def snapshot_slot(self, slot_id: int | None, limit: int):
        with self._lock:
            if not self.handle:
                raise RuntimeError("Qwen3.8 volume is closed")
            self._select_locked(slot_id)
            size = int(self.lib.cv_q38f_snapshot_size(self.handle))
            if size <= 0 or size > limit:
                raise ValueError("Qwen3.8 snapshot exceeds the host cache budget")
            buf = np.empty(size, dtype=np.uint8)
            written = C.c_size_t(0)
            if not self.lib.cv_q38f_snapshot_save(
                self.handle,
                buf.ctypes.data_as(C.POINTER(C.c_uint8)),
                size,
                C.byref(written),
            ):
                raise RuntimeError(f"Could not capture Qwen3.8 snapshot: {self._last_error()}")
        n = int(written.value)
        view = buf if n == size else buf[:n].copy()
        view.setflags(write=False)
        return memoryview(view), n

    def restore_slot(self, slot_id: int | None, blob) -> None:
        arr = np.frombuffer(blob, dtype=np.uint8)
        with self._lock:
            if not self.handle:
                raise RuntimeError("Qwen3.8 volume is closed")
            self._select_locked(slot_id)
            if not self.lib.cv_q38f_snapshot_restore(
                self.handle,
                arr.ctypes.data_as(C.POINTER(C.c_uint8)),
                len(arr),
            ):
                raise RuntimeError(f"Could not restore Qwen3.8 snapshot: {self._last_error()}")

    def speculate(self, slot_id: int, seed: int, k: int) -> list[int]:
        """Return verified greedy predictions. Caller consumes seed + all but the last."""
        if k not in (1, 2, 3) or not 0 <= seed < self.vocab_size:
            raise ValueError("Invalid MTP seed or draft length")
        target = (C.c_int32 * 4)()
        with self._lock:
            self._select_locked(slot_id)
            n = self.lib.cv_q38f_speculate(self.handle, seed, k, target)
            if not 1 <= n <= k + 1:
                raise RuntimeError(f"MTP verification failed: {self._last_error()}")
            return list(target[:n])
