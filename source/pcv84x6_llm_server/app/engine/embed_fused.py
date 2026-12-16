"""ctypes bindings for the static auxiliary graph families."""

import ctypes as c
import math
import os
import struct

from .cores import CoreList, core_kwargs, open_aux
from .aux_native import AuxNativeError


I32 = c.POINTER(c.c_int32)
F32 = c.POINTER(c.c_float)
ERROR = c.POINTER(c.c_char_p)


def has_graph(model_path, name):
    """Look for a FlatBuffer string in BModel metadata, excluding the weights.

    Only a dispatch hint. The native loader checks each graph and tensor.
    The installed filename may still be the name of the old download.
    """
    try:
        with open(model_path, "rb") as model:
            header = model.read(64)
            if len(header) != 64:
                return False
            magic, offset, size = struct.unpack_from("<III", header)
            if magic != 0xff55aaee or offset != 64 or size > 16 * 1024 * 1024:
                return False
            key = name.encode("ascii")
            return struct.pack("<I", len(key)) + key + b"\0" in model.read(size)
    except OSError:
        return False  # Let the ordinary loader report a missing file.


def check(message):
    raise AuxNativeError((message.value or b"fused inference failed").decode(errors="replace"))


class FusedSession:
    """Owned by the worker's serial gate. No concurrent calls on one session."""

    def __init__(self, lib, model_path, dev_id, valen, *, core_list: CoreList = None):
        self.lib = lib
        lib.cv_fused_open.argtypes = [c.c_char_p, c.c_int, c.c_int, ERROR]
        lib.cv_fused_open.restype = c.c_void_p
        lib.cv_fused_close.argtypes = [c.c_void_p]
        lib.cv_fused_close.restype = None
        lib.cv_fused_fault.argtypes = [c.c_void_p]
        lib.cv_fused_fault.restype = c.c_int
        error = c.c_char_p()
        self.handle = open_aux(
            lib, "cv_fused_open", core_list,
            os.fsencode(model_path), dev_id, int(valen), c.byref(error))
        if not self.handle:
            check(error)

    @property
    def fault(self):
        return bool(self.lib.cv_fused_fault(self.handle))

    def close(self):
        if self.handle:
            self.lib.cv_fused_close(self.handle)
            self.handle = None


class BatchEngine(FusedSession):
    seq_len = 2048
    hidden_size = 1024

    def __init__(self, model_path, lib_path, dev_id=0, *, core_list: CoreList = None):
        lib = c.CDLL(lib_path)
        lib.cv_fused_embed.argtypes = [c.c_void_p, c.POINTER(I32), I32,
                                       c.c_int, c.c_int, F32, ERROR]
        lib.cv_fused_embed.restype = c.c_int
        super().__init__(lib, model_path, dev_id, False, **core_kwargs(core_list))

    def forward(self, tokens, dimensions=None):
        return self.forward_batch([tokens], dimensions)[0]

    def forward_batch(self, rows, dimensions=None):
        if not self.handle:
            raise AuxNativeError("embed engine is closed")
        dim = self.hidden_size if dimensions is None else int(dimensions)
        if not 0 < dim <= self.hidden_size or len(rows) > 65536:
            raise AuxNativeError("invalid embedding dimensions or batch size")
        if not rows:
            return []
        for row in rows:
            if not 0 < len(row) <= self.seq_len or any(t < 0 or t >= 151669 for t in row):
                raise AuxNativeError("invalid embedding token row")
        count = len(rows)
        lengths = (c.c_int32 * count)(*(len(row) for row in rows))
        arrays = [(c.c_int32 * len(row))(*row) for row in rows]
        pointers = (I32 * count)(*arrays)
        output = (c.c_float * (count * dim))()
        error = c.c_char_p()
        if self.lib.cv_fused_embed(self.handle, pointers, lengths, count, dim, output, c.byref(error)):
            check(error)
        vectors = []
        for offset in range(0, count * dim, dim):
            row = output[offset:offset + dim]
            length = math.sqrt(sum(x*x for x in row))
            if not math.isfinite(length):
                raise AuxNativeError("non-finite embedding")
            vectors.append([x / length for x in row] if length else row)
        return vectors
