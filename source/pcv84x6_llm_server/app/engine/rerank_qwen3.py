"""Qwen3-Reranker token pairs and static CV84X6 batches."""
import ctypes as c
import os
from pathlib import Path

from .aux_native import AuxNativeError
from .cores import CoreList, open_aux
from .embed_fused import ERROR, F32, I32, check

PREFIX = (
    '<|im_start|>system\nJudge whether the Document meets the requirements based on '
    'the Query and the Instruct provided. Note that the answer can only be "yes" or '
    '"no".<|im_end|>\n<|im_start|>user\n'
)
SUFFIX = "<|im_end|>\n<|im_start|>assistant\n<think>\n\n</think>\n\n"
INSTRUCTION = "Given a web search query, retrieve relevant passages that answer the query"


class PairTokenizer:
    def __init__(self, config):
        from tokenizers import Tokenizer
        self.tokenizer = Tokenizer.from_file(str(Path(config) / "tokenizer.json"))
        self.tokenizer.no_truncation()
        self.tokenizer.no_padding()
        if [self.tokenizer.token_to_id(t) for t in ("no", "yes", "<think>", "</think>")] != [
                2152, 9693, 151667, 151668]:
            raise ValueError("Qwen3-Reranker requires its own tokenizer.json")
        self.prefix = self._ids(PREFIX)
        self.suffix = self._ids(SUFFIX)

    def _ids(self, text):
        return self.tokenizer.encode(text, add_special_tokens=False).ids

    def encode(self, query, document):
        body = f"<Instruct>: {INSTRUCTION}\n<Query>: {query}\n<Document>: {document}"
        return self.prefix + self._ids(body) + self.suffix


class QwenReranker:
    seq_len = 4096
    hidden_size = 1024

    def __init__(self, path, lib_path, device, *, core_list: CoreList = None):
        self.lib = lib = c.CDLL(lib_path)
        lib.cv_rr3_open.argtypes = [c.c_char_p, c.c_int, ERROR]
        lib.cv_rr3_open.restype = c.c_void_p
        lib.cv_rr3_close.argtypes = [c.c_void_p]
        lib.cv_rr3_close.restype = None
        lib.cv_rr3_fault.argtypes = [c.c_void_p]
        lib.cv_rr3_fault.restype = c.c_int
        lib.cv_rr3_batch.argtypes = [c.c_void_p, c.POINTER(I32), I32, c.c_int, F32, ERROR]
        lib.cv_rr3_batch.restype = c.c_int
        error = c.c_char_p()
        self.handle = open_aux(
            lib, "cv_rr3_open", core_list,
            os.fsencode(path), device, c.byref(error))
        if not self.handle:
            check(error)

    @property
    def fault(self):
        return bool(self.lib.cv_rr3_fault(self.handle))

    def close(self):
        if self.handle:
            self.lib.cv_rr3_close(self.handle)
            self.handle = None

    def forward_batch(self, rows):
        """Return yes - no. The API's sigmoid yields two-token softmax(yes)."""
        if not self.handle:
            raise AuxNativeError("reranker is closed")
        if not rows:
            return []
        count = len(rows)
        if count > 256 or any(not 0 < len(row) <= self.seq_len or
                              any(not 0 <= t < 151669 for t in row) for row in rows):
            raise AuxNativeError("invalid rerank batch")
        lengths = (c.c_int32 * count)(*(len(row) for row in rows))
        arrays = [(c.c_int32 * len(row))(*row) for row in rows]
        logits = (c.c_float * count)()
        error = c.c_char_p()
        if self.lib.cv_rr3_batch(self.handle, (I32 * count)(*arrays), lengths, count,
                                 logits, c.byref(error)):
            check(error)
        return list(logits)
