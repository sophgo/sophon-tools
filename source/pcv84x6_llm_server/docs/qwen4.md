# Qwen4-35B-A3B 离线候选

服务从模型目录下的 `model-manifest.json` 识别候选。已验证的主机卷对应官方修订 `849378c8db0d4537b7c6731738147378729d8920`。BModel SHA256 为 `892fd43b4df8adb67e24abbc4681286b5a9c79234c8c2a284ea9ff32e380fd22`。容量为 2,098 个 token，单图的 16×16 patch 网格合并为 64 个视觉 token。解码使用贪心选择。

## 单 BModel 真机候选

服务识别 `model-manifest.json` 中的 `indexer: tpu-qsa`。将编译器 `qwen4_ple_probe/single.py` 生成的完整目录放入私有 models 目录下。单文件内含文本和视觉权重、完整的 16 头 PLE、长前缀 QSA、MoE 路由及贪心输出选择。运行时需要板载 BMRuntime、服务的 `cv_q4_*` 原生桥、NumPy、Pillow 和与板端 Python 匹配的 tiktoken。该路径的快照记录各层 KV、压缩分组尾部、循环与卷积状态，以及已消费的词元。

目录内的 `config/` 保存 `config.json`、`preprocessor_config.json`、`generation_config.json`、`tokenizer_config.json` 和 `tiktoken.model`。以服务的标准 native 后端在私有端口启动后，可使用 `/v1/chat/completions` 的文本和图片消息。前缀缓存命中数见响应的 `usage.prompt_tokens_details.cached_tokens`。

从 `v0.6.40-qwen4.1` 起，此路径使用配套编译器 `v1.31.1-qwen4-tpu.5` 的位置网络。服务向 `text_positions` 提交上一次设备返回的游标及特征序号（文本为 −1，图像为 0 至 63）。TPU 返回三轴坐标、旋转编码和下一游标。恢复 KV 快照时一起恢复该游标。前一版单文件候选可使用与其配套的 `v0.6.39-qwen4.1` 包重放。

40 层 MoE 都按单行执行。首层 prefill 每次最多处理 8 个有效位置，随后为每个位置独立执行专家子网。序列长度上限为 2,304。仅文本请求缓存完整提示的下一 token 和已消费的生成前缀；图片请求会重新执行视觉网络。完整提示命中时可直接输出首 token。

## 已验收主机对照卷的隔离部署

使用 CPython 3.10、板上 libsophon、ARM64 服务包和配套的 `qwen4-runtime-cp310-aarch64.tar.gz`。以下变量分别指定本次测试的私有目录、独立只读模型卷、预发布附件目录和现场确认空闲的端口。模型卷需要至少 64 GiB **实际可用空间**。运行文件和服务数据放在卷外。先核对该卷的清单和 BModel 摘要，在现场记录连续 NPU 空间及邮箱基线。

```sh
mkdir -p "$RUN/root" "$RUN/models" "$RUN/state"
dpkg-deb -x "$ASSETS/cv84x6-llm-server_0.6.38_arm64.deb" "$RUN/root"
service="$RUN/root/opt/sophgo/cv84x6_llm_server"
tar -xzf "$ASSETS/qwen4-runtime-cp310-aarch64.tar.gz" -C "$service"
ln -s "$MODEL_VOLUME" "$RUN/models/qwen4-35b-a3b"
cd "$service"
PYTHONPATH="$service:$service/vendor" LD_LIBRARY_PATH=/opt/sophon/libsophon-current/lib \
  python3.10 -m app.main --host 127.0.0.1 --port "$PORT" --backend native \
  --data-root "$RUN/state" --models-dir "$RUN/models"
```

在私有实例创建推理密钥，加载模型。编译器清单报告的设备分配为 22,409,888,096 B，实际加载峰值、可用连续堆、首 token 延迟和卸载回收需要在板上测量。CPU 逐行读取 11 个 PLE 分片，token embedding 以只读方式映射。解包后的 CPU 运行库和服务数据另占空间。

## 对话复验

在模型刚加载且启用前缀缓存的实例，设置 `OPENAI_API_KEY`，使用 MYS-3244 的 `MYS-3244-chat-golden.zip` 顺序执行以下命令。脚本保存实际 HTTP 输出、usage 和整请求耗时。首 token 延迟取 worker 的首 token 指标。

```sh
python tools/qwen4/check_chat.py --url "http://127.0.0.1:$PORT" --model qwen4-35b-a3b \
  --golden "$ASSETS/MYS-3244-chat-golden.zip" --out "$RUN/responses"
```

| 请求 | 主机 CModel 参考 | 提示 token | 缓存命中 |
| --- | --- | ---: | ---: |
| 记住暗号 | 好 | 36 | 0 |
| 取回暗号 | 暗号是「青竹」。 | 58 | 37 |
| 通知图 | 文字通知 | 102 | 0 |
| 彩色噪点图 | 前导空格后接「彩色噪点」 | 102 | 0 |

Qwen4 worker 一次运行一个会话。文本快照包含已消费的输出 token、KV、压缩 K、未满组的尾部、GDN 状态和 PLE 历史。图片请求从空状态运行，同一文本提示换图会重新计算视觉特征。归档 FP32 在第二轮仅答「青竹」，噪点分类也少一个前导空格。

## 构建来源

服务基线为 `fdd109c8`。设备桥接代码随 `native/CMakeLists.txt` 一同构建。CPU 控制和子图调度移植自编译器合入点 `01eca8798` 的 `python/llm`。分段对话编码器来自上面的官方模型修订。两者的许可证在 `app/engine/qwen4/`。服务从已发布的 Python 源码执行这些逻辑，模型卷提供配置、词表和权重数据。

在可联网主机准备 CPython 3.10/aarch64 wheelhouse。从 PyTorch CPU 索引下载 `torch==2.11.0+cpu`，从 PyPI 补齐 `requirements-qwen4.txt` 及该 CPU wheel 的依赖。随后运行 `scripts/package_qwen4_runtime.sh WHEELHOUSE OUT_DIR` 制作离线 CPU 附件。服务包仍按 `scripts/package_deb.sh --lib LIB --config QWEN35_CONFIG --out OUT_DIR` 构建。运行 `python -m pytest -q` 验证服务。模拟器和实板使用同一份 BMRuntime 桥接源码。

### 单行融合候选

运行时按模型清单的 `fused_layers` 识别单行融合子图。编译器选项 `--compact-text --fuse-decode` 将第 1–39 层的主干、路由、专家和残差合并到各自的单个 TPU 图中，保留第 0 层的八行预填充及原有 KV 快照格式。候选的真机性能仍待验收。

在单独的基准实例中可设置 `CV84X6_QWEN4_EXPERT_CHAIN=1`，对仍使用分离专家图的层测量设备缓冲区路径。此项默认关闭，依赖提供 `cv_q4_experts` 的原生库。

融合清单配合 0.6.43 原生库时，30 个 GDN 层各保留一份 FP32 循环状态，并共用一个下一步输出缓冲区。连续生成直接复用这些状态。保存快照时先检查主机缓存预算，再下载当前状态。恢复后首次执行该层时重新上传；关闭会话时释放状态。30 层与备用缓冲区共占 62 MiB 设备内存。

10 个稀疏注意力层共用一对 9 MiB 的 K/V 设备缓冲区；主机保留每层完整的 K/V。第一次调用写入完整零填充数组，随后只上传有效行。切换到较短序列时会覆盖上一序列超出的行，避免注意力读取旧值。两个路径均等待图执行完成后才复用设备缓冲区。

在私有实例的 worker 环境设置 `CV84X6_QWEN4_RESIDENT_STATE=0` 可关闭循环状态复用，`CV84X6_QWEN4_PREFIX_KV=0` 可关闭按有效长度传输；同时关闭即可复跑原搬运路径。更改设置后需重新加载模型。设备缓冲区在首次使用时分配；提交前发现布局不兼容或分配失败时，服务先读回已有状态，再释放缓冲区并切回主机搬运。设备提交或同步报错后需卸载并重新加载模型。

### 八行预填充联调

单 BModel 可用 `prefill_rows` 和 `prefill_layers` 声明额外的块主干与路由图。清单中的每一层还必须提供独立的单行专家图，模型须包含对应宽度的块合并图。加载时校验所有依赖，可与 `fused_layers` 的单行解码图共存。

设置 `CV84X6_QWEN4_BLOCK_PREFILL=1` 后，文本提示的每个完整八行块在已声明的层上执行块主干与路由、八次单行专家、一次块合并。其余层沿用原图，稀疏注意力按因果顺序推进。最后不足八行的部分逐行执行，输出头只接收最后一个真实 token 的残差。图片请求、其它块宽度和默认设置均走原预填充路径。

稀疏层分块在 QSA 之后保留各行输入残差，以该残差执行块合并。兼容五输出图及旧的六输出稀疏图。线性层继续使用主干输出的跳连与块末状态。

### 四核静态融合引擎（`tpu-qsa-fused4`，支持 128K 长上下文与 CPU-PLE / ION `mmap`）

清单中 `indexer: "tpu-qsa-fused4"` 启用四核静态融合后端（`native/src/qwen4_fast_engine.cpp`，导出 `cv_q4f_*`），默认面向 141 图 ShiftStage 静态多档批处理 Prefill + ION 常驻 QSA + CPU-PLE 混合前端版（`ple_layout: "cpu_w4"`、`embed_layout: "cpu_w8"`、`rope_layout: "cpu"`、`batched_prefill: true`、`shift_stage: true`、`prefill_lens: [4,16,64,256,512,1024,2048]`，`0.6.52+`），同时 100% 向下兼容既有 137 图、51 图、61 图（`ple_layout: "quad4"`）与 73 图（`ple_head_00..15`）BModel，并兼容 `capacity = 2304` 与 `capacity = 131072`（128K）。40 层主干按 FA 边界半层平移合并为 11 个 4 核静态 ShiftStage（`qwen4_shift_head`、`qwen4_shift_stage_0..8`、`qwen4_shift_tail`，四档静态窗口 `64/128/512/2304` 共享权重，迭代式无 HAU 精确 Top-K 路由），搭配 4 核融合 `qwen4_lm_head`（支持 W4BF16 gs64 与 TPU 端分块 ArgMax 32B 回传）及零拷贝 ION 多槽并发（`serial_only=False`）。

- **Tier 1+2+3 混合 CPU 前端与 ION `mmap` 零拷贝（141 图 / 137 图 / 51 图版）**：将 PLE 查表（`ple_w4.bin`，16 头 uint64 N-gram 哈希 + ARM64 NEON W4 解包）、W8 分组词嵌入（`embed_w8.bin`）与 1D/3D M-RoPE 移至 CPU 执行，工作 I/O 与 128K QSA KV 采用 4KB 对齐 ION `mmap` 零拷贝（WC+`dsb` 写入 / Cached+`invalidate` 回读），单 token 解码压缩至 12 次 TPU 发射 + 1 次同步。64 GB 平台开 ION 常驻 KV 约 `~20.22 GiB`，32 GB 平台可用 ION `< 4 GiB` 时自动回退 `ION_KV=0`（ION 占 `~19.31 GiB`）。
- **W4 PLE 默认从模型卷按需读取**（`CV_Q4F_PLE_MEM=emmc_direct`）。将模型卷放在 eMMC 上即可直接读取 `ple_w4.bin`，支持 Layer 0 和跨块异步预读。行缓存默认使用 256 MiB 主存（`CV_Q4F_PLE_CACHE_MB=256`），设为 `0` 可关闭。仅在显式设置 `CV_Q4F_PLE_CACHE_VPP=1` 时将缓存行数据放入 VPP。仍可通过 `CV_Q4F_PLE_MEM` 选择 `host`、`ion`、`auto` 或 `emmc_mmap`。`ple_bf16.bin` 仍默认使用 `emmc_mmap`。
- **`pos ≤ 2050` 零回退高速路径**：因果注意力与 QSA 选块等价，工作 KV（`max_stage_win = 2304` 槽，零 Concat FA）与设备端历史常驻 NPU；Prefill 支持 1D DP 向上 Pad 单块（`L=4..2048` 含 `L=1024`）、18-IO 4× 预交错打包 `A16MatMul` MoE（CPU/TPU 异步流水）与 GDN `L=1024` 3D Schur-Apply。
- **`pos ≥ 2051` 至 `131071`（128K）1-Pass ION 常驻 QSA 与 O10 多槽并发**：跨过 `2050` 时按需懒扩容 ION 常驻 128K KV/BF16 Key 桶（64 GB 默认开启，32 GB 自动回退分页 `ChunkedKvArchive`），`0.6.54+` 对新建/重置/短快照恢复后的未写 KV 尾行统一硬件 `bm_memset_device_ext` 清零同步、`ion_qsa_keys` 按 `mq ∈ {1,4,16,64,256}` 最大 `g_pad` 对齐分配、`fast_top_k_sorted` 全 NaN/边界防护且仅硬件故障锁死全局 `failed`；`0.6.55+` 配合 Tier-2 4 核 `G_pad` 切分 BF16 `qwen4_qsa_score`（消除 4× 冗余 DDR 读并补齐 16 档防整幂跳档）、Prefill `+256` headroom 与滑窗 256 行清零（根除整 2 的幂 Step-0 ION 扩容毛刺）、NEON BF16 双阈值 `fast_top_k_sorted_bf16` 及 `Fused4ChatSession` 专属执行器 + `max-ahead=1` HTTP(SSE) 流水重叠（并修正 `worker.py` `decode_tps` 的 `N/(N-1)` 虚高口径），实现 4K–64K 稳态 `30.0–30.8 tok/s`、120K `29.4 tok/s`；多会话采用 `SessionSlot` 零拷贝指针切换（~27 μs）解除 `serial_only`；Host-RAM Prefix Cache 与 NPU `mem_limit` 解耦（`0.6.53+`，64 GB 开箱默认 6.0 GiB / 32 GB 2.0 GiB，`/api/stats` 报告 `location: "host"` 且不计入 NPU 占用），支持长系统提示（`≥128 tok`）边界自动快照、256-token 块级哈希与 Direct ION Snapshot（40K 命中恢复 <0.3 s）。
- **DFSS 目录一键下载**：`app/core/downloader.py` `CATALOG` 已收录 `qwen4-35b-a3b-128k`（指向 `open@sophgo.com:/tools/cv84x6_llm_server/qwen4-35b-a3b-128k-v2/`，10 文件：`qwen4-35b-a3b_w4bf16_seq131072_cv84x6_4core_tier2_cb.bmodel`、`ple_w4.bin`、`ple_trans_v1.bin`、`embed_w8.bin`、`model-manifest.json` 及 `config/` 5 文件，均带 `install_as`、`size_bytes`、`md5` 与 `REQUIRED_FILES` 完整性保护）。设置 `CV84X6_Q4F_SYNC_STEP=1` 可强制逐网同步以做数值对拍，`CV84X6_Q4F_TRACE=1` 输出子图发射日志，`CV84X6_Q4F_PROFILE=1` 输出单步分项耗时。
