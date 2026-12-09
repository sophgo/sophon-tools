"""FP32 CPU indexer for one dense, unpadded Qwen4 prefill/decode session."""
import math

import torch
from torch.nn import functional as F


class Qwen4CpuGateIndexer:
    """CPU side of one split attention layer, with session-local compressed K."""

    def __init__(self, config, loader, layer, capacity):
        if not 0 <= layer < len(config.layer_types) or config.layer_types[layer] != "full_attention":
            raise ValueError("Split QSA requires a full-attention layer")
        prefix = f"model.language_model.layers.{layer}."

        def read(name):
            return torch.from_numpy(loader.read(prefix + name)).float()

        hc = "attn_hyper_connection."
        self.streams = config.hc_count
        self.hidden_size = config.hidden_size
        self.eps = config.rms_norm_eps
        self.scale = 1 + read(hc + "hc_norm.weight")
        self.down = read(hc + "input_mix_weight_down.weight")
        self.up = read(hc + "input_mix_weight_up.weight")
        self.inject = read(hc + "block_inject_weight.weight")
        index = "self_attn.indexer."
        self.cache = Qwen4CpuQsa(config, read(index + "index_qk_proj.weight"),
                                 read(index + "q_layernorm.weight"),
                                 read(index + "k_layernorm.weight"), capacity)

    @torch.inference_mode()
    def append(self, residual, cos, sin):
        """Fork mixed_input before any device cast. Return it, injection weights and physical IDs."""
        if (residual.device.type != "cpu" or residual.ndim != 3 or residual.shape[0] != 1
                or residual.shape[-1] != self.streams * self.hidden_size
                or residual.dtype not in (torch.float32, torch.bfloat16)):
            raise ValueError("Expected batch-1 FP32 or BF16 CPU residual streams")
        streams = residual.float().unflatten(-1, (self.streams, self.hidden_size))
        norm = (streams *
                torch.rsqrt(streams.square().mean(-1, keepdim=True) + self.eps)).flatten(-2)
        norm = norm * self.scale
        mix = F.linear(F.silu(F.linear(norm, self.down) / self.streams), self.up).sigmoid()
        mixed = (mix * norm).unflatten(-1, (self.streams, self.hidden_size)).mean(-2)
        injection = 2 * (F.linear(norm, self.inject) / self.streams).sigmoid()
        return mixed, injection, self.cache.append(mixed, cos, sin)


class Qwen4CpuQsa:
    """Append pre-rounding mixed_input. Return physical int32 KV positions per query."""

    def __init__(self, config, qk_weight, q_norm_weight, k_norm_weight, capacity):
        self.heads = config.indexer_n_heads
        self.dim = config.indexer_head_dim
        self.group = config.indexer_compress_ratio
        self.budget = config.indexer_budget
        self.eps = config.rms_norm_eps
        if config.indexer_kv_heads != 1 or capacity < 1 or self.group < 1:
            raise ValueError("QSA requires a positive capacity and one indexer KV head")
        if self.budget < self.group or self.budget % self.group:
            raise ValueError("QSA budget must be a positive multiple of group size")
        self.weight = qk_weight.detach().to(device="cpu", dtype=torch.float32)
        self.q_scale = 1 + q_norm_weight.detach().cpu().float()
        self.k_scale = 1 + k_norm_weight.detach().cpu().float()
        if (self.weight.ndim != 2 or self.weight.shape[0] != (self.heads + 1) * self.dim
                or self.q_scale.shape != (self.dim, ) or self.k_scale.shape != (self.dim, )):
            raise ValueError("QSA projection or normalization weight shape mismatch")
        self.capacity = capacity
        self.keys = torch.empty(1, capacity // self.group, self.dim, dtype=torch.float32)
        self.tail = None
        self.length = 0

    @property
    def completed(self):
        return self.length // self.group

    @property
    def tail_length(self):
        return self.length % self.group

    def _norm_rope(self, x, scale, cos, sin):
        x = (x * torch.rsqrt(x.square().mean(-1, keepdim=True) + self.eps)) * scale
        width = cos.shape[-1]
        rotated, rest = x[..., :width], x[..., width:]
        left, right = rotated.chunk(2, dim=-1)
        return torch.cat((rotated * cos + torch.cat((-right, left), -1) * sin, rest), -1)

    @torch.inference_mode()
    def append(self, hidden, cos, sin):
        if any(t.device.type != "cpu" or t.dtype != torch.float32 for t in (hidden, cos, sin)):
            raise ValueError("QSA requires FP32 CPU hidden states and rotary inputs")
        if (hidden.ndim != 3 or hidden.shape[0] != 1 or hidden.shape[2] != self.weight.shape[1]
                or cos.ndim != 3 or cos.shape[:2] != hidden.shape[:2] or cos.shape != sin.shape):
            raise ValueError("QSA expects compatible batch-1 hidden and rotary tensors")
        width = cos.shape[-1]
        if not 0 < width <= self.dim or width % 2:
            raise ValueError("Invalid partial rotary width")
        rows = hidden.shape[1]
        end = self.length + rows
        if rows < 1 or end > self.capacity:
            raise ValueError("QSA append is empty or exceeds session capacity")
        if self.tail is not None and self.tail.shape[-1] != self.dim + 2 * width:
            raise ValueError("Rotary width changed during a session")

        q, raw_k = F.linear(hidden, self.weight).split([self.heads * self.dim, self.dim], -1)
        q = self._norm_rope(q.unflatten(-1, (self.heads, self.dim)), self.q_scale, cos.unsqueeze(2),
                            sin.unsqueeze(2))
        states = torch.cat((raw_k, cos, sin), -1)
        if self.tail is not None:
            states = torch.cat((self.tail, states), 1)
        complete = end // self.group
        take = (complete - self.completed) * self.group
        if take:
            groups = states[:, :take].unflatten(1, (-1, self.group))
            k, c, s = groups.split([self.dim, width, width], -1)
            self.keys[:, self.completed:complete] = self._norm_rope(k.mean(2), self.k_scale,
                                                                    c[:, :, 0], s[:, :, 0])

        counts = torch.arange(self.length + 1, end + 1, dtype=torch.int32).view(1, rows, 1)
        visible = counts // self.group
        take_groups = min(self.budget // self.group, complete)
        if take_groups:
            scores = (q @ self.keys[:, None, :complete].transpose(-1, -2)).relu().sum(-2)
            scores = scores / math.sqrt(self.dim)
            scores.masked_fill_(torch.arange(complete) >= visible, -torch.inf)
            order = scores.argsort(dim=-1, descending=True, stable=True)[..., :take_groups].int()
            physical = order.unsqueeze(-1) * self.group + torch.arange(self.group,
                                                                       dtype=torch.int32)
            physical.masked_fill_((torch.arange(take_groups) >= visible).unsqueeze(-1), -1)
            selected = F.pad(physical.flatten(-2), (0, self.budget - take_groups * self.group),
                             value=-1)
        else:
            selected = torch.full((1, rows, self.budget), -1, dtype=torch.int32)
        tail_ids = visible * self.group + torch.arange(self.group - 1, dtype=torch.int32)
        result = torch.cat((selected, tail_ids.masked_fill(tail_ids >= counts, -1)), -1)
        # Retain only the incomplete group, never the backing storage of the prefill.
        self.tail = states[:, take:].clone() if end % self.group else None
        self.length = end
        return result
