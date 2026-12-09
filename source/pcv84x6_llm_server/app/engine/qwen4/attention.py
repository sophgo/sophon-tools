"""Host driver for a single unpadded Qwen4 split-attention session."""
from pathlib import Path

import numpy as np
import torch

from .indexer import Qwen4CpuGateIndexer


class Qwen4SplitSession:
    """Own independent network buffers and CPU index state for one sequence.

    open_model(path) must return the runtime's model object with networks and Net().
    Feed the actual four-stream decoder residual, in time order. Each append accepts
    one token or up to tile_rows tokens and returns the post-attention residual,
    physical KV indices and the attention output before residual injection.
    """

    def __init__(self, config, loader, layer, directory=None, open_model=None, *, combined=None):
        directory = Path(directory) if combined is None else None
        self.models = []
        self.nets = {}
        self.inputs = {}
        for suffix in ("project", "project_decode", "attend", "attend_prefill"):
            name = f"qsa_{suffix}_{layer}"
            if combined is not None:
                if suffix == "attend_prefill" and name not in combined.networks:
                    continue
                model = combined
                net = model.Net(name)
            else:
                file = directory / name / (name + ".bmodel")
                if suffix == "attend_prefill" and not file.exists():
                    continue
                model = open_model(str(file))
                net = model.Net(model.networks[0])
            self.models.append(model)
            self.nets[suffix] = net
            self.inputs[suffix] = {port.name: port.data for port in net.inputs}
        self.tile_rows = 1
        if "attend_prefill" in self.nets:
            self.tile_rows = self.inputs["attend_prefill"]["kv_indices"].shape[0]
            if self.inputs["project"]["mixed_input"].shape[0] != self.tile_rows:
                raise ValueError("The prefill projection and attention tile sizes differ")
        keys = self.inputs["attend"]["keys"]
        self.indexer = Qwen4CpuGateIndexer(config, loader, layer, keys.shape[0])
        self.hidden_size = config.hidden_size
        for name in ("attend", "attend_prefill"):
            if name in self.nets:
                buffers = self.inputs[name]
                if buffers["values"].shape != keys.shape or buffers["keys"].shape != keys.shape:
                    raise ValueError("Attention network KV cache shapes differ")
                buffers["keys"].fill(0)
                buffers["values"].fill(0)

    def append(self, residual, cos, sin):
        if residual.ndim != 3 or not 1 <= residual.shape[1] <= self.tile_rows:
            raise ValueError("Append one token or at most one query tile")
        return self._evaluate(residual, cos, sin)

    def append_prefill(self, residual, cos, sin):
        """Index one logical append, then send its physical positions to attention in tiles."""
        return self._evaluate(residual, cos, sin)[0]

    @torch.inference_mode()
    def _evaluate(self, residual, cos, sin):
        cache = self.indexer.cache
        start, previous_tail = cache.length, cache.tail
        mixed, injection, ids = self.indexer.append(residual, cos, sin)
        rows = mixed.shape[1]
        try:
            if rows <= self.tile_rows:
                attention = self._device_attention(start, mixed, cos, sin, ids)
            else:
                attention = mixed.new_empty((1, rows, self.hidden_size))
                for first in range(0, rows, self.tile_rows):
                    block = slice(first, first + self.tile_rows)
                    attention[:, block] = self._device_attention(start + first, mixed[:, block],
                                                                 cos[:, block], sin[:, block],
                                                                 ids[:, block])
            update = (attention.unsqueeze(-2) * injection.unsqueeze(-1)).flatten(-2)
            return residual.float() + update, ids, attention
        except Exception:
            # A retry overwrites only the uncommitted suffix in the device buffers.
            cache.length, cache.tail = start, previous_tail
            raise

    def _device_attention(self, start, mixed, cos, sin, ids):
        rows = mixed.shape[1]
        project = "project_decode" if rows == 1 else "project"
        for key, tensor in (("mixed_input", mixed), ("cos", cos), ("sin", sin)):
            buf = self.inputs[project][key]
            buf[:rows] = tensor[0].numpy()
            buf[rows:] = 0
        self.nets[project].forward()
        query, gate, keys, values = (p.data[:rows] for p in self.nets[project].outputs)
        # Each compiled attention network has its own input buffers. Write only
        # the new suffix, including the transition from tiled prefill to decode.
        for name in ("attend", "attend_prefill"):
            if name in self.nets:
                self.inputs[name]["keys"][start:start + rows] = keys
                self.inputs[name]["values"][start:start + rows] = values
        if rows == 1:
            target = "attend"
            for key, value in (("query", query[0]), ("gate", gate[0]), ("kv_indices",
                                                                        ids[0, 0].numpy())):
                np.copyto(self.inputs[target][key], value)
        else:
            target = "attend_prefill"
            for key, value in (("query", query), ("gate", gate), ("kv_indices", ids[0].numpy())):
                buf = self.inputs[target][key]
                buf[:rows] = value
                buf[rows:] = value[-1]
        self.nets[target].forward()
        output = self.nets[target].outputs[0].data.reshape(-1, self.hidden_size)[:rows]
        return torch.from_numpy(output.copy()).unsqueeze(0)
