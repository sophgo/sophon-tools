# CV84X6 离线 LLM 推理服务

在 CV84X6（8×Cortex-A55 + Sophon NPU）上运行的**完全离线**多模型推理服务：OpenAI 兼容 API +
Web 管理页 + VLM 图片输入 + 多会话并发 + 多模型/Agent 进程管理。推理走自研纯 bmrt C++ 四核静态融合引擎
（`native/`，不依赖 sail / torch / torchaudio），内置分词、音频前端与图像预处理。

- **模型覆盖**：官方 DFSS 目录已支持 **18 款**四核无损静态融合模型，覆盖对话/多模态、文本与图文向量、重排序、语音转写、文档 OCR/版面识别与视觉决策 6 大类（详表见下文），全部遵循硬件厂商零上游权重劣化原则（轻量与专用模型全原生 BF16/F16，对话模型统一原生 BF16 `lm_head` + `embed_bf16.bin` 与静态多档 4 核 BF16 ViT）
- **轻量零外部 ML 依赖**：板上只需系统 Python 3.10 与 `libsophon`，不安装 torch/sail
- **进程隔离与并发**：每个模型独立 worker 进程，全部 8 款对话模型（含 3 款 Dense 与 5 款 35B-A3B MoE）均支持零拷贝多槽并发、前缀缓存与跨会话权重复用合批解码（Continuous Batching `B∈{1,2,4}`，Dense 4 路总吞吐最高 `3.47×`、35B MoE 4 路总吞吐最高 `1.89×`）

设计取舍见 [`docs/DESIGN.md`](docs/DESIGN.md)，面向使用者的完整说明在服务内的「文档」页。
Qwen4-35B-A3B 的部署、运行库与架构说明见[设备接入说明](docs/qwen4.md)。

## 安装（arm64 deb）

```bash
sudo apt install ./cv84x6-llm-server_0.6.74_arm64.deb
```

一条命令完成解包、Python 检查、数据目录初始化、systemd enable 与启动。包内自带 Web 依赖与统一引擎库，
依赖只用板上已有的系统包，**不联网**；`libsophon` 是厂商运行时，postinst 会检查并明确提示。

| 操作 | 命令 | 数据 |
|---|---|---|
| 升级 | 装新包即可 | `etc/server.env`、数据目录、模型、API key、管理密码、agent 全部保留 |
| 卸载 | `apt remove cv84x6-llm-server` | 删程序、停服务，**保留** `etc/server.env` 与数据目录 |
| 彻底卸载 | `apt purge cv84x6-llm-server` | 连配置一起删，**默认仍保留数据目录**并打印删除命令 |
| 看状态 | `dpkg -l cv84x6-llm-server`、`systemctl status cv84x6-llm`、`journalctl -u cv84x6-llm -n 80` | |

程序与数据分开：`/opt/sophgo/cv84x6_llm_server/` 只放程序（升级整体替换），
`/data/cv84x6_llm_server/` 放全部可变数据（`models/ state/ agents/ downloads/`）。
数据目录可在「设置」页迁移，流程与回滚见 [`docs/DESIGN.md`](docs/DESIGN.md)。

## 首次使用

浏览器打开 `http://<板子IP>:8000`（默认管理密码 `admin`，请立即修改）→「模型」页一键下载官方 DFSS 模型（自动校验 MD5 与配套文件）→ 加载 →「API Key」页创建密钥。手工放置模型时放在 `<数据目录>/models/<模型目录>/*.bmodel`。

「Agent」页可一键安装、配置、启停、重置、卸载 **PicoClaw / opencode / OpenClaw**，支持离线安装，
也可经本服务同源代理（`/agents/<id>/`）内嵌或外开。三个 agent 的端口、内存与默认配置见服务内「文档」页。

「推理记录」页保存每次推理的完整现场（请求、参数、输出、耗时、结束原因），成功 / 流式中断 / 异常
各一条，可导出 NDJSON 或按条数/天数自动清理。记录里是客户对话明文，位置、字段语义与隐私说明见
[`docs/inference-records.md`](docs/inference-records.md)。

## 模型支持与实测性能

以下均为 **CV84X6（4 核 NPU，libsophon + 统一四核融合引擎，v0.6.74 全系无损目录）** 实机实测数据（测试设备：64 GB 10160 与 64 GB EVB；全系 18 款生产模型均满足 `0` 动态子网、`host mem size = 0`、`384 MiB NaN` 投毒门禁与卸载 ION 归 `0 B`）。

### 1. 对话与多模态大模型（`chat`，`/v1/chat/completions`）

全部支持 **128K 上下文、静态多档 4 核 BF16 视觉多模态输入、原生 BF16 `lm_head` + `embed_bf16.bin`、Host RAM 前缀缓存与跨会话权重复用合批解码（Continuous Batching `B∈{1,2,4}`）**。

#### 1.1 不同上下文单路 Decode 速度（tok/s）

| 模型 ID | 架构与精度策略 | 短文 (≤256) | 2K | 4K | 8K | 16K | 32K | 64K | 120K | 静态 / 峰值 ION |
|---|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| `qwen4-35b-a3b-128k` | MoE W4BF16 + 原生 BF16 头/嵌入 + CPU PLE W4 + Tier-2 BF16 QSA | **31.91**（eMMC 2G `31.11`） | 25.25 | 25.75 | 25.55 | 25.47 | 25.58 | **25.63** | **25.10** | 21.07 / 24.33 GiB |
| `huihui-qwen4-35b-a3b-128k` | Abliterated MoE W4BF16 + 原生 BF16 头/嵌入 + CPU PLE W4 + Tier-2 QSA | **31.89**（eMMC 2G `31.20`） | 25.31 | 25.62 | 25.87 | 25.70 | 25.90 | **25.64** | **24.83** | 21.07 / 24.33 GiB |
| `qwen3.6-35b-a3b-128k` | MoE W4BF16 + 原生 BF16 头/嵌入 + Even/Odd Split-K FA | **37.85** | 37.10 | 36.49 | 35.57 | 33.64 | 30.29 | **25.27** | — | 20.91 / 22.20 GiB |
| `huihui-qwen3.6-35b-a3b-128k-r10` | Abliterated MoE W4BF16 + 原生 BF16 头/嵌入 + Split-K FA | **37.81** | 37.12 | 36.41 | 35.52 | 33.61 | 30.29 | **25.27** | — | 20.91 / 22.20 GiB |
| `minicpm-v-4.7-35b-a3b` | MoE W4BF16 + 原生 BF16 头/嵌入 + Split-K FA + 静态 SigLIP 4x/16x | **37.25** | 36.37 | 35.57 | 34.84 | 32.85 | 29.72 | **24.95** | — | 20.46 / 21.75 GiB |
| `qwen3.8-27b-128k` | Dense INT4 + 原生 BF16 头/嵌入 + 无损 MTP-1 | **7.30**（MTP **7.69**） | 7.24 | 7.16 | 7.04 | 6.80 | 6.37 | **5.65** | — | 19.01 / 23.11 GiB |
| `qwen3.5-9b-128k` | Dense INT4 + 原生 BF16 头/嵌入 | **19.22** | 19.03 | 18.65 | 18.36 | 17.46 | 16.12 | **13.88** | — | 7.93 / 9.97 GiB |
| `qwen3.5-4b-128k` | Dense INT4 + 原生 BF16 头/嵌入 | **32.38** | 31.76 | 31.13 | 30.01 | 27.82 | 24.43 | **19.69** | — | 5.04 / 7.07 GiB |

#### 1.2 不同上下文 Prefill 吞吐（tok/s）

| 模型 ID | 2K | 4K | 8K | 16K | 32K | 40K / 64K | 120K |
|---|---:|---:|---:|---:|---:|---:|---:|
| `qwen4-35b-a3b-128k` | **687.5** | **674.6** | **701.2** | **703.0** | **704.3** | **703.2**（40K）/ **686.3**（64K） | **691.2** |
| `huihui-qwen4-35b-a3b-128k` | **697.1** | **672.4** | **698.5** | **705.0** | **703.4** | **703.4**（40K）/ **683.6**（64K） | **691.7** |
| `qwen3.6-35b-a3b-128k` | **758.9** | **759.8** | **746.0** | **721.3** | **613.2** | **484.2**（64K） | — |
| `huihui-qwen3.6-35b-a3b-128k-r10` | **769.9** | **772.1** | **767.2** | **741.2** | **625.5** | **490.4**（64K） | — |
| `minicpm-v-4.7-35b-a3b` | **821.1** | **827.6** | **804.7** | **746.3** | **645.6** | **489.9**（64K） | — |
| `qwen3.8-27b-128k` | **319.4** | **315.4** | **306.4** | **289.3** | **273.8** | **241.4**（64K） | — |
| `qwen3.5-9b-128k` | **992.7** | **986.7** | **966.7** | **925.9** | **839.1** | **709.7**（64K） | — |
| `qwen3.5-4b-128k` | **1394.2** | **1377.3** | **1337.1** | **1260.8** | **1104.1** | **890.3**（64K） | — |

#### 1.3 多路跨会话合批加速（Continuous Batching `B∈{1,2,4}`，总吞吐 tok/s）

| 模型 ID | 1 路 (短文) | 2 路总吞吐 (倍率) | 3 路借 B=4 (倍率) | 4 路短文总吞吐 (倍率) | 4 路 HTTP(SSE) | 4 路 2K / 8K | 4 路异构 `8K+3×512` |
|---|---:|---:|---:|---:|---:|---:|---:|
| `qwen4-35b-a3b-128k` | 31.91 | **44.71** (`1.40×`) | **45.01** (`1.41×`) | **59.93** (`1.88×`；eMMC `60.28`) | **56.03** | **41.35** (`1.64×`) / **43.98** (`1.72×`) | **53.07** |
| `huihui-qwen4-35b-a3b-128k` | 31.89 | **45.33** (`1.42×`) | **45.19** (`1.42×`) | **60.40** (`1.89×`；eMMC `59.80`) | **56.22** | **41.61** (`1.64×`) / **43.84** (`1.69×`) | **53.28** |
| `qwen3.6-35b-a3b-128k` | 37.85 | **50.21** (`1.33×`) | **53.47** (`1.41×`) | **69.93** (`1.85×`) | **67.43** | **67.09** (`1.81×`) / **62.00** (`1.74×`) | **66.65** |
| `huihui-qwen3.6-35b-a3b-128k-r10` | 37.81 | **50.18** (`1.33×`) | **53.47** (`1.41×`) | **69.91** (`1.85×`) | **67.37** | **67.05** (`1.81×`) / **61.99** (`1.75×`) | **66.62** |
| `minicpm-v-4.7-35b-a3b` | 37.25 | **48.58** (`1.30×`) | **52.32** (`1.40×`) | **68.55** (`1.84×`) | **66.48** | **65.56** (`1.80×`) / **60.72** (`1.74×`) | **65.42** |
| `qwen3.8-27b-128k` | 7.30 | **13.73** (`1.88×`) | **19.21** (`2.63×`) | **25.34** (`3.47×`) | **24.85** | **24.51** (`3.39×`) / **22.42** (`3.18×`) | **24.29** |
| `qwen3.5-9b-128k` | 19.22 | **36.19** (`1.88×`) | **50.12** (`2.61×`) | **66.01** (`3.43×`) | **64.00** | **63.14** (`3.32×`) / **56.35** (`3.07×`) | **62.43** |
| `qwen3.5-4b-128k` | 32.38 | **58.33** (`1.80×`) | **78.15** (`2.41×`) | **101.96** (`3.15×`) | **97.49** | **95.30** (`3.00×`) / **80.71** (`2.69×`) | **93.75** |

#### 1.4 与上游 PyTorch FP32 参考精度及多模态 / 长上下文门禁对比

统一在 16 条中英文/数学/代码/逻辑提示 × 2 位置（`prefill` 末位 + teacher-forced `decode1` = 32 位置）上，将 CV84X6 实机全词表 Logits 与同上游 checkpoint 解量化 PyTorch FP32 参考逐位比对：

| 模型 ID | Logits 余弦均值 (`min`) | Logits MAE | KL 散度 (`PPL ratio`) | Top-1 命中率 | Top-5 重合率 | 384 MiB NaN 投毒 NIAH | 静态多分辨率 ViT 验收 |
|---|---:|---:|---:|---:|---:|:---:|:---:|
| `qwen4-35b-a3b-128k` | `0.7834` (`0.4398`) | `1.2089` | `0.9822` | `20/32` (`62.5%`) | `28/32` (`87.5%`) | **6/6** (4K/16K/64K) | 静态多档 ViT |
| `huihui-qwen4-35b-a3b-128k` | `0.7967` (`0.3947`) | `1.1925` | `1.1445` | `19/32` (`59.4%`) | `27/32` (`84.4%`) | **6/6** (4K/16K/64K) | 静态多档 ViT |
| `qwen3.6-35b-a3b-128k` | **`0.9987`** (`0.9930`) | `0.0920` | **`0.0030`** (`1.0030`) | **`32/32` (`100.0%`)** | **`98.75%`** | **3/3** (2K/16K/64K) | **6/6** (`cos=1.0000`) |
| `huihui-qwen3.6-35b-a3b-128k-r10` | **`0.9987`** (`0.9937`) | `0.0945` | **`0.0033`** (`1.0033`) | `31/32` (`96.9%`) | `95.00%` | **3/3** (2K/16K/64K) | **6/6** (`cos=1.0000`) |
| `minicpm-v-4.7-35b-a3b` | `0.9842` (`0.9604`) | `0.3951` | `0.0557` (`1.0573`) | `28/32` (`87.5%`) | `92.50%` | **3/3** (2K/16K/64K) | **5/5** (SigLIP 4x/16x) |
| `qwen3.8-27b-128k` | **`0.9999`** (`0.9996`) | **`0.0253`** | **`0.0005`** (`1.0006`) | **`32/32` (`100.0%`)** | **`98.12%`** | **3/3** (2K/16K/64K) | **6/6** (`cos=1.0000`) |
| `qwen3.5-9b-128k` | **`0.9999`** (`0.9994`) | **`0.0271`** | **`0.0004`** (`1.0005`) | **`32/32` (`100.0%`)** | `96.25%` | **3/3** (2K/16K/64K) | **6/6** (`cos=1.0000`) |
| `qwen3.5-4b-128k` | **`0.9999`** (`0.9997`) | **`0.0281`** | **`0.0005`** (`1.0005`) | `31/32` (`96.9%`) | **`98.12%`** | **3/3** (2K/16K/64K) | **6/6** (`cos=1.0000`) |

**上下文、精度与多路加速说明：**
- **精度原则与量化边界**：全部 8 款对话模型均已恢复上游原生 **BF16 `lm_head`**（`right_transpose=True`，`B∈{1,2,4}` 共享单份权重零膨胀）与 **BF16 `embed_bf16.bin`**（`EMBF v1` 零量化查表），对比旧版 `W4/W8` 头尾方案 KL 散度降幅达 **`75%–92%`**（`Qwen3.6` / `Qwen3.8` / `Qwen3.5-9B` 实现 `32/32` 100% Top-1 一致）。`Qwen4-35B-A3B` 与 `Huihui-Qwen4-35B-A3B` 因原生 BF16 主干（~70 GiB）与原生 `ple_bf16.bin`（`38.15 GiB`）超出 64 GB 单板物理容量，保留物理容量必选的 35B `W4BF16` 主干与 `ple_w4.bin`（`9.83 GiB`，支持 Host RAM 或 eMMC 2 GiB 缓存），其余计算与 `C8-BF16QSA` 保持零权重改动；`MiniCPM-V-4.7-35B-A3B` 已消除头尾量化误差，其主干沿用原编译 `W4BF16` 线性层。
- **自动合批与升降档**：全部 8 款对话 BModel 内置 `B∈{1,2,4}` 共享权重静态图，推理期随活跃请求数自动切换（1 路→`B=1`，2 路→`B=2`，3 路借道 `B=4` 并掩码隔离空槽，4 路→`B=4`，超出 4 路排队轮入），**无需重启服务**；新请求在 **1 个解码步**内并入当前批次，100% 逐 token 隔离零串台。`qwen3.8-27b-128k` 单路自动启用无损 MTP-1（`7.69 tok/s`），多路时自动切合批，回落单路自动恢复。
- **Dense vs MoE 多路倍率**：Dense 模型（4B/9B/27B）全层与 BF16 `lm_head` 权重完全跨会话复用，4 路总吞吐达 **`3.15×–3.47×`**；35B-A3B MoE 的共享投影/路由/共享专家/`lm_head` 合批复用、独立路由专家逐槽走精确单行算子，4 路总吞吐达 **`1.84×–1.89×`**（`qwen4` eMMC 2G 缓存模式下 4 路同样保持 `60.28 tok/s`）。
- **长上下文解码衰减特性**：`qwen3.6` / `minicpm-v-4.7` / `qwen3.5` / `qwen3.8` 采用全注意力 + 4 核 Even/Odd Split-K FA，64K 仍保持高带宽；`qwen4` / `huihui-qwen4` 在 ≤1.5K 走全注意力（`31.9 tok/s`），≥2K 自动切换 Tier-2 BF16 QSA 稀疏 Top-512 注意力，**2K 至 120K 解码速度几乎零衰减（`25.75 → 25.10 tok/s`）**，120K Prefill 稳定 **`691+ tok/s`**。
- **统计口径**：表 1.3 主列为 C-API 原生实测总吞吐，`HTTP(SSE)` 列为 OpenAI 流式接口共同窗口总吞吐；`qwen3.5-9b-128k`（峰值 `9.97 GiB`）与 `qwen3.5-4b-128k`（峰值 `7.07 GiB`）在 32 GB 平台预算充裕。

### 2. 向量模型（`embedding`，`/v1/embeddings`）

| 模型 ID | 模态 / 精度 / 维度 | 短文本单条 | 批处理 / 长文与图文实测 | 加载 ION | 与上游 PyTorch FP32 精度对拍 |
|---|---|---:|---|---:|---|
| `qwen3-embedding-0.6b` | 纯文本 · 全原生 BF16 · MRL 1024 维（`seq32–2048`） | **13.16 ms**（32 tok，`76.0/s`） | 32 tok `batch=8`：**222.96 条/s**（`2.93×` 批加速）；512 tok `54.67 ms`；2048 tok `228.71 ms` | 1.35 GiB | 全点位最低余弦 **`0.999387`**（993 维 MRL） |
| `wemm-embedding-omni-0.9b` | 图文多模态 · 全原生 F16 · MRL 1024 维（`seq2048`） | **24.62 ms**（9 tok，`40.6/s`） | 1705 tok `411.13 ms`；256² 图文 **63.68 ms**（`15.7/s`）；587 tok 全图 `409.54 ms` | 1.73 GiB | 全模态最低余弦 **`0.999832`**（文本 `0.999852` / 视觉 `0.999832`） |
| `wemm-embedding-omni-3b` | 图文多模态 · 全原生 BF16 · MRL 2048 维（`seq2048`） | **61.85 ms**（9 tok，`16.2/s`） | 1705 tok `2996.93 ms`；256² 图文 **126.68 ms**（`7.9/s`）；587 tok 全图 `967.90 ms` | 3.88 GiB | 文本 MRL 最低余弦 **`0.999522`**；全模态 **`0.999408`** |

### 3. 重排序模型（`rerank`，`/v1/rerank`）

| 模型 ID | 规格与精度 | 单条延迟 | 多批加速吞吐 | 加载 ION | 与上游 PyTorch FP32 精度对拍 |
|---|---|---:|---|---:|---|
| `qwen3-reranker-0.6b` | 全原生 BF16 四核多桶批处理 + 裁切 2 行 `yes/no` 头（`seq4096`） | **20.29 ms**（`49.29 pairs/s`） | `batch=4`：**78.84 pairs/s**（`1.60×`）；`batch=8`：**104.60 pairs/s**（`2.12×`） | 1.46 GiB | `Kendall τ-b = 1.0`、`nDCG@4 = 1.0`（最大分差 `0.00426`） |

### 4. 语音转写模型（`asr`，`/v1/audio/transcriptions`）

均采用纯 NumPy 稀疏梅尔离线前端（零 torch/torchaudio/kaldiio），四核共享权重静态多桶，**全部恢复全网原生 BF16**。

| 模型 ID | 规格与分桶 | 实时率 (RTF) | 解码速度 / 音频分段 | 加载 ION | 与上游 PyTorch FP32 精度对拍 (CER) |
|---|---|---:|---|---:|---|
| `qwen3-asr-0.6b` | 全原生 BF16（Enc + Dec + `lm_head`），5/10/20/30/38s 五桶 | **0.0534**（`18.7×` 实时） | **68.01 tok/s**（3s–60s 自动分段） | 1.98 GiB | **`0.269%`**（23 段 369 s，19/23 逐字全一致） |
| `qwen3-asr-1.7b` | 全原生 BF16（Enc + Dec + `lm_head`），5/10/20/30/38s 五桶 | **0.1549**（`6.5×` 实时） | **22.00 tok/s**（3s–60s 自动分段） | 4.62 GiB | **`0.345%`**（23 段 369 s，19/23 逐字全一致） |
| `fireredasr2-aed` | 全原生 BF16（Conformer Enc + Transformer Dec），5/10/20/30s 四桶 | `beam=1` **0.049–0.059**；`beam=3` **0.134–0.209** | `beam=1` **110.5–117.9 tok/s**；`beam=3` **74.4–102.9 tok/s** | 3.20 GiB | `beam=3` **`0.000%`**（24/24 同段逐字零差异；vs 官方全长参考 `0.152%`） |

### 5. 文档 OCR 与版面识别模型（`ocr` / `ocr_vl`，`/v1/ocr`）

| 模型 ID | 类型与规格 | 核心实测性能 | 加载 ION | 与上游参考精度对拍 |
|---|---|---|---:|---|
| `paddleocr-vl-1.8` | `ocr_vl` · 全原生 BF16 四核静态融合（视觉 448/560/784，`seq2048`） | Decode 中位 **88.88 tok/s**（聚合 `87.07`）；ViT 448 档 **147.1 ms**；单页中位 **1517.8 ms** | 2.35 GiB | 14 页全终止，13/14 逐字一致，**CER `0.244%`**（3/3 表格 + 1/1 公式零编辑误差） |
| `ppocrv6-medium` | `ocr` · 4 核 F16 det 736 + 12 档批处理 rec（`batch∈{1,4,8,16}`）+ 4 核 BF16 `PP-DocLayoutV4` | 36 行密集页：`lines` **625.96 ms**（`57.5 行/s`）；`layout` **704.78 ms**（`51.1 行/s`）；`rec b4` `495.3 行/s` | 2.20 GiB（峰值 2.31） | 14 页 212 行与双栏 `15/15` 阅读顺序全一致 |

### 6. 视觉与文本决策模型（`decisions`，`/v1/decisions`）

| 模型 ID | 规格与精度 | 推理延迟实测 | 加载 ION | 与上游 PyTorch FP32 精度对拍 |
|---|---|---|---:|---|
| `valen-decision-1.5-0.8b` | 全原生 BF16 文本骨干 + 无损 FP16→BF16 ViT 四核多桶融合（`seq2048`） | 纯文本 134 tok：**299.98 ms**；双图 1320 tok：**2566.29 ms**；r4 套件中位 **469.70 ms** | 2.18 GiB | r4 **8/8** Top-1 一致（最大概率差 `0.0156`，**`bbox_min_iou = 0.9816`**）；双图 2/2 判定一致，**`bbox IoU = 0.9867 / 0.9869`** |

## API

```bash
curl http://<板子IP>:8000/v1/chat/completions \
  -H "Authorization: Bearer $CV84X6_KEY" \
  -H "Content-Type: application/json" \
  -d '{"model":"your-model-id","messages":[{"role":"user","content":"你好"}],"max_tokens":256,"stream":true}'
```

`/v1/models`、`/v1/chat/completions`；字段按 OpenAI 格式，含 SSE、`stop`、`tools`/`tool_calls`、
`reasoning_content`，以及 `usage.prompt_tokens_details.cached_tokens`（前缀缓存命中的 token 数）。
任何接受「OpenAI 兼容 base URL」的客户端指过来即可用。

辅助模型另有五类接口，同一个模型会在 `/v1/models` 的 `kind` 里声明自己是哪一种：

| 接口 | `kind` | 文档 |
|---|---|---|
| `POST /v1/embeddings` | `embedding` | [`docs/aux-models.md`](docs/aux-models.md) |
| `POST /v1/rerank`（别名 `POST /rerank`） | `rerank` | [`docs/aux-models.md`](docs/aux-models.md) |
| `POST /v1/audio/transcriptions` | `asr` | [`docs/aux-models.md`](docs/aux-models.md) |
| `POST /v1/ocr` | `ocr` / `ocr_vl` | [`docs/ocr.md`](docs/ocr.md) |
| `POST /v1/decisions` | `decisions` | [`docs/admin-api.md`](docs/admin-api.md) |

**就绪语义**（v0.6.14 起）：模型只有在权重、引擎、tokenizer/vision、缓存预算与调度器全部初始化完成后
才接受推理；加载中、卸载中、加载失败时 `/v1/chat/completions` 与 `/api/chat*` 一律返回 **409**，
不产生推理记录。`/healthz` 只表示**服务存活**（`loaded` 是计数，可为 0），
不代表模型已加载——客户端要判断能否推理请查 `/v1/models`（只列当前可推理的模型）或控制台「模型」页。
细节见 [`docs/DESIGN.md`](docs/DESIGN.md) §5.1.1。

## 开发与测试

```bash
./scripts/install_venv.sh                  # x86 开发 venv（mock 后端 + 测试）
./scripts/test.sh                          # pytest（等价 python3 -m pytest -q）
./scripts/build_web.sh                     # 构建控制台，只有构建时需要 node
.venv/bin/python -m app.main --backend mock --port 8000
cd native && mkdir -p build && cd build && cmake .. && make -j8   # 引擎，需在板上链接 libsophon
```

- 测试无需板卡：`MockBackend` 跑通调度、缓存、鉴权、OpenAI 协议全链路；原生行为检查
  `bash tests/native/run_tests.sh <libsophon>/include`。
- 控制台浏览器验收（布局、昼夜主题、对比度、图表）：[`web/acceptance/README.md`](web/acceptance/README.md)。
- 真机验收工具在 [`tools/`](tools/README.md)：服务接口、缓存、长上下文与并发、引擎直测。
- 打包：`scripts/package_deb.sh --lib <libcv84x6_llm.so> --config <qwen3_5 配置目录>`；
  版本号只来自 `app/__init__.py`。发布纪律见 [`CONTRIBUTING.md`](CONTRIBUTING.md)。

## 目录

```
app/          服务：main.py 组装、api/（OpenAI 兼容层与管理面）、core/（状态/鉴权/进程/下载/监控）、
              engine/（引擎抽象 + native ctypes + mock + 调度器 + worker 进程）、agents/
native/       纯 bmrt C++ 引擎、C ABI、分词器与图像预处理（替代 Python ML 依赖）
web/          React + TypeScript 控制台，dist/ 是提交在仓库里的构建产物；acceptance/ 浏览器验收
scripts/      install / uninstall / package / test / build_web
tests/        pytest 回归与原生行为检查，含分词与图像 golden
tools/        真机与端到端验证工具，见 tools/README.md
analysis/     decode / BMRT 队列的可复现研究探针与原始测量数据（不是发布包内容）
docs/         当前架构与契约；docs/research/ 是历史评测专题
deploy/       systemd unit 模板
```

## 文档

| 文档 | 内容 |
|---|---|
| [`docs/README.md`](docs/README.md) | 文档索引：当前契约 / 研究专题 / 历史评测 |
| [`docs/DESIGN.md`](docs/DESIGN.md) | 当前架构与关键不变量 |
| [`docs/admin-api.md`](docs/admin-api.md) | 管理接口 `/api/*` 的对外契约（由代码生成）：admin key 认证、错误码表、每个接口的字段与 curl 示例；离线 Swagger 在 `/api/docs` |
| [`docs/session-state-contract.md`](docs/session-state-contract.md) | 会话快照/恢复/续算契约 |
| [`docs/console-design.md`](docs/console-design.md) | 控制台视觉规范 |
| [`docs/inference-records.md`](docs/inference-records.md) | 推理记录：记录时机、字段语义、保留与隐私 |
| [`docs/decode-submission.md`](docs/decode-submission.md) | decode 提交与线性状态处理 |
| [`tools/precision/README.md`](tools/precision/README.md) | 预填充 MoE 精度问题的证据与复现 |

## 已知边界

- **贪心解码模式**：当前主流四核融合 bmodel 的 `lm_head` 内置 TPU ArgMax，同一输入得到确定性输出，采样参数不生效。
- **单板模型共存边界**：35B MoE 模型加载占约 `20.46–21.07 GiB` NPU ION，同一时刻只能加载一个 35B 模型；需要与多款辅助模型同板长期共存时推荐 `qwen3.5-9b-128k`（静态 `7.93 GiB`）或 `qwen3.5-4b-128k`（静态 `5.04 GiB`）。
- **长上下文前缀缓存**：四核静态融合引擎已将 120K Prefill 缩短至约 3 分钟（`691+ tok/s`），多轮对话可继续借助 Host RAM 前缀缓存实现亚秒级复热。
- **全系静态多档视觉编码器**：v0.6.74 起全部多模态对话模型均采用 0 动态子网的静态多档 4 核 BF16 ViT（`cos = 1.0000`），彻底规避动态视觉子网（`sg_api_dynamic_fullnet`）在闭源固件侧的 C906 同步死锁与 64 GB 地址盲区；旧动态 ViT 仍保留四层故障隔离护栏。
- **不要在 NPU 进程执行中途强杀它**（`pkill`/`kill -9`），会卡死 TPU；停服务用 SIGTERM。
- **原始 PNG 间歇性驱动超时**未稳定复现、未定位，见
  [`docs/session-state-contract.md`](docs/session-state-contract.md) 末节。

版本变更看 [releases](https://github.com/sophgo/sophon-tools/releases)——
自 v26.11.30 起本服务随 sophon-tools 统一发版，最新安装包与版本清单见该 release 说明；
v0.6.38 及更早的历史版本在私有仓库 `zzttzzmyswy/cv84x6-llm-server` 的 releases 里，仅供追溯。
