# 构建输入与来源（build inputs & provenance — v1.0.0 纯 GGUF 架构）

本目录记录 `source/pcv84x6_llm_server` 的源码来源与固定运行时构建输入，保证 `sophon-tools` 内的一键出包可复现、可验签、不依赖私有路径或浮动依赖。

## 架构变更（v1.0.0）

自 **`v1.0.0`** 起，`cv84x6-llm-server` 彻底移除了旧版 `native/`、`libcv84x6_llm.so`（`libbmrt`）与 `qwen3_5-config/` 固定输入，统一采用开源纯 GGUF JIT 底座 **`cv84x6-gguf-jit`**（`llama-server` + `whisper-server` + `libggml-cv84x6.so`）：

| 项 | 值 |
| --- | --- |
| 源码来源 | `zzttzzmyswy/cv84x6-llm-server`（同步提交见 `build/source-commit.txt`） |
| 服务版本 | 唯一版本源 `app/__init__.py`（`1.0.0`，与 `web/package.json` 同步） |
| 固定运行时清单 | `build/inputs/gguf-jit.env`（锁定 `cv84x6-gguf-jit v1.4.1` 下载 URL 与 SHA-256，受 `build/inputs/SHA256SUMS` 保护） |
| 构建入口 | `bash release.sh arm64`（离线构建可提前放置 `cv84x6-gguf-jit_1.4.1_arm64.deb` 至 `build/inputs/` 或传 `CV84X6_GGUF_JIT_DEB`） |
