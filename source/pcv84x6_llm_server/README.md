# CV84X6 离线 LLM 推理服务

在 CV84X6（8×Cortex-A55 + Sophon NPU）上运行的**完全离线**多模型推理服务：OpenAI 兼容 API +
Web 管理页 + VLM 图片输入 + 多会话并发 + 多模型/Agent 进程管理。推理走自研纯 bmrt C++ 四核静态融合引擎
（`native/`，不依赖 sail / torch / torchaudio），内置分词、音频前端与图像预处理。

- **模型覆盖**：官方 DFSS 目录已支持 **18 款**四核优化模型，覆盖对话/VLM、文本与图文向量、重排序、语音转写、文档 OCR/版面识别与视觉决策 6 大类（详表见下文）
- **轻量零外部 ML 依赖**：板上只需系统 Python 3.10 与 `libsophon`，不安装 torch/sail
- **进程隔离与并发**：每个模型独立 worker 进程，对话模型支持零拷贝多槽并发与前缀缓存；`Qwen3.8-27B / Qwen3.5-9B / Qwen3.5-4B` 支持跨会话合批解码（Continuous Batching `B∈{2,4}`，最高 4 路并发拉升至 `3.36×` 总输出吞吐，其中 `Qwen3.8-27B` 单路保留 MTP-1 投机加速），其余模型默认并发上限 3，支持多辅助模型同板共存

设计取舍见 [`docs/DESIGN.md`](docs/DESIGN.md)，面向使用者的完整说明在服务内的「文档」页。
Qwen4-35B-A3B 的部署、运行库与架构说明见[设备接入说明](docs/qwen4.md)。

## 安装（arm64 deb）

```bash
sudo apt install ./cv84x6-llm-server_0.6.70_arm64.deb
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

以下均为 **CV84X6（4 核 NPU，libsophon + 统一四核融合引擎，v0.6.70 目录）** 实机实测数据（测试设备：64 GB 10160 / EVB 与 32 GB 10152；所有生产模型均满足 `host mem size = 0`、384 MiB NaN 投毒门禁与卸载 ION 归 `0 B`）。

### 1. 对话与多模态大模型（`chat`，`/v1/chat/completions`）

全部支持 **128K 上下文、视觉多模态输入、多槽并发与前缀缓存**（`prefix_cache`）。

| 模型 ID | 架构与量化 | 短文 Decode | 长文 Decode (64K / 120K) | Prefill 吞吐 (2K / 8K) | 静态 / 峰值 ION | 推荐内存与说明 |
|---|---|---:|---:|---:|---:|---|
| `qwen4-35b-a3b-128k` | MoE W4BF16 + CPU PLE W4 + Tier-2 QSA | **39.7 tok/s**（eMMC 2G `37.1`） | **30.0 / 29.4 tok/s**（4K `30.8`） | **677 / 664 tok/s**（40K `663`） | 20.2 / 22.8 GiB（32 GB 回退 `19.3 GiB`） | 64 GB 全 DDR；32 GB 可启用 eMMC 2G 缓存 |
| `huihui-qwen4-35b-a3b-128k` | Abliterated MoE W4BF16 + CPU PLE W4 + Tier-2 QSA | **39.6 tok/s**（eMMC 2G `37.3`） | **30.4 / 29.6 tok/s**（4K `31.2`） | **681 / 675 tok/s**（40K `674`） | 20.2 / 22.8 GiB | 同上，默认附带 `ple_trans_v1.bin` 优化 eMMC 预读 |
| `qwen3.6-35b-a3b-128k` | MoE W4BF16 + Even/Odd Split-K FA | **47.7 tok/s** | **29.4 tok/s**（64K） | **752–764 tok/s**（2K–8K） | 20.1 / 21.4 GiB | 32 GB / 64 GB 单模型主力 |
| `huihui-qwen3.6-35b-a3b-128k-r10` | Abliterated MoE W4BF16 + Split-K FA | **48.0 tok/s** | **29.5 tok/s**（64K） | **769 / 767 tok/s**（4K `775`） | 20.1 / 21.4 GiB | 32 GB / 64 GB 单槽实测通过，较旧版直省 3+ GiB |
| `minicpm-v-4.7-35b-a3b` | MoE W4BF16 + Split-K FA + SigLIP 4x/16x + `B∈{2,4}` 合批 | **48.0 tok/s**（4 路合批原生 **77.1** / 异构 **74.6** / SSE **72.8 tok/s**；图文四路 **75.9**） | **29.5 tok/s**（64K；32K `36.2`；4 路 8K 合批 **66.2 tok/s**） | **787–803 tok/s**（4K 峰值） | 19.8 / 21.1 GiB | 32 GB / 64 GB 多模态视觉主力（支持 4 路并发） |
| `qwen3.8-27b-128k` | Dense AutoRound INT4 + W4 `lm_head` + MTP-1 + `B∈{2,4}` 合批 | **8.23 tok/s**（MTP-1 **10.32**；4 路合批 **27.69** / SSE **25.72 tok/s**） | **6.17 tok/s**（64K；4 路 8K 合批 **24.56 tok/s**） | **319.4 tok/s**（2K） | 17.15 / 19.73 GiB（4×8K；64K 单槽 `21.16 GiB`） | 64 GB 推荐（32 GB 4×8K 推算余 `4.02 GiB`）；单路 MTP-1 ↔ 4 路合批（`3.36×` 总吞吐）无缝切换 |
| `qwen3.5-9b-128k` | Dense AutoRound INT4 + W8 `lm_head` + `B∈{2,4}` 合批 | **22.6 tok/s**（4 路合批 **75.0** / SSE **71.3 tok/s**） | **15.7 tok/s**（64K；4 路 8K 合批 **63.4 tok/s**） | **1002 / 972 tok/s**（4K `993`） | 6.89 / 8.89 GiB | 32 GB / 64 GB；支持 4 路连续合批（`3.32×` 总吞吐），可与多辅助模型共存 |
| `qwen3.5-4b-128k` | Dense AutoRound INT4 + W8 `lm_head` + `B∈{2,4}` 合批 | **39.1 tok/s**（4 路合批 **114.1** / SSE **108.5 tok/s**） | **22.1 tok/s**（64K；4 路 8K 合批 **89.9 tok/s**） | **1399 / 1347 tok/s**（4K `1389`） | 4.35 / 6.35 GiB | 32 GB 轻量首选；支持 4 路连续合批（`2.94×` 总吞吐，9B+4B 同载 `11.24 GiB`） |

> 注：除 `qwen3.8-27b` 与 `qwen3.5-9b/4b` 括号内标注的多路合批总吞吐外，以上为 `10160`（64 GB）或 `10152`（32 GB）单流实测；`qwen4` 与 `huihui-qwen4` 的 10.56 GB `ple_w4.bin` 默认驻留 Host RAM（64 GB）或 eMMC 2 GiB 缓存（32 GB），不占用 NPU ION。三款合批稠密模型默认并发为 2，在设置页调至 4 即可跑满 4 路合批（`qwen3.8-27b-128k` 4 并发默认上限 `21,184 MiB` 已直接覆盖 4×8K；`qwen3.5-9b` 跑 4×4K/8K 时同步调高单模型显存上限即可）。

### 2. 向量模型（`embedding`，`/v1/embeddings`）

| 模型 ID | 模态 / 量化 / 维度 | 短文本单条 | 批处理 / 长文与图文实测 | 加载 ION | FP32 精度对拍 |
|---|---|---:|---|---:|---|
| `qwen3-embedding-0.6b` | 纯文本 · BF16 · MRL 1024 维（`seq32–2048`） | **13.16 ms**（32 tok） | 32 tok `batch=8`：**222.96 条/s**（原生 1/4/8 批） | ~1.17 GiB | 最低余弦 **0.999387**（993 维 MRL） |
| `wemm-embedding-omni-0.9b` | 图文多模态 · F16 · MRL 1024 维（`seq2048`） | **24.62 ms**（9 tok，`40.6/s`） | 1705 tok `411.13 ms`；256² 图文 **63.68 ms**（`15.7/s`）；587 tok 全图 `409.54 ms` | 1.73 GiB | 最低余弦 **0.999837**（65/65 维 MRL） |
| `wemm-embedding-omni-3b` | 图文多模态 · W8BF16 · MRL 2048 维（`seq2048`） | **33.32 ms**（9 tok，`30.0/s`） | 1705 tok `586.31 ms`；256² 图文 **91.92 ms**（`10.9/s`）；587 tok 全图 `645.77 ms` | 2.67 GiB | 最低余弦 **0.999151**（78/78 维 MRL） |

### 3. 重排序模型（`rerank`，`/v1/rerank`）

| 模型 ID | 规格与量化 | 单条延迟 | 批处理吞吐 | 加载 ION | 精度对拍 |
|---|---|---:|---|---:|---|
| `qwen3-reranker-0.6b` | BF16 四核多桶批处理 + 裁切 2 行 `yes/no` 头（`seq4096`） | **20.29 ms**（`49.29 pairs/s`） | `batch=4`：**78.84 pairs/s**；`batch=8`：**104.60 pairs/s** | 1.46 GiB | vs FP32 `Kendall τ-b = 1.0`、`nDCG@4 = 1.0`（最大分差 `0.0043`） |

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
- **版本号唯一来源**：包版本来自 `app/__init__.py`（当前 0.6.70），`release.sh` 只校验不修改。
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
