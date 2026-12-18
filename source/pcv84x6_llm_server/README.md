# CV84X6 离线 LLM 推理服务

在 CV84X6（8×Cortex-A55 + Sophon NPU）上运行的**完全离线**多模型推理服务：OpenAI 兼容 API +
Web 管理页 + VLM 图片输入 + 多会话并发 + 多模型/Agent 进程管理。推理走自研纯 bmrt C++ 多核静态融合引擎
（`native/`，不依赖 sail / torch / torchaudio），内置分词、音频前端与图像预处理。

- **模型覆盖**：官方 DFSS 目录已支持 **23 款**零精度妥协静态融合模型，覆盖对话/多模态、文本与图文向量（含 **5 款 CLIP / Chinese-CLIP / SigLIP 2 双塔模型**）、重排序、语音转写、文档 OCR/版面识别与视觉决策 6 大类（详表见下文），严格遵循硬件厂商不劣化上游权重原则（15 款轻量/专用模型全原生 BF16/F16，6 款权威 INT4 对话模型零二次量化直通解包，全部 8 款对话模型统一原生 BF16 `lm_head` + `embed_bf16.bin` 与静态多档视觉编码器）
- **高并发连续合批与多核隔离**：每个模型独立 worker 进程，全部 8 款对话模型均支持零拷贝多槽并发、Host RAM 前缀缓存与跨会话权重复用合批解码（Continuous Batching `B∈{1..8}`，Dense 8 路总吞吐最高 **`191.47 tok/s`**、倍率最高 **`6.48×`**，35B MoE 8 路总吞吐最高 **`107.32 tok/s`**、倍率最高 **`3.76×`**）；全系支持 **`1-core / 2-core / 4-core`** 编译与加载期物理绑核（`core_list`），满足 **CV + VLM 同板零干扰共存**
- **轻量零外部 ML 依赖**：板上只需系统 Python 3.10 与 `libsophon`，不安装 torch/sail；`Qwen4-35B-A3B` 默认 `emmc_direct + 256 MiB` 缓存，32 GB 板卡零环境变量开箱直启

设计取舍见 [`docs/DESIGN.md`](docs/DESIGN.md)，面向使用者的完整说明在服务内的「文档」页。
Qwen4-35B-A3B 的部署与架构说明见[设备接入说明](docs/qwen4.md)，`1/2/4-core` 物理绑核见[静态卷与物理绑核](docs/cv84x6-cores.md)，23 款模型完整编译与升级命令见[模型上游权重源与编译指南](docs/model-compilation.md)。

## 安装（arm64 deb）

```bash
sudo apt install ./cv84x6-llm-server_0.6.76_arm64.deb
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

以下均为 **CV84X6（4 核 NPU，libsophon + 统一静态融合引擎，`v0.6.76` 全系零精度妥协全栈优化目录）** 真机实测数据（测试设备：64 GB EVB / 10160 / 10155 与 32 GB 10157；全系 23 款生产模型均满足 `0` 动态子网、`host mem size = 0`、`addr_mode = 2`、四核均衡、`384 MiB NaN` 投毒门禁与卸载 ION 归 `0 B`）。

### 1. 对话与多模态大模型（`chat`，`/v1/chat/completions`）

全部 8 款均支持 **128K 上下文、静态多档 BF16 视觉多模态输入、原生 BF16 `lm_head` + `embed_bf16.bin`、Host RAM 前缀缓存与 `B∈{1..8}` 跨会话权重复用连续合批解码**。

#### 1.1 不同上下文单路 Decode 速度（tok/s）与 ION 显存

| 模型 ID | 架构与精度策略 | 短文 (64) | 2K | 4K | 8K | 16K | 32K | 64K | 120K | 静态 / 120K 峰值 ION |
|---|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| `qwen4-35b-a3b-128k` | MoE W4BF16 + 原生 BF16 头/嵌入 + CPU PLE W4（默认 eMMC 256M）+ Tier-2 BF16 QSA | **33.15** | 27.56 | 27.88 | 28.04 | 27.77 | 27.53 | **27.11** | **26.19** | 19.50 / 22.25 GiB |
| `huihui-qwen4-35b-a3b-128k` | Abliterated MoE W4BF16 + 原生 BF16 头/嵌入 + CPU PLE W4 + Tier-2 QSA | **32.80** | 26.98 | 27.49 | 27.23 | — | 26.54 | **25.88** | **25.60** | 20.06 / 22.81 GiB |
| `qwen3.6-35b-a3b-128k` | MoE AutoRound INT4 + 原生 BF16 头/嵌入 + 片上 PPL GDN + 4 核静态 Masked FA | **39.51** | 38.75 | 37.96 | 37.21 | 35.30 | 31.79 | **27.11** | **20.51** | 19.80 / 22.26 GiB |
| `huihui-qwen3.6-35b-a3b-128k-r10` | Abliterated MoE AutoRound INT4 + 原生 BF16 头/嵌入 + 540 网全栈优化 | **39.40** | 38.68 | 38.05 | 37.11 | 35.37 | 31.61 | **26.93** | **20.59** | 19.72 / 22.26 GiB |
| `minicpm-v-4.7-35b-a3b` | MoE OpenBMB AWQ（14 类非路由全原生 BF16）+ 静态 SigLIP 16×/4× | **23.04** | 22.71 | 22.48 | 22.05 | 21.23 | 19.86 | **17.67** | **14.07** | 21.35 / 23.88 GiB |
| `qwen3.8-27b-128k` | Dense RedHatAI INT4 + 全原生 BF16 头/嵌入/MTP（无损 MTP-2 代码 **11.51**） | **7.31** | 7.26 | 7.19 | 7.06 | 6.85 | 6.46 | **5.78** | **4.79** | 18.15 / 26.22 GiB |
| `qwen3.5-9b-128k` | Dense Intel AutoRound INT4 + 原生 BF16 头/嵌入 + 片上 PPL GDN | **18.94** | 18.84 | 18.62 | 18.18 | 17.40 | 16.24 | **14.10** | **11.19** | 7.94 / 11.97 GiB |
| `qwen3.5-4b-128k` | Dense Intel AutoRound INT4 + 原生 BF16 头/嵌入 + 片上 PPL GDN | **33.02** | 32.20 | 31.73 | 30.64 | 28.74 | 25.32 | **20.33** | **14.83** | 5.01 / 9.04 GiB |

#### 1.2 不同上下文 Prefill 吞吐（tok/s）

| 模型 ID | 512 | 2K | 4K | 8K | 16K | 32K | 64K | 120K |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| `qwen4-35b-a3b-128k` | 729.4 | **1,120.0** | **1,105.2** | **1,115.2** | **1,112.0** | **1,113.3** | **1,106.5** | **1,088.3** |
| `huihui-qwen4-35b-a3b-128k` | 744.0 | **1,087.6** | **1,068.5** | **1,090.0** | — | **1,083.6** | **1,077.8** | **1,056.8** |
| `qwen3.6-35b-a3b-128k` | 1,081.2 | **1,563.5** | **1,552.1** | **1,561.8** | **1,411.3** | **1,312.0** | **1,101.7** | **793.6** |
| `huihui-qwen3.6-35b-a3b-128k-r10` | 1,059.8 | **1,600.4** | **1,607.3** | **1,551.0** | **1,421.6** | **1,306.7** | **1,103.4** | **793.7** |
| `minicpm-v-4.7-35b-a3b` | 820.3 | **1,466.6** | **1,476.2** | **1,435.5** | **1,337.6** | **1,234.0** | **1,053.8** | **822.4** |
| `qwen3.8-27b-128k` | 459.4 | **489.1** | **482.9** | **468.8** | **441.5** | **414.3** | **362.5** | **277.8** |
| `qwen3.5-9b-128k` | 1,451.7 | **1,584.8** | **1,570.6** | **1,536.6** | **1,455.5** | **1,342.5** | **1,155.9** | **845.9** |
| `qwen3.5-4b-128k` | 2,437.2 | **2,725.4** | **2,675.0** | **2,559.0** | **2,343.0** | **2,063.7** | **1,651.0** | **1,083.0** |

#### 1.3 多路跨会话合批加速（Continuous Batching `B∈{1..8}`，总吞吐 tok/s）

| 模型 ID | 1 路 (短文) | 2 路 (倍率) | 3 路专用 (倍率) | 4 路短文 (倍率) | 8 路短文 (倍率) | HTTP(SSE) 4 路 / 8 路 | 4 路 2K / 8K | 4 路异构 `8K+3×512` |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| `qwen4-35b-a3b-128k` | 33.15 | **48.26** (`1.46×`) | **57.70** (`1.74×`) | **65.68** (`1.98×`) | **80.67** (`2.43×`) | **47.03** / **58.66**（32 GB eMMC） | **51.82**（4K） / **60.88**（`8×4K`） | **58.49**（`2K+4K+2×64`） |
| `huihui-qwen4-35b-a3b-128k` | 32.80 | **48.35** (`1.47×`) | **58.33** (`1.78×`) | **66.38** (`2.02×`) | **81.28** (`2.48×`) | **60.10** / **72.96**（64 GB EVB） | **68.88**（8 路混合） | **57.39** |
| `qwen3.6-35b-a3b-128k` | 39.51 | **59.35** (`1.50×`) | **74.52** (`1.89×`) | **84.86** (`2.15×`) | **107.32** (`2.72×`) | **78.69** / **98.00** | **81.73** / **74.50** | **79.53** |
| `huihui-qwen3.6-35b-a3b-128k-r10` | 39.40 | **59.21** (`1.50×`) | **74.84** (`1.90×`) | **84.81** (`2.15×`) | **107.09** (`2.72×`) | **78.48** / **99.06** | **81.96** / **74.85** | **79.69** |
| `minicpm-v-4.7-35b-a3b` | 23.04 | **38.67** (`1.68×`) | **51.77** (`2.25×`) | **61.89** (`2.69×`) | **86.70** (`3.76×`) | **53.39**（6 路） / **62.29** | **59.52** / **55.43** | **58.33** |
| `qwen3.8-27b-128k` | 7.31 | **13.60** (`1.86×`) | **19.75** (`2.70×`) | **25.69** (`3.51×`) | **44.31** (`6.06×`) | **24.39** / **40.40** | **24.85** / **22.75** | **23.09** |
| `qwen3.5-9b-128k` | 18.94 | **36.43** (`1.92×`) | **53.19** (`2.81×`) | **69.09** (`3.65×`) | **122.68** (`6.48×`) | **65.13** / **112.48** | **66.03** / **58.80** | **64.51** |
| `qwen3.5-4b-128k` | 33.02 | **61.60** (`1.87×`) | **88.56** (`2.68×`) | **113.50** (`3.44×`) | **191.47** (`5.80×`) | **102.68** / **169.18** | **105.15** / **88.12** | **100.83** |

#### 1.4 多核宽与物理核心绑定实测（`1-core / 2-core / 4-core`，CV + VLM 同板隔离）

全部模型均可通过 `--num_core 1 | 2 | 4` 编译并在加载期经 `core_list` 物理绑核，其余 NPU 核心可供独立 CV 进程满载运行且零跨核干扰（EVB 实测 CV + VLM 共存 `failures = 0`，跨核 mailbox 增量恒为 `0`）：

| 模型 | 核宽与绑定核心 | Prefill 2K / 64K (tok/s) | Decode 64 / 64K (tok/s) | 4 路 / 8 路总吞吐 (tok/s) | CV 并发共存实测 |
|---|---|---:|---:|---:|---|
| `qwen3.5-4b-128k` | **1-core**（`[3]`） | 826.0 / 466.4 | 15.64 / 8.79 | 56.56 / 101.10 | 核心 `[0,1]` + `[2]` 双 CV 并发 `10,501+` 帧零干扰 |
| `qwen3.5-4b-128k` | **2-core**（`[2,3]`） | 1,577.7 / 907.3 | 27.54 / 15.99 | 96.09 / 166.96 | 核心 `[0,1]` CV 并发 `7,101+` 帧零干扰 |
| `qwen3.5-4b-128k` | **4-core**（`[0,1,2,3]`） | 2,725.4 / 1,651.0 | 33.02 / 20.33 | 113.50 / 191.47 | 4 核独占满血模式 |
| `qwen3.6-35b-a3b-128k` | **2-core**（`[2,3]`） | 1,271.8 / 733.6 | 33.29 / 21.35 | 70.45 / 87.68 | 释放核心 `[0,1]` 给 CV 业务 |
| `qwen3.8-27b-128k` | **2-core**（`[2,3]`） | 267.4 / — | 5.64 / — | 18.25 / 25.64 | 释放核心 `[0,1]` 给 CV 业务 |

#### 1.5 与上游参考权重 PyTorch FP32 精度及门禁对拍

统一在 16 条中英文/数学/代码/逻辑提示 × 2 位置（`prefill` 末位 + teacher-forced `decode1` = 32 位置）上，将 CV84X6 实机全词表 Logits 与同上游参考权重 PyTorch FP32 反量化结果逐位比对：

| 模型 ID | 对比上游参考基准 | Logits 余弦均值 (`min`) | KL 散度 | Top-1 命中率 | Top-5 重合率 | 384 MiB NaN 投毒 NIAH | 静态多分辨率 ViT |
|---|---|---:|---:|---:|---:|:---:|:---:|
| `qwen3.8-27b-128k` | `RedHatAI/Qwen3.8-27B-INT4` | **`0.9999`** (`0.9995`) | **`0.00041`** | **`32/32` (`100.0%`)** | **`98.75%`** | **12/12** (2K–64K) | **6 档**（`11/11` 一致） |
| `qwen3.5-9b-128k` | `Intel/Qwen3.5-9B-int4-AutoRound` | **`0.9999`** (`0.9994`) | **`0.00043`** | **`32/32` (`100.0%`)** | `96.25%` | **12/12** (2K–64K) | **6 档**（`11/11` 一致） |
| `qwen3.5-4b-128k` | `Intel/Qwen3.5-4B-int4-AutoRound` | **`0.9999`** (`0.9997`) | **`0.00055`** | `31/32` (`96.9%`) | **`98.12%`** | **12/12** (2K–64K) | **6 档**（`11/11` 一致） |
| `qwen3.6-35b-a3b-128k` | `Intel/Qwen3.6-35B-A3B-int4-AutoRound` | **`0.9987`** (`0.9930`) | **`0.00303`** | **`32/32` (`100.0%`)** | **`98.75%`** | **12/12** (2K–64K) | **6 档**（`cos=1.0000`） |
| `huihui-qwen3.6-35b-a3b-128k-r10` | `Huihui-Qwen3.6-35B-A3B-int4-AutoRound` | **`0.9987`** (`0.9937`) | **`0.00330`** | `31/32` (`96.9%`) | `95.00%` | **12/12** (2K–64K) | **6 档**（`cos=1.0000`） |
| `minicpm-v-4.7-35b-a3b` | `openbmb/MiniCPM-V-4.7-35B-A3B-AWQ` | **`0.9985`** (`0.9934`) | **`0.00366`** | **`32/32` (`100.0%`)** | **`97.50%`** | **12/12** (2K–64K) | **SigLIP 16×/4×**（`8/8` 一致） |
| `qwen4-35b-a3b-128k` | `Qwen/Qwen4-35B-A3B`（原版 BF16） | `0.7834` (`0.4398`) | `0.9822` | `20/32` (`62.5%`) | `87.50%` | **12/12** (2K–64K) | 静态多档 ViT |
| `huihui-qwen4-35b-a3b-128k` | `Huihui-Qwen4-35B-A3B`（原版 BF16） | `0.7967` (`0.3947`) | `1.1445` | `19/32` (`59.4%`) | `84.38%` | **8/8** (2K–64K) | 静态多档 ViT |

**上下文、精度与多路加速说明：**
- **无损全栈提速机制**：在严格保证全部系数区逐字节不动的前提下，通过片上循环 PPL GDN、4 核静态 Masked FlashAttention、多层段融合、显式 `B=3` 专网及原生 `B=5..8` 静态合批，使全系对话模型 Prefill 达到 **`1.48×–2.45×`**、多路峰值合批吞吐较旧 4 路提升 **`1.54×–1.89×`**，并回收 **`0.94–1.38 GiB`** 静态 NPU ION（使 14 类非路由全 BF16 对齐后的 `MiniCPM-V-4.7-35B-A3B` 静态 ION 仍压降至 `21.35 GiB`，安全适配 32 GB 平台）。
- **动态升降档与零串台**：全部 8 款对话模型内置 `B=1..8` 共享权重静态图，随活跃请求数在 **1 个解码步**内自动并入并按需升降档（`1 → 2 → 3 → 4 → 5..8`），无需重启服务且 100% 逐 token 隔离；`qwen3.8-27b-128k` 单路支持无损 MTP-1/MTP-2 投机解码（代码场景最高 **`11.51 tok/s`**，`6/6` 逐 token 精确一致），多路时自动切换连续合批。
- **长上下文衰减特性**：`qwen4` / `huihui-qwen4` 在 `≥2K` 自动切换 Tier-2 BF16 QSA 稀疏 Top-512 注意力，**2K 至 120K 解码几乎零衰减（`27.56 → 26.19 tok/s`）**，120K Prefill 稳定 **`1,056–1,088 tok/s`**；其余 6 款采用全注意力 + 4 核静态 Split-K/Masked FA，120K Prefill 达 **`793–1,083 tok/s`**。

### 2. 向量模型（`embedding`，`/v1/embeddings`）

| 模型 ID | 模态 / 精度 / 维度 | 短文本单条 | 批处理 / 长文与图文实测 | 加载 ION | 与上游 PyTorch FP32 精度对拍 |
|---|---|---:|---|---:|---|
| `qwen3-embedding-0.6b` | 纯文本 · 全原生 BF16 · MRL 1024 维（`seq32–2048`） | **12.36 ms**（32 tok，`80.9/s`） | DP 填充合批：32 tok `batch=3` **21.34 ms**（`140.6/s`，`1.79×`）、`batch=8` **226.6 条/s**；512 tok `54.15 ms`；2048 tok `230.11 ms` | 1.35 GiB | 全点位最低余弦 **`0.999748`**（bit-exact） |
| `wemm-embedding-omni-0.9b` | 图文多模态 · 全原生 F16 · 4 核 PPL GDN · MRL 1024 维（`seq2048`） | **19.97 ms**（9 tok，`50.1/s`） | 405 tok `59.59 ms`；805 tok `120.22 ms`；1705 tok **238.11 ms**（`1.71×`）；图文 `blue` **49.36 ms**；587 tok 全图 `332.92 ms` | 1.93 GiB | 全模态最低余弦 **`0.999838`**（文本 `0.999872` / 视觉 `0.999838`） |
| `wemm-embedding-omni-3b` | 图文多模态 · 全原生 BF16 · 4 核 PPL GDN · MRL 2048 维（`seq2048`） | **60.48 ms**（9 tok，`16.5/s`） | 405 tok `135.07 ms`；805 tok `275.22 ms`（`2.04×`）；1705 tok **529.75 ms**（**`5.63×`**）；图文 `blue` **111.69 ms**；587 tok 全图 `685.99 ms` | 4.30 GiB | 全模态最低余弦 **`0.999545`**（文本 `0.999568`） |
| `siglip2-base-patch16-224` | 图文双塔（109 语言 · Sigmoid）· 原生 BF16 · 768 维（`224×224` / `seq64`） | 文本 **3.57 ms** / 图 **7.63 ms** | 图像 `b=4` `17.42 ms` / `b=8` **`26.52 ms`**（**`301.6 img/s`**）；文本 `b=8` **`11.45 ms`**（**`698.9/s`**）；外置 `EMBF v1` 词表 | 0.43 GiB (`436 MiB`) | 图 **`0.999747`** (`min 0.999621`) / 文 **`0.999961`** · Top-1 **6/6** |
| `siglip2-so400m-patch14-384` | 图文双塔（109 语言 · Sigmoid）· 原生 BF16 · 1152 维（`384×384` / `seq64`） | 文本 **13.46 ms** / 图 **58.82 ms** | 图像 `b=4` `184.06 ms` / `b=8` **`351.18 ms`**（`22.8 img/s`）；文本 `b=8` **`45.84 ms`**（`174.5/s`）；外置 `EMBF v1` 词表 | 2.09 GiB | 图 **`0.999812`** (`min 0.999731`) / 文 **`0.999943`** · Top-1 **6/6** |
| `chinese-clip-vit-base-patch16` | 中文图文双塔（Softmax）· 原生 BF16 · 512 维（`224×224` / `seq64`） | 文本 **3.28 ms** / 图 **6.39 ms** | 图像 `b=4` `16.34 ms` / `b=8` **`25.09 ms`**（**`318.9 img/s`**）；文本 `b=8` **`10.65 ms`**（**`750.9/s`**）；支持 1/2 核共存 | 0.41 GiB (`422 MiB`) | 图 **`0.999826`** (`min 0.999542`) / 文 **`0.999930`** · Top-1 **6/6** |
| `clip-vit-large-patch14` | 通用图文双塔（Softmax）· 原生 BF16 · 768 维（`224×224` / `seq77`） | 文本 **3.83 ms** / 图 **23.94 ms** | 图像 `b=4` `77.55 ms` / `b=8` **`101.65 ms`**（`78.7 img/s`）；文本 `b=8` **`13.40 ms`**（`597.1/s`） | 0.92 GiB (`942 MiB`) | 图 **`0.999656`** (`min 0.999442`) / 文 **`0.999887`** · Top-1 **6/6** |
| `clip-vit-base-patch32` | 轻量高速图文双塔（Softmax）· 原生 BF16 · 512 维（`224×224` / `seq77`） | 文本 **2.48 ms** / 图 **3.44 ms** | 图像 `b=4` `7.22 ms` / `b=8` **`11.56 ms`**（**`692.1 img/s`**）；文本 `b=8` **`7.77 ms`**（**`1,029.4/s`**） | 0.29 GiB (`300 MiB`) | 图 **`0.999658`** (`min 0.999465`) / 文 **`0.999940`** · Top-1 **6/6** |

### 3. 重排序模型（`rerank`，`/v1/rerank`）

| 模型 ID | 规格与精度 | 单条延迟 | 多批加速吞吐 | 加载 ION | 与上游 PyTorch FP32 精度对拍 |
|---|---|---:|---|---:|---|
| `qwen3-reranker-0.6b` | 全原生 BF16 四核多桶 DP 合批 + 裁切 2 行 `yes/no` 头（`seq4096`） | **19.90 ms**（`50.24 pairs/s`） | `batch=3` **50.01 ms**（`1.21×`）；`batch=4` **79.56 pairs/s**；`batch=8` **105.25 pairs/s**；长文 `s512 b=8` **331.33 ms** | 1.46 GiB | 排序 100% 一致（`rank_eq=True`，最大分差 `0.0088`） |

### 4. 语音转写模型（`asr`，`/v1/audio/transcriptions`）

均采用纯 NumPy + BLAS 稀疏梅尔离线前端（零 torch/torchaudio/kaldiio），四核共享权重静态多桶，**全部保持全网原生 BF16**。

| 模型 ID | 规格与分桶 | 实时率 (RTF) | 解码 / 音频分段实测 | 加载 ION | 与上游 PyTorch FP32 精度对拍 (CER) |
|---|---|---:|---|---:|---|
| `qwen3-asr-0.6b` | 全原生 BF16（Enc + Dec + `lm_head`），5/10/20/30/38s 五桶 | **0.0527**（`19.0×` 实时，区间 `0.0457–0.0827`） | BLAS `log_mel` 提速 `1.40×–1.55×`（30s `68.4 ms`）；3s–60s 自动分段 | 1.98 GiB | **`0.269%`**（23 段 369 s，19/23 逐字全一致） |
| `qwen3-asr-1.7b` | 全原生 BF16（Enc + Dec + `lm_head` + `right_transpose=True`），5/10/20/30/38s 五桶 | **0.1182**（`8.5×` 实时；30s **`0.0955`**，全时长提速 **`1.30×–1.33×`**） | 30s 端到端 `2,866.2 ms`；解码带宽达 `100.26 GB/s` | 4.62 GiB | **`0.345%`**（23 段 369 s，19/23 逐字全一致） |
| `fireredasr2-aed` | 全原生 BF16（Conformer Enc + Transformer Dec），5/10/20/30s 四桶 | `beam=1` **0.049–0.059**；`beam=3` **0.134–0.209** | 3s/10s/30s/60s 端到端 `195.6 / 487.9 / 1,615.9 / 3,069.4 ms`（解码带宽 `88.7–93.7 GB/s`） | 3.20 GiB | `beam=3` **`0.000%`**（24/24 同段逐字零差异；vs 官方全长参考 `0.152%`） |

### 5. 文档 OCR 与版面识别模型（`ocr` / `ocr_vl`，`/v1/ocr`）

| 模型 ID | 类型与规格 | 核心实测性能 | 加载 ION | 与上游参考精度对拍 |
|---|---|---|---:|---|
| `paddleocr-vl-1.8` | `ocr_vl` · 全原生 BF16 四核静态融合（视觉 448/560/784，`seq2048`，设备端切片嵌入 + 异步发射） | Decode **`106.3–108.2 tok/s`**（`1.18×–1.19×` 提速；公式 `418.7 ms`、简单表格 `1,204.5 ms`）；ViT 448 档 `147.4 ms` | 2.35 GiB | 6 类版面/表格/公式 `edit_dist = 0`（100% 逐字一致）；14 页全终止 CER `0.244%` |
| `ppocrv6-medium` | `ocr` · 4 核 F16 det 736 + 12 档批处理 rec（`batch∈{1,4,8,16}`）+ 4 核 BF16 `PP-DocLayoutV4` 片上驻留 | 36 行密集页：`lines` **`500.6–502.8 ms`**（`71.9 行/s`，`1.26×`）；`layout` **`554.2–554.5 ms`**（`1.24×`）；纯版面 `48.5–48.8 ms`（`1.23×`） | 2.20 GiB（峰值 2.30） | 14 页 212 行文本与双栏阅读顺序 100% 一致 |

### 6. 视觉与文本决策模型（`decisions`，`/v1/decisions`）

| 模型 ID | 规格与精度 | 推理延迟实测 | 加载 ION | 与上游 PyTorch FP32 精度对拍 |
|---|---|---|---:|---|
| `valen-decision-1.5-0.8b` | 全原生 BF16 文本骨干（4 核 PPL GDN + 原生 GELU）+ 无损 FP16→BF16 ViT（`seq2048`） | 纯文本 134 tok：**`63.79 ms`**（`3.85×`）；`urgency_repeat` **`38.76 ms`**（`5.01×`）；单图 `small_image` **`166.68 ms`**（`3.88×`）；双图 1320 tok **`865.16 ms`**（`3.55×`） | 2.40 GiB | **10/10** Top-1 一致（最大概率差 `0.0126`），目标框 **`bbox_min_iou = 0.978`**（单图 `0.9895–0.9896`、双图 `0.9814`） |

## 模型上游权重源、量化说明与编译方式

### 1. 全系 23 款模型上游权重源与是否额外量化

| 模型 ID | 上游权重源 | 相对权重源是否额外量化 | 静态图与核宽 |
|---|---|---|---|
| `qwen4-35b-a3b-128k` | `Qwen/Qwen4-35B-A3B`（官方原版 BF16，无官方 INT4） | **是（硬件容量必选）**：主干在线量化 `W4BF16` + `ple_w4.bin`（`9.83 GiB`）；头/嵌入/QSA 原生 BF16 | 257 网 / 1,246 档（支持 `--num_core 1/2/4`） |
| `huihui-qwen4-35b-a3b-128k` | `huihui-ai/Huihui-Qwen4-35B-A3B-abliterated`（原版 BF16） | **是（硬件容量必选）**：同上 | 257 网 / 1,246 档（支持 `--num_core 1/2/4`） |
| `qwen3.6-35b-a3b-128k` | `Intel/Qwen3.6-35B-A3B-int4-AutoRound`（Intel 官方认证） | **否（零二次量化）**：直通解包对称 INT4-g128 + 原生 BF16 头/嵌入/ViT | 540 网 / 1,543 档（支持 `--num_core 1/2/4`） |
| `huihui-qwen3.6-35b-a3b-128k-r10` | `YuYu1015/Huihui-Qwen3.6-35B-A3B-abliterated-int4-AutoRound` | **否（零二次量化）**：同上 | 540 网 / 1,543 档（支持 `--num_core 1/2/4`） |
| `minicpm-v-4.7-35b-a3b` | `openbmb/MiniCPM-V-4.7-35B-A3B-AWQ`（OpenBMB 原厂官方） | **否（零二次量化）**：仅路由专家 INT4，14 类非路由线性层与头/嵌入/ViT 全原生 BF16 | 334 网 / 1,312 档（支持 `--num_core 1/2/4`） |
| `qwen3.8-27b-128k` | `RedHatAI/Qwen3.8-27B-INT4`（Red Hat AI 官方认证） | **否（零二次量化）**：直通解包对称 INT4-g128，`in_proj_a/b`、头/嵌入/ViT 与整层 MTP 全原生 BF16 | 292 网 / 1,493 档（支持 `--num_core 1/2/4`） |
| `qwen3.5-9b-128k` | `Intel/Qwen3.5-9B-int4-AutoRound`（Intel 官方认证） | **否（零二次量化）**：直通解包对称 INT4-g128 + 原生 BF16 头/嵌入/ViT | 190 网 / 915 档（支持 `--num_core 1/2/4`） |
| `qwen3.5-4b-128k` | `Intel/Qwen3.5-4B-int4-AutoRound`（Intel 官方认证） | **否（零二次量化）**：同上 | 190 网 / 915 档（支持 `--num_core 1/2/4`） |
| `qwen3-embedding-0.6b` | `Qwen/Qwen3-Embedding-0.6B`（官方原版） | **否（全网原生 BF16）** | 13 网 / 53 档（支持 `--num_core 1/2/4`） |
| `wemm-embedding-omni-0.9b` | `tencent/WeMM-Embedding-Omni-0.9B`（腾讯官方原版） | **否（全网原生 F16）** | 7 网 / 41 档（支持 `--num_core 1/2/4`） |
| `wemm-embedding-omni-3b` | `tencent/WeMM-Embedding-Omni-3B`（腾讯官方原版） | **否（全网原生 BF16）** | 7 网 / 41 档（支持 `--num_core 1/2/4`） |
| `qwen3-reranker-0.6b` | `Qwen/Qwen3-Reranker-0.6B`（官方原版） | **否（全网原生 BF16）** | 12 网 / 48 档（支持 `--num_core 1/2/4`） |
| `qwen3-asr-0.6b` | `Qwen/Qwen3-ASR-0.6B`（官方原版） | **否（全网原生 BF16）** | 24 网 / 88 档（支持 `--num_core 1/2/4`） |
| `qwen3-asr-1.7b` | `Qwen/Qwen3-ASR-1.7B`（官方原版） | **否（全网原生 BF16）** | 24 网 / 88 档（支持 `--num_core 1/2/4`） |
| `fireredasr2-aed` | `FireRedTeam/FireRedASR2-AED`（官方原版） | **否（全网原生 BF16）** | 4 网 / 16 档（支持 `--num_core 1/2/4`） |
| `ppocrv6-medium` | `PaddlePaddle/PP-OCRv6` + `PaddlePaddle/PP-DocLayoutV4`（飞桨官方原版） | **否（det/rec 原生 F16，版面原生 BF16）** | 4 个 BModel / 15 档（支持 `--num_core 1/2/4`） |
| `paddleocr-vl-1.8` | `PaddlePaddle/PaddleOCR-VL-1.8`（飞桨官方原版） | **否（全网原生 BF16）** | 21 网 / 105 档（支持 `--num_core 1/2/4`） |
| `valen-decision-1.5-0.8b` | `Valen-Team/Valen-Decision-1.5-0.8B`（官方原版） | **否（全网原生 BF16 骨干 + 无损 FP16→BF16 ViT）** | 8 网 / 42 档（支持 `--num_core 1/2/4`） |
| `siglip2-base-patch16-224` | `google/siglip2-base-patch16-224`（Google 官方 Apache-2.0） | **否（全网原生 BF16，视觉 LayerNorm F32，外置 `EMBF v1` 词表）** | 2 网 / 6 档（`b=1/4/8`，支持 `--num_core 1/2/4`） |
| `siglip2-so400m-patch14-384` | `google/siglip2-so400m-patch14-384`（Google 官方 Apache-2.0） | **否（全网原生 BF16，视觉 LayerNorm F32，外置 `EMBF v1` 词表）** | 2 网 / 6 档（`b=1/4/8`，支持 `--num_core 1/2/4`） |
| `chinese-clip-vit-base-patch16` | `OFA-Sys/chinese-clip-vit-base-patch16`（阿里达摩院官方 Apache-2.0） | **否（全网原生 BF16，外置 `EMBF v1` 词表）** | 2 网 / 6 档（`b=1/4/8`，支持 `--num_core 1/2/4`） |
| `clip-vit-large-patch14` | `openai/clip-vit-large-patch14`（OpenAI 官方 MIT） | **否（全网原生 BF16，外置 `EMBF v1` 词表）** | 2 网 / 6 档（`b=1/4/8`，支持 `--num_core 1/2/4`） |
| `clip-vit-base-patch32` | `openai/clip-vit-base-patch32`（OpenAI 官方 MIT） | **否（全网原生 BF16，外置 `EMBF v1` 词表）** | 2 网 / 6 档（`b=1/4/8`，支持 `--num_core 1/2/4`） |

### 2. 编译与升级入口速查（`tpu-mlir:1.30.2-38` 容器 + `zzttzzmyswy/tpu-mlir@master`）

使用非 root 容器并挂载 `--tmpfs /tmp:rw,exec,mode=1777,size=8g`（工作目录请置于 SSD 或 `/tmp`），设置 `PYTHONPATH="/job/tpu-mlir/python:/job/tpu-mlir/python/llm:$TPUC_ROOT/python:$PYTHONPATH"` 后执行；需要 `1-core` 或 `2-core` 卷时将 `--num_core 4` 改为 `1` 或 `2`（完整容器挂载、参数与核验步骤见 [`docs/model-compilation.md`](docs/model-compilation.md)）：

```bash
# 1) 对话与多模态融合模型（支持 --num_core 1|2|4；从基卷无损升级至 B=1..8 终版卷）
python3 -u -m llm.Qwen3_5Fused4Core --model_path <HF_DIR> --out_dir <BASE_DIR> --num_core 4 -j 4 \
  --model_name qwen3.5-4b-int4_w4bf16_seq131072_cv84x6_4core_fused4.bmodel                 # 仅首次构建基卷
python3 -u -m llm.Qwen3_5Fused4Core --model_path <HF_DIR> --out_dir <EXT_DIR> --num_core 4 -j 3 \
  --extend_decode <BASE_BMODEL> --shift_build <BASE_DIR>                                    # 仅首次扩展多路
python3 -u -m llm.Qwen3_5Upgrade    --checkpoint <HF_DIR> --base <BASE_VOL> --output <OUT> --scratch <TMP> --num_core 4
python3 -u -m llm.Qwen3_6MoeUpgrade --checkpoint <HF_DIR> --base <BASE_VOL> --output <OUT> --scratch <TMP> --num_core 4
python3 -u -m llm.Qwen3_8Upgrade    --checkpoint <HF_DIR> --base <BASE_VOL> --output <OUT> --scratch <TMP> --num_core 4
python3 -u -m llm.MiniCPMV4_7Upgrade --checkpoint <HF_DIR> --base <BASE_VOL> --output <OUT> --scratch <TMP> --num_core 4 --jobs 1
python3 -u -m llm.Qwen4Upgrade      --checkpoint <HF_DIR> --base <BASE_VOL> --output <OUT> --scratch <TMP> --num_core 4 --jobs 2

# 2) 辅助与专项模型（从 Checkpoint / ONNX 直接构建，均支持 --num_core 1|2|4）
python3 -u -m llm.Qwen3EmbedFused4Core    <HF_DIR> <OUT> --quantize BF16 --workers 2 --num_core 4
python3 -u -m llm.Qwen3RerankerFused4Core <HF_DIR> <OUT> --quantize BF16 --workers 2 --num_core 4
python3 -u -m llm.WeMMOmniFused4Core      <HF_DIR> <OUT> --quantize F16  --workers 2 --num_core 4   # 3B 改为 --quantize BF16
python3 -u -m llm.ValenFused4Core         <HF_DIR> <OUT> --quantize BF16 --workers 2 --num_core 4   # 并拷入 heads.npz 与 tokenizer.json
python3 -u -m llm.Qwen3AsrFused4Core --checkpoint <HF_DIR> --output <OUT_BMODEL> --work <TMP> --encoder BF16 --decoder BF16 --group-size 128 --workers 2 --num_core 4
python3 -u tools/fireredasr2/compile_bmodel.py --onnx-dir <ONNX> --build-dir <TMP> --out-bmodel <OUT_BMODEL> --package-dir <OUT> --assets-dir <ASSETS> --chip bm1684x2 --addr-mode io_tag --enc-quantize BF16 --cross-kv-quantize BF16 --dec-quantize BF16 --jobs 2 --num_core 4
python3 -u -m llm.PPOCRv6 <DET_ONNX> <REC_ONNX> <LAYOUT_ONNX> <OUT> --precision F16 --layout-precision BF16 --num_core 4
python3 -u -m llm.PaddleOCRVL18 <HF_DIR> <OUT> --prefill BF16 --decoder BF16 --vision BF16 --workers 2 --num_core 4
python3 -u -m llm.ClipFused4Core <HF_DIR> <OUT> --num_core 4 --batches 1,4,8 --workers 3 --scratch /tmp   # 5 款 CLIP / Chinese-CLIP / SigLIP 2 统一入口
```

**加载期物理绑核（CV + VLM 共存）**：启动服务时传 `--core-list 2,3`（或 `CV84X6_CORE_LIST`），或按模型在加载接口传 `{"core_list":[2,3]}`（`1-core` 卷传 `[3]`），详见 [`docs/cv84x6-cores.md`](docs/cv84x6-cores.md)。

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
| [`docs/model-compilation.md`](docs/model-compilation.md) | 全系 23 款模型上游权重源、量化说明与编译 / 升级命令 |
| [`docs/cv84x6-cores.md`](docs/cv84x6-cores.md) | CV84X6 `1/2/4-core` 静态卷与物理核心绑定（CV + VLM 共存） |
| [`docs/admin-api.md`](docs/admin-api.md) | 管理接口 `/api/*` 的对外契约（由代码生成）：admin key 认证、错误码表、每个接口的字段与 curl 示例；离线 Swagger 在 `/api/docs` |
| [`docs/session-state-contract.md`](docs/session-state-contract.md) | 会话快照/恢复/续算契约 |
| [`docs/console-design.md`](docs/console-design.md) | 控制台视觉规范 |
| [`docs/inference-records.md`](docs/inference-records.md) | 推理记录：记录时机、字段语义、保留与隐私 |
| [`docs/decode-submission.md`](docs/decode-submission.md) | decode 提交与线性状态处理 |
| [`tools/precision/README.md`](tools/precision/README.md) | 预填充 MoE 精度问题的证据与复现 |

## 已知边界

- **贪心解码模式**：当前主流静态融合 bmodel 的 `lm_head` 内置 TPU ArgMax，同一输入得到确定性输出，采样参数不生效。
- **单板模型共存边界**：35B MoE 模型静态加载占约 `19.50–21.35 GiB` NPU ION，同一时刻只能加载一个 35B 模型（`Qwen4-35B-A3B` 与 `MiniCPM-V-4.7-35B-A3B` 均已适配 32 GB 平台）；需要与多款辅助模型或 CV 任务长期共存时推荐 `qwen3.5-9b-128k`（静态 `7.94 GiB`）或 `qwen3.5-4b-128k`（静态 `5.01 GiB`，可编译 `1-core` / `2-core` 并通过 `core_list` 与 CV 物理隔离）。
- **长上下文前缀缓存**：四核静态融合引擎已将 `Qwen4` 120K Prefill 压缩至约 1.9 分钟（`1,056–1,088 tok/s`）、`Qwen3.6` 120K 约 2.6 分钟（`793+ tok/s`），多轮对话继续借助 Host RAM 前缀缓存实现亚秒级复热。
- **全系静态多档视觉编码器**：全部多模态对话模型均采用 `0` 动态子网的静态多档 BF16 视觉编码器，彻底规避动态视觉子网（`sg_api_dynamic_fullnet`）在闭源固件侧的 C906 同步死锁与 64 GB 地址盲区；旧动态 ViT 仍保留四层故障隔离护栏。
- **不要在 NPU 进程执行中途强杀它**（`pkill`/`kill -9`），会卡死 TPU；停服务用 SIGTERM。
- **原始 PNG 间歇性驱动超时**未稳定复现、未定位，见
  [`docs/session-state-contract.md`](docs/session-state-contract.md) 末节。

版本变更看 [releases](https://github.com/sophgo/sophon-tools/releases)——
自 v26.11.30 起本服务随 sophon-tools 统一发版，最新安装包与版本清单见该 release 说明；
私有仓库 `zzttzzmyswy/cv84x6-llm-server` 的 releases 保留同步镜像与历史版本追溯。
