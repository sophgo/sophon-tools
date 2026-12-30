# CV84X6 离线 LLM 推理服务（v1.0.0 纯 GGUF 架构）

在 CV84X6（8×Cortex-A55 + 4 核 Sophon NPU）上运行的**完全离线**多模态 AI 推理服务：OpenAI 兼容 API + Web 管理控制台 + RAG 知识库 + MCP 服务 + 内置 Agent 管理。

自 **`v1.0.0`** 起，服务彻底移除历史 BModel / `libbmrt` / `native/` 静态编译引擎，全面切换至 **`llama.cpp` + `whisper.cpp` + [`cv84x6-gguf-jit`](https://github.com/zfsopv/cv84x6-gguf-jit)（`libggml-cv84x6.so` v1.4.1）纯 GGUF 原生 JIT 生态**：

- **零编译直跑社区 `.gguf`**：直接加载单文件 / 多分片 `.gguf`（及多模态 `mmproj.gguf`、Whisper `ggml-*.bin`），自动从 GGUF 头部解析架构、模态与上下文长度，**免离线编译、免手工提供 tokenizer / config 目录**。
- **全 5 大类一期模态原生上 NPU**：
  - **大语言模型 / 多模态（`chat`）**：OpenAI `/v1/chat/completions`（SSE 流式、真随机采样 `temperature`/`top_p`/`top_k`/`repeat_penalty`/`seed`、Tool Calling、思考模式与 VLM 图像理解）；
  - **向量嵌入（`embedding`）**：`/v1/embeddings`（支持纯文本与 `WeMM-Embedding-Omni` 图文多模态向量）；
  - **语义重排（`rerank`）**：`/v1/rerank`（智能识别已归一化 `Qwen3-Reranker` 与 raw logit 架构，避免双重 sigmoid）；
  - **语音识别（`asr`）**：`/v1/audio/transcriptions`（同时支持 `llama.cpp` `Qwen3-ASR` GGUF 与 `whisper.cpp` 引擎）；
  - **文档 OCR（`ocr`）**：`/v1/ocr`（兼容 `lines` / `layout` / `vl` 三模式，由 VLM GGUF 原生驱动）；
  - **预留扩展槽位**：进程监督器已预留 `audio.cpp`（`/v1/audio/speech`）与 `stable-diffusion.cpp`（`/v1/images/generations`）接口（当前返回 `501`），供后续版本平滑接入。
- **运行时物理绑核与多芯协同**：同一份 `.gguf` 无需重编，加载时即可在 Web 设置或 API 中配置 **`1 / 2 / 4-core` 物理核组**（`CV84X6_CORE_LIST`，如 2 核对话 + 2 核辅助模型并发零干扰）及双芯 / 四芯 **`TP` / `PP`** 并行模式。
- **官方 DFSS GGUF 目录 + 自定义扫描**：内置 **24 款**已实硅验收的官方 DFSS GGUF 一键拉取与 SHA-256 校验（另有 5 款预留扩展模型只读展示），亦支持 URL 直链或手工放入 `<数据目录>/models/<模型名>/*.gguf` 自动发现。
- **单包离线交付**：安装包自包含 `llama-server`、`whisper-server`、`libggml-cv84x6.so`（`v1.4.1`）、Python Web 运行时与静态前端，仅依赖板上系统库与 `sophon-soc-libsophon`，全程不联网。

---

## 安装与从 v0.6.x 原地升级（arm64 `.deb`）

```bash
# 下载并校验（以 v1.0.0 为例）
sha256sum -c SHA256SUMS

# 全新安装或从 v0.6.x 原地离线升级（一条命令完成）
sudo apt-get install -y --no-install-recommends ./cv84x6-llm-server_1.0.0_arm64.deb
```

| 操作 | 命令 | 数据与配置 |
|---|---|---|
| 全新安装 / 原地升级 | `sudo apt-get install -y --no-install-recommends ./cv84x6-llm-server_1.0.0_arm64.deb` | 自动替换 `/opt/sophgo/cv84x6_llm_server/`，**完整保留** `etc/server.env`、管理密码、API Key、知识库、Agent、推理记录与日志 |
| 卸载 | `sudo apt-get remove cv84x6-llm-server` | 停服务、删程序，保留配置与 `/data/cv84x6_llm_server/` |
| 彻底卸载 | `sudo apt-get purge cv84x6-llm-server` | 删除配置，**默认仍保留 `/data/cv84x6_llm_server/`** 并打印手动清理命令 |
| 状态核验 | `curl -s http://127.0.0.1:8000/healthz`、`systemctl status cv84x6-llm`、`journalctl -u cv84x6-llm -n 80` | 正常返回 `{"ok":true,"version":"1.0.0","loaded":...}` |

### 从 `v0.6.x`（BModel 时代）升级须知

- **平滑保数据**：`v0.6.x → v1.0.0` 原地升级约释放 `105 MB` 程序空间（移除了旧 `native/` 与 `libcv84x6_llm.so`），用户配置、管理密码、所有 API Key、RAG 知识库、已安装的 Agent 与历史记录 **100% 保留**。
- **旧 `.bmodel` 只读告警、绝不自动删除**：系统扫描到 `<数据目录>/models/` 下遗留的 `.bmodel` 目录时，会在 Web「模型」页顶部展示黄色只读提示卡片，并在 `GET /api/models` 返回 `legacy_bmodels` 列表；尝试加载旧 `.bmodel` 返回 HTTP `409`，**绝不自动删除任何旧权重文件**。请拉取对应 GGUF 模型后，按需自行清理旧 `.bmodel` 释放磁盘空间。
- *(注：跨大版原地 `dpkg` 升级时，已删除的旧 Python 目录因曾含 `__pycache__` 可能输出若干无害的 `dpkg: warning: unable to delete old directory ... Directory not empty` 提示，不影响运行。)*

---

## 快速上手

1. 浏览器打开 `http://<板卡IP>:8000`（首次默认管理密码 `admin`，升级沿用原密码）。
2. 进入「**模型**」页：从官方 DFSS GGUF 目录一键下载（自动校验 SHA-256），或通过 URL 直链 / 手工拷贝任意 `.gguf`（含分片与可选 `mmproj`）到 `/data/cv84x6_llm_server/models/<模型名>/` 后点击「重新扫描目录」。
3. 点击「**设置**」可按需调整 `1/2/4-core` 物理核组、多芯 `TP/PP`、上下文长度覆盖、空闲自动卸载与内存上限；点击「**加载**」即可在「对话测试」「应用演示」或经 OpenAI 兼容 `/v1/*` 接口调用。
4. 进入「**API Key**」页创建调用密钥，或在「**Agent**」页一键管理内置 **PicoClaw / opencode / OpenClaw**。

---

## 官方 DFSS GGUF 目录一览（24 款可用 + 5 款架构预留）

### 可直接下载与加载（24 款，均含 SHA-256 校验）

| 类别 | 模型 ID | 量化 | 文件体积 | 接口 |
|---|---|---|---:|---|
| **大语言模型 / VLM** (18) | `Qwen3-0.6B` | `Q4_K_M` | `378 MiB` | `/v1/chat/completions` |
| | `Qwen3.5-4B` (+ `mmproj`) | `Q4_K_M` | `3.18 GiB` | `/v1/chat/completions`, `/v1/ocr` |
| | `Qwen3-8B` | `Q4_K_M` | `4.68 GiB` | `/v1/chat/completions` |
| | `Qwen3.5-9B` (+ `mmproj`) | `Q4_K_M` | `6.15 GiB` | `/v1/chat/completions`, `/v1/ocr` |
| | `Qwen3.6-35B-A3B` (+ `mmproj`, MoE) | `UD-Q4_K_M` | `21.46 GiB` | `/v1/chat/completions`, `/v1/ocr` |
| | `Qwen3.8-27B` (+ `mmproj` + MTP) | `UD-Q4_K_M` | `17.57 GiB` | `/v1/chat/completions`, `/v1/ocr` |
| | `Qwen4-35B-A3B` (双分片, MoE) | `UD-Q4_K_M` | `32.77 GiB` | `/v1/chat/completions` |
| | `Gemma-4-E2B-it` (+ `mmproj` + MTP) | `Q8_0` | `5.64 GiB` | `/v1/chat/completions` |
| | `Gemma-4-E4B-it` (+ `mmproj` + MTP) | `Q8_0` | `8.49 GiB` | `/v1/chat/completions` |
| | `MiniCPM-V-4.7-1B` (+ `mmproj`) | `Q4_K_M` | `1.66 GiB` | `/v1/chat/completions`, `/v1/ocr` |
| | `MiniCPM-V-4.7-35B-A3B` (+ `mmproj`, MoE) | `Q4_K_M` | `20.76 GiB` | `/v1/chat/completions`, `/v1/ocr` |
| | `MiniCPM5-1B` / `MiniCPM5-2B` | `Q4_K_M` | `656 MiB` / `1.45 GiB` | `/v1/chat/completions` |
| | `MiniCPM5-15B-A2.5B` (MoE) | `Q4_K_M` | `8.49 GiB` | `/v1/chat/completions` |
| | `OLMoE-1B-7B` (MoE) | `Q4_K_M` | `3.92 GiB` | `/v1/chat/completions` |
| | `LFM2-1.2B` | `Q4_K_M` | `697 MiB` | `/v1/chat/completions` |
| | `Muse-Glimmer-1.5-30B` | `UD-Q4_K_XL` | `14.61 GiB` | `/v1/chat/completions` |
| | `NemoChonk-Nano-95B-A7B-Preview` (双分片, 64GB 双堆) | `UD-Q4_K_XL` | `49.72 GiB` | `/v1/chat/completions` |
| **Embedding** (4) | `Qwen3-Embedding-0.6B` / `BGE-M3` / `Nomic-Embed-Text-v1.5` | `Q8_0` | `610 / 605 / 139 MiB` | `/v1/embeddings` |
| | `WeMM-Embedding-Omni-0.9B` (图文多模态) | `Q8_0` | `1.57 GiB` | `/v1/embeddings` |
| **Reranker** (1) | `Qwen3-Reranker-0.6B` | `BF16` | `1.12 GiB` | `/v1/rerank` |
| **语音识别 ASR** (1 + Whisper) | `Qwen3-ASR-1.7B` (+ `mmproj`)；另支持手工放入任意 `ggml-*.bin` Whisper 模型 | `Q8_0` | `2.35 GiB` | `/v1/audio/transcriptions` |

- **架构预留目录（5 款，Web 底部只读展示，不提供下载，后续版本接入）**：`CAM++`（声纹）、`Chatterbox`（TTS）、`SD-1.5` / `Z-Image-Turbo` / `MiniMax-H3`（文生图/视频，预留 `/v1/audio/speech` 与 `/v1/images/generations`）。

---

## API 概览

| 端点 | 用途 | 认证 |
|---|---|---|
| `GET /healthz` | 服务健康与版本号检查 | 公开 |
| `POST /v1/chat/completions` | OpenAI 兼容对话 / VLM / Tool Calling / 思考模式（流式 & 非流式） | `Bearer <api-key>` |
| `POST /v1/embeddings` | 文本与图文向量（`Nomic` / `BGE-M3` / `Qwen3-Embedding` / `WeMM`） | `Bearer <api-key>` |
| `POST /v1/rerank` | 文档精排打分（`Qwen3-Reranker` 等） | `Bearer <api-key>` |
| `POST /v1/audio/transcriptions` | 音频转文字（`Qwen3-ASR` / `Whisper`） | `Bearer <api-key>` |
| `POST /v1/ocr` | 文档 OCR 与版面结构化识别（`lines` / `layout` / `vl`，VLM 驱动） | `Bearer <api-key>` |
| `POST /mcp` | Streamable HTTP MCP 工具服务（知识库 / OCR / 语音转写） | `Bearer <api-key>` |
| `/api/*` | 管理接口（模型加载/配置/DFSS 下载/监控/日志/知识库/Agent），详参 [`docs/admin-api.md`](docs/admin-api.md) | 管理员登录 / Admin Key |

---

## 本地开发、测试与打包

```bash
# 1. 运行全量 Python 单元测试（x86_64 无需板卡，含 mock GGUF worker 与 API/文档/打包契约校验）
pytest

# 2. 构建前端静态资源
cd web && npm ci && npm run build && cd ..

# 3. 打包 arm64 .deb（传入已发布的 cv84x6-gguf-jit .deb 解包或预备目录）
./scripts/package_deb.sh --gguf-jit-dir /path/to/cv84x6-gguf-jit-root --out-dir ./out
```

---

## 文档导航

- 服务内置面向用户的「**文档**」页（`http://<板卡IP>:8000`）
- 架构设计与不变量：[`docs/DESIGN.md`](docs/DESIGN.md) · 全量文档索引：[`docs/README.md`](docs/README.md)
- 管理 API 契约：[`docs/admin-api.md`](docs/admin-api.md) · 模型设置：[`docs/model-settings.md`](docs/model-settings.md) · 推理记录：[`docs/inference-records.md`](docs/inference-records.md)
- 开发贡献指南：[`CONTRIBUTING.md`](CONTRIBUTING.md) · 工具脚本：[`tools/README.md`](tools/README.md) · 控制台验收：[`web/acceptance/README.md`](web/acceptance/README.md)
- 历史 BModel 阶段参考档案（保留作历史证据）：[`docs/cv84x6-cores.md`](docs/cv84x6-cores.md) · [`docs/qwen4.md`](docs/qwen4.md) · [`docs/model-compilation.md`](docs/model-compilation.md) · [`docs/aux-models.md`](docs/aux-models.md) · [`docs/ocr.md`](docs/ocr.md)
