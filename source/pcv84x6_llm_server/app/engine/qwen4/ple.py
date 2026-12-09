"""Read lexical BF16 rows from the immutable Qwen4 model volume."""
from contextlib import ExitStack
import json
import os
from pathlib import Path

import numpy as np


class Qwen4PleVolume:
    """Read-only row access. Verify source hashes once when provisioning the volume."""

    def __init__(self, directory, layout):
        spec = json.loads(Path(layout).read_text())
        self.width = spec['row_bytes']
        if self.width < 2 or self.width % 2:
            raise ValueError('Invalid BF16 row size')
        self.stack = ExitStack()
        self.files = {}
        self.tables = spec['tables']
        self.starts = []
        end = 0
        with ExitStack() as stack:
            for item in spec['files']:
                name = item['file']
                if Path(name).name != name or name in self.files:
                    raise ValueError('Invalid shard name')
                f = stack.enter_context((Path(directory) / name).open('rb', buffering=0))
                if os.fstat(f.fileno()).st_size != item['size']:
                    raise ValueError(f'Incorrect source size for {name}')
                self.files[name] = f
            for table in self.tables:
                rows = table['rows']
                offset = table['byte_offset']
                f = self.files[table['file']]
                if (end != table['first_row'] or rows < 1 or offset < 0
                        or offset + rows * self.width > os.fstat(f.fileno()).st_size):
                    raise ValueError('Invalid lexical table extent')
                self.starts.append(end)
                end += rows
            if end != spec['total_rows'] or not self.starts:
                raise ValueError('Inconsistent lexical row count')
            self.total = end
            self.stack = stack.pop_all()

    def __enter__(self):
        return self

    def __exit__(self, *exc):
        self.close()

    def close(self):
        self.stack.close()

    def read_bf16(self, row_ids):
        ids = np.asarray(row_ids)
        if ids.dtype.kind not in 'iu' or np.any(ids < 0) or np.any(ids >= self.total):
            raise ValueError('Expected integer PLE row IDs within the volume')
        unique, inverse = np.unique(ids.ravel(), return_inverse=True)
        parts = np.searchsorted(self.starts, unique, side='right') - 1
        raw = np.empty((len(unique), self.width // 2), dtype='<u2')
        for i, (idx, part) in enumerate(zip(unique, parts)):
            t = self.tables[part]
            offset = t['byte_offset'] + (int(idx) - t['first_row']) * self.width
            value = os.pread(self.files[t['file']].fileno(), self.width, offset)
            if len(value) != self.width:
                raise OSError(f'Short PLE read at row {idx}')
            raw[i] = np.frombuffer(value, dtype='<u2')
        return raw[inverse].reshape(*ids.shape, self.width // 2)


class Qwen4PleInput:
    """Unpadded batch-one input. Commit the returned history only after a successful tile."""

    def __init__(self, volume, multipliers, sizes, offsets, eos):
        self.volume = volume
        self.mult = np.asarray(multipliers, dtype=np.int64)
        self.sizes = np.asarray(sizes, dtype=np.int64)
        self.offsets = np.asarray(offsets, dtype=np.int64)
        self.eos = int(eos)
        if (self.mult.shape != (3, ) or self.sizes.ndim != 1 or not self.sizes.size
                or self.sizes.size % 2 or self.sizes.shape != self.offsets.shape
                or np.any(self.sizes <= 0) or np.any(self.offsets < 0)
                or np.any(self.offsets > self.volume.total - self.sizes)):
            raise ValueError('Invalid Qwen4 n-gram hash controls')

    def prepare(self, input_ids, history=()):
        tokens = np.asarray(input_ids)
        if tokens.ndim != 1 or tokens.size == 0 or tokens.dtype.kind not in 'iu':
            raise ValueError('Expected a nonempty unpadded vector of token IDs')
        # Like the reference, discard history before the latest EOS. Shift zero
        # still keeps the current token (including EOS itself).
        prev = [self.eos, self.eos]
        context = []
        for token in (*history, *tokens):
            context.append((int(token), prev[-1], prev[-2]))
            prev = [self.eos, self.eos] if token == self.eos else [prev[-1], int(token)]
        products = np.asarray(context[-len(tokens):], dtype=np.int64) * self.mult
        two = products[:, 0] ^ products[:, 1]
        three = two ^ products[:, 2]
        half = self.sizes.size // 2
        ids = np.concatenate((two[:, None] % self.sizes[:half], three[:, None] % self.sizes[half:]),
                             axis=1) + self.offsets
        rows = self.volume.read_bf16(ids)
        floats = (rows.astype(np.uint32) << 16).view(np.float32)
        return floats.reshape(len(tokens), -1), tuple(prev)
