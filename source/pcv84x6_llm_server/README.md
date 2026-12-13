# CV84X6 离线 LLM 推理服务

在 CV84X6（8×Cortex-A55 + Sophon NPU）上运行的**完全离线**多模型推理服务：OpenAI 兼容 API +
Web 管理页 + VLM 图片输入 + 多会话并发 + 多模型/Agent 进程管理。推理走自研纯 bmrt C++ 四核静态融合引擎
（`native/`，不依赖 sail / torch / torchaudio），内置分词、音频前端与图像预处理。

- **模型覆盖**：官方 DFSS 目录已支持 **18 款**四核优化模型，覆盖对话/VLM、文本与图文向量、重排序、语音转写、文档 OCR/版面识别与视觉决策 6 大类（详表见下文）
- **轻量零外部 ML 依赖**：板上只需系统 Python 3.10 与 `libsophon`，不安装 torch/sail
- **进程隔离与并发**：每个模型独立 worker 进程，全部 8 款对话模型（含 3 款 Dense 与 5 款 35B-A3B MoE）均支持零拷贝多槽并发、前缀缓存与跨会话权重复用合批解码（Continuous Batching `B∈{1,2,4}`，Dense 4 路总吞吐最高 `3.36×`、35B MoE 4 路总吞吐最高 `1.69×`）

设计取舍见 [`docs/DESIGN.md`](docs/DESIGN.md)，面向使用者的完整说明在服务内的「文档」页。
Qwen4-35B-A3B 的部署、运行库与架构说明见[设备接入说明](docs/qwen4.md)。

## 安装（arm64 deb）

```bash
sudo apt install ./cv84x6-llm-server_0.6.71_arm64.deb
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

以下均为 **CV84X6（4 核 NPU，libsophon + 统一四核融合引擎，v0.6.71 目录）** 实机实测数据（测试设备：64 GB 10160 / EVB 与 32 GB 10152；所有生产模型均满足 `host mem size = 0`、384 MiB NaN 投毒门禁与卸载 ION 归 `0 B`）。

### 1. 对话与多模态大模型（`chat`，`/v1/chat/completions`）

全部支持 **128K 上下文、视觉多模态输入、Host RAM 前缀缓存与跨会话权重复用合批解码（Continuous Batching `B∈{1,2,4}`）**。

#### 1.1 不同上下文单路 Decode 速度（tok/s）

| 模型 ID | 架构与量化 | 短文 (≤256) | 2K | 4K | 8K | 16K | 32K | 64K | 120K | 静态 / 峰值 ION |
|---|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| `qwen4-35b-a3b-128k` | MoE W4BF16 + CPU PLE W4 + Tier-2 QSA | **39.7**（eMMC 2G `37.1`） | 30.7 | 30.8 | 30.8 | 30.5 | 30.4 | **30.0** | **29.4** | 20.4 / 24.7 GiB |
| `huihui-qwen4-35b-a3b-128k` | Abliterated MoE W4BF16 + CPU PLE W4 + Tier-2 QSA | **39.6**（eMMC 2G `37.3`） | — | 31.2 | — | — | — | **30.4** | **29.6** | 20.4 / 24.7 GiB |
| `qwen3.6-35b-a3b-128k` | MoE W4BF16 + Even/Odd Split-K FA | **48.0** | 47.4 | 46.0 | 44.7 | 41.2 | 36.1 | **29.4** | — | 20.1 / 21.6 GiB |
| `huihui-qwen3.6-35b-a3b-128k-r10` | Abliterated MoE W4BF16 + Split-K FA | **48.0** | — | — | — | — | — | **29.5** | — | 20.1 / 21.6 GiB |
| `minicpm-v-4.7-35b-a3b` | MoE W4BF16 + Split-K FA + SigLIP 4x/16x | **48.0** | 46.6 | 45.6 | 44.1 | 40.9 | 36.2 | **29.5** | — | 19.8 / 21.1 GiB |
| `qwen3.8-27b-128k` | Dense INT4 + W4 `lm_head` + MTP-1 | **8.23**（MTP **10.32**） | 8.17 | 8.08 | 7.92 | 7.61 | 7.07 | **6.17** | — | 17.15 / 19.73 GiB |
| `qwen3.5-9b-128k` | Dense INT4 + W8 `lm_head` | **22.6** | 22.5 | — | 21.6 | 20.5 | 18.6 | **15.7** | — | 6.89 / 8.89 GiB |
| `qwen3.5-4b-128k` | Dense INT4 + W8 `lm_head` | **39.1** | 38.6 | — | 36.0 | 33.1 | 28.4 | **22.1** | — | 4.35 / 6.35 GiB |

#### 1.2 不同上下文 Prefill 吞吐（tok/s）

| 模型 ID | 2K | 4K | 8K | 16K | 32K | 40K / 64K | 120K |
|---|---:|---:|---:|---:|---:|---:|---:|
| `qwen4-35b-a3b-128k` | **683** | **664** | 663–670 | 663–670 | 663–670 | **663**（40K） | **663** |
| `huihui-qwen4-35b-a3b-128k` | **681** | 673–681 | 673–681 | 673–681 | 673–681 | **673**（40K） | — |
| `qwen3.6-35b-a3b-128k` | **754** | **764** | **749** | **724** | **613** | **482**（64K） | — |
| `huihui-qwen3.6-35b-a3b-128k-r10` | **769** | **775** | **767** | — | — | — | — |
| `minicpm-v-4.7-35b-a3b` | **795** | **804** | **786** | **736** | **642** | **491**（64K） | — |
| `qwen3.8-27b-128k` | **319** | **315** | **306** | **289** | **273** | **241**（64K） | — |
| `qwen3.5-9b-128k` | **1002** | **993** | **972** | **931** | — | **712**（64K） | — |
| `qwen3.5-4b-128k` | **1399** | **1389** | **1347** | **1269** | — | **895**（64K） | — |

#### 1.3 多路跨会话合批加速（Continuous Batching `B∈{1,2,4}`，总吞吐 tok/s）

| 模型 ID | 1 路 (短文) | 2 路总吞吐 (倍率) | 3 路借 B=4 (倍率) | 4 路短文总吞吐 (倍率) | 4 路 HTTP(SSE) | 4 路 2K / 8K | 4 路异构 `8K+3×512` |
|---|---:|---:|---:|---:|---:|---:|---:|
| `qwen4-35b-a3b-128k` | 39.1 | **51.4** (`1.32×`) | **49.7** (`1.28×`) | **65.5** (`1.69×`；eMMC `65.4`) | **62.3** | **46.7** (`1.52×`) / **47.0** (`1.53×`) | **57.6** |
| `huihui-qwen4-35b-a3b-128k` | 38.9 | **51.7** (`1.33×`) | **50.0** (`1.29×`) | **65.5** (`1.69×`) | **62.2** | — | — |
| `qwen3.6-35b-a3b-128k` | 48.0 | **57.7** (`1.20×`) | **59.0** (`1.23×`) | **76.2** (`1.59×`) | **72.8** | **74.7** (`1.58×`) / **68.5** (`1.53×`) | **74.2** (`1.66×`) |
| `huihui-qwen3.6-35b-a3b-128k-r10` | 48.0 | **57.7** (`1.20×`) | — | **76.2** (`1.59×`) | **72.0** | — | — |
| `minicpm-v-4.7-35b-a3b` | 46.8 | **57.0** (`1.22×`) | **59.0** (`1.26×`) | **77.1** (`1.65×`；图文 `75.9`) | **72.8** | **72.4** (`1.58×`) / **66.2** (`1.52×`) | **72.6** |
| `qwen3.8-27b-128k` | 8.20 | **15.2** (`1.87×`) | **21.0** (`2.59×`) | **27.7** (`3.36×`) | **25.7** | **27.1** (`3.32×`) / **24.6** (`3.11×`) | **26.8** (`3.30×`) |
| `qwen3.5-9b-128k` | 22.6 | **41.9** (`1.86×`) | **57.1** (`2.54×`) | **75.0** (`3.32×`) | **71.3** | **72.0** / **63.4**（4K `69.0`） | **71.0** |
| `qwen3.5-4b-128k` | 38.8 | **67.3** (`1.73×`) | **89.8** (`2.29×`) | **114.1** (`2.94×`) | **108.5** | **108.6** / **89.9**（4K `99.6`） | **106.8** |

**上下文与多路加速说明：**
- **自动合批与升降档**：全部 8 款对话 BModel 内置 `B∈{1,2,4}` 共享权重静态图，推理期随活跃请求数自动切换（1 路→`B=1`，2 路→`B=2`，3 路借道 `B=4` 并掩码隔离空槽，4 路→`B=4`，超出 4 路排队轮入），**无需重启服务**；新请求在 **1 个解码步**内并入当前批次，100% 逐 token 隔离零串台。`qwen3.8-27b-128k` 单路自动启用无损 MTP-1（`10.32 tok/s`），多路时自动切合批，回落单路自动恢复。
- **Dense vs MoE 多路倍率**：Dense 模型（4B/9B/27B）全层权重完全跨会话复用，4 路总吞吐达 **`2.94×–3.36×`**；35B-A3B MoE 的共享投影/路由/共享专家/`lm_head` 合批复用、独立路由专家逐槽走精确单行算子，4 路总吞吐达 **`1.59×–1.69×`**（`qwen4` eMMC 2G 缓存模式下 4 路同样保持 `65.4 tok/s`）。
- **长上下文解码衰减特性**：`qwen3.6` / `minicpm-v-4.7` / `qwen3.5` / `qwen3.8` 采用全注意力 + 4 核 Even/Odd Split-K FA，64K 仍保持高带宽（35B MoE 约 `102 GB/s`、`29.4–29.5 tok/s`）；`qwen4` / `huihui-qwen4` 在 ≤1.5K 走全注意力（`38.2–39.7 tok/s`），≥2K 自动切换 Tier-2 QSA 稀疏 Top-512 注意力，**2K 至 120K 解码速度几乎零衰减（`30.8 → 29.4 tok/s`）**。
- **口径与内存**：表 1.3 主列为 C-API 原生实测总吞吐，`HTTP(SSE)` 列为 OpenAI 流式接口共同窗口总吞吐；`Huihui` 变体与对应基础版同构同速；`qwen4` 的 10.56 GB `ple_w4.bin` 驻留 Host RAM 或 eMMC 2 GiB 缓存，不占 NPU ION。

### 2. 向量模型（`embedding`，`/v1/embeddings`）

| 模型 ID | 模态 / 量化 / 维度 | 短文本单条 | 批处理 / 长文与图文实测 | 加载 ION | FP32 精度对拍 |
|---|---|---:|---|---:|---|
| `qwen3-embedding-0.6b` | 纯文本 · BF16 · MRL 1024 维（`seq32–2048`） | **13.16 ms**（32 tok，`76.0/s`） | 32 tok `batch=8`：**222.96 条/s**（`2.93×` 多批加速，原生 1/4/8 批） | ~1.17 GiB | 最低余弦 **0.999387**（993 维 MRL） |
| `wemm-embedding-omni-0.9b` | 图文多模态 · F16 · MRL 1024 维（`seq2048`） | **24.62 ms**（9 tok，`40.6/s`） | 1705 tok `411.13 ms`；256² 图文 **63.68 ms**（`15.7/s`）；587 tok 全图 `409.54 ms` | 1.73 GiB | 最低余弦 **0.999837**（65/65 维 MRL） |
| `wemm-embedding-omni-3b` | 图文多模态 · W8BF16 · MRL 2048 维（`seq2048`） | **33.32 ms**（9 tok，`30.0/s`） | 1705 tok `586.31 ms`；256² 图文 **91.92 ms**（`10.9/s`）；587 tok 全图 `645.77 ms` | 2.67 GiB | 最低余弦 **0.999151**（78/78 维 MRL） |

### 3. 重排序模型（`rerank`，`/v1/rerank`）

| 模型 ID | 规格与量化 | 单条延迟 | 多批加速吞吐 | 加载 ION | 精度对拍 |
|---|---|---:|---|---:|---|
| `qwen3-reranker-0.6b` | BF16 四核多桶批处理 + 裁切 2 行 `yes/no` 头（`seq4096`） | **20.29 ms**（`49.29 pairs/s`） | `batch=4`：**78.84 pairs/s**（`1.60×`）；`batch=8`：**104.60 pairs/s**（`2.12×`） | 1.46 GiB | vs FP32 `Kendall τ-b = 1.0`、`nDCG@4 = 1.0`（最大分差 `0.0043`） |

### 4. 语音转写模型（`asr`，`/v1/audio/transcriptions`）

均采用纯 NumPy 稀疏梅尔离线前端（零 torch/torchaudio/kaldiio），四核共享权重多桶。

| 模型 ID | 规格与分桶 | 实时率 (RTF) | 解码速度 / 音频分段 | 加载 ION | 精度对拍 (CER) |
|---|---|---:|---|---:|---|
| `qwen3-asr-0.6b` | BF16 Enc / W8 Dec，5/10/20/30/38s 五桶 | **0.0414** | **90.55 tok/s**（3s–60s 自动分段） | 1.50 GiB | `0.247%`（18 条 399 s 实测） |
| `qwen3-asr-1.7b` | W8 Enc / W8 Dec，5/10/20/30/38s 五桶 | **0.0781** | **45.82 tok/s**（3s–60s 自动分段） | 2.98 GiB | `0.070%`（18 条 399 s 实测） |
| `fireredasr2-aed` | BF16 Enc / W8 Dec，5/10/20/30s 四桶 | **0.0359–0.0445** | **164–179 tok/s**（最长 30s/段） | 2.87 GiB | `0.000%`（24/24 与官方 PyTorch 零损一致） |

### 5. 文档 OCR 与版面识别模型（`ocr` / `ocr_vl`，`/v1/ocr`）

| 模型 ID | 类型与规格 | 核心实测性能 | 加载 ION | 精度与能力 |
|---|---|---|---:|---|
| `paddleocr-vl-1.8` | `ocr_vl` · W8-ViT/PF + W4-Dec 四核融合（视觉 448/560/784，`seq2048`） | Decode **154.11 tok/s**；ViT **159.81 ms** | 1.93 GiB | 表格 `47/47` 单元格全中，支持表格/公式/版面转 OTSL/Markdown |
| `ppocrv6-medium` | `ocr` · 4 核 F16 det 736 + 12 档批处理 rec（`batch∈{1,4,8,16}`）+ 4 核 BF16 `PP-DocLayoutV4` | 36 行密集页：`lines` **625.96 ms**；`layout`（含四边形矫正 + D²RO）**704.78 ms** | 峰值 2.31 GiB | 14 页 212 行与双栏 `15/15` 阅读顺序全一致 |

### 6. 视觉与文本决策模型（`decisions`，`/v1/decisions`）

| 模型 ID | 规格与量化 | 推理延迟实测 | 加载 ION | 精度对拍 |
|---|---|---|---:|---|
| `valen-decision-1.5-0.8b` | MIXED（首尾 BF16 / 中间 W8）+ FP16→BF16 ViT 四核多桶融合（`seq2048`） | 纯文本 134 tok：**239.28 ms**；双图 1320 tok：**1418.02 ms**（9 例中位提速 `3.01×`） | 1.92 GiB | 12/12 决策与官方 FP32 全一致（最大概率差 `0.0136`） |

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

## sophon-tools 统一构建（本仓库内出包）

本目录已接入 sophon-tools 统一 Docker 出包（在仓库根执行）：

```bash
bash release.sh --project pcv84x6_llm_server   # 单项目（推荐，约 2–7 分钟，首次较慢）
bash release.sh                                 # 全量（含本目录，失败隔离）
cd source/pcv84x6_llm_server && bash release.sh arm64   # 宿主直接调用（需 node/pip3/dpkg-deb）
```

- 产物：`output/pcv84x6_llm_server/cv84x6-llm-server_<ver>_arm64.deb` + `.sha256`，
  计入根 `output/MANIFEST.txt` 与 `.build-status.txt`。只支持 arm64；`all` 等同 arm64。
- 引擎库与 qwen3_5 基础配置是**固定输入**（`build/inputs/`，SHA256 校验，来源与重建方式见
  [`build/README.md`](build/README.md)）；Web 控制台从 `web/` 源码 + lockfile 现场构建；
  vendored Python 依赖按 `requirements-vendor-lock.txt` 锁定（= 官方 v0.6.38 实发版本）。
- **版本号唯一来源**：包版本来自 `app/__init__.py`（当前 0.6.72），`release.sh` 只校验不修改。
- 源码来源：本目录自 v0.6.38 起就是**本仓库的源码**，不再是私有仓库的快照。
  `build/source-commit.txt` 记录构建所用提交（指向本仓库 `sophgo/sophon-tools`），
  包内 `COMMIT` 与之一致；历史上游导入来源见 [`build/README.md`](build/README.md)。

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
- **单板模型共存边界**：35B MoE 模型加载占约 `19.8–20.2 GiB` NPU ION，同一时刻只能加载一个 35B 模型；需要与多款辅助模型同板长期共存时推荐 `qwen3.5-9b-128k`（`6.87 GiB`）或 `qwen3.5-4b-128k`（`4.34 GiB`）。
- **长上下文前缀缓存**：四核静态融合引擎已将 120K Prefill 缩短至约 3 分钟（`665+ tok/s`），多轮对话可继续借助 Host RAM 前缀缓存实现亚秒级复热。
- **历史动态图 MoE 预填充误差**：旧版动态 bmodel 的多 token MoE 误差分析保留于 [`tools/precision/README.md`](tools/precision/README.md)；当前四核静态融合版已改用零权重静态 A16MatMul 路径消除该问题。
- **不要在 NPU 进程执行中途强杀它**（`pkill`/`kill -9`），会卡死 TPU；停服务用 SIGTERM。
- **原始 PNG 间歇性驱动超时**未稳定复现、未定位，见
  [`docs/session-state-contract.md`](docs/session-state-contract.md) 末节。

版本变更看 [releases](https://github.com/sophgo/sophon-tools/releases)——
自 v26.11.30 起本服务随 sophon-tools 统一发版，最新安装包与版本清单见该 release 说明；
v0.6.38 及更早的历史版本在私有仓库 `zzttzzmyswy/cv84x6-llm-server` 的 releases 里，仅供追溯。
