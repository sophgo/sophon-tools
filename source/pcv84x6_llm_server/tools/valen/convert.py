"""Convert a Valen checkpoint for CV84X6 with a real attention mask input.

Why this script exists
----------------------
Valen-Decision-1.5 replaces the causal mask on its full-attention layers with a
block-bidirectional one (state prefix attends within itself, question blocks stay
separate). Qwen3_5Converter's dynamic path bakes a 256x256 causal weight into the
prefill graph (`mask_size=64`, no mask input), which cannot express that.

`LlmConverter.get_fattention_mask_op()` is the single decision point:

    if self.use_small_mask():   # == self.dynamic
        mask = weight(attention_mask.weight)   # baked-in causal
    else:
        mask = in2_op                          # real [1,1,L,L] input

So the port overrides exactly that method and keeps everything else stock:
dynamic stays on (the linear-attention ChunkGatedDeltaRuleOp has no static
codegen at all — verified: it is the only op in tpuc-opt with that restriction),
and full-attention blocks get a genuine additive mask input.

Verified on a synthetic 8-layer Qwen3.5 (tools/make_tiny_qwen35.py):
  dynamic + baked mask : inputs input_states, position_ids          mask_size=64
  dynamic + real mask  : inputs input_states, position_ids, mask     mask_size=0
  static  + real mask  : full-attn block OK, linear block FAILS (ChunkGatedDeltaRule)
"""

import argparse
import os
import sys


def build(tiny_or_model, out, seq, chip="bm1684x2", num_core=4, quant="bf16"):
    from tpu_mlir.python.llm.Qwen3_5Converter import Qwen3_5Converter
    from tpu_mlir.python.llm.ModelHandle import SafetensorsModelHandle
    from tpu_mlir.python.llm.transformers_compat import load_auto_config

    class MaskedQwen35(Qwen3_5Converter):
        """Stock converter, except the prefill mask stays a real graph input."""

        def use_small_mask(self):
            return False

    config = load_auto_config(tiny_or_model, trust_remote_code=True)
    loader = SafetensorsModelHandle(tiny_or_model)

    converter_args = argparse.Namespace(
        model_path=tiny_or_model, seq_length=seq, quantize=quant, chip=chip,
        num_core=num_core, num_device=1, batch=1, max_pixels=768 * 768,
        max_input_length=0, dynamic=True, debug=False, out_dir=out, only_mlir=False,
        lora_max_rank=0, q_group_size=64, symmetric=False, do_sample=False,
        use_history_kv=False, chunk_length=0, gen_test_input=False, rvti=False,
        embedding_disk=False, distribute_strategy="tp", dynamic_vit=False,
        input_length_list=None, again=False,
    )
    # The converter refuses to write under the source model directory.
    out = os.path.abspath(out)
    if out.startswith(os.path.abspath(tiny_or_model) + os.sep) or out == os.path.abspath(tiny_or_model):
        raise SystemExit(f"out_dir must be outside the model directory: {out}")
    os.makedirs(out, exist_ok=True)
    os.chdir(out)
    converter = MaskedQwen35(converter_args, config, loader=loader)
    print(f"dynamic={converter.dynamic} use_small_mask={converter.use_small_mask()}")
    converter.run()
    print("done; artifacts:")
    for name in sorted(os.listdir(os.path.join(out, "bmodel")) if os.path.isdir(os.path.join(out, "bmodel")) else []):
        print(" ", name)


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("model")
    parser.add_argument("out")
    parser.add_argument("--seq", type=int, default=512)
    parser.add_argument("--chip", default="bm1684x2")
    parser.add_argument("--num-core", type=int, default=4)
    parser.add_argument("--quant", default="bf16")
    a = parser.parse_args()
    build(a.model, a.out, a.seq, a.chip, a.num_core, a.quant)
