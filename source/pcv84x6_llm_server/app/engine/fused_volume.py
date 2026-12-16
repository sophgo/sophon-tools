"""Static volume ABI and the shifted Qwen text/vision session implementation."""
from __future__ import annotations

import ctypes as C
import logging
import threading
from pathlib import Path
from types import SimpleNamespace

import numpy as np

from .cores import check_core_list, model_cores, open_native

logger = logging.getLogger(__name__)


class FusedVolume:
    prefix: str

    def _open(self, model_path, dev_id, manifest, core_list):
        self.num_core = model_cores(manifest)
        self.core_list = check_core_list(core_list, self.num_core)
        args = (bytes(model_path), int(dev_id), self.eos_id, int(self.capacity))
        self.handle = open_native(self.lib, self.prefix + "open", args, self.core_list,
                                  manifest.get("num_core"))


class QwenVolume(FusedVolume):
    """Shared slot, ViT, append, batch and snapshot ABI; bind symbols once per volume."""
    legacy_batch = False
    batch_logits = True
    mtp = False
    memory_plan = None

    def __init__(self, path, library, dev_id: int, config: dict, manifest: dict, *, core_list=None):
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

        self.api = SimpleNamespace()

        def bind(name, result, *params, optional=False):
            fn = getattr(self.lib, self.prefix + name, None)
            if fn is None and optional:
                return None
            if fn is None:
                raise RuntimeError(f"Missing native symbol {self.prefix}{name}")
            fn.argtypes = list(params)
            fn.restype = result
            setattr(self.api, name, fn)
            return fn

        bind("open", ptr, C.c_char_p, i32, i32, i32)
        bind("close", None, ptr)
        bind("last_error", C.c_char_p)
        bind("net_count", i32, ptr)
        bind("net_name", C.c_char_p, ptr, i32)
        dimensions = ("hidden_size", "vocab_size", "capacity", "has_vision", "vit_max_patches")
        sizes = ("session_state_bytes", "kv_bytes_per_token", "linear_state_bytes")
        for name in (*dimensions, "length", "session_create"):
            bind(name, i32, ptr)
        for name in sizes:
            bind(name, sz, ptr)
        for name in ("session_destroy", "session_select"):
            bind(name, C.c_bool, ptr, i32)
        bind("reset", C.c_bool, ptr)
        bind("vit", C.c_bool, ptr, i32, f32p, i32p, i32p, f32p, u16p)
        bind("append", C.c_bool, ptr, i32p, i32, i32p, i32, i32p, i32p, u16p, i32p, f32p)
        bind("snapshot_size", sz, ptr)
        bind("snapshot_save", C.c_bool, ptr, u8p, sz, C.POINTER(sz))
        bind("snapshot_restore", C.c_bool, ptr, u8p, sz)
        if self.mtp:
            bind("speculate", i32, ptr, i32, i32, i32p)

        widths = self.layout.decode_batches(manifest)
        self._batch_tail = (None,) if self.batch_logits else ()
        tail = (f32p,) if self.batch_logits else ()
        batch = bind("step_batch", C.c_bool, ptr, i32p, i32p, i32, i32p, *tail, optional=True)
        probe = bind("supports_batch", C.c_bool, ptr, optional=True)
        limit = bind("max_batch", i32, ptr, optional=True)
        if self.mtp and widths and batch is None:
            raise RuntimeError(f"{self.label} batch volume requires {self.prefix}step_batch")

        model_path = Path(path)
        files = self.layout.external_weight_files(manifest, model_path.parent)
        missing = [p.name for p in files if not p.is_file()]
        if missing:
            raise FileNotFoundError(
                f"Missing {self.label} external weight file(s) beside {model_path.name}: {', '.join(missing)}"
            )
        plan = self.memory_plan(model_path) if self.memory_plan else None
        if plan is not None:
            logger.info(
                "Opening %s fused4 volume %s (embed_mem=%s, host_weights=%.1f MiB, ion_extra=%.1f MiB)",
                self.label, model_path.name, plan["mode"], plan["host_bytes"] / 2**20,
                plan["ion_extra_bytes"] / 2**20,
            )
        self._tok1 = C.c_int32(0)
        self._next1 = C.c_int(0)
        self._open(model_path, dev_id, manifest, core_list)
        if not self.handle:
            raise RuntimeError(f"BMRuntime could not load fused4 {self.label} model {path}: {self._last_error()}")
        try:
            self.networks = {
                self.api.net_name(self.handle, i).decode()
                for i in range(self.api.net_count(self.handle))
            }
            for name in (*dimensions, *sizes):
                setattr(self, name, int(getattr(self.api, name)(self.handle)))
            self.has_vision = bool(self.has_vision)
            self.supports_multi_slot = True
            self.max_batch = self._batch_limit(widths, batch, probe, limit)
            self.supports_batch = self.max_batch > 1
        except BaseException:
            self.close()
            raise

    def _batch_limit(self, widths, batch, probe, limit):
        if not widths or batch is None:
            return 1
        if self.mtp:
            native = int(limit(self.handle)) if limit else 0
            return min(widths[-1], native) if native > 0 else widths[-1]
        if probe is None:
            return 4 if self.legacy_batch and widths == (2, 4) else 1
        if not probe(self.handle):
            return 1
        # Pre-extension libraries only know about the original B=2/4 path.
        native = int(limit(self.handle)) if limit else 4
        if native != widths[-1]:
            raise ValueError(f"{self.label} native batch limit disagrees with manifest")
        return native

    def _last_error(self) -> str:
        raw = self.api.last_error()
        return raw.decode("utf-8", "replace") if raw else f"unknown {self.label} error"

    def close(self) -> None:
        with self._lock:
            if self.handle:
                self.api.close(self.handle)
                self.handle = None

    def _select_locked(self, slot_id: int | None) -> None:
        if slot_id is None:
            return
        if not self.handle or not self.api.session_select(self.handle, int(slot_id)):
            raise RuntimeError(f"Could not select {self.label} session slot {slot_id}: {self._last_error()}")

    def create_session(self) -> int:
        with self._lock:
            if not self.handle:
                raise RuntimeError(f"{self.label} volume is closed")
            sid = int(self.api.session_create(self.handle))
            if sid < 0:
                raise RuntimeError(f"Could not allocate {self.label} ION session slot: {self._last_error()}")
            return sid

    def destroy_session(self, slot_id: int | None) -> None:
        with self._lock:
            if self.handle and slot_id is not None and int(slot_id) > 0:
                self.api.session_destroy(self.handle, int(slot_id))

    def reset_slot(self, slot_id: int | None = 0) -> None:
        with self._lock:
            if not self.handle:
                raise RuntimeError(f"{self.label} volume is closed")
            self._select_locked(slot_id)
            if not self.api.reset(self.handle):
                raise RuntimeError(f"Could not reset {self.label} session slot: {self._last_error()}")

    def slot_length(self, slot_id: int | None = 0) -> int:
        with self._lock:
            if not self.handle:
                return 0
            self._select_locked(slot_id)
            return int(self.api.length(self.handle))

    def run_vit(self, patches: int, pixels, pos_ids, pos_idx, pos_weight) -> np.ndarray:
        """Execute dynamic BF16 ViT and return [patches // 4, hidden_size] uint16 BF16 array."""
        merged = patches // 4
        out = np.empty((merged, self.hidden_size), dtype=np.uint16)
        px_p = C.cast(pixels, C.POINTER(C.c_float))
        pid_p = C.cast(pos_ids, C.POINTER(C.c_int32))
        pidx_p = C.cast(pos_idx, C.POINTER(C.c_int32))
        pw_p = C.cast(pos_weight, C.POINTER(C.c_float))
        with self._lock:
            if not self.handle:
                raise RuntimeError(f"{self.label} volume is closed")
            ok = self.api.vit(
                self.handle, int(patches), px_p, pid_p, pidx_p, pw_p,
                out.ctypes.data_as(C.POINTER(C.c_uint16)),
            )
            if not ok:
                raise RuntimeError(f"{self.label} ViT forward failed: {self._last_error()}")
        return out

    def step_batch(self, slots, tokens):
        count = len(slots)
        if (not self.supports_batch and not self.mtp) or not 1 <= count <= self.max_batch or len(tokens) != count:
            raise ValueError(f"Expected 1..{self.max_batch} slot/token pairs")
        array = C.c_int32 * count
        result = array()
        with self._lock:
            args = (self.handle, array(*slots), array(*tokens), count, result)
            if not self.handle or not self.api.step_batch(*args, *self._batch_tail):
                raise RuntimeError(f"{self.label} batch failed: {self._last_error()}")
        return list(result)

    def append_slot(self, slot_id: int | None, ids, pos3=None, images=(), return_logits: bool = False):
        """Append tokens (fast L=1 decode or batched prefill with optional M-RoPE & ViT embeddings)."""
        # Ultra-low-overhead single-token pure-text decode fast path
        if not images and pos3 is None and not return_logits and len(ids) == 1:
            tok = int(ids[0])
            if tok < 0 or tok >= self.vocab_size:
                raise ValueError(f"Invalid {self.label} token id")
            with self._lock:
                if not self.handle:
                    raise RuntimeError(f"{self.label} volume is closed")
                self._select_locked(slot_id)
                self._tok1.value = tok
                ok = self.api.append(
                    self.handle, C.byref(self._tok1), 1, None,
                    0, None, None, None, C.byref(self._next1), None,
                )
                if not ok:
                    raise RuntimeError(f"{self.label} decode failed: {self._last_error()}")
                return int(self._next1.value)

        ids_list = list(ids)
        if not ids_list or any(t < 0 or t >= self.vocab_size for t in ids_list):
            raise ValueError(f"Invalid {self.label} token ids")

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
                raise RuntimeError(f"{self.label} volume is closed")
            self._select_locked(slot_id)
            ok = self.api.append(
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
                raise RuntimeError(f"{self.label} append failed: {self._last_error()}")
        if return_logits:
            return int(next_tok.value), logits_arr
        return int(next_tok.value)

    def snapshot_slot(self, slot_id: int | None, limit: int):
        with self._lock:
            if not self.handle:
                raise RuntimeError(f"{self.label} volume is closed")
            self._select_locked(slot_id)
            size = int(self.api.snapshot_size(self.handle))
            if size <= 0 or size > limit:
                raise ValueError(f"{self.label} snapshot exceeds the host cache budget")
            buf = np.empty(size, dtype=np.uint8)
            written = C.c_size_t(0)
            if not self.api.snapshot_save(
                self.handle,
                buf.ctypes.data_as(C.POINTER(C.c_uint8)),
                size,
                C.byref(written),
            ):
                raise RuntimeError(f"Could not capture {self.label} snapshot: {self._last_error()}")
        n = int(written.value)
        view = buf if n == size else buf[:n].copy()
        view.setflags(write=False)
        return memoryview(view), n

    def restore_slot(self, slot_id: int | None, blob) -> None:
        arr = np.frombuffer(blob, dtype=np.uint8)
        with self._lock:
            if not self.handle:
                raise RuntimeError(f"{self.label} volume is closed")
            self._select_locked(slot_id)
            if not self.api.snapshot_restore(
                self.handle,
                arr.ctypes.data_as(C.POINTER(C.c_uint8)),
                len(arr),
            ):
                raise RuntimeError(f"Could not restore {self.label} snapshot: {self._last_error()}")
