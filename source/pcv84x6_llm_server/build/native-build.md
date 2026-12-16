# 原生引擎库的构建记录

## v0.6.75 全系 18 款模型无损极限优化、双仓重构与 1/2/4-core 物理绑核及 Qwen4 控制台 P0 修复（c4abf772，发版）

固定输入 `build/inputs/lib/libcv84x6_llm.so` 来自本仓库**源码提交 A**
`c4abf7725cf3fca1db5d8fd642aadfadf153a480` 的完整 `native/` 目录，
子树为 `827fa2514d474254923b4144af63c72f33cbadc4`。在 CV84X6 EVB 10.42.0.63（aarch64）使用
GCC 11.4.0、CMake 3.22.1 与 `/opt/sophon/libsophon-current` 构建。
库的 SHA256 为 `c7f0160098640a8c147bca179bfe1bcd5d34c1468f29cef4308b1fb17eea6fe0`（2818632 字节）。

同步 MYS-3524 / MYS-3523 / MYS-3532 / MYS-3533 / MYS-3534 / MYS-3535 / MYS-3536 / MYS-3539 / MYS-3537 / MYS-3547（`cv84x6-llm-server` PR #211–#220）：完成全系 18 款模型零精度妥协全栈优化与上游权威权重对齐（`RedHatAI/Qwen3.8-27B-INT4`、`openbmb/MiniCPM-V-4.7-35B-A3B-AWQ` 14 类非路由 BF16）、连续合批扩展至 `B=1..8`、`Qwen4` 默认 `emmc_direct + 256 MiB` 32 GB 零环境变量直启、全系 `1/2/4-core` 参数化编译与 `core_list` 物理绑核（CV + VLM 同板零干扰共存）、双仓跨模型共享底座重构（代码重复率 `19.18%→7.53%`），以及现场 Qwen4 / Huihui-Qwen4 Web 控制台（`/api/chat/stream`、`/api/chat`）与知识库问答分段协议 P0 修复（双模型真机 54/54 100% `finish_reason="stop"` 零泄漏）。全部 12 款升级 4-core 终版卷（31 个文件）已原子上架 DFSS 并通过公网回拉 MD5 验签（31/31 VERIFIED）；宿主机原生 C++ + ASan/UBSan/LSan、全量 `pytest`（3,661+ 项）、四板盲区实机验证与 EVB 公网 DFSS E2E 冒烟全绿。

## v0.6.74 全系 14 款模型原生无损 BF16 恢复、全系 6 档静态 4 核 BF16 ViT 与全仓代码审查加固（e7901171，发版）

固定输入 `build/inputs/lib/libcv84x6_llm.so` 来自本仓库**源码提交 A**
`e7901171f137f33af9a7ce9396c9cbd00c45fe5b` 的完整 `native/` 目录，
子树为 `8cde6ee826b78c879f23442eeda502f385d2d724`。在 CV84X6 EVB 10.42.0.63（aarch64）使用
GCC 11.4.0、CMake 3.22.1 与 `/opt/sophon/libsophon-current` 构建（与 10160 构建逐字节一致）。
库的 SHA256 为 `81bb356a3425a5e8ed07f88f5131b3ff22d6867313fe3d2102e4da6fe9de11b2`（2577472 字节）。

同步 MYS-3515（`cv84x6-llm-server` PR #205）、MYS-3516（PR #206）、MYS-3519（PR #207）、MYS-3521（PR #208）、MYS-3522（PR #209）与 README 全量更新（PR #210）：新增共享静态多档 ViT 辅助头 `native/src/cv84x6_static_vit.h`、共享无损 `EMBF v1` (`embed_bf16.bin`) 与 Qwen4 `PLEB v1` 加载头 `native/src/cv84x6_embed_table.h` 及 `native/src/cv84x6_lm_head.h`，全部 5 款 Qwen3.x 视觉对话模型切换为 0 动态子网 6 档静态 4 核 BF16 ViT（余弦 `1.0000`、提速 `5.88×–7.26×`、`140/140` 轮含 NaN 投毒重载零超时），全部 14 款需重编模型恢复原生 BF16 精度并原子上架 DFSS（32/32 公网回拉 MD5 验签通过）；回溯 101 次提交完成全仓 Code Review 修复 12 类真实缺陷（`-Wall -Wextra -Werror` 零告警、`ruff` 零问题）。宿主机原生 C++ + ASan/UBSan/LSan 7 套件 `2,833/2,833` 断言、全量 `pytest` `3,509/3,509` 及 EVB 3 模型公网 DFSS 一键下载加载推理 E2E 冒烟全绿。

## v0.6.73 动态 ViT 四层 C906 故障隔离与 64 GB 地址护栏、NDJSON 导出单线程 RSS 收敛及 OCR VL 表格去重（57dde393，发版）

固定输入 `build/inputs/lib/libcv84x6_llm.so` 来自本仓库**源码提交 A**
`57dde39392df1efe5ccf1c64d79a2ee8860c53fc` 的完整 `native/` 目录，
子树为 `962617c22a4500c9f76f49243490b49d2e283815`。在 CV84X6 10160（aarch64）使用
GCC 11.4.0、CMake 3.22.1 与 `/opt/sophon/libsophon-current` 构建（与 EVB 10.42.0.63 构建逐字节一致）。
库的 SHA256 为 `d1d3e04799b959056d57df38a6a40e75d7b0843953e42b3a7c20e506eec204a5`（2549232 字节）。

同步 MYS-3510（`cv84x6-llm-server` PR #203）、MYS-3508（PR #201）与 MYS-3511（PR #202）：零 BModel 重编，新增共享防护头 `native/src/cv84x6_vit_guard.h` 并统一接入全部动态 `vit` 引擎（`qwen36_moe_fast_engine` / `qwen38_fast_engine` / `qwen35_fast_engine`），实现 64 GB 顶部 256 MiB `map_to_kaddr()` 未映射盲区（`>=0x1800000000`）拦截、`vit_out` 64 B BF16 `0x7FC1` 哨兵反静默超时校验、发射前后 `/proc/bmtpu/mbox_info` 信号崩溃标志（如 `0xAA0B0036`）及 `fails` 增量核查，并在故障时锁存熔断阻断后续 TPU 下发防止邮箱降级；服务端将 `GET /api/inference-records-export` 固定至按需单线程 `export_executor` 逐行流式读取消除跨工作线程 glibc arena 高水位叠加（`10152` aarch64 glibc 2.35 100 轮 RSS 增量 `+30.75→+8.29 MiB`，200 轮第 100–200 轮稳态 `91.33–91.37 MiB`），同时在 `ocr_ppocr.py` 对 `PP-DocLayoutV4` 同 query `table`/`text` 竞争标签按高分去重消除 VL 订单表重复识别（订单号重复 `32→16`、48/48 格全对、VL 耗时 `4,774→2,502 ms`）。完整保留全部 230 个既有 `cv_*`/`llm_*` C API 导出符号（零增删）；宿主机 12/12 原生 C++ 单测 + ASan/UBSan/LSan + 全量 `pytest` 及 EVB 20/20 轮含 384 MiB NaN 投毒前置 `unload→reload→single/batch4/vision`、Qwen3.6/Huihui 32K/64K NIAH 与 B=4 零回归均全通过。

## v0.6.72 全板 15h 回归首轮 7 项缺陷合流修复（Qwen3.6 32K+ pf_fa 死锁根治 + Qwen3.8 长文自适应 MTP-1 + 5 项服务层修复）（fdee4e4a，发版）

固定输入 `build/inputs/lib/libcv84x6_llm.so` 来自本仓库**源码提交 A**
`fdee4e4a5fc09c21ac5cf6ffd57bfe2cdfc843ff` 的完整 `native/` 目录，
子树为 `ebf53e4f32bb42968e3b32b93df355e1a9c0c48c`。在 CV84X6 10160（aarch64）使用
GCC 11.4.0、CMake 3.22.1 与 `/opt/sophon/libsophon-current` 构建。
库的 SHA256 为 `1b678bc2e93c2494cfc6550b013b19beedd65305f574c259ee8d7c8d462ee586`（2527392 字节）。

同步 MYS-3505（`cv84x6-llm-server` PR #199）与 MYS-3506（`cv84x6-llm-server` PR #198）：零 BModel 重编，根治 Qwen3.6 / Huihui-Qwen3.6 32K+ 长文非对齐尾块预填充触发 `qwen36_pf_fa` 4 核非对称多命令组邮箱死锁（跳过 `mq<64 && mk>mq*4160` 危险档并安全升档至预分配 2048 行缓存且初始化清零 `pf_q_buf`），新增 Qwen3.8-27B 长文自适应 MTP-1 门控（`pos>=4096` 自动切单步 + 滑窗接受率 `<35%` 冷却回退，短文均值保持 `10.57 tok/s` 且 8K–64K 全面恢复 `7.91/7.61/7.07/6.18 tok/s`），并合入服务层 5 项修复（OCR `mode=vl` 稀疏整页漏首行/空公式回退、35B MoE 默认总内存预算补齐、DFSS 目录补齐 `qwen4-35b-a3b-128k-v2/ple_trans_v1.bin` 并移除 5 个失效 OCR dflag、Prefix Cache `entries<=2` 淘汰修正、SSE 零首帧断连 404 修复）。完整保留全部 230 个既有 `cv_*`/`llm_*` C API 导出符号（零增删）；`10160` 实测 Qwen3.6 / Huihui-Qwen3.6 16K–64K 原生 12/12 + HTTP 12/12 连续 3/3 全过且零 Coeff 错误与 `mbox fails=0`、384 MiB NaN 投毒 NIAH 5/5 全中、4 路合批 `78.37/78.22 tok/s`、Qwen3.8 4 路 `28.22 tok/s` 与卸载归 `0 B`。

## v0.6.71 Qwen3.6-35B-A3B & Qwen4-35B-A3B 全系 35B MoE 跨会话合批解码（B∈{2,4}）（8b43ade5，发版）

固定输入 `build/inputs/lib/libcv84x6_llm.so` 来自本仓库**源码提交 A**
`8b43ade54213a59399da723e3131e718b4913eea` 的完整 `native/` 目录，
子树为 `256b1bb0d5ca563252091913d4b1a2cec18d0e46`。在 CV84X6 10152（aarch64）使用
GCC 11.4.0、CMake 3.22.1 与 `/opt/sophon/libsophon-current` 构建。
库的 SHA256 为 `387ae01ace4d813338ae37a29a8104b52dba1a8ba42feeb2cbafd88fd8920829`（2531560 字节）。

同步 MYS-3498（`cv84x6-llm-server` PR #193、`tpu-mlir` PR #25：`qwen3.6-35b-a3b-128k` 与 `huihui-qwen3.6-35b-a3b-128k-r10`）与 MYS-3500（`cv84x6-llm-server` PR #194、`tpu-mlir` PR #26：`qwen4-35b-a3b-128k` 与 `huihui-qwen4-35b-a3b-128k`）：至此全部 8 款对话模型（3 款 Dense + 5 款 35B-A3B MoE）全量支持跨会话权重复用合批解码（`B∈{1,2,4}`）。完整保留全部 184 个既有 `cv_*` C API 导出符号并新增 `cv_q36m_supports_batch`、`cv_q36m_step_batch`、`cv_q4f_supports_batch`、`cv_q4f_step_batch`（共 188 个 `cv_*` 入口，零删减）；`10160` 实测 Qwen3.6 4 路原生 `76.22 tok/s`（`1.59×`）/ 8K `68.47` / `8K+3×512` `74.17`（`1.66×`）/ SSE `72.76 tok/s`，`EVB 10.42.0.63` 实测 Qwen4 4 路原生 `65.49 tok/s`（`1.69×`）/ eMMC 2G `65.37` / 4K-8K QSA `47.12-47.02` / `8K+3×512` `57.58` / SSE `62.30 tok/s`，全系 100% 逐 token 隔离与 384 MiB NaN 投毒 NIAH 全中。

## v0.6.70 MiniCPM-V-4.7-35B-A3B 128K 跨会话合批解码（B∈{2,4}）（bc332808，发版）

固定输入 `build/inputs/lib/libcv84x6_llm.so` 来自本仓库**源码提交 A**
`bc3328081a8ebf7d23efcc76bf2d8b9ec647b233` 的完整 `native/` 目录，
子树为 `2ca1502fbb29be1fe517e7eef76d2071fbdb11a2`。在 CV84X6 10152（aarch64）使用
GCC 11.4.0、CMake 3.22.1 与 `/opt/sophon/libsophon-current` 构建。
库的 SHA256 为 `00faa13ce545289f9ce347aef1f048348432eb19f3d4e07102e33960d1289046`（2494920 字节）。

同步 MYS-3499（`cv84x6-llm-server` PR #192、`tpu-mlir` PR #24）：扩展 `minicpmv47_fast_engine` 支持 `B∈{2,4}` 跨会话共享权重合批解码（204 网，权重零重复增量，仅 +35.25 MiB，116 组四核 TCYC 均衡，`host mem size = 0`）与 `kv_peak_rows` 32 GB 内存准入护栏。完整保留全部 224 个既有 C API 导出符号并新增 `cv_mc47_supports_batch`、`cv_mc47_step_batch`（共 226 个 C API 导出符号）；`10152`（32 GB）实测 4 路合批原生 `77.08 tok/s`（OpenAssistant `1.65×`）/ 异构 `74.60 tok/s`（`1.62×`）/ 2K `72.37` / 8K `66.22` / 图文四路 `75.91` / HTTP(SSE) 共同窗口 `72.79 tok/s`，单路 `47.99` / 64K `29.47` / 4K Prefill `802.83` 与 SigLIP 零回退，3,779/3,779 token 100% 隔离一致与 384 MiB NaN 投毒 12/12 全中。

## v0.6.69 Qwen3.8-27B 128K 跨会话合批解码与单路 MTP-1 正式入库（7e75c6f9，发版）

固定输入 `build/inputs/lib/libcv84x6_llm.so` 来自本仓库**源码提交 A**
`7e75c6f953d15033407d9467c1de08a4f371d141` 的完整 `native/` 目录，
子树为 `d235de7f686965f77b3e85cde27a6d033ef1742e`。在 CV84X6 10160（aarch64）使用
GCC 11.4.0、CMake 3.22.1 与 `/opt/sophon/libsophon-current` 构建。
库的 SHA256 为 `d65056ec4188a031dc8e5afcceb8f43671832e9ce25fd08b11cabce0bdac6b2b`（2477736 字节）。

同步 MYS-3495（`cv84x6-llm-server` PR #190、`tpu-mlir` PR #23）：新增 `native/include/qwen38_fast_engine.h`、`native/src/qwen38_fast_engine.cpp`、`app/engine/qwen38/` 并接入官方目录 `qwen3.8-27b-128k`（190 网 128K 四核静态融合 + 动态 ViT + 内置 MTP-1 + `B∈{2,4}` 共享权重合批，含单路排队 1 步提前切入优化）。完整保留全部 199 个既有 C API 导出符号并新增 25 个 `cv_q38f_*` 入口（共 224 个导出符号）；`10160` 同板实测 4 路合批原生 `27.69 tok/s`（`3.36×` vs 单步 `8.24`）/ HTTP(SSE) 共同窗口 `25.72 tok/s`（墙钟 `24.71 tok/s`），2K–8K 4 路 `27.10 / 26.20 / 24.56 tok/s`，`8K+3×512` `26.83 tok/s`，单路普通 `8.23` / MTP-1 `10.32` / 2K Prefill `319.4 tok/s` 零回退，严格 `1(MTP)→2→4→3→1(MTP)` 切换与 412 token/32 SSE 路 100% 隔离一致、384 MiB NaN 投毒 6/6 NIAH 全中、ViT 3/3 与思考模板 12/12 全过。

## v0.6.68 Qwen3.5-9B / 4B 跨会话合批解码（Continuous Batching B∈{2,4}）（08a2ef83，发版）

固定输入 `build/inputs/lib/libcv84x6_llm.so` 来自本仓库**源码提交 A**
`08a2ef8353ce847593686b098c36991075f3b206` 的完整 `native/` 目录，
子树为 `a3f4aefe8849639e7a9cfbc8146ced95d3ae3c43`。在 CV84X6 10160（aarch64）使用
GCC 11.4.0、CMake 3.22.1 与 `/opt/sophon/libsophon-current` 构建。
库的 SHA256 为 `03bc597db0a327ad8d1a0c65c763dc0a87025e361ac1a4ada21546acdb84e888`（2327504 字节）。

同步 MYS-3490（`cv84x6-llm-server` PR #188、`tpu-mlir` PR #22）：扩展 `native/include/qwen35_fast_engine.h` 与 `native/src/qwen35_fast_engine.cpp` 新增 `cv_q35f_step_batch`（支持 1–4 独立会话槽合批解码与空槽私有缓冲区隔离，100% 向后兼容旧 78 网单路 BModel），升级 `app/engine/scheduler.py` / `worker.py` / `qwen35/` 为 Iteration-Level Continuous Batching 并为合批后端放开 4 路并发上限，更新 `app/core/downloader.py` 的 `qwen3.5-9b-128k` 与 `qwen3.5-4b-128k` 99 网合批卷哈希。完整保留全部 198 个既有 C API 导出符号并新增 1 个 `cv_q35f_step_batch` 入口（共 199 个导出符号）；`10160` 同板实测 9B 四路合批原生 `74.96 tok/s`（`3.32×`）/ SSE `71.31 tok/s`（`3.18×`），4B 四路合批原生 `114.13 tok/s`（`2.94×`）/ SSE `108.49 tok/s`（`2.79×`），单路零回退、1688/1688 原生 token 与 120/120 SSE 路 100% 隔离一致、384 MiB NaN 投毒 10/10 NIAH 全中。

## v0.6.65 Qwen3-Reranker-0.6B 与 WeMM-Embedding-Omni-0.9B/3B 四核多桶融合优化（1f3cc542，发版）

固定输入 `build/inputs/lib/libcv84x6_llm.so` 来自本仓库**源码提交 A**
`1f3cc5427d636d5c28ded4b492354d7e602be699` 的完整 `native/` 目录，
子树为 `c57543e6cbfcda86f54df0db54166632d24aecd3`。在 CV84X6 EVB 10.42.0.63（aarch64）使用
GCC 11.4.0、CMake 3.22.1 与 `/opt/sophon/libsophon-current` 构建。
库的 SHA256 为 `5cc6911e894e3e1f511cb46411e65bf5115e79d63d796510a1178aa18a4d8773`（2318936 字节）。

同步 MYS-3484（`cv84x6-llm-server` PR #182/#183、`tpu-mlir` PR #21）：新增 `app/engine/rerank_qwen3.py`、`native/src/rerank_engine_io.h`、`native/src/vl_embed_engine_omni.h`，扩展 `native/include/rerank_engine.h`、`native/src/rerank_engine.cpp`、`native/src/vl_embed_engine.cpp`、`app/engine/vl_embed_native.py`、`app/engine/aux_backend.py`（仅 `AuxRerankBackend`）、`app/core/models.py`、`app/core/mem_limit.py` 与 `app/core/downloader.py`，接入 `Qwen3-Reranker-0.6B`（BF16 四核多桶批处理 + 裁切 2 行 yes/no 头，替代移除旧 `bge-reranker-v2-m3`）与 `WeMM-Embedding-Omni-0.9B`（F16）/ `3B`（W8BF16）双规格图文向量（外置 `tokens.bf16` + 四核多桶融合，替代移除旧 `wemm-embedding-2b`）。完整保留全部 194 个既有 C API 导出符号并新增 4 个 `cv_rerank_*` 入口（共 198 个导出符号）；14 个 DFSS 产物文件已原子上传并完成 `python3 -m dfss` 公网 MD5 校验。宿主机原生 C++ 全部 10 套单测 + 显式 ASan/UBSan（777/777）、`pytest`（330 passed）及 10152（32 GB）实测（Reranker single `20.29 ms` `13.80×` / `batch=8` `104.60 pairs/s` `29.06×` / 4 组 `τ-b=1.0, nDCG@4=1.0`；WeMM-Omni-0.9B 9-tok `24.62 ms` / 256² 图文 `63.68 ms` / 65 维 MRL 最低余弦 `0.999837`；WeMM-Omni-3B 9-tok `33.32 ms` / 256² 图文 `91.92 ms` / 78 维 MRL 最低余弦 `0.999151`；384 MiB NaN 投毒逐位一致、HTTP 4 并发 12/12 与卸载归 `0 B`）全通过。

## v0.6.64 PaddleOCR-VL-1.8、批量 PP-OCRv6 与 PP-DocLayoutV4 深度优化（ed9b1bcc，发版）

固定输入 `build/inputs/lib/libcv84x6_llm.so` 来自本仓库**源码提交 A**
`ed9b1bccc6e793d7aa1a561feef0b8cf3b670f6a` 的完整 `native/` 目录，
子树为 `d90a307225367bbdd26db0737bdea2e75def6707`。在 CV84X6 EVB 10.42.0.63（aarch64）使用
GCC 11.4.0、CMake 3.22.1 与 `/opt/sophon/libsophon-current` 构建。
库的 SHA256 为 `601c4cf8177fa628dd0cc9d246e82790c5239c72c997ff2af99a9318fde24db4`（2255056 字节）。

同步 MYS-3483（`cv84x6-llm-server` PR #180/#181、`tpu-mlir` PR #20）：重构 `native/include/vl_engine.h`、`native/src/vl_engine.cpp` 与 `app/engine/ocr_*.py`/`paddle_vl.py`，新增 `app/engine/ocr_v4.py`，接入 `PaddleOCR-VL-1.8`（W8-ViT/PF + W4-Dec 混合精度 4 核静态融合、3 档视觉 448/560/784、7 档 Decode 窗口，替代移除旧 1.5）、`PP-OCRv6 medium`（4 核 F16 det + 12 档共享批处理 rec `batch∈{1,4,8,16}`）与 `PP-DocLayoutV4`（4 核 BF16 encoder/decoder + 四边形矫正 + D²RO 阅读顺序，替代移除旧 M），并同步升级 `model-config/paddleocr_vl_1_8` 与 `mem_limit` 批量工作区预留。完整保留全部 191 个既有 C API 导出符号并新增 3 个 `cv_ocr_rec_*` 入口（共 194 个导出符号）；5 份新 BModel 已原子上传 DFSS 并通过 `python3 -m dfss` 公网 MD5 回下校验。宿主机原生 C++ 单测 + ASan/UBSan、`pytest`（OCR/VL/dflag/downloader/mem_limit/admin-api-docs/packaging 593 passed）及 EVB 10.42.0.63 实测（VL Decode 154.11 tok/s `2.08×`、ViT 159.81 ms `3.10×`、ION 1.93 GiB `-15.85%`、表格 47/47 单元格全中；36 行密集页 lines 625.96 ms `2.88×` / layout 704.78 ms `2.59×`、14 页 212 行与双栏 15/15 全一致；384 MiB NaN 投毒 VL 14/14 / PP 28/28 全一致、HTTP 4 并发通过与卸载归 `0 B`）全通过。

## v0.6.63 Qwen3-ASR-0.6B / 1.7B 四核静态多桶深度优化（5304587e，发版）

固定输入 `build/inputs/lib/libcv84x6_llm.so` 来自本仓库**源码提交 A**
`5304587e9463fe6055f3f5ab97af49dd78737d08` 的完整 `native/` 目录，
子树为 `b7392852465d2f3564a4f23a1e68636f1745edd0`。在 CV84X6 10152（aarch64）使用
GCC 11.4.0、CMake 3.22.1 与 `/opt/sophon/libsophon-current` 构建。
库的 SHA256 为 `7deafb1af024b4a6e2bc83dd8562e829a8b1a570983312fed96dff459ce41392`（2236984 字节）。

同步 MYS-3480（`cv84x6-llm-server` PR #177、`tpu-mlir` PR #19）：重构 `native/src/asr_engine.cpp` 与 `app/engine/asr_audio.py`/`asr_prompt.py`，接入 5/10/20/30/38s 四核共享权重多桶 Audio Encoder + 四档 Prefill/Decode + 直写 ION KV + TPU 分片 ArgMax + 纯 NumPy 稀疏梅尔前端（3s 48 kHz 312→26 ms）。完整保留全部 191 个既有 C API 导出符号（零符号增删）；两份新 BModel 已原地原子替换 DFSS 并通过 `python3 -m dfss` 公网回下校验。宿主机原生 C++ 单测 + ASan/UBSan、Python `pytest` 及 10152（32 GB）18 条 3s–60s（399 s / 24 段）实测（0.6B Decode 90.55 tok/s `1.52×`、RTF 0.0414、ION 1.50 GiB `-8.4%`、CER 0.247%；1.7B Decode 45.82 tok/s `2.16×`、RTF 0.0781、ION 2.98 GiB `-25.9%`、CER 0.070%；384 MiB NaN 投毒 48/48 一致、HTTP E2E 10/10 200 与卸载归 `0 B`）全通过。

## v0.6.62 Qwen3-Embedding-0.6B 与 Valen-Decision-1.5-0.8B 四核静态多桶融合优化（cef1f2df，发版）

固定输入 `build/inputs/lib/libcv84x6_llm.so` 来自本仓库**源码提交 A**
`cef1f2dfe9256fff32053793ea62064888c02e7e` 的完整 `native/` 目录，
子树为 `bb4fa810d385134ff1d7c3190803458dfd2c6405`。在 CV84X6 EVB 10.42.0.63（aarch64）使用
GCC 11.4.0、CMake 3.22.1 与 `/opt/sophon/libsophon-current` 构建。
库的 SHA256 为 `6420ac542a8b9ae5e0807a8d23ef1456e2c4c93b3c7e09bfd81577f1be1bba14`（2235872 字节）。

同步 MYS-3481（`cv84x6-llm-server` PR #175/#178、`tpu-mlir` PR #17）：新增 `native/include/embed_engine.h`、`app/engine/embed_fused.py`、`app/engine/valen_fused.py`，扩展 `native/src/net_engine.cpp`、`native/src/embed_engine.cpp`、`app/engine/aux_backend.py`（仅 `AuxEmbedBackend`）与 `app/engine/valen.py`，接入 `Qwen3-Embedding-0.6B` 四核静态多桶批处理（`seq32..2048`，`<=128` 原生 `batch=1/4/8`，合并替代旧 `seq2048`/`seq512`）与 `Valen-Decision-1.5-0.8B` 四核静态多桶融合（MIXED W8/BF16 + FP16→BF16 ViT）。完整保留全部 187 个既有 C API 导出符号并新增 5 个 `cv_fused_*` 入口（共 191 个 `llm_*`/`cv_*` 符号）；两份新 BModel 已原地原子替换 DFSS 并通过 `python3 -m dfss` 公网回下校验。宿主机原生 C++ 单测 2551/2551 + 显式 ASan/UBSan、Python `pytest` 及 EVB 10.42.0.63 同板 A/B 实测（Embedding 32-tok 单条 13.16 ms `21.93×`/`6.39×`、`batch=8` 222.96 条/s、FP32 最低余弦 0.999387；Valen 9 例中位提速 3.01×、ION 降 111.98 MiB、12/12 决策与 FP32/旧版全一致、384 MiB NaN 投毒逐位一致、HTTP E2E 200 与卸载归 `0 B`）全通过。

## v0.6.61 MiniCPM-V-4.7-35B-A3B 14 档 +256 窗口与 4 核 Split-K Decode FA 优化（9ce79574，发版）

固定输入 `build/inputs/lib/libcv84x6_llm.so` 来自本仓库**源码提交 A**
`9ce79574d16260b60a7731785a401f2577e6eb2c` 的完整 `native/` 目录，
子树为 `7032b4632e7f0e1802203a724d1cdac4f23a7ec7`。在 CV84X6 10160（aarch64）使用
GCC 11.4.0、CMake 3.22.1 与 `/opt/sophon/libsophon-current` 构建。
库的 SHA256 为 `9bd8172d68137f4e019e1895704a8ba31ba49f91a44f852b4a993b875f6f0461`（2190000 字节）。

同步 MYS-3463（`cv84x6-llm-server` PR #173/#174、`tpu-mlir` PR #16）：在 `native/src/minicpmv47_fast_engine.cpp` 中新增按编译窗口对齐紧分配 KV（`choose_kv_target()`，避免 65792 窗口 2× 过冲至 131072，64K 峰值 ION 节省 1.23 GiB）、`append()` 批前一次性 KV 预分配清零与顺序无关窗口发现，配合 14 档 `+256` headroom 窗口与无权重 2-Pass 4 核 Split-K 块对角 MatMul + FP32 Softmax Decode FA BModel（已原地原子更新 DFSS `minicpm-v-4.7-35b-a3b/` 并通过 `python3 -m dfss` 公网校验，100% 兼容旧 9-window v1 BModel）。完整保留全部既有 C API 导出符号（187/187 零增删）；宿主机全部原生 C++ 单测（`test_minicpmv47_fast_engine` 73/73 + 显式 ASan/UBSan）、Python `pytest`（148/148 全过）及 10152（32 GB）同板 A/B 实测（短文 Decode 47.93 tok/s、4K 45.64、8K 44.09、16K 40.89、32K 36.24、64K 29.50 tok/s `2.02×`、FA 有效带宽 102.8 GB/s、静态 ION 19.763 GiB、64K 峰值 ION 21.052 GiB、11/11 文本 100% bit-exact greedy 对拍、384 MiB NaN 投毒 12/12 NIAH 全中零 `'!'`、ViT 4/4 零回归、HTTP(SSE) `+0.182 ms/tok` 与卸载归 `0 B`）全通过。

## v0.6.60 Qwen3.6-35B-A3B 128K 四核静态融合 + Even/Odd Split-K FA 引擎接入（c46569bc，发版）

固定输入 `build/inputs/lib/libcv84x6_llm.so` 来自本仓库**源码提交 A**
`c46569bc5d521826f15009faed3da59a86092d27` 的完整 `native/` 目录，
子树为 `e78974206eb8862cb9e8e80865fbb04003699160`。在 CV84X6 EVB 10.42.0.63（aarch64）使用
GCC 11.4.0、CMake 3.22.1 与 `/opt/sophon/libsophon-current` 构建。
库的 SHA256 为 `b3390745a674de51efaf008a9de356309bf273d26dc2ca97d543f8756fe76c97`（2190192 字节）。

同步 MYS-3464（`cv84x6-llm-server` PR #171/#172）：新增 Qwen3.6-35B-A3B 128K 四核静态融合原生引擎（`native/src/qwen36_moe_fast_engine.cpp`：11 段 Shift-Stage `addr_mode=2`、Even/Odd 4 核 Split-K FlashDecoding `top.FAttentionLse` + `+256` 细分窗口、18-IO 4× MoE、GDN 3D Schur-Apply、CPU `embed_w8.bin` + Interleaved 3D M-RoPE、动态 4 核 BF16 ViT 与 O10 多槽并发）并升级 DFSS `qwen3.6-35b-a3b-128k/` 10 文件目录（保留旧 `mask128` 回退兼容）。完整保留全部 162 个既有 C API 导出符号（零符号删除）并新增 24 个 `cv_q36m_*` 入口（共 186 个）；宿主机 9 套原生 C++ 单测（`test_qwen36_moe_fast_engine` 127/127 + ASan/UBSan）、Python `pytest`（142/142 全过）及 10160（64 GB）同板实测（短文 Decode 47.74 tok/s `1.72×`、64K Decode 29.37 tok/s、2K–8K Prefill 752–764 tok/s `3.38–3.43×`、静态 ION 20.084 GiB 直省 3.343 GiB、NaN 投毒 12/12 NIAH 零 `'!'`、ViT 1.49–1.91× 与 4 并发 SSE 零串台）全通过。

## v0.6.59 Qwen4 首次 QSA 零往返 ION 压缩、4104 快照修复与按需异步 PLE 预热（bd3ca479，发版）

固定输入 `build/inputs/lib/libcv84x6_llm.so` 来自本仓库**源码提交 A**
`bd3ca47977474ee5fbadcf1e4b767697a0a4fe36` 的完整 `native/` 目录，
子树为 `79882563449dec0da2f3317efa98ace436701c6b`。在 CV84X6 EVB 10.42.0.63（aarch64）使用
GCC 11.4.0、CMake 3.22.1 与 `/opt/sophon/libsophon-current` 构建。
库的 SHA256 为 `d6fcccfa2b264ff611eca75d9bebc76d5fd639b7a534803c948c3c6aba1fcb2f`（2013408 字节）。

同步 MYS-3466（`cv84x6-llm-server` PR #169/#170）：在 `native/src/qwen4_fast_engine.cpp` 中新增 `prepare_ion_qsa_history()` 消除 2K 跨入 QSA 时 80 MiB Device↔Host 往返拷贝（第 4 步停顿 `118.07 → 56.06 ms` 降幅 `52.5%`，2K Decode `29.60 → 30.74 tok/s`，4K Prefill `651.9 → 664.3 tok/s`），修复 4K+8 步（`pos=4104`）整组归档后 `host_hist_synced` 未推进导致快照保存失败的问题，并新增默认关闭的 `CV_Q4F_PLE_ASYNC_WARMUP=1` 可选异步 Host PLE 预热（冷打开 `97.99 → 65.83 s`）；同时重新生成 `docs/admin-api.md` 修复版本文档漂移。完整保留全部 162 个既有 C API 导出符号（零增删）；宿主机 8 套原生 C++ 单测（2388/2388 + Qwen4 ASan/UBSan 659/659）、Python `pytest`（`test_qwen4*` 38/38、`test_admin_api_docs` + `test_api` 全过）及 EVB 10.42.0.63 同板 A/B（1924/1924 token 逐位一致、384 MiB NaN 投毒 6/6 NIAH 零 `'!'`、2056/4104 快照续推 16/16 一致与卸载归 `0 B`）全通过。

## v0.6.58 MiniCPM-V-4.7-35B-A3B 128K 四核静态融合原生多模态引擎接入（eab8c7b7，发版）

固定输入 `build/inputs/lib/libcv84x6_llm.so` 来自本仓库**源码提交 A**
`eab8c7b7aca4198742f1870c178a8c4e9e27aaae` 的完整 `native/` 目录，
子树为 `32c0ef16418aeab6624e7da055ad9249a05bfbfd`。在 CV84X6 EVB 10.42.0.63（aarch64）使用
GCC 11.4.0、CMake 3.22.1 与 `/opt/sophon/libsophon-current` 构建。
库的 SHA256 为 `0f054c04a3dfe11b52f9aeee052b1225d1f875f57e71c1ccd5f5823396a31139`（2011984 字节）。

同步 MYS-3460 新增 MiniCPM-V-4.7-35B-A3B-AWQ 128K 四核静态融合原生引擎（`native/src/minicpmv47_fast_engine.cpp`：10 段 Shift-Stage、18-IO 4× 预交错打包 MoE、GDN `L=1024` 3D Schur-Apply、CPU W8 词嵌入 + Canvas 3D M-RoPE、ION `mmap` 零拷贝、O10 多槽并发与静态 `vit_16x`/`vit_4x` 零 Torch 视觉前端），并注册 DFSS `minicpm-v-4.7-35b-a3b` 10 文件目录与加载校验；完整保留全部 143 个既有 C API 导出符号（含 Valen / Qwen4 / FireRedASR2 / Qwen3.5，零符号删除）并新增 19 个 `cv_mc47_*` 入口（共 162 个）；宿主机 8 套原生 C++ 单测（`test_minicpmv47_fast_engine` 73/73 + ASan/UBSan、Qwen3.5 207/207、Qwen4 659/659、FireRedASR2 67/67、VL embedding 761/761）、Python `pytest` 及 10160（64 GB）同板 A/B 实测（短文 Decode 47.32 tok/s `3.64×`、4K Prefill 787.2 tok/s、`16x`/`4x` 图像 FTL 提速 `5.1–5.4×`、NaN 投毒 4K–64K NIAH 5/5、4 路并发 SSE 与卸载归 `0 B`）全通过。

## v0.6.57 Qwen3.5-9B / Qwen3.5-4B 128K 四核静态融合原生引擎接入（40d87598，发版）

固定输入 `build/inputs/lib/libcv84x6_llm.so` 来自本仓库**源码提交 A**
`40d8759861d31e0559fefe533d4a67bff091f29d` 的完整 `native/` 目录，
子树为 `33111502fcb07bd5ca5251002da8f5de8739546e`。在 CV84X6 EVB 10.42.0.63（aarch64）使用
GCC 11.4.0、CMake 3.22.1 与 `/opt/sophon/libsophon-current` 构建。
库的 SHA256 为 `dce229fba876510b4df81681b781509cb55c903c256dd8712f0f16cc2c32f0c8`（1866520 字节）。

同步 MYS-3459 新增 Qwen3.5-9B / Qwen3.5-4B 128K 四核静态融合原生引擎（`native/src/qwen35_fast_engine.cpp`：8 段 Shift-Stage、多档静态 Prefill + GDN `L=512` 3D Schur-Apply、CPU W8 词嵌入 `embed_w8.bin` + 3D M-RoPE、ION `mmap` 零拷贝、O10 多槽并发、Host-RAM Prefix Cache 与动态 4 核 BF16 ViT），更新 DFSS `qwen3.5-9b-128k` 与 `qwen3.5-4b-128k` 8 文件目录与加载校验；完整保留全部既有 C API 导出符号（含 Valen / Qwen4 / FireRedASR2，零符号删除）并新增 23 个 `cv_q35f_*` 入口；宿主机 7 套原生 C++ 单测（`test_qwen35_fast_engine` 207/207 + ASan/UBSan、Qwen4 659/659、FireRedASR2 67/67、VL embedding 761/761）、Python `pytest` 及 10152（32 GB）全套实测（4B 39.47 tok/s / 4.34 GiB ION、9B 22.74 tok/s / 6.87 GiB ION、9B+4B 同板共存 11.21 GiB、NaN 投毒 2K–64K NIAH 5/5、ViT 与 HTTP/SSE 4 并发）全通过。

## v0.6.56 FireRedASR2-AED 四核静态多桶原生引擎接入（1fd440f0，发版）

固定输入 `build/inputs/lib/libcv84x6_llm.so` 来自本仓库**源码提交 A**
`1fd440f03cbeda0bce1c85fc7e4e47c0b72113df` 的完整 `native/` 目录，
子树为 `b984cc7370385444e321999ab066cb366fb764c6`。在 CV84X6 EVB 10.42.0.63（aarch64）使用
GCC 11.4.0、CMake 3.22.1 与 `/opt/sophon/libsophon-current` 构建。
库的 SHA256 为 `f9d53b352dcee70eb9d38f4c5179fea7b10482bd26d4cfad7a24ea664b1a04de`（1759632 字节）。

同步 MYS-3461 新增 FireRedASR2-AED 四核静态多桶（5/10/20/30s）ION `mmap` 零拷贝原生引擎（`native/src/firered_asr2_engine.cpp`）与纯 NumPy 稀疏梅尔离线前端（零 torch/torchaudio/kaldiio 依赖），并注册 DFSS `fireredasr2-aed` 5 文件目录；保留全部 115 个既有 C API 导出符号（零符号删除）并新增 5 个 `cv_firered_asr2_*` 入口（共 120 个）；宿主机 6 套原生 C++ 单测（`test_firered_asr2_engine` 67/67 + ASan/UBSan、Qwen4 659/659、VL embedding 761/761）、Python `pytest`（含 `test_sophon_tools_build.py` 与 `test_docs_layout.py`）及 EVB 10.42.0.63 24/24 零损对拍（RTF 0.036–0.045、35B LLM 同板共存、HTTP/SSE/4 并发 E2E）全通过。

## v0.6.55 Qwen4 长文 QSA 解码第一+二档优化与 HTTP(SSE) 差异修复（4b83bfd6，发版）

固定输入 `build/inputs/lib/libcv84x6_llm.so` 来自本仓库**源码提交 A**
`4b83bfd6389b27b2b0795ec54b70d2d6ca137631` 的完整 `native/` 目录，
子树为 `e91c2579995d8d812839a51790df4c33ca71df5f`。在 CV84X6 10160（aarch64）使用
GCC 11.4.0、CMake 3.22.1 与 `/opt/sophon/libsophon-current` 构建。
库的 SHA256 为 `0fc79cbee0df97a085f6158183b638ca1a537dde7e5715ef7eb846ed204c6416`（1693280 字节）。

同步 MYS-3447 优化（修复 `worker.py` `decode_tps` `N/(N-1)` 虚高口径、HTTP(SSE) 发送与下一步推理流水重叠、`invalidate_qsa_slot_cache` 早退、Prefill `+256` headroom 与滑窗 256 行清零根除整 2 的幂 Step-0 ION 扩容毛刺、NEON BF16 双阈值 `fast_top_k_sorted_bf16`、适配 Tier-2 4 核 BF16 `qsa_score` 与 `N=1` `qsa_group` 且向后兼容 P1 141 网与 32 GB Host-RAM 回退）；保留全部既有 C 导出入口（115 个 `cv_/llm_/aux_/vl_` 符号与 v0.6.54 零差异）；宿主机 5 套原生 C++ 单测（`test_qwen4_fast_engine` 659/659 + ASan/UBSan 全通过）、Python `pytest`（含 `test_sophon_tools_build.py`）与 10160 四层实测 / 384 MiB NaN 投毒 9/9 NIAH / 7/7 25 步位级对拍全通过。

## v0.6.54 Qwen4 P1 ION-KV 稳定性加固（5671c3e4，发版）

固定输入 `build/inputs/lib/libcv84x6_llm.so` 来自本仓库**源码提交 A**
`5671c3e4e463c4e24ffd5a75a4fbb117a47d7c98` 的完整 `native/` 目录，
子树为 `3e3b7751d50689c0e657f624508668f68a9f74f4`。在 CV84X6 10160（aarch64）使用
GCC 11.4.0、CMake 3.22.1 与 `/opt/sophon/libsophon-current` 构建。
库的 SHA256 为 `cffb7c709ec6286ceb3ca12a51d838f76a4689ba6e2a8c2cdd8936a2505179da`（1638720 字节）。

修复 MYS-3441 EVB 测试发现的 3 项 P1 Blocker（未清零 ION KV 尾行 NaN、`fast_top_k_sorted` NaN 堆破坏、`ion_qsa_keys` 非对称 `g_pad` 越界与非硬件错误全局锁死）及 `Qwen4Backend.snapshot_points()` 双系统块边界；保留全部既有 C 导出入口（115 个 `cv_/llm_/aux_/vl_` 符号与 v0.6.53 零差异）；宿主机 5 套原生 C++ 单测（`test_qwen4_fast_engine` 588/588 + ASan/UBSan 全通过）、Python `pytest` 与 10160 384 MiB NaN 投毒真机 C-API/HTTP E2E 全通过。

## Qwen4 二期 P1 优化（O6-O10：ION 常驻 1-Pass QSA / 18-IO 4x MoE / GDN L=1024 / O10 多槽并发）同步（cce2b629，未发版）

固定输入 `build/inputs/lib/libcv84x6_llm.so` 来自本仓库**源码提交 A**
`cce2b6297ce23aa2fb8955cbeefd80538f6fb84e` 的完整 `native/` 目录，
子树为 `fc772d750dd825e52add22c1922f604c4e2c59f7`。在 CV84X6 10160（aarch64）使用
GCC 11.4.0、CMake 3.22.1 与 `/opt/sophon/libsophon-current` 构建。
库的 SHA256 为 `823a87ab306f14f1e890b11dbbd71d53a724111f927d498915aaccc77faf7cf9`（1638112 字节）。

保留全部 110 个既有 C 导出入口（含 Valen 与 Qwen4 全部接口），零符号删除；新增 6 个 O10 多槽并发 C 导出入口（共 116 个：`cv_q4f_session_create`、`cv_q4f_session_destroy`、`cv_q4f_session_select`、`cv_q4f_session_state_bytes`、`cv_q4f_kv_bytes_per_token`、`cv_q4f_linear_state_bytes`）；宿主机 5 套原生 C++ 单测（`test_qwen4_fast_engine` 523/523、VL embedding 761/761）、`test_sophon_tools_build.py`、`test_qwen4_fused4.py`、`test_prefix_cache.py` 与 `test_scheduler.py` 全通过。

## Qwen4 二期 P0 优化（O1-O5，零重编 BModel）同步（d58e0712，未发版）

固定输入 `build/inputs/lib/libcv84x6_llm.so` 来自本仓库**源码提交 A**
`d58e0712e42956f40fa2769389a6db130b36b5bb` 的完整 `native/` 目录，
子树为 `9b99f54669ce61f23ac7154866754d23321ae2eb`。在 CV84X6 10160（aarch64）使用
GCC 11.4.0、CMake 3.22.1 与 `/opt/sophon/libsophon-current` 构建。
库的 SHA256 为 `b794caa97f18f9592e18dfe95fd0c6a27ff71a9a7b02759762a2bbff12501c81`（1521072 字节）。

保留全部 110 个 C 导出入口（含 Valen 与 Qwen4 全部接口），零符号删除；宿主机 5 套原生 C++ 单测 1,737/1,737（`test_qwen4_fast_engine` 355/355）、`test_sophon_tools_build.py`、`test_qwen4_fused4.py` 与 `test_prefix_cache.py` 全通过。

## Qwen4 Pad Single-Chunk 防碎片优化与 <=40K 分算子 Profiling 同步（e2535c3d，未发版）

固定输入 `build/inputs/lib/libcv84x6_llm.so` 来自本仓库**源码提交 A**
`e2535c3dea75420669ad567f7d6becf77d9187c8` 的完整 `native/` 目录，
子树为 `29dad6fa3cd5ab5d27a93c2e0b2982fe87aa2cd7`。在 CV84X6 10160（aarch64）使用
GCC 11.4.0、CMake 3.22.1 与 `/opt/sophon/libsophon-current` 构建。
库的 SHA256 为 `dea83385dda5e78dfb351034f9fb59ad5c865563e159ad54afff2007c16f5871`（1330928 字节）。

保留全部 110 个 C 导出入口（含 Valen 与 Qwen4 全部接口），零符号删除；宿主机 5 套原生 C++ 单测 1,635/1,635（`test_qwen4_fast_engine` 253/253）、`test_sophon_tools_build.py` 23/23、`test_qwen4_fused4.py` 7/7 全通过。

## Qwen4 eMMC INT4 异步预读与 2K-16K 批处理 Prefill 同步（ebf69951，未发版）

固定输入 `build/inputs/lib/libcv84x6_llm.so` 来自本仓库**源码提交 A**
`ebf699519eaef1c0e53269eda46f7077d3f2fc13` 的完整 `native/` 目录，
子树为 `60786c21be63cfa367a3ca52f5b66e66b7305d90`。在 CV84X6 10160（aarch64）使用
GCC 11.4.0、CMake 3.22.1 与 `/opt/sophon/libsophon-current` 构建。
库的 SHA256 为 `d4a84c472ffa1066fd78246315015cb7273a240c64ac188279f753b548260530`（1,313,736 字节）。

保留 0.6.50 全部 106 个 C 入口（含 Valen 与 Qwen4），新增 4 个阶段 45 eMMC PLE 统计/缓存入口（共 110 个：`cv_q4f_ple_stats`、`cv_q4f_ple_stats_reset`、`cv_q4f_ple_save_hot_cache`、`cv_q4f_ple_wait_warmup`），零符号删除；宿主机 5 套原生 C++ 单测 1,556/1,556、`test_sophon_tools_build.py` 23/23、`test_qwen4_fused4.py` 7/7 全通过。

## 0.6.40 Valen 掩码错误返回

源码提交 `f6e19f374eb30b9488b202d3b5ba55c0ed0023ad`。在 10184 的独立目录运行以下命令构建完整库。

```sh
cmake -S native -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j3
```

库 SHA256 为 `87a6679b7c0f42b34b5608588ad89cb45de39266f79688dfca07dbb2523bfad9`。与 0.6.39 相同的 81 个 C 入口全部保留。GCC 在 llm_engine.cpp 的 snprintf 模板实例报告一处 -Wformat-security 警告。

## 0.6.39 正式版共享库

固定输入 `build/inputs/lib/libcv84x6_llm.so` 来自本仓库提交
`ad93151a0d4d854e1fd20223f3faec93ad5f9fbc` 的完整 `native/` 目录，
子树为 `873d5d9e1e062335bb458e7fb1b33c8722870680`。在 CV84X6（aarch64）使用
GCC 11.4.0、CMake 3.22.1 构建。库的 SHA256 为
`23443c4ffd63a158f1e3c6e2745aedc4286cfaec274bcfa60e4d94e9feccf8fe`。

在子项目根目录执行：

```sh
cmake -S native -B build-native -DCMAKE_BUILD_TYPE=Release -DLIBSOPHON=/opt/sophon/libsophon-current
cmake --build build-native --target cv84x6_llm -j4
```

板端导出表保留 v0.6.38 的全部 80 个 C 入口，新增 `llm_session_set_prefill_visibility`。
11 个文本和图文请求对官方 CPU FP32 ONNX 的 38 项比较通过。关闭自定义掩码时，
两个不同提示各解码 12 个 token，串行、交错和新建会话均与 v0.6.38 逐 token 一致。

## 0.6.40 开发期间的候选库（da82f298）

该轮候选库来自本仓库**源码提交 A**
`da82f2985779879cf130e74288277ae70c8a5e77` 的完整 `native/` 目录，
子树为 `8d17bc9a50815e5582d9e99f2d9a4cd22a18b25f`。在 CV84X6（aarch64）使用
GCC 11.4.0、CMake 3.22.1 构建。库的 SHA256 为
`682b1ff32214ca09198e240f352e5b8c4398b773b6fb9377480caae3d3f7fff9`（938,360 字节）。

按 `build/README.md` 的约定，源码与产物分两次提交：**A** 是引擎源码，**B** 在其上加入 `libcv84x6_llm.so` 与 `SHA256SUMS`。
构建前已逐文件核对：板上解包出来的 `native/` 与 `git archive A:source/pcv84x6_llm_server/native`
**完全相同**，所以本记录描述的是这份源码真实产出的库，而不是另一次构建。

在子项目根目录执行：

```sh
cmake -S native -B build-native -DCMAKE_BUILD_TYPE=Release -DLIBSOPHON=/opt/sophon/libsophon-current
cmake --build build-native --target cv84x6_llm -j4
```

**这一版改了什么**：MYS-3193 的 R1–R5 —— 掩码契约从"记着谁的矩阵"补成"这个矩阵这台硬件
能不能跑"。旧库在无法表达的可见关系上会**静默改回因果掩码并返回成功**，还会在 C 接口上抛
`std::bad_alloc`、在清 KV 尾部失败后继续推理、并在同一会话后续 prefill 上重复付 2.50 GiB
的清零。逐项说明见 `docs/valen-decision.md` §5.2。

**首轮复验后的三处补齐**（R1 掩码物理落点、R3 上限一致性、R4 首因留存）见
`docs/valen-decision.md` §5.3。核心一条：真实 decode 图的掩码是
`[2048 个历史位置 | 1 个当前 token]`，当前 token 在**最后一格**，不是第 `cur_pos` 格。

**导出表**：完整保留 v0.6.38 的全部 80 个 C 入口，`llm_session_set_prefill_visibility` 仍在。
逐项比对 80 个 C 符号，与已验收版本**完全一致**；符号表整体差异只有两个 libstdc++
模板实例（per-row 拷贝由 `assign(n, inner)` 改为 `resize` + 区间 `assign` 引起），不是 API。
`readelf -d` 的 `NEEDED`/`RUNPATH` 与上一版逐项相同：

```
NEEDED  libbmrt.so.1.0 libbmlib.so.0 libjpeg.so.8 libz.so.1
        libstdc++.so.6 libm.so.6 libgcc_s.so.1 libc.so.6 ld-linux-aarch64.so.1
RUNPATH /opt/sophon/libsophon-current/lib
```

**板端验证（10184，CV84X6 ASIC，libsophon 0.4.15）**：原生 287 + 292 + 761 项检查全通过。
用负责人复验时的同一批输入（`input/requests.json`，11 个有效请求）：

- 11 个答案与负责人已接受的那一轮**逐位完全相同** —— R1 的物理布局修正没有改变任何板上数值；
- 对官方 FP32 ONNX 参考 61 项字段比较，60 项在容差内，三个定位框 IoU 为
  0.98639 / 0.98121 / 0.99257。唯一超差项 `shelf_bbox` 的 `scene_type.confidence`
  （0.07556 > 0.05）同样与已接受运行逐位相同，是 bf16 精度属性，不是本次改动引入的；
- 双提示因果基线：两个提示各 12 token，与新库和 **v0.6.38 旧库**产生的 token 流
  **完全相同**（串行 / 逐步交错 / 新建会话三项均一致）；
- 两条错误路径（视频、缺图）按预期拒绝。

既有服务全程 `active`、PID 5547、`/health` 200 未变。

`shelf_only` / `small_bbox` / `shelf_bbox` 用的是另外两张图（shelf.png / small512.png），
参考里有对应条目，已一并比较。

## v0.6.38 历史构建

本文件记录 `build/inputs/lib/libcv84x6_llm.so` 这一次**实际是怎么构建出来的**。
它存在的理由很具体：0.6.37 及更早的包用的是私有仓库快照里的预编译库，
`sophgo/sophon-tools` 内没有该库与源码的对应关系。v0.6.38 的库由本仓库源码构建，
所以来源必须可核对，而不是一句"来自官方 release"。

## 结论

| 项 | 值 |
| --- | --- |
| 源码提交（**A**） | `78b5f0125767e4ffdd097ae2dca781660d1fcab2`（本仓库 `sophgo/sophon-tools`） |
| 源码子目录 | `source/pcv84x6_llm_server/native` |
| 源码子树对象 | `66456d0aed0369c0d1ca2e9f1837204681b0a6ee`（`git rev-parse A:source/pcv84x6_llm_server/native`） |
| 库 SHA256 | `26bd2702cf903bd69a1e413be16f93d327f04a0d99679c6408ea46a8694eee09` |
| 库大小 | 921192 bytes |
| 构建主机 | CV84X6 板卡（aarch64），独立构建目录 `/data/mys2914/build-full` |
| 编译器 | `g++ (Ubuntu 11.4.0-1ubuntu1~22.04) 11.4.0` |
| CMake | `3.22.1` |
| libsophon | `/opt/sophon/libsophon-current`：`libbmrt.so.1.0` SHA256 `3a71347e079690c437e8d5f408bbcfde65197497f239d48e48918348df53b696`，`libbmlib.so.0` SHA256 `cf17bc768920c49fc906133f4213edd2906c653b90c616ee79931318b77fb620` |
| 编译警告 | 0（`-Wall -Wextra`，全量目标） |

## 复现命令

在 CV84X6 板上，从源码提交 A 的干净导出执行：

```bash
cmake -S source/pcv84x6_llm_server/native -B /tmp/cv84x6-native-build \
      -DCMAKE_BUILD_TYPE=Release
cmake --build /tmp/cv84x6-native-build -j"$(nproc)"
sha256sum /tmp/cv84x6-native-build/libcv84x6_llm.so
```

**不要求逐字节一致**（编译器版本、路径长度、链接顺序都会影响产物），要求的是
ABI 与行为一致：`readelf -d` 的 `NEEDED`/`RUNPATH` 清单相同，`nm -D` 的导出入口
相同，`tests/native/run_tests.sh` 通过。本次构建的核对结果：

- `NEEDED`：`libbmrt.so.1.0`、`libbmlib.so.0`、`libjpeg.so.8`、`libz.so.1`、
  `libstdc++.so.6`、`libm.so.6`、`libgcc_s.so.1`、`libc.so.6`、`ld-linux-aarch64.so.1`
  —— 与 0.6.37 发行库逐项相同。
- `RUNPATH`：`/opt/sophon/libsophon-current/lib`。
- 导出 `T` 符号 223 个，与 0.6.37 发行库数量相同，且包含**全部**入口族
  （`cv_vle_*`、`cv_embed_*`、`cv_rerank_*`、`cv_asr_*`、`cv_net_*`、`cv_vl_*`），
  不是只含 WeMM 诊断入口的子集库。

## 这次构建包含什么

相对 0.6.37 发行库，`native/src/vl_embed_engine.cpp` 增加了设备拷贝完成序：
`zero()` / `upload()` / `copy()` / `launch()` 在返回前等待 SDK 同步完成并检查
返回码，失败与 launch 失败走同一条致命路径。原因与证据见
[`tools/vl_embed/MYS-2913-wemm-zero-vector.md`](../tools/vl_embed/MYS-2913-wemm-zero-vector.md)
与板端实测记录。

其余引擎（chat / OCR / ASR / rerank / 通用单图）的源码未改动，仍编入同一个库。

## 验收证据

| 项 | 结果 |
| --- | --- |
| 板端 `tests/native/run_tests.sh /opt/sophon/libsophon-current/include` | 761 checks, 0 failures（含延后完成写模型的回归用例） |
| 无模型 A→B→C 拷贝链，加同步 64 轮 | 0 错，逐字节一致 |
| 3 个全新进程 × 100 个有效请求 | 全部有限、非零；同输入向量**跨进程逐位相同** |
| 四个编译档 128/512/1024/2048 | 全部被实际执行 |
| 对固定 FP32 参考 226/233 样本 × 六档 MRL | 最差余弦 0.993148（门槛 ≥0.99） |
| 加载/卸载后 NPU 堆 | 前后均为 `free_bytes=12283027456` |

完整报告（含原始延迟、每档最差样本）随子任务交付附上。
