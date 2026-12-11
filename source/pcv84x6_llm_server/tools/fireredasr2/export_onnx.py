#!/usr/bin/env python3
"""Export FireRedASR2-AED (model.pth.tar) to static multi-bucket TPU-friendly ONNX graphs.

Architecture exported per static bucket T_enc (e.g., 128, 256, 512, 768 -> 5s/10s/20s/30s):
  1. encoder (or encoder_0 .. encoder_{E-1} when --enc-splits > 1):
       - Conv2dSubsampling + RelPosEmbConformerBlock stack
       - Zero shape-dependent weight constants (uses F.pad in _rel_shift and external
         precomputed pos_emb so model_tool --combine shares 100% of weights across buckets)
  2. cross_kv:
       - One-shot projection of ALL decoder layers' Cross-Attention K (pre-scaled by
         1/sqrt(d_k) and pre-transposed to [L_dec, H, d_k, T_enc]) and V ([L_dec, H, T_enc, d_k])
  3. decoder:
       - Fused single-step autoregressive Transformer Decoder (Token Embedding + all L_dec
         layers with static Self-Attention KV Cache + precomputed Cross-Attention KV +
         Final LayerNorm + LM Head + TPU ArgMax)
       - Outputs (argmax_id, logits, new_k, new_v) [or (argmax_id, new_k, new_v) if --greedy-only]

Runs automatic FP32 numerical equivalence verification against official PyTorch
FireRedAsrAed before writing ONNX files.
"""

from __future__ import annotations

import argparse
import importlib.machinery
import json
import math
import os
import sys
import types
from pathlib import Path

import torch
import torch.nn as nn
import torch.nn.functional as F


def _ensure_firered_importable(repo_path: str | None) -> None:
    if repo_path and repo_path not in sys.path:
        sys.path.insert(0, repo_path)
    # torchaudio is only used for optional forced_align timestamps in FireRedAsrAed;
    # stub it if absent on host CPU / tpu-mlir container environments.
    if "torchaudio" not in sys.modules:
        try:
            import torchaudio  # noqa: F401
        except ImportError:
            ta = types.ModuleType("torchaudio")
            ta.__spec__ = importlib.machinery.ModuleSpec("torchaudio", None)
            sys.modules["torchaudio"] = ta
    # Register pure-Python namespace stubs for fireredasr2s / fireredasr2s.fireredasr2
    # so importing FireRedAsrAed does not execute fireredasr2s/__init__.py (which
    # eagerly imports soundfile, kaldiio, sentencepiece, transformers).
    if repo_path:
        root = Path(repo_path).resolve()
        for pkg_name, pkg_dir in (
            ("fireredasr2s", root / "fireredasr2s"),
            ("fireredasr2s.fireredasr2", root / "fireredasr2s" / "fireredasr2"),
            ("fireredasr2s.fireredasr2.models", root / "fireredasr2s" / "fireredasr2" / "models"),
        ):
            if pkg_name not in sys.modules and pkg_dir.is_dir():
                mod = types.ModuleType(pkg_name)
                mod.__path__ = [str(pkg_dir)]
                mod.__spec__ = importlib.machinery.ModuleSpec(pkg_name, None, is_package=True)
                sys.modules[pkg_name] = mod


class ConformerBlockExport(nn.Module):
    """Exact TPU-friendly rewrite of RelPosEmbConformerBlock (zero boolean masked_fill)."""

    def __init__(self, orig_block: nn.Module) -> None:
        super().__init__()
        self.ffn1 = orig_block.ffn1
        self.mhsa = orig_block.mhsa
        self.conv = orig_block.conv
        self.ffn2 = orig_block.ffn2
        self.layer_norm = orig_block.layer_norm

        self.n_head = int(self.mhsa.n_head)
        self.d_k = int(self.mhsa.d_k)
        self.d_model = int(self.n_head * self.d_k)
        self.scale = float(self.mhsa.scale)

    @staticmethod
    def _rel_shift(x: torch.Tensor) -> torch.Tensor:
        # F.pad uses scalar constant 0.0 -> zero shape-dependent weight tensors across buckets!
        n, h, t1, t2 = x.shape
        x_padded = F.pad(x, (1, 0), mode="constant", value=0.0)
        x_padded = x_padded.reshape(n, h, t2 + 1, t1)
        x = x_padded[:, :, 1:, :].reshape(n, h, t1, t2)
        return x[:, :, :, :t1]

    def _forward_ffn(self, ffn: nn.Module, x: torch.Tensor) -> torch.Tensor:
        # ConformerFeedForward.net: [LayerNorm, Linear(D,4D), Swish, Dropout, Linear(4D,D), Dropout]
        h = ffn.net[0](x)
        h = ffn.net[1](h)
        h = h * torch.sigmoid(h)
        h = ffn.net[4](h)
        return x + h

    def _forward_mhsa(
        self, x: torch.Tensor, pos_emb: torch.Tensor, attn_bias: torch.Tensor
    ) -> torch.Tensor:
        sz_b, len_q, _ = x.shape
        residual = x

        q = self.mhsa.w_qs(self.mhsa.layer_norm_q(x)).reshape(sz_b, len_q, self.n_head, self.d_k)
        k = (
            self.mhsa.w_ks(self.mhsa.layer_norm_k(x))
            .reshape(sz_b, len_q, self.n_head, self.d_k)
            .transpose(1, 2)
        )
        v = (
            self.mhsa.w_vs(self.mhsa.layer_norm_v(x))
            .reshape(sz_b, len_q, self.n_head, self.d_k)
            .transpose(1, 2)
        )
        p = (
            self.mhsa.linear_pos(pos_emb)
            .reshape(1, -1, self.n_head, self.d_k)
            .transpose(1, 2)
        )

        q_u = (q + self.mhsa.pos_bias_u).transpose(1, 2)
        q_v = (q + self.mhsa.pos_bias_v).transpose(1, 2)

        matrix_ac = torch.matmul(q_u, k.transpose(-2, -1))
        matrix_bd = self._rel_shift(torch.matmul(q_v, p.transpose(-2, -1)))
        scores = (matrix_ac + matrix_bd) * self.scale + attn_bias
        attn = torch.softmax(scores, dim=-1)
        out = torch.matmul(attn, v).transpose(1, 2).reshape(sz_b, len_q, self.d_model)
        return residual + self.mhsa.fc(out)

    def _forward_conv(self, x: torch.Tensor, pad_mask: torch.Tensor) -> torch.Tensor:
        residual = x
        out = self.conv.pre_layer_norm(x).transpose(1, 2)
        out = out * pad_mask
        out = self.conv.pointwise_conv1(out)
        c1, c2 = torch.chunk(out, 2, dim=1)
        out = c1 * torch.sigmoid(c2)
        out = self.conv.depthwise_conv(out)
        out = out.transpose(1, 2)
        out = self.conv.batch_norm(out)
        out = (out * torch.sigmoid(out)).transpose(1, 2)
        out = self.conv.pointwise_conv2(out) * pad_mask
        out = out.transpose(1, 2)
        return residual + out

    def forward(
        self,
        x: torch.Tensor,
        pos_emb: torch.Tensor,
        pad_mask: torch.Tensor,
        attn_bias: torch.Tensor,
    ) -> torch.Tensor:
        out = 0.5 * x + 0.5 * self._forward_ffn(self.ffn1, x)
        out = self._forward_mhsa(out, pos_emb, attn_bias)
        out = self._forward_conv(out, pad_mask)
        out = 0.5 * out + 0.5 * self._forward_ffn(self.ffn2, out)
        out = self.layer_norm(out)
        return out


class EncoderSegmentExport(nn.Module):
    """Exportable static Conformer Encoder (full or split segment)."""

    def __init__(self, orig_encoder: nn.Module, start_layer: int, end_layer: int,
                 include_subsampling: bool) -> None:
        super().__init__()
        self.include_subsampling = include_subsampling
        if include_subsampling:
            self.conv = orig_encoder.input_preprocessor.conv
            self.sub_out = orig_encoder.input_preprocessor.out
        self.blocks = nn.ModuleList(
            [ConformerBlockExport(orig_encoder.layer_stack[i]) for i in range(start_layer, end_layer)]
        )

    def forward(
        self,
        inp: torch.Tensor,
        pos_emb: torch.Tensor,
        pad_mask: torch.Tensor,
        attn_bias: torch.Tensor,
    ) -> torch.Tensor:
        if self.include_subsampling:
            x = self.conv(inp.unsqueeze(1))
            n, c, t, d = x.shape
            x = self.sub_out(x.transpose(1, 2).reshape(n, t, c * d))
        else:
            x = inp
        for blk in self.blocks:
            x = blk(x, pos_emb, pad_mask, attn_bias)
        return x


class CrossKvExport(nn.Module):
    """One-shot Cross-Attention K/V projection for all Decoder layers.

    Fuses all ``L_dec`` layers' K projections into a single ``Linear(D, L_dec*D)``
    (pre-scaled by ``1 / sqrt(d_k)``) and all V projections into a single
    ``Linear(D, L_dec*D)``, then permutes directly to ``[L_dec, H, d_k, T_enc]``
    and ``[L_dec, H, T_enc, d_k]``. Eliminating the 16-way ``Concat`` reduces
    TPU-MLIR 4-core runtime ``ctx_size`` on ``t_enc=768`` from ~1.07 GB/core
    (~4.09 GiB ION) down to ~60 MB/core (saving >3.1 GiB ION!).
    """

    def __init__(self, orig_decoder: nn.Module) -> None:
        super().__init__()
        self.n_layers = int(orig_decoder.n_layers)
        first = orig_decoder.layer_stack[0].cross_attn
        self.n_head = int(first.n_head)
        self.d_k = int(first.d_k)
        self.d_model = int(first.d_model)
        inv_sqrt_dk = 1.0 / math.sqrt(self.d_k)

        total_out = self.n_layers * self.d_model
        self.k_proj_all = nn.Linear(self.d_model, total_out, bias=False)
        self.v_proj_all = nn.Linear(self.d_model, total_out, bias=True)
        with torch.no_grad():
            k_weights = [
                layer.cross_attn.w_ks.weight.detach().float() * inv_sqrt_dk
                for layer in orig_decoder.layer_stack
            ]
            v_weights = [
                layer.cross_attn.w_vs.weight.detach().float()
                for layer in orig_decoder.layer_stack
            ]
            v_biases = [
                layer.cross_attn.w_vs.bias.detach().float()
                for layer in orig_decoder.layer_stack
            ]
            self.k_proj_all.weight.copy_(torch.cat(k_weights, dim=0))
            self.v_proj_all.weight.copy_(torch.cat(v_weights, dim=0))
            self.v_proj_all.bias.copy_(torch.cat(v_biases, dim=0))

    def forward(self, enc_out: torch.Tensor) -> tuple[torch.Tensor, torch.Tensor]:
        # enc_out: [1, T_enc, D]
        t_enc = enc_out.shape[1]
        # [1, T_enc, L*D] -> [T_enc, L, H, d_k] -> [L, H, d_k, T_enc]
        k = (
            self.k_proj_all(enc_out)
            .reshape(t_enc, self.n_layers, self.n_head, self.d_k)
            .permute(1, 2, 3, 0)
        )
        # [1, T_enc, L*D] -> [T_enc, L, H, d_k] -> [L, H, T_enc, d_k]
        v = (
            self.v_proj_all(enc_out)
            .reshape(t_enc, self.n_layers, self.n_head, self.d_k)
            .permute(1, 2, 0, 3)
        )
        return k, v


class DecoderLayerStepExport(nn.Module):
    """One autoregressive Decoder layer with static Self-KV cache + precomputed Cross-KV."""

    def __init__(self, orig_layer: nn.Module) -> None:
        super().__init__()
        self.n_head = int(orig_layer.self_attn.n_head)
        self.d_k = int(orig_layer.self_attn.d_k)
        self.d_model = int(orig_layer.self_attn.d_model)
        inv_sqrt_dk = 1.0 / math.sqrt(self.d_k)

        self.self_attn_norm = orig_layer.self_attn_norm
        # Pre-scale self_attn.w_qs by 1 / sqrt(d_k) to eliminate per-step scaling op
        self.sa_q = nn.Linear(self.d_model, self.d_model, bias=True)
        with torch.no_grad():
            self.sa_q.weight.copy_(orig_layer.self_attn.w_qs.weight.detach().float() * inv_sqrt_dk)
            self.sa_q.bias.copy_(orig_layer.self_attn.w_qs.bias.detach().float() * inv_sqrt_dk)
        self.sa_k = orig_layer.self_attn.w_ks
        self.sa_v = orig_layer.self_attn.w_vs
        self.sa_fc = orig_layer.self_attn.fc

        self.cross_attn_norm = orig_layer.cross_attn_norm
        # cross_k is already scaled by 1 / sqrt(d_k) in CrossKvExport
        self.ca_q = orig_layer.cross_attn.w_qs
        self.ca_fc = orig_layer.cross_attn.fc

        self.mlp_norm = orig_layer.mlp_norm
        self.mlp_w1 = orig_layer.mlp.w_1
        self.mlp_w2 = orig_layer.mlp.w_2

    def forward(
        self,
        x: torch.Tensor,
        self_mask: torch.Tensor,
        cross_mask: torch.Tensor,
        past_k: torch.Tensor,
        past_v: torch.Tensor,
        cross_k: torch.Tensor,
        cross_v: torch.Tensor,
    ) -> tuple[torch.Tensor, torch.Tensor, torch.Tensor]:
        # Self-Attention (1 token query attending to [past_k, new_k])
        xn = self.self_attn_norm(x)
        q = self.sa_q(xn).reshape(1, 1, self.n_head, self.d_k).transpose(1, 2)
        kn = self.sa_k(xn).reshape(1, 1, self.n_head, self.d_k).transpose(1, 2)
        vn = self.sa_v(xn).reshape(1, 1, self.n_head, self.d_k).transpose(1, 2)
        kf = torch.cat([past_k, kn], dim=2)  # [1, H, S+1, d_k]
        vf = torch.cat([past_v, vn], dim=2)  # [1, H, S+1, d_k]
        sa_scores = torch.matmul(q, kf.transpose(-2, -1)) + self_mask
        sa_attn = torch.softmax(sa_scores, dim=-1)
        sa_out = torch.matmul(sa_attn, vf).transpose(1, 2).reshape(1, 1, self.d_model)
        x = x + self.sa_fc(sa_out)

        # Cross-Attention (cross_k already [1, H, d_k, T_enc] and scaled by 1/sqrt(d_k))
        cq = self.ca_q(self.cross_attn_norm(x)).reshape(1, 1, self.n_head, self.d_k).transpose(1, 2)
        ca_scores = torch.matmul(cq, cross_k) + cross_mask
        ca_attn = torch.softmax(ca_scores, dim=-1)
        ca_out = torch.matmul(ca_attn, cross_v).transpose(1, 2).reshape(1, 1, self.d_model)
        x = x + self.ca_fc(ca_out)

        # Positionwise GELU FFN
        x = x + self.mlp_w2(F.gelu(self.mlp_w1(self.mlp_norm(x))))
        return x, kn, vn


class FusedDecoderExport(nn.Module):
    """All-layers fused static Transformer Decoder + LM Head + TPU ArgMax."""

    def __init__(self, orig_decoder: nn.Module, greedy_only: bool = False) -> None:
        super().__init__()
        self.greedy_only = greedy_only
        self.n_layers = int(orig_decoder.n_layers)
        vocab, d_model = orig_decoder.tgt_word_emb.weight.shape
        self.vocab_size = int(vocab)
        self.d_model = int(d_model)

        # Pre-multiply token embedding weight by sqrt(d_model)
        emb_w = orig_decoder.tgt_word_emb.weight.detach().float() * float(orig_decoder.scale)
        self.tgt_word_emb = nn.Embedding.from_pretrained(emb_w.clone(), freeze=True)

        self.layers = nn.ModuleList(
            [DecoderLayerStepExport(layer) for layer in orig_decoder.layer_stack]
        )
        self.layer_norm_out = orig_decoder.layer_norm_out
        self.lm_head = nn.Linear(self.d_model, self.vocab_size, bias=False)
        with torch.no_grad():
            self.lm_head.weight.copy_(orig_decoder.tgt_word_prj.weight.detach().float())

    def forward(
        self,
        token_id: torch.Tensor,
        dec_pos_emb: torch.Tensor,
        self_mask: torch.Tensor,
        cross_mask: torch.Tensor,
        past_k: torch.Tensor,
        past_v: torch.Tensor,
        cross_k: torch.Tensor,
        cross_v: torch.Tensor,
    ):
        # token_id: [1, 1] int32, dec_pos_emb: [1, 1, D]
        x = self.tgt_word_emb(token_id) + dec_pos_emb
        new_ks = []
        new_vs = []
        for i, layer in enumerate(self.layers):
            pk_i = past_k[i : i + 1]
            pv_i = past_v[i : i + 1]
            ck_i = cross_k[i : i + 1]
            cv_i = cross_v[i : i + 1]
            x, kn, vn = layer(x, self_mask, cross_mask, pk_i, pv_i, ck_i, cv_i)
            new_ks.append(kn)
            new_vs.append(vn)
        x = self.layer_norm_out(x)
        logits = self.lm_head(x.squeeze(1))  # [1, V]
        argmax_id = torch.argmax(logits, dim=-1, keepdim=True).to(torch.int32)
        new_k_all = torch.cat(new_ks, dim=0)  # [L_dec, H, 1, d_k]
        new_v_all = torch.cat(new_vs, dim=0)  # [L_dec, H, 1, d_k]
        if self.greedy_only:
            return argmax_id, new_k_all, new_v_all
        return argmax_id, logits, new_k_all, new_v_all


def _make_enc_pos_emb(t_enc: int, d_model: int) -> torch.Tensor:
    half = d_model // 2
    div_term = torch.exp(
        torch.arange(0, d_model, 2, dtype=torch.float64) * (-math.log(10000.0) / d_model)
    )
    pos = torch.arange(t_enc - 1, -t_enc, -1, dtype=torch.float64).unsqueeze(1)
    pe = torch.zeros(1, 2 * t_enc - 1, d_model, dtype=torch.float64)
    pe[0, :, 0::2] = torch.sin(pos * div_term)
    pe[0, :, 1::2] = torch.cos(pos * div_term)
    return pe.float()


def _make_dec_pos_emb(step: int, d_model: int) -> torch.Tensor:
    div_term = torch.exp(
        torch.arange(0, d_model, 2, dtype=torch.float64) * (-math.log(10000.0) / d_model)
    )
    pos = torch.tensor([[float(step)]], dtype=torch.float64)
    pe = torch.zeros(1, 1, d_model, dtype=torch.float64)
    pe[0, :, 0::2] = torch.sin(pos * div_term)
    pe[0, :, 1::2] = torch.cos(pos * div_term)
    return pe.float()


@torch.no_grad()
def verify_equivalence(
    orig_model: nn.Module,
    enc_segs: list[nn.Module],
    cross_kv_mod: nn.Module,
    dec_mod: nn.Module,
    t_enc: int,
    max_dec_len: int,
    sos_id: int,
) -> dict:
    """Verify FP32 numerical equivalence against official PyTorch FireRedAsrAed."""
    torch.manual_seed(1234)
    t_in = 4 * t_enc + 3
    valid_frames = max(16, t_in - 50)
    feat_raw = torch.randn(1, valid_frames, 80, dtype=torch.float32)
    lengths = torch.tensor([valid_frames], dtype=torch.long)

    # 1. Official PyTorch encoder
    ref_enc, ref_enc_lens, ref_enc_mask = orig_model.encoder(feat_raw, lengths, pad=True)
    ref_valid = int(ref_enc_lens[0].item())

    # 2. Exported static encoder
    feat_pad = torch.zeros(1, t_in, 80, dtype=torch.float32)
    feat_pad[:, :valid_frames, :] = feat_raw
    enc_valid_len = min(t_enc, (valid_frames + 3) // 4)
    assert enc_valid_len == ref_valid, f"enc_valid_len mismatch: {enc_valid_len} vs {ref_valid}"

    pos_emb = _make_enc_pos_emb(t_enc, orig_model.encoder.odim)
    pad_mask = torch.zeros(1, 1, t_enc, dtype=torch.float32)
    pad_mask[:, :, :enc_valid_len] = 1.0
    attn_bias = torch.full((1, 1, 1, t_enc), -10000.0, dtype=torch.float32)
    attn_bias[:, :, :, :enc_valid_len] = 0.0

    x = feat_pad
    for seg in enc_segs:
        x = seg(x, pos_emb, pad_mask, attn_bias)
    enc_diff = float((x[:, :ref_valid] - ref_enc[:, :ref_valid]).abs().max().item())
    print(f"[verify] Encoder valid_len={ref_valid}/{t_enc} max_diff={enc_diff:.3e}")
    assert enc_diff < 1e-4, f"Encoder max_diff too high: {enc_diff}"

    # 3. Step-by-step autoregressive decoder verification (steps 0..5)
    cross_k, cross_v = cross_kv_mod(x)
    n_dec = orig_model.decoder.n_layers
    n_head = orig_model.decoder.layer_stack[0].self_attn.n_head
    d_k = orig_model.decoder.layer_stack[0].self_attn.d_k
    past_k = torch.zeros(n_dec, n_head, max_dec_len, d_k, dtype=torch.float32)
    past_v = torch.zeros(n_dec, n_head, max_dec_len, d_k, dtype=torch.float32)

    ys = torch.tensor([[sos_id]], dtype=torch.long)
    caches = [None for _ in range(n_dec)]
    cur_tok = sos_id
    worst_logit_diff = 0.0

    for step in range(6):
        # Official decoder step
        tgt_mask = orig_model.decoder.ignored_target_position_is_0(ys, orig_model.decoder.pad_id)
        dec_in = (
            orig_model.decoder.tgt_word_emb(ys) * orig_model.decoder.scale
            + orig_model.decoder.positional_encoding(ys)
        )
        h = dec_in
        for li, layer in enumerate(orig_model.decoder.layer_stack):
            h = layer.forward(h, ref_enc, tgt_mask, ref_enc_mask, cache=caches[li])
            caches[li] = h
        ref_logits = orig_model.decoder.tgt_word_prj(orig_model.decoder.layer_norm_out(h)[:, -1])
        ref_tok = int(torch.argmax(ref_logits, dim=-1).item())

        # Exported decoder step
        self_mask = torch.full((1, 1, 1, max_dec_len + 1), -10000.0, dtype=torch.float32)
        if step > 0:
            self_mask[:, :, :, :step] = 0.0
        self_mask[:, :, :, max_dec_len] = 0.0
        dec_pe = _make_dec_pos_emb(step, orig_model.encoder.odim)
        tok_t = torch.tensor([[cur_tok]], dtype=torch.int32)
        out = dec_mod(tok_t, dec_pe, self_mask, attn_bias, past_k, past_v, cross_k, cross_v)
        if dec_mod.greedy_only:
            got_tok, nk, nv = int(out[0].item()), out[1], out[2]
            step_diff = 0.0
        else:
            got_tok, got_logits, nk, nv = int(out[0].item()), out[1], out[2], out[3]
            step_diff = float((got_logits - ref_logits).abs().max().item())
            worst_logit_diff = max(worst_logit_diff, step_diff)
        print(f"[verify] Decoder step={step}: ref_tok={ref_tok} got_tok={got_tok} logit_diff={step_diff:.3e}")
        assert got_tok == ref_tok, f"Token mismatch at step {step}: {got_tok} vs {ref_tok}"
        assert step_diff < 1e-4, f"Decoder logit diff too high at step {step}: {step_diff}"

        past_k[:, :, step : step + 1, :] = nk
        past_v[:, :, step : step + 1, :] = nv
        cur_tok = got_tok
        ys = torch.cat([ys, torch.tensor([[cur_tok]], dtype=torch.long)], dim=1)

    return {"enc_max_diff": enc_diff, "dec_max_logit_diff": worst_logit_diff}


@torch.no_grad()
def main() -> None:
    parser = argparse.ArgumentParser(description="Export FireRedASR2-AED to static multi-bucket ONNX")
    parser.add_argument("--model-dir", required=True, help="Directory with model.pth.tar")
    parser.add_argument("--firered-repo", default="", help="Path to FireRedASR2S repo root")
    parser.add_argument("--out-dir", required=True, help="Output directory for ONNX + export_meta.json")
    parser.add_argument("--buckets", default="128,256,512,768", help="Comma-separated T_enc bucket sizes")
    parser.add_argument("--max-dec-len", type=int, default=384, help="Static decoder KV capacity")
    parser.add_argument("--enc-splits", type=int, default=2, choices=[1, 2],
                        help="Split Conformer Encoder into 1 or 2 chained nets")
    parser.add_argument("--greedy-only", action="store_true", help="Omit logits output from decoder")
    parser.add_argument("--skip-verify", action="store_true", help="Skip FP32 equivalence check")
    args = parser.parse_args()

    _ensure_firered_importable(args.firered_repo or None)
    from fireredasr2s.fireredasr2.models.fireredasr_aed import FireRedAsrAed

    model_path = Path(args.model_dir) / "model.pth.tar"
    out_dir = Path(args.out_dir)
    out_dir.mkdir(parents=True, exist_ok=True)

    print(f"[export] Loading checkpoint {model_path} ...")
    pkg = torch.load(str(model_path), map_location="cpu", weights_only=False)
    margs = pkg["args"]
    print(f"[export] Checkpoint args: {margs}")

    orig_model = FireRedAsrAed.from_args(margs)
    orig_model.load_state_dict(pkg["model_state_dict"], strict=False)
    orig_model = orig_model.float().eval()
    d_model = int(margs.d_model)
    n_head = int(margs.n_head)
    d_k = d_model // n_head
    n_layers_enc = int(margs.n_layers_enc)
    n_layers_dec = int(margs.n_layers_dec)
    idim = int(margs.idim)
    odim = int(margs.odim)
    sos_id = int(margs.sos_id)
    eos_id = int(margs.eos_id)
    pad_id = int(margs.pad_id)

    buckets = [int(x.strip()) for x in args.buckets.split(",") if x.strip()]
    buckets.sort()

    # Build export modules
    enc_segs: list[tuple[str, nn.Module]] = []
    if args.enc_splits == 1:
        enc_segs.append(("encoder", EncoderSegmentExport(orig_model.encoder, 0, n_layers_enc, True).eval()))
    else:
        mid = n_layers_enc // 2
        enc_segs.append(("encoder_0", EncoderSegmentExport(orig_model.encoder, 0, mid, True).eval()))
        enc_segs.append(("encoder_1", EncoderSegmentExport(orig_model.encoder, mid, n_layers_enc, False).eval()))

    cross_kv_mod = CrossKvExport(orig_model.decoder).eval()
    dec_mod = FusedDecoderExport(orig_model.decoder, greedy_only=args.greedy_only).eval()

    verify_stats = {}
    if not args.skip_verify:
        verify_stats = verify_equivalence(
            orig_model,
            [m for _, m in enc_segs],
            cross_kv_mod,
            dec_mod,
            t_enc=buckets[0],
            max_dec_len=args.max_dec_len,
            sos_id=sos_id,
        )

    # Free original model reference before exporting large ONNX graphs
    del orig_model, pkg

    exported_files: list[dict] = []

    def _export(mod: nn.Module, inputs: tuple, path: Path, in_names: list[str], out_names: list[str]):
        print(f"[export] Writing {path.name} ...")
        torch.onnx.export(
            mod,
            inputs,
            str(path),
            opset_version=17,
            dynamo=False,
            do_constant_folding=True,
            input_names=in_names,
            output_names=out_names,
        )

    for stage_idx, t_enc in enumerate(buckets):
        t_in = 4 * t_enc + 3
        pos_len = 2 * t_enc - 1
        pos_emb = torch.zeros(1, pos_len, d_model, dtype=torch.float32)
        pad_mask = torch.ones(1, 1, t_enc, dtype=torch.float32)
        attn_bias = torch.zeros(1, 1, 1, t_enc, dtype=torch.float32)

        for seg_idx, (net_name, seg_mod) in enumerate(enc_segs):
            onnx_path = out_dir / f"{net_name}_t{t_enc}.onnx"
            if seg_idx == 0:
                inp0 = torch.zeros(1, t_in, idim, dtype=torch.float32)
                in_names = ["feat", "pos_emb", "pad_mask", "attn_bias"]
            else:
                inp0 = torch.zeros(1, t_enc, d_model, dtype=torch.float32)
                in_names = ["x", "pos_emb", "pad_mask", "attn_bias"]
            _export(seg_mod, (inp0, pos_emb, pad_mask, attn_bias), onnx_path, in_names, ["enc_out"])
            exported_files.append({"group": "encoder", "net": net_name, "stage": stage_idx,
                                   "t_enc": t_enc, "t_in": t_in, "onnx": onnx_path.name})

        # Cross-KV
        ckv_path = out_dir / f"cross_kv_t{t_enc}.onnx"
        enc_out_dummy = torch.zeros(1, t_enc, d_model, dtype=torch.float32)
        _export(cross_kv_mod, (enc_out_dummy,), ckv_path, ["enc_out"], ["cross_k", "cross_v"])
        exported_files.append({"group": "cross_kv", "net": "cross_kv", "stage": stage_idx,
                               "t_enc": t_enc, "t_in": t_in, "onnx": ckv_path.name})

        # Decoder
        dec_path = out_dir / f"decoder_t{t_enc}.onnx"
        dec_inputs = (
            torch.tensor([[sos_id]], dtype=torch.int32),
            torch.zeros(1, 1, d_model, dtype=torch.float32),
            torch.zeros(1, 1, 1, args.max_dec_len + 1, dtype=torch.float32),
            torch.zeros(1, 1, 1, t_enc, dtype=torch.float32),
            torch.zeros(n_layers_dec, n_head, args.max_dec_len, d_k, dtype=torch.float32),
            torch.zeros(n_layers_dec, n_head, args.max_dec_len, d_k, dtype=torch.float32),
            torch.zeros(n_layers_dec, n_head, d_k, t_enc, dtype=torch.float32),
            torch.zeros(n_layers_dec, n_head, t_enc, d_k, dtype=torch.float32),
        )
        dec_in_names = [
            "token_id", "dec_pos_emb", "self_mask", "cross_mask",
            "past_k", "past_v", "cross_k", "cross_v",
        ]
        dec_out_names = (
            ["argmax_id", "new_k", "new_v"]
            if args.greedy_only
            else ["argmax_id", "logits", "new_k", "new_v"]
        )
        _export(dec_mod, dec_inputs, dec_path, dec_in_names, dec_out_names)
        exported_files.append({"group": "decoder", "net": "decoder", "stage": stage_idx,
                               "t_enc": t_enc, "t_in": t_in, "onnx": dec_path.name})

    meta = {
        "model_family": "fireredasr2-aed",
        "idim": idim,
        "d_model": d_model,
        "n_head": n_head,
        "d_k": d_k,
        "n_layers_enc": n_layers_enc,
        "n_layers_dec": n_layers_dec,
        "vocab_size": odim,
        "sos_id": sos_id,
        "eos_id": eos_id,
        "pad_id": pad_id,
        "max_dec_len": args.max_dec_len,
        "enc_splits": args.enc_splits,
        "greedy_only": bool(args.greedy_only),
        "buckets_t_enc": buckets,
        "buckets_t_in": [4 * t + 3 for t in buckets],
        "verify": verify_stats,
        "graphs": exported_files,
    }
    (out_dir / "export_meta.json").write_text(
        json.dumps(meta, indent=2, ensure_ascii=False) + "\n", encoding="utf-8"
    )
    print(f"[export] Done! Wrote {len(exported_files)} ONNX graphs + export_meta.json to {out_dir}")


if __name__ == "__main__":
    main()
