"""Batch-one, append-only host inference for a compiled offline Qwen4 volume."""
import json
from pathlib import Path

import numpy as np
import torch

from .assets import Config, SafetensorsModelHandle, vision_positions
from .ple import Qwen4PleInput, Qwen4PleVolume
from .attention import Qwen4SplitSession
from .trunk import Qwen4TrunkSession


def text_rotary(config, positions):
    spec = config.rope_parameters
    width = int(config.head_dim * spec['partial_rotary_factor'])
    inv = 1 / (spec['rope_theta']**(torch.arange(0, width, 2).float() / width))
    phase = positions.float().unsqueeze(-1) * inv
    result = phase[0].clone()
    for axis in (1, 2):
        indices = slice(axis, spec['mrope_section'][axis] * 3, 3)
        result[:, indices] = phase[axis, :, indices]
    result = result.repeat(1, 2).unsqueeze(0)
    return result.cos(), result.sin()


class Qwen4VolumeSession:
    """One sequence per runtime network-buffer set. Construct a fresh session to reset KV."""

    def __init__(self, directory, open_model):
        folder = Path(directory)
        manifest = json.loads((folder / 'model-manifest.json').read_text())
        self.config = Config(json.loads((folder / 'config/config.json').read_text()))
        c = self.config.text_config
        self.capacity = manifest['capacity']
        self.tile = manifest['tile']
        self.grid = manifest['grid']
        self.slab = manifest['logits_slab']
        self.model = open_model(str(folder / manifest['model']))
        self.length = 0
        self.position = 0
        self.embeddings = np.memmap(folder / 'cpu/embedding.bf16',
                                    mode='r',
                                    dtype='<u2',
                                    shape=(c.vocab_size, c.hidden_size))
        control = SafetensorsModelHandle(str(folder / 'cpu'))
        self.trunks = []
        self.attention = {}
        self.nets = {}
        try:
            self.ple = Qwen4PleVolume(folder / 'ple-shards', folder / 'verification/ple-layout.json')
            for layer, kind in enumerate(c.layer_types):
                lexical = {}
                if layer + 1 in c.ple_layer_ids:
                    prefix = f'model.language_model.layers.{layer}.ple.ple_embedding.'
                    values = [
                        control.read(prefix + k)
                        for k in ('layer_multipliers', 'ngram_heads_vocab_sizes',
                                  'ngram_heads_offsets')
                    ]
                    eos = c.eos_token_id[0] if isinstance(c.eos_token_id, list) else c.eos_token_id
                    lexical[layer] = Qwen4PleInput(self.ple, *values, eos)
                self.trunks.append(Qwen4TrunkSession(self.model, [layer], lexical))
                if kind == 'full_attention':
                    self.attention[layer] = Qwen4SplitSession(c,
                                                              control,
                                                              layer,
                                                              combined=self.model)
        except BaseException:
            self.close()
            raise

    def close(self):
        if hasattr(self, "ple"):
            self.ple.close()
        self.nets.clear()
        self.attention.clear()
        self.trunks.clear()
        self.model = None
        self.embeddings._mmap.close()

    def _run(self, name, **inputs):
        if name not in self.nets:
            self.nets[name] = self.model.Net(name)
        net = self.nets[name]
        for port in net.inputs:
            np.copyto(port.data, inputs[port.name])
        net.forward()
        return net.outputs[0].data.copy()

    def image(self, pixels):
        v = self.config.vision_config
        theta = (getattr(v, 'rope_parameters', None) or {}).get('rope_theta', 10000.)
        _, _, cos, sin = vision_positions(*self.grid, v.spatial_merge_size,
                                          v.hidden_size // v.num_heads, theta)
        x = self._run('qwen4_vision_stem', pixels=np.asarray(pixels, dtype=np.float32))
        for i in range(v.depth):
            x = self._run(f'qwen4_vision_{i}', hidden=x, cos=cos.numpy(), sin=sin.numpy())
        return self._run('qwen4_vision_merger', hidden=x)

    @torch.inference_mode()
    def append(self, input_ids, images=()):
        """Return next-token logits. Images correspond to consecutive placeholder runs in this append."""
        ids = np.asarray(input_ids)
        c = self.config.text_config
        if (ids.ndim != 1 or ids.dtype.kind not in 'iu' or not len(ids) or np.any(ids < 0)
                or np.any(ids >= c.vocab_size) or self.length + len(ids) > self.capacity):
            raise ValueError('Invalid token IDs or insufficient KV capacity')
        x = (self.embeddings[ids].astype(np.uint32) << 16).view(np.float32)
        positions = torch.empty(3, len(ids), dtype=torch.long)
        cursor = self.position
        offset = 0
        image_count = 0
        while offset < len(ids):
            if not len(images) or ids[offset] != self.config.image_token_id:
                positions[:, offset] = cursor
                offset += 1
                cursor += 1
                continue
            if image_count >= len(images):
                raise ValueError('Missing visual features for image placeholder')
            features = np.asarray(images[image_count])
            merge = self.config.vision_config.spatial_merge_size
            h, w = (n // merge for n in self.grid)
            end = offset + h * w
            if (features.shape != (h * w, c.hidden_size) or end > len(ids)
                    or not np.all(ids[offset:end] == self.config.image_token_id)):
                raise ValueError('Image placeholders and merged features differ')
            x[offset:end] = features
            positions[:, offset:end] = cursor
            positions[1, offset:end] += torch.arange(h).repeat_interleave(w)
            positions[2, offset:end] += torch.arange(w).repeat(h)
            offset = end
            cursor += max(h, w)
            image_count += 1
        if image_count != len(images):
            raise ValueError('Visual features exceed the supplied placeholders')
        cos, sin = text_rotary(c, positions)
        saved_trunk = [(t.state.copy(), t.length, t.token_history) for t in self.trunks]
        saved_attention = {
            i: (a.indexer.cache.length, a.indexer.cache.tail)
            for i, a in self.attention.items()
        }
        try:
            residual = np.tile(x, (1, c.hc_count))
            for i, trunk in enumerate(self.trunks):
                if i in self.attention:
                    # Preserve the same FP32 GEMM shape as the official prefill or decode.
                    value = self.attention[i].append_prefill(
                        torch.from_numpy(residual)[None], cos, sin)
                    residual = value[0].numpy()
                # Each dense tile owns its GDN/PLE continuation state. Overwrite
                # consumed residual rows after the independent output has returned.
                begin = 0
                while begin < len(ids):
                    rows = self.tile if begin + self.tile <= len(ids) else 1
                    end = begin + rows
                    residual[begin:end] = trunk.append_tokens(ids[begin:end], residual[begin:end])
                    begin = end
            mixed = self._run('qwen4_output_mix', hidden=residual[-1:])
            logits = np.concatenate([
                self._run(f'qwen4_logits_{i}', hidden=mixed).ravel()
                for i in range(0, c.vocab_size, self.slab)
            ])
            if len(logits) != c.vocab_size or not np.isfinite(logits).all():
                raise ValueError('Invalid vocabulary logits')
        except Exception:
            for trunk, saved in zip(self.trunks, saved_trunk):
                trunk.state, trunk.length, trunk.token_history = saved
            for layer, (length, tail) in saved_attention.items():
                cache = self.attention[layer].indexer.cache
                cache.length, cache.tail = length, tail
            raise
        self.length += len(ids)
        self.position = cursor
        return logits
