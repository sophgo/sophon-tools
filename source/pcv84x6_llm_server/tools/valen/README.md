# Valen-Decision on CV84X6

执行器、转换适配与对拍工具。设计说明见 [`docs/valen-decision.md`](../../docs/valen-decision.md)。

Valen 是**决策模型**：一次前向直接给出 predicate 概率、choice 分布、score 期望和 bbox，
`output_tokens` 恒为 0。backbone 是 Qwen3.5-0.8B。

## 流程

```bash
# 1) 权重按 tpu-mlir 的命名重打包（backbone.* -> model.*，丢弃 CPU 侧的决策头）
python3 repack_for_tpumlir.py <ckpt>/model.safetensors <model>

# 2) 转换（唯一改动是 use_small_mask()，理由见 docs §1）
python3 convert.py <model> <out> --seq 2048

# 3) 官方参考：两条官方路径的数字，和对拍用的编译计划
python3 run_reference.py ref.json            # 原生 PyTorch FP32（需 transformers + torch）
python3 run_onnx_reference.py --model <onnx-fp32> --out onnx.json \
    --cases requests.json --verify-sha256     # 官方 FP32 ONNX（CPUExecutionProvider）
python3 dump_official_plan.py                # 落到 official_plans.json

# 4) 板端执行（两种入口）
python3 run_valen.py --bmodel <bmodel> --lib ../../build/inputs/lib/libcv84x6_llm.so \
    --plans official_plans.json --heads heads.npz --image scene.png --out board.json
python3 run_valen.py --bmodel <bmodel> --lib ../../build/inputs/lib/libcv84x6_llm.so \
    --request request.json --tokenizer <tokenizer dir> --heads heads.npz \
    --media-root <dir with the images> --out board.json

# 5) 对拍（概率绝对误差、choice 排序与选项、score 标度、bbox IoU、label 与顺序）
python3 check_reference.py onnx.json --requests requests.json   # 先确认参考本身完整
python3 compare.py onnx.json board.json                          # 再判板端是否在门槛内
python3 reference_delta.py ref.json onnx.json --fail-over        # 两条官方路径之间的差（噪声底）
```

两条参考工具的 `--cases` 都接受卡上那份 `requests.json`；给出的图片找不到时直接失败
（退出码 2）并列出用例与路径，不会退回默认图。

`--plans` 回放官方编译器产出的行；`--request` 直接在板上编译公开请求
（`request.py`，与官方 `Compiler` 逐字节一致，见 `tests/test_valen_mask.py`）。

**两种入口的差别**：`--request` 按**每条请求自己的图**预处理（占位数量、merged 网格、
bbox 网格都随图走），一份 JSON 里可以有多张不同的图；`--plans` 回放已编译的行，
没有媒体路径，才用全局 `--image` 兜底。不支持的媒体（视频、远程 URL、文件缺失）
只让那一条请求报错，同批其余请求照常出结果。

板端编译请求需要 `tokenizers`：本机没装时用服务自带的
`PYTHONPATH=/opt/sophgo/cv84x6_llm_server/vendor`。

## 两条官方参考

| 文件 | 路径 | 用途 |
|---|---|---|
| `run_reference.py` | checkpoint 自带 `modeling_valen.py`，FP32 CPU | 原生实现，历史上板端对拍用的就是它 |
| `run_onnx_reference.py` | 官方 ONNX 导出，ORT `CPUExecutionProvider` FP32 | 卡上指定的对拍基准；与板上 bmodel 同源（都从官方导出而来） |

两条都是官方路径，**它们之间的差就是移植无法做得更好的下限**。
`reference_delta.py` 逐项列出这个差，`compare.py` 只负责判板端是否过门槛——
两者分开，避免"参考差 0.03、板端差 0.04"这类情况被混成一句话。

`run_onnx_reference.py` 用官方 `valen-sdk[onnx]` 跑，不重写请求编译、掩码、视觉前处理
或响应公式：那些都是官方实现，重写一遍就变成"板端 vs 第三份实现"了。

| 项 | 值 |
|---|---|
| SDK | `valen-sdk[onnx]==0.5.1` |
| ONNX Runtime | `1.31.0`（`valen_onnx.json` 的 fp32 变体要求 ≥1.31） |
| 图 | `embedding` / `vision` / `decision` / `grounding`，opset 22，6 个 com.microsoft 算子 |
| provider | 仅 `CPUExecutionProvider` |
| 资产 | 15 个文件，`--verify-sha256` 逐个比对 `valen_onnx.json` 的 SHA256 |

`decision` 图带 18×`CausalConvWithState` / `GatedRMSNorm` / `LinearAttention` /
`LinearAttentionGate`、12×`MRotaryEmbedding`、48×`SkipSimplifiedLayerNormalization`，
以及 `block_mask` 与 `role_spans` 两个真实输入——即 Valen 的分块双向掩码在官方
ONNX 里也是显式输入，不存在"转换时才丢"的问题。这与 bmodel 侧必须覆写
`use_small_mask()` 是同一件事的两端。

## 状态隔离回归

```bash
python3 order_probe.py --bmodel <bmodel> --lib <libcv84x6_llm.so> \
    --plans official_plans.json --heads heads.npz --out order.json \
    --order urgency_score scene_predicate_only scene_box_and_checks urgency_score \
    --images "" scene.png scene.png ""
```

固定交错顺序（紧急度 → 单图判断题 → 原图多问 → 相同紧急度）跑两遍同一计划，
`--images` 与 `--order` 一一对应（不需要图的写 `""`），每条用例用自己的图。
打印分数漂移。**应为 0**；非 0 说明会话状态在请求之间泄漏。

## 各文件

| 文件 | 作用 |
|---|---|
| `repack_for_tpumlir.py` | Valen 权重命名 → tpu-mlir 的 `QWEN3VL_INFO` 映射 |
| `convert.py` | 转换入口，覆写 `use_small_mask()` 让掩码成为真实图输入 |
| `valen_mask.py` | `bbox_blocks` 掩码：段号折叠 + `segment_mask`，自测见文件末尾 |
| `request.py` | 公开请求 → bmodel 的一行（token ids / 段号 / 角色 span / 图像网格） |
| `run_valen.py` | 板端执行器（引擎 + numpy 决策头），提交 `bbox_blocks` 掩码与补齐后的 M-RoPE |
| `valen_heads.py` | Mixer / Grounding 头的 numpy 实现（与 torch 差 ≤1.5e-7） |
| `run_reference.py`、`corpus.py` | 官方原生 PyTorch FP32 参考（checkpoint 自带 `predict()`） |
| `run_onnx_reference.py` | 官方 FP32 ONNX 参考（`valen-sdk[onnx]` + ORT `CPUExecutionProvider`） |
| `dump_official_plan.py` | 用官方 `Compiler` 导出对拍计划 |
| `check_reference.py` | 参考/板端结果文件的完整性检查（缺失用例、缺失字段、非有限数、顺序与标签、分布和、bbox 几何） |
| `compare.py` | 对拍，含阈值与字段说明 |
| `reference_delta.py` | 两条官方参考之间逐项差值（移植的噪声底） |
| `order_probe.py` | 交错请求的状态隔离回归 |
| `export_heads.py` | 导出决策头权重为 `.npz` |
| `make_scenes.py` | 生成带已知 bbox 的测试图 |

## 测试

```bash
VALEN_TOKENIZER_DIR=<tokenizer dir> python3 -m pytest tests/test_valen_mask.py \
    tests/test_valen_executor_mask.py tests/test_valen_media.py
```

- `test_valen_mask.py`：`bbox_blocks` 折叠与 `segment_mask`；请求编译结果与官方
  `Compiler` 的行逐字节一致（含角色 span、图像位置）。
- `test_valen_executor_mask.py`：按**执行器真正提交的补齐形状**与官方掩码逐位比对，
  以及补齐行、前缀隔离、bbox 段号。
- `test_valen_media.py`：每条请求用自己的图（占位数量、bbox 网格、多图索引）、
  以及不支持媒体时的明确报错。

## 依赖

- 转换需 `tpu-mlir` 镜像（1.30.2-38）；
- `run_reference.py` / `dump_official_plan.py` 需 `transformers` + `torch`（x86，FP32）；
- `run_onnx_reference.py` 需 `valen-sdk[onnx]==0.5.1` + `onnxruntime==1.31.0`，不需要 torch；
- 板端只需 numpy，图像请求另需 tokenizer（`--tokenizer`）与 PIL；
- `compare.py`、`check_reference.py`、`reference_delta.py` 与 `valen_mask.py` 无额外依赖。

## 检查器自证

`check_reference.py` 是交付门槛的一部分，所以它必须能证明自己会拒：

```bash
python3 check_reference.py --self-test --requests requests.json
```

它伪造一份应通过的文件，再逐项破坏（缺用例、缺字段、值为 null、候选概率为 null、
NaN、Inf、未声明选项、打乱标签顺序、分布和不为 1、bbox 反向、概率越界、空文档），
断言每种破坏都被报出。

**"缺失"与"值为 null"分开报**：`answers.get(field)` 会把两者都变成 `None`，
于是 null 字段跳过全部检查、文件读作完整。现在缺失报 `missing_field`、
null 报 `null_value`，`compare.py` 同理区分 `missing_answer` 与 `null_answer`。

`tests/test_valen_reference_tools.py` 把同一批破坏固化成 pytest 用例，并额外覆盖：

- `compare.py` 的 NaN/Inf 判负（`nan > tol` 恒为 False，不显式判就会误判通过）；
- `confidence` 这类必需数值字段的存在性与有限性（值本身不设阈值，保持原规则）；
- `reference_delta.py --fail-over` 对 predicate / score / 候选概率的判负与非有限值；
- 媒体解析：请求点名而找不到的图片报出用例与路径并以非零退出，**不会**替换成默认图。

## 媒体解析

两张不同的图、以及缺图，都必须按请求本身处理：

- 相对路径先按图片所在目录解析，再按当前目录；
- 绝对路径照用；
- **找不到就失败**（`run_onnx_reference.py` 退出码 2，`run_reference.py` 退出码 2），
  输出里写明用例名与尝试过的路径。

不做替换的理由很直接：替换后算出的参考对应的是另一张图，板端永远对不上；
而"只问 predicate 的图片请求拿到 0 分"这个现场问题，正是图片根本没被送进去造成的。
