# CV84X6 全系 23 款模型上游权重源与编译 / 升级指南

本文档记录 `cv84x6-llm-server` 官方目录全部 **23 款**静态融合模型的上游权重来源、量化说明以及基于 `zzttzzmyswy/tpu-mlir@master`（`tpu-mlir:1.30.2-38` 非 root 容器）的可复现编译与无损升级命令。

- **零精度妥协原则**：全部 15 款轻量/专用模型（含 5 款 CLIP / Chinese-CLIP / SigLIP 2 双塔模型）保持上游原生 `BF16` / `F16` 零量化；全部 6 款拥有官方/权威 INT4 上游的对话模型（`Qwen3.6`、`Huihui-Qwen3.6`、`MiniCPM-V-4.7`、`RedHatAI/Qwen3.8-27B`、`Qwen3.5-9B/4B`）均为零二次量化直通解包并完整保留上游原生 `BF16` 层；仅 `Qwen4-35B-A3B` 与 `Huihui-Qwen4-35B-A3B` 因上游未发布官方 INT4 且原生 `BF16` 主干 + `ple_bf16`（`38.15 GiB`）超出单板硬件物理容量，保留主干 `W4BF16` 与外置 `ple_w4.bin`（`9.83 GiB`），其余头尾与 `Tier-2 BF16 QSA` 均维持原生 `BF16`。
- **多核宽与物理绑核**：所有 23 款模型均支持 `--num_core 1 | 2 | 4` 参数化静态编译，加载期通过服务参数 `--core-list` / `CV84X6_CORE_LIST` 或 `POST /api/models/{model_id}/load` 请求体 `{"core_list":[2,3]}` 绑定物理 NPU 核心区间，实现 `CV + VLM` 同板零干扰共存（详见 [`cv84x6-cores.md`](cv84x6-cores.md)）。

## 一、23 款模型上游权重源、量化说明与四核静态图规格

下表按四核生产构建汇总：**网络数**为 BModel 中 `Net` 数量，**档位数**为全部 `Net` 的 `Parameter` 总数（`PP-OCRv6 medium` 一行汇总 4 个 BModel 文件；两款 `Qwen4` 沿用基卷 29 个单核视觉档位）。

| 序号 | 模型 ID | 上游权重源 | 相对权重源是否额外量化 | 静态图规格（4 核） |
|---:|---|---|---|---|
| 1 | `qwen4-35b-a3b-128k` | `Qwen/Qwen4-35B-A3B`（官方原版 BF16，无官方 INT4） | **是（硬件容量必选）**：35B 主干在线对称量化为 `W4BF16`，外置 PLE 量化为 `ple_w4.bin`（`9.83 GiB`）；`lm_head`、`embed_bf16.bin` 与 Tier-2 QSA 保持原生 BF16 | 257 网 / 1,246 档（`B=1..8` + QSA + CPU W4 PLE） |
| 2 | `huihui-qwen4-35b-a3b-128k` | `huihui-ai/Huihui-Qwen4-35B-A3B-abliterated`（原版 BF16，无主流 W4A16） | **是（硬件容量必选）**：同 `qwen4-35b-a3b-128k` | 257 网 / 1,246 档（`B=1..8` + QSA + CPU W4 PLE） |
| 3 | `qwen3.6-35b-a3b-128k` | `Intel/Qwen3.6-35B-A3B-int4-AutoRound`（Intel 官方认证对称 INT4-g128） | **否（零二次量化）**：直通解包上游 INT4-g128，保留原生 BF16 `lm_head`、`embed_bf16.bin`、门控路由与 6 档静态 4 核 BF16 ViT | 540 网 / 1,543 档（`B=1..8` 分段解码 + 6 档 ViT） |
| 4 | `huihui-qwen3.6-35b-a3b-128k-r10` | `YuYu1015/Huihui-Qwen3.6-35B-A3B-abliterated-int4-AutoRound`（基于 `huihui-ai` 原版 AutoRound INT4-g128） | **否（零二次量化）**：同 `qwen3.6-35b-a3b-128k` | 540 网 / 1,543 档（`B=1..8` 分段解码 + 6 档 ViT） |
| 5 | `minicpm-v-4.7-35b-a3b` | `openbmb/MiniCPM-V-4.7-35B-A3B-AWQ`（原厂 OpenBMB 官方 AWQ） | **否（零二次量化）**：直通解包路由专家 INT4；全部 40 层 14 类非路由线性层（`self_attn.*`、`linear_attn.*`、`mlp.shared_expert.*` 等）、`lm_head`、`embed_bf16.bin` 与 SigLIP 16×/4× ViT 全按上游保留原生 BF16 | 334 网 / 1,312 档（`B=1..8` + SigLIP 16×/4×） |
| 6 | `qwen3.8-27b-128k` | `RedHatAI/Qwen3.8-27B-INT4`（Red Hat AI 官方认证 `compressed-tensors` 对称 INT4-g128） | **否（零二次量化）**：直通解包主干对称 INT4-g128；全部 48 层 `in_proj_a/b`、`lm_head`、`embed_bf16.bin`、6 档静态 ViT 与整层无损 MTP-1 全按上游保留原生 BF16 | 292 网 / 1,493 档（`B=1..8` + 无损 MTP-1 + 6 档 ViT） |
| 7 | `qwen3.5-9b-128k` | `Intel/Qwen3.5-9B-int4-AutoRound`（Intel 官方认证对称 INT4-g128） | **否（零二次量化）**：直通解包上游 INT4-g128，保留原生 BF16 头尾与 6 档静态 4 核 BF16 ViT | 190 网 / 915 档（`B=1..8` + 6 档 ViT） |
| 8 | `qwen3.5-4b-128k` | `Intel/Qwen3.5-4B-int4-AutoRound`（Intel 官方认证对称 INT4-g128） | **否（零二次量化）**：同 `qwen3.5-9b-128k` | 190 网 / 915 档（`B=1..8` + 6 档 ViT） |
| 9 | `qwen3-embedding-0.6b` | `Qwen/Qwen3-Embedding-0.6B`（官方原版 BF16） | **否（全网原生 BF16）** | 13 网 / 53 档（`seq32–2048` + 批处理桶） |
| 10 | `wemm-embedding-omni-0.9b` | `tencent/WeMM-Embedding-Omni-0.9B`（腾讯官方原版） | **否（全网原生 F16）** | 7 网 / 41 档（4 核 PPL GDN + 图文多桶 `seq2048`） |
| 11 | `wemm-embedding-omni-3b` | `tencent/WeMM-Embedding-Omni-3B`（腾讯官方原版） | **否（全网原生 BF16）** | 7 网 / 41 档（4 核 PPL GDN + 图文多桶 `seq2048`） |
| 12 | `qwen3-reranker-0.6b` | `Qwen/Qwen3-Reranker-0.6B`（官方原版 BF16） | **否（全网原生 BF16）** | 12 网 / 48 档（裁切 2 行 `yes/no` 头，`seq4096`） |
| 13 | `qwen3-asr-0.6b` | `Qwen/Qwen3-ASR-0.6B`（官方原版 BF16） | **否（全网原生 BF16）** | 24 网 / 88 档（5/10/20/30/38s 五桶） |
| 14 | `qwen3-asr-1.7b` | `Qwen/Qwen3-ASR-1.7B`（官方原版 BF16） | **否（全网原生 BF16）** | 24 网 / 88 档（5/10/20/30/38s 五桶） |
| 15 | `fireredasr2-aed` | `FireRedTeam/FireRedASR2-AED`（官方原版） | **否（全网原生 BF16）** | 4 网 / 16 档（5/10/20/30s 四桶，编码/交叉 KV/解码全 BF16） |
| 16 | `ppocrv6-medium` | `PaddlePaddle/PP-OCRv6`（det/rec）+ `PaddlePaddle/PP-DocLayoutV4`（飞桨官方原版） | **否（det/rec 原生 F16，版面原生 BF16）** | 4 个 BModel / 15 档（det 736 + 12 档批处理 rec + DocLayoutV4） |
| 17 | `paddleocr-vl-1.8` | `PaddlePaddle/PaddleOCR-VL-1.8`（飞桨官方原版 BF16） | **否（全网原生 BF16）** | 21 网 / 105 档（视觉 448/560/784 + `seq2048`） |
| 18 | `valen-decision-1.5-0.8b` | `Valen-Team/Valen-Decision-1.5-0.8B`（官方原版 BF16/FP16） | **否（全网原生 BF16 骨干 + 无损 FP16→BF16 视觉）** | 8 网 / 42 档（4 核 PPL GDN + `seq2048` + 外置 `heads.npz`） |
| 19 | `siglip2-base-patch16-224` | `google/siglip2-base-patch16-224`（Google 官方 Apache-2.0，rev `75de2d55ec2d`） | **否（全网原生 BF16，视觉 `LayerNorm` F32，外置 `EMBF v1` 词表）** | 2 网 / 6 档（`vision_encoder` + `text_encoder`，`b=1/4/8` 权重共享） |
| 20 | `siglip2-so400m-patch14-384` | `google/siglip2-so400m-patch14-384`（Google 官方 Apache-2.0，rev `e8e487298228`） | **否（全网原生 BF16，视觉 `LayerNorm` F32，外置 `EMBF v1` 词表）** | 2 网 / 6 档（`vision_encoder` + `text_encoder`，`b=1/4/8` 权重共享） |
| 21 | `chinese-clip-vit-base-patch16` | `OFA-Sys/chinese-clip-vit-base-patch16`（阿里达摩院官方 Apache-2.0，rev `36e679e65c2a`） | **否（全网原生 BF16，外置 `EMBF v1` 词表）** | 2 网 / 6 档（`vision_encoder` + `text_encoder`，`b=1/4/8` 权重共享） |
| 22 | `clip-vit-large-patch14` | `openai/clip-vit-large-patch14`（OpenAI 官方 MIT，rev `32bd64288804`） | **否（全网原生 BF16，外置 `EMBF v1` 词表）** | 2 网 / 6 档（`vision_encoder` + `text_encoder`，`b=1/4/8` 权重共享） |
| 23 | `clip-vit-base-patch32` | `openai/clip-vit-base-patch32`（OpenAI 官方 MIT，rev `3d74acf9a28c`） | **否（全网原生 BF16，外置 `EMBF v1` 词表）** | 2 网 / 6 档（`vision_encoder` + `text_encoder`，`b=1/4/8` 权重共享） |

## 二、编译容器与环境变量

使用非 root 的 `tpu-mlir:1.30.2-38` 容器（`v1.30.2-20260831`），搭配 `zzttzzmyswy/tpu-mlir@master` 与 `zzttzzmyswy/cv84x6-llm-server@main`。PPL JIT 编译需要可执行的临时目录，启动容器时挂载 `--tmpfs /tmp:rw,exec,mode=1777,size=8g`；工作目录与输出目录**务必放在 NVMe SSD 或 `/tmp` 内存盘**，避免机械硬盘 I/O 阻塞。不同核宽与不同量化版本的中间目录请独立隔离，不要复用。

```bash
export TPUC_ROOT=/usr/local/lib/python3.10/dist-packages/tpu_mlir
export PYTHONPATH="/job/tpu-mlir/python:/job/tpu-mlir/python/llm:$TPUC_ROOT/python:$PYTHONPATH"
export LD_LIBRARY_PATH="$TPUC_ROOT/lib:$LD_LIBRARY_PATH"
export HOME=/tmp OMP_NUM_THREADS=1 OPENBLAS_NUM_THREADS=1 MKL_NUM_THREADS=1
# 手动调用 tpuc-opt 或预加载内核时显式指定 PPL 路径：
export PPL_PROJECT_ROOT="$TPUC_ROOT/cross_toolchains/ppl_compile"
export PPL_RUNTIME_PATH="$PPL_PROJECT_ROOT/deps"
```

## 三、对话与多模态融合模型（8 款，128K 上下文 + `B=1..8`）

所有 8 款对话成品容量均为 `131072`，预填充静态档覆盖 `4 / 16 / 64 / 256 / 512 / 1024 / 2048`，升级后覆盖单路与 `2–8` 路连续合批解码。输出目录在运行前必须尚不存在。

### 1. `qwen3.5-4b-128k`（含 `1 / 2 / 4-core` 全流程示例）

```bash
# 4 核完整流程：基卷 -> 连续合批扩展 -> 无损全栈升级
python3 -u -m llm.Qwen3_5Fused4Core --model_path /hf/Qwen3.5-4B-int4-AutoRound --out_dir /scratch/base4 \
  --num_core 4 -j 4 --model_name qwen3.5-4b-int4_w4bf16_seq131072_cv84x6_4core_fused4.bmodel

python3 -u -m llm.Qwen3_5Fused4Core --model_path /hf/Qwen3.5-4B-int4-AutoRound --out_dir /scratch/extend4 \
  --num_core 4 -j 3 --extend_decode /scratch/base4/qwen3.5-4b-int4_w4bf16_seq131072_cv84x6_4core_fused4.bmodel \
  --shift_build /scratch/base4

python3 -u -m llm.Qwen3_5Upgrade --checkpoint /hf/Qwen3.5-4B-int4-AutoRound --base /scratch/extend4 \
  --output /job/deliverables/qwen3.5-4b-128k --scratch /scratch/run-q35-4b --num_core 4
```

**编译 `1-core` 或 `2-core` 卷（CV + VLM 物理隔离部署）**：将 `n` 设为 `1` 或 `2`，各核宽使用独立工作目录：

```bash
n=2  # 设为 1 或 2
name="qwen3.5-4b-int4_w4bf16_seq131072_cv84x6_${n}core_fused4.bmodel"
python3 -u -m llm.Qwen3_5Fused4Core --model_path /hf/Qwen3.5-4B-int4-AutoRound --out_dir "/scratch/base$n" \
  --num_core "$n" -j 4 --model_name "$name"
python3 -u -m llm.Qwen3_5Fused4Core --model_path /hf/Qwen3.5-4B-int4-AutoRound --out_dir "/scratch/extend$n" \
  --num_core "$n" -j 3 --extend_decode "/scratch/base$n/$name" --shift_build "/scratch/base$n"
python3 -u -m llm.Qwen3_5Upgrade --checkpoint /hf/Qwen3.5-4B-int4-AutoRound --base "/scratch/extend$n" \
  --output "/job/deliverables/q35c$n" --scratch "/scratch/upgrade$n" --num_core "$n"
```

### 2. `qwen3.5-9b-128k`

```bash
python3 -u -m llm.Qwen3_5Upgrade --checkpoint /hf/Qwen3.5-9B-int4-AutoRound \
  --base /data/base/qwen3.5-9b-128k --output /job/deliverables/qwen3.5-9b-128k \
  --scratch /scratch/run-q35-9b --num_core 4
```

### 3. `qwen3.6-35b-a3b-128k`

```bash
python3 -u -m llm.Qwen3_6MoeUpgrade --checkpoint /hf/Qwen3.6-35B-A3B-int4-AutoRound \
  --base /data/base/qwen3.6-35b-a3b-128k --output /job/deliverables/qwen3.6-35b-a3b-128k \
  --scratch /scratch/run-q36 --num_core 4
```

### 4. `huihui-qwen3.6-35b-a3b-128k-r10`

```bash
python3 -u -m llm.Qwen3_6MoeUpgrade --checkpoint /hf/Huihui-Qwen3.6-35B-A3B-abliterated-int4-AutoRound \
  --base /data/base/huihui-qwen3.6-35b-a3b-128k-r10 --output /job/deliverables/huihui-qwen3.6-35b-a3b-128k-r10 \
  --scratch /scratch/run-hh36 --num_core 4
```

### 5. `qwen3.8-27b-128k`（`RedHatAI/Qwen3.8-27B-INT4`）

```bash
python3 -u -m llm.Qwen3_8Upgrade --checkpoint /hf/RedHatAI-Qwen3.8-27B-INT4 \
  --base /data/base/qwen3.8-27b-128k --output /job/deliverables/qwen3.8-27b-128k \
  --scratch /scratch/run-q38 --num_core 4
```

### 6. `minicpm-v-4.7-35b-a3b`（`openbmb/MiniCPM-V-4.7-35B-A3B-AWQ`）

```bash
# 无损升级至 334 网（B=1..8 + 14 类非路由 BF16 + 32 GB ION 瘦身）
python3 -u -m llm.MiniCPMV4_7Upgrade --checkpoint /hf/MiniCPM-V-4.7-35B-A3B-AWQ \
  --base /data/base/minicpm-v-4.7-35b-a3b --output /job/deliverables/minicpm-v-4.7-35b-a3b \
  --scratch /scratch/run-mc47 --num_core 4 --jobs 1

# 如需从 shifted 部件重建升级前 204 网基卷：
python3 -u -m llm.MiniCPMV4_7Fused4Core --model_path /hf/MiniCPM-V-4.7-35B-A3B-AWQ --num_core 4 \
  --capacity 131072 --lm_head_quantize BF16 --extend_decode /data/mc47_parts/minicpm-v-4.7-35b-a3b_w4bf16_seq131072_cv84x6_4core_fused.bmodel \
  --base_parts /data/mc47_parts --base_layouts /data/mc47_parts --flatc /job/tmp/flatc --out_dir /scratch/mcCB4
```

### 7. `qwen4-35b-a3b-128k`

```bash
python3 -u -m llm.Qwen4Upgrade --checkpoint /hf/Qwen4-35B-A3B \
  --base /data/base/qwen4-35b-a3b-128k --output /job/deliverables/qwen4-35b-a3b-128k \
  --scratch /scratch/run-q4 --num_core 4 --jobs 2
```

### 8. `huihui-qwen4-35b-a3b-128k`

```bash
python3 -u -m llm.Qwen4Upgrade --checkpoint /hf/Huihui-Qwen4-35B-A3B-abliterated \
  --base /data/base/huihui-qwen4-35b-a3b-128k --output /job/deliverables/huihui-qwen4-35b-a3b-128k \
  --scratch /scratch/run-hh4 --num_core 4 --jobs 2
```

## 四、轻量与专项辅助模型（15 款，从 Checkpoint / ONNX 直接构建）

以下全部命令均支持将 `--num_core 4` 替换为 `1` 或 `2` 生成对应核宽卷；输出目录需为空目录。

```bash
# 9. Qwen3-Embedding-0.6B（全原生 BF16）
python3 -u -m llm.Qwen3EmbedFused4Core /hf/Qwen3-Embedding-0.6B /job/deliverables/qwen3-embedding-0.6b \
  --quantize BF16 --workers 2 --num_core 4

# 10. Qwen3-Reranker-0.6B（全原生 BF16）
python3 -u -m llm.Qwen3RerankerFused4Core /hf/Qwen3-Reranker-0.6B /job/deliverables/qwen3-reranker-0.6b \
  --quantize BF16 --workers 2 --num_core 4

# 11. WeMM-Embedding-Omni-0.9B（全原生 F16）
python3 -u -m llm.WeMMOmniFused4Core /hf/WeMM-Embedding-Omni-0.9B /job/deliverables/wemm-embedding-omni-0.9b \
  --quantize F16 --workers 2 --num_core 4

# 12. WeMM-Embedding-Omni-3B（全原生 BF16）
python3 -u -m llm.WeMMOmniFused4Core /hf/WeMM-Embedding-Omni-3B /job/deliverables/wemm-embedding-omni-3b \
  --quantize BF16 --workers 2 --num_core 4

# 13. Valen-Decision-1.5-0.8B（全原生 BF16 骨干 + 配套 heads.npz 与 tokenizer.json）
python3 -u -m llm.ValenFused4Core /hf/Valen-Decision-1.5-0.8B-backbone /job/deliverables/valen-decision-1.5-0.8b \
  --quantize BF16 --workers 2 --num_core 4
mkdir -p /job/deliverables/valen-decision-1.5-0.8b/config
cp /data/valen-heads.npz /job/deliverables/valen-decision-1.5-0.8b/heads.npz
cp /hf/Valen-Decision-1.5-0.8B/tokenizer.json /job/deliverables/valen-decision-1.5-0.8b/config/tokenizer.json

# 14. Qwen3-ASR-0.6B（全原生 BF16，group-size 128）
python3 -u -m llm.Qwen3AsrFused4Core --checkpoint /hf/Qwen3-ASR-0.6B \
  --output /job/deliverables/qwen3-asr-0.6b/qwen3-asr-0.6b_bf16_4core_static.bmodel \
  --work /scratch/w-asr-06 --encoder BF16 --decoder BF16 --group-size 128 --workers 2 --num_core 4

# 15. Qwen3-ASR-1.7B（全原生 BF16，group-size 128）
python3 -u -m llm.Qwen3AsrFused4Core --checkpoint /hf/Qwen3-ASR-1.7B \
  --output /job/deliverables/qwen3-asr-1.7b/qwen3-asr-1.7b_bf16_4core_static.bmodel \
  --work /scratch/w-asr-17 --encoder BF16 --decoder BF16 --group-size 128 --workers 2 --num_core 4

# 16. FireRedASR2-AED（全原生 BF16，编译入口位于服务仓）
python3 -u /job/cv84x6-llm-server/tools/fireredasr2/compile_bmodel.py --onnx-dir /data/fireredasr2-onnx \
  --build-dir /scratch/w-firered --out-bmodel /job/deliverables/fireredasr2-aed/fireredasr2-aed_bf16_buckets5-30s_bm1684x2_4core_static.bmodel \
  --package-dir /job/deliverables/fireredasr2-aed --assets-dir /data/fireredasr2-assets \
  --chip bm1684x2 --addr-mode io_tag --enc-quantize BF16 --cross-kv-quantize BF16 \
  --dec-quantize BF16 --jobs 2 --num_core 4

# 17. PP-OCRv6 medium + PP-DocLayoutV4（det/rec F16，版面 BF16）
python3 -u -m llm.PPOCRv6 /data/ocr/ppocrv6_medium_det.onnx /data/ocr/ppocrv6_medium_rec.onnx \
  /data/ocr/PP-DocLayoutV4_onnx/inference.onnx /job/deliverables/ppocrv6-medium \
  --precision F16 --layout-precision BF16 --num_core 4

# 18. PaddleOCR-VL-1.8（预填充、解码与视觉全原生 BF16）
python3 -u -m llm.PaddleOCRVL18 /hf/PaddleOCR-VL-1.8 /job/deliverables/paddleocr-vl-1.8 \
  --prefill BF16 --decoder BF16 --vision BF16 --workers 2 --num_core 4

# 19–23. CLIP / Chinese-CLIP / SigLIP 2 双塔家族（5 款统一入口，全原生 BF16，b=1/4/8 100% 权重共享）
# 切换 --num_core 1 或 2 即可导出 1 核 / 2 核卷；--scratch 请指向 NVMe SSD 或 /tmp
python3 -u -m llm.ClipFused4Core /hf/siglip2-base-patch16-224 /job/deliverables/siglip2-base-patch16-224 \
  --num_core 4 --batches 1,4,8 --workers 3 --scratch /tmp
python3 -u -m llm.ClipFused4Core /hf/siglip2-so400m-patch14-384 /job/deliverables/siglip2-so400m-patch14-384 \
  --num_core 4 --batches 1,4,8 --workers 3 --scratch /tmp
python3 -u -m llm.ClipFused4Core /hf/chinese-clip-vit-base-patch16 /job/deliverables/chinese-clip-vit-base-patch16 \
  --num_core 4 --batches 1,4,8 --workers 3 --scratch /tmp
python3 -u -m llm.ClipFused4Core /hf/clip-vit-large-patch14 /job/deliverables/clip-vit-large-patch14 \
  --num_core 4 --batches 1,4,8 --workers 3 --scratch /tmp
python3 -u -m llm.ClipFused4Core /hf/clip-vit-base-patch32 /job/deliverables/clip-vit-base-patch32 \
  --num_core 4 --batches 1,4,8 --workers 3 --scratch /tmp
```

## 五、编译后产物核验清单

1. **静态图与内存门禁**：对产物运行 `model_tool --info`，核对每个阶段均为静态图（`0` 个动态子网）、`addr mode: 2`、`host mem size: 0`、`core num` 与编译 `--num_core` 及 `model-manifest.json` 声明一致（两款 `Qwen4` 沿用基卷 29 个单核视觉档位除外）。
2. **权重与核均衡审计**：对 8 款对话升级卷核对 `audit/` 目录下的权重哈希（确认系数区零字节改动）与编译 profile（确认四核周期均衡）；辅助模型比对输入形状、输出签名及外置分词器/嵌入表/决策头。
3. **板端物理放核验证**：`--num_core` 决定编译宽度，`core_list` 在模型加载期指定，具体绑核契约与复测命令见 [`cv84x6-cores.md`](cv84x6-cores.md)。
