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

# 3) 官方参考：x86 FP32 的数字，和对拍用的编译计划
python3 run_reference.py ref.json            # 需要 transformers + torch
python3 dump_official_plan.py                # 落到 official_plans.json

# 4) 板端执行（两种入口）
python3 run_valen.py --bmodel <bmodel> --lib <libcv84x6_llm.so> \
    --plans official_plans.json --heads heads.npz --image scene.png --out board.json
python3 run_valen.py --bmodel <bmodel> --lib <libcv84x6_llm.so> \
    --request request.json --tokenizer <tokenizer dir> --heads heads.npz --out board.json

# 5) 对拍（概率绝对误差、choice 排序与选项、score 标度、bbox IoU、label 与顺序）
python3 compare.py ref.json board.json
```

`--plans` 回放官方编译器产出的行；`--request` 直接在板上编译公开请求
（`request.py`，与官方 `Compiler` 逐字节一致，见 `tests/test_valen_mask.py`）。

## 状态隔离回归

```bash
python3 order_probe.py --bmodel <bmodel> --lib <libcv84x6_llm.so> \
    --plans official_plans.json --heads heads.npz --image scene.png --out order.json
```

固定交错顺序（紧急度 → 单图判断题 → 原图多问 → 相同紧急度）跑两遍同一计划，
打印分数漂移。**应为 0**；非 0 说明会话状态在请求之间泄漏。

## 各文件

| 文件 | 作用 |
|---|---|
| `repack_for_tpumlir.py` | Valen 权重命名 → tpu-mlir 的 `QWEN3VL_INFO` 映射 |
| `convert.py` | 转换入口，覆写 `use_small_mask()` 让掩码成为真实图输入 |
| `valen_mask.py` | `bbox_blocks` 掩码：段号折叠 + `segment_mask`，自测见文件末尾 |
| `request.py` | 公开请求 → bmodel 的一行（token ids / 段号 / 读出位置） |
| `run_valen.py` | 板端执行器（引擎 + numpy 决策头） |
| `valen_heads.py` | Mixer / Grounding 头的 numpy 实现（与 torch 差 ≤1.5e-7） |
| `run_reference.py`、`corpus.py` | 官方 x86 FP32 参考 |
| `dump_official_plan.py` | 用官方 `Compiler` 导出对拍计划 |
| `compare.py` | 对拍，含阈值与字段说明 |
| `order_probe.py` | 交错请求的状态隔离回归 |
| `export_heads.py` | 导出决策头权重为 `.npz` |
| `make_scenes.py` | 生成带已知 bbox 的测试图 |

## 依赖

- 转换需 `tpu-mlir` 镜像（1.30.2-38）；
- `run_reference.py` / `dump_official_plan.py` 需 `transformers` + `torch`（x86，FP32）；
- 板端只需 numpy，图像请求另需 tokenizer（`--tokenizer`）与 PIL；
- `compare.py` 与 `valen_mask.py` 无额外依赖。
