# Valen-Decision-1.5-0.8B on CV84X6（MYS-3180）

Valen-Decision-1.5-0.8B 是**决策模型**，不是生成模型：一次前向直接给出 predicate 概率、
choice 分布、score 期望和 bbox 坐标，`output_tokens` 恒为 0。backbone 是 Qwen3.5-0.8B，
与本服务已移植的 `qwen3.5-4b/9b` 同一架构族（`qwen3_5_text`）。

本文记录三件在别处看不到的事：**为什么默认转换会产出数值错误的 bmodel**、
**掩码必须怎样构造**，以及**读出行必须全部走 prefill**。

| 项 | Valen 0.8B |
|---|---|
| 层 | 24（18 线性注意力 + 6 全注意力） |
| hidden / FFN | 1024 / 3584 |
| 全注意力 | 8 Q 头 / 2 KV 头，head_dim 256 |
| 视觉 | depth 12，hidden 768，patch 16，merge 2，out 1024 |
| 决策头 | Mixer 256×2 + Grounding 512（FP32） |
| bmodel | 1.6 GB，`_seq2048_bm1684x2_4core_dynamic` |

## 1. ★ 默认转换会静默丢掉 Valen 的掩码

官方 `block_attention.py` 把 6 个全注意力层的掩码从因果改成**分块双向**：
状态前缀内部双向且看不到题目区，题目区按块隔离。18 个线性注意力层仍因果。

`Qwen3_5Converter` 强制 `dynamic=True`，而 `LlmConverter.use_small_mask()` 返回
`self.dynamic`，于是 `get_fattention_mask_op()` 把一张 256×256 **因果掩码烤进权重**：

| 模式 | prefill 图输入 | `mask_size` |
|---|---|---|
| 默认 | `input_states`, `position_ids` | 64（烤死因果） |
| 覆写 `use_small_mask()`→False | 再加 `[1,1,L,L]` 真实 mask | **0** |

**bmodel 照样能跑，数值全错且不报错。** `tools/valen/convert.py` 只覆写这一处：

```python
class MaskedQwen35(Qwen3_5Converter):
    def use_small_mask(self):
        return False
```

为什么不用 static（看似更直接）：`ChunkGatedDeltaRuleOp` 是 `tpuc-opt` 里**唯一**
"No Support static global codegen" 的算子，而 24 层里 18 层是它。**保留 dynamic 才是唯一
能同时满足"线性注意力可编"和"真实掩码"的方案** —— 两者不冲突，只看 `use_small_mask()`。

## 2. 掩码必须按 `bbox_blocks` 折叠段号

`forward_kwargs(mask="bbox_blocks")` 在 `segment_mask` **之前**先改写段号：
所有 **非 bbox 的题段**折叠成段 1（共用一个块），每道 bbox 题保留自己的段号并隔离。
`tools/valen/valen_mask.py` 照此实现：

```python
segs = collapse_bbox_blocks(segments, bbox_segments)   # 先折叠
visible = segment_mask(segs, prefix)                   # 再算可见性
```

漏掉折叠（按"每题各自一块"算）会让多问用例整体错位：`mixed_intents` 在 192×192 的
graph head 上有 **16,004** 个位置与官方不同。

`tools/valen/valen_mask.py` 的自测覆盖折叠规则、前缀双向、题间隔离；
对 5 个用例与官方 `forward_kwargs → segment_mask` **逐位一致（差异 0）**。

## 3. ★ 读出行必须全部落在 prefill 图内

dynamic prefill 只跑 **64 对齐的头部**（`llm_engine.cpp`: `L = cur / 64 * 64`），剩余行
逐行走 **decode 图回放**。decode 图按 KV 槽逐 token 因果推进：第 i 行只能看到
`[0, i]` 的 KV。

而 Valen 的块内是**双向**的 —— 读出行必须能看到**同块内排在它后面的 token**，
那些 KV 在回放路径上还没写。结果：所有读出行（本模型每个用例的读出行都在尾部）
走回放时会拿到不完整上下文。

`tools/valen/run_valen.py` 因此把 prompt 补齐到 64 的倍数，**让所有读出行留在 prefill 图内**：

```python
pad = (-len(ids)) % 64
ids += [IMAGE_PAD] * pad          # 读出行之后的位置，语义上无影响
segments += [COMMON] * pad        # 归入公共胶水块
```

效果（同一引擎，交错请求）：

| | 修复前 | 修复后 |
|---|---|---|
| `urgency_score` 交错后漂移 | 2.52405 → 2.62796 | **0.000000** |
| `urgency_score` vs FP32 2.71925 | 2.52405（差 0.195） | **2.72322（差 0.004）** |
| 最高档概率差 | 0.09061 | **0.0050** |

## 4. 图像由请求媒体决定，不由题目类型决定

`has_mug` 这种**只问 predicate 的图片请求**，prompt 里仍有 576 个图像占位 token。
早期原型按"问项是否带 bbox 读出行"决定是否编码图像，于是这种请求 `images=0`，
占位行拿到的是 embedding 的 pad 向量，输出 0.0317（官方 0.9135）。

现在按**请求是否带媒体**决定（`plan["has_image"]`）：

```python
needs_image = bool(entry.get("has_image"))
```

## 5. 引擎侧的三处修复

这三处不是 Valen 专属，是引擎在"非因果掩码"下暴露出来的缺陷；默认因果路径行为不变
（新增逻辑全部由 `mask_override_*` 开关控制）。

| # | 缺陷 | 影响 |
|---|---|---|
| 1 | `s2d` 失败不写 `last_error` | 上传失败只报 "unknown error"，无从定位 |
| 2 | ViT 输入直接从调用方大缓冲区上传 | 本板驱动拒绝（`user buffer is not accessible`）；改 C++ 暂存 |
| 3 | fresh prefill 跳过清零 FA KV、`unpark` 只恢复自己的 `[0,history)`、decode 尾部用固定因果掩码 | 自定义掩码会让前缀看到陈旧 KV 槽 → 跨请求漂移；因果掩码把这三处都掩盖住了 |

`Session::set_prefill_visibility()` 是一次性覆盖 prefill 掩码的入口；
配合 `prefill_visible_rows` 让回放行也拿到同一结构。

## 6. 决策头在 CPU

Mixer / Grounding 是普通 MLP/GELU/Softplus，几 k FLOP × 几十行，放 NPU 得不偿失。
`tools/valen/valen_heads.py` 是 numpy 实现，与 checkpoint 自带 torch 头对比
**max abs diff ≤ 1.5e-7**（Mixer 9.5e-8、Grounding logits 1.5e-7、boxes 1.0e-7）。

## 6.5 对拍基准：官方 FP32 ONNX 与原生 PyTorch 两条路径

官方同时发布原生权重（PyTorch）和 ONNX 导出，两者都是"官方实现"，
所以板上对拍必须先说清基准是哪一条：

| 参考 | 跑法 | 与板端的关系 |
|---|---|---|
| 原生 PyTorch FP32 | checkpoint 自带 `modeling_valen.py::predict`，CPU | 历史对拍基准 |
| 官方 FP32 ONNX | `valen_onnx.json` 的 `fp32` 变体，ORT `CPUExecutionProvider` | 与板上 bmodel 同源（bmodel 也由同一份导出/权重转来） |

`tools/valen/run_onnx_reference.py` 用官方 `valen-sdk[onnx]==0.5.1` 跑第二条，
**不重写请求编译、掩码、视觉前处理或响应公式**——那些重写一遍就等于拿板上结果
和第三份实现比。`reference_delta.py` 逐项列出两条官方路径之间的差，
这个差是移植无法做得更好的下限：板端误差小于它，说明板端与参考的差异已经落在
官方两条实现自身的分歧之内。

`valen_sdk` 的 fp32 变体在 `valen_onnx.json` 里声明 `minimum_onnxruntime: 1.31.0`，
低于此版本的 ORT 会在加载前被 SDK 拒绝；`decision` 图实际用到 6 个
`com.microsoft` 算子，所以 ORT 版本是复跑的一部分，必须记录（见参考 JSON 的
`runtime` 段）。

两条参考都**按请求本身解析媒体**：请求点名的图片找不到时以非零退出并列出用例与路径，
不会退回默认图。否则算出的参考对应的是另一张图，板端永远对不上——而"只问 predicate
的图片请求"拿不到分数，本来就是图片没被送进引擎造成的。

## 7. 复跑

```bash
# 1) 权重按 tpu-mlir 的命名重打包（backbone.* -> model.*，丢弃 CPU 侧头）
python3 tools/valen/repack_for_tpumlir.py <ckpt>/model.safetensors <model>
# 2) 转换
python3 tools/valen/convert.py <model> <out> --seq 2048
# 3) 官方参考计划（x86，需 transformers + torch）
python3 tools/valen/run_reference.py ref.json
python3 tools/valen/run_onnx_reference.py --model <onnx-fp32> --out onnx.json \
    --cases requests.json --verify-sha256
python3 tools/valen/dump_official_plan.py
# 4) 板上执行
python3 tools/valen/run_valen.py --bmodel <bmodel> --lib <libcv84x6_llm.so> \
    --plans official_plans.json --heads heads.npz --image scene.png --out board.json
# 5) 对拍
python3 tools/valen/compare.py ref.json board.json
```

`tools/valen/order_probe.py` 是状态隔离回归：固定交错顺序跑两遍同一计划，
打印分数漂移（应为 0）。

## 8. 版本

- tpu-mlir `1.30.2-38`（镜像内有 `num_split_fused_moe=2` 的手工改动，Valen 是稠密模型不受影响；
  沿用 `docs/qwen35-small.md` 的做法，转换前应比对 `.orig`）
- libsophon 0.4.15，芯片 bm1684x2，4 core
