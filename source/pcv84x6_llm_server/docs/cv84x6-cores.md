# CV84X6 静态卷与物理绑核

## 从卷到工作进程

`model-manifest.json` 中的 `num_core` 描述编译宽度，合法值为整数 1、2、4。同一卷的文本、合批和新视觉图使用相同宽度。旧融合卷省略该字段时沿用 4。PP-OCR 的检测、识别和布局文件共用主清单的核宽，附属文件由 `parts` 字段逐一列出。没有声明的独立辅助模型在加载时检查 BMRT 的网络信息。`fused4`、`Fused4Core`、`indexer`、文件名和批宽都不能代替这项检查。改变编译宽度要重建基卷、扩展和升级图。

| 业务部署 | 编译时 | 加载时 | CV 进程可用区间示例 |
| --- | --- | --- | --- |
| 单核 VLM | `--num_core 1` | `[3]` | `[0,1]` 与 `[2]` |
| 双核 VLM | `--num_core 2` | `[2,3]` | `[0,1]` |
| 四核 VLM | `--num_core 4` 或省略 | 省略或 `[0,1,2,3]` | 无独立核 |

仅 native 后端支持绑核。启动参数 `--core-list 2,3` 与 `--core_list '[2,3]'` 等价，未传参数时读取 `CV84X6_CORE_LIST`。也可调用 `create_app(..., core_list=[2, 3])`。混合宽度部署可省略服务默认值，逐卷指定绑定。

使用现有管理员身份调用 `POST /api/models/{model_id}/load`，可选的 JSON 请求体如下。

```json
{"core_list":[2,3]}
```

- 新进程优先使用显式列表。空请求体或 `null` 沿用服务默认值。未设置默认值时由 BMRT 调度。
- 指定列表须连续、升序、无重复，元素为 0 到 3 的整数，数量等于实际编译宽度。空列表、跳号、倒序、布尔值、越界或与已知清单不符返回 422。缺少清单的模型还要通过原生加载检查。
- 同一模型加载中或已加载时，省略列表可复用原实例。显式要求不同列表返回 409，先卸载再加载。接管已有进程时从工作进程 argv 恢复实际绑定。
- `GET /api/models` 返回 `num_core` 和 `core_list`。未绑定时列表为 `null`。列表不会为其他应用预留核心，CV 进程也须显式指定互不重叠的范围。各核共享 DDR 和 ION。

## SDK 边界

在本次核对的 libsophon `d7cbee7c11a6` 上，`tpu-runtime/src/backend/CV84X6.cpp` 的 `Launcher_CV84X6::static_subnet` 向 mailbox 传递任务块数，物理区间还取决于设备句柄。`driver/84x6/84x6_mbox.c` 的 `bmdev_mbox_submit` 在绑定范围放不下任务时可回到全范围。单独传核心数组无法保证隔离。

1. `native/src/cv84x6_launch.h` 的 `LaunchPlan` 校验 `CoreOptions`，复制 ID。在创建 BMRT 之前用 `bm_set_core_affinity(handle, start, count)` 绑定。缺少该符号或绑定失败时拒绝显式绑核。不同范围不能复用同一句柄。
2. 加载后检查各网络的 `core_num`。保留已知单核 ViT，按实际图宽在已绑定范围中运行。旧 PaddleOCR-VL 的 `embedding` 首档 `[1,1]` 为单核，长档 `[1,2048]` 为四核，BMRT 只在网络信息中报告首档。此例外仅适用于已知图和形状。生产卷仍须在编译端逐阶段核验。
3. 未绑定沿用 `bmrt_launch_tensor_ex` 和 `bm_thread_sync`。绑定后使用 `bmrt_launch_tensor_multi_cores` 并以首个物理 ID 调用 `bm_thread_sync_from_core`。该 SDK 在 CV84X6 上按提交线程合并完成序列，一次同步覆盖整组。host 数据路径使用相应的 `bmrt_launch_data_multi_cores`。四核与显式绑定的提交保留原有同步点。对于未绑定的单核和双核卷，驱动的 `mbox_claim` 可以把连续提交分配给不同物理核。共享的张量提交路径在每次成功提交后调用 `bm_thread_sync`，防止后续图提前读取前图的输出。需要连续异步提交时，指定匹配核宽的物理区间。
4. `tpu-runtime/include/bmruntime_context.hpp` 中 `MemoryManager::Instance(bm_handle_t)` 用 `call_once` 按设备缓存首个借用句柄。引擎关闭时调用 `bm_dev_free` 会让同进程下一次加载在系数分配时使用失效句柄。所有引擎通过 `native/src/cv84x6_device.h` 按设备和物理范围复用进程级句柄。卸载仍销毁模型运行时，释放张量、映射和 ION。回归须覆盖加载失败后重试、同一进程重复装卸，以及切换绑定。
5. 分开记录 SDK 装卸和推理。当前 EVB 上，独立进程首次 `bmrt_load_bmodel` 每核增加 6 条控制消息，最后 `bmrt_destroy` 每核增加 1 条。另一个 CV 进程已加载模型时，VLM 装卸未出现这组全核控制消息。Qwen3.5-4B 的引擎初始化另有 46 次核提交，均在指定范围内。计数取决于 SDK 与模型，不能把这些常数写入驱动或调度逻辑。测推理时让双方先预热再取起点，冷启动另测。

新增 `*_with_cores` C 入口保留原入口的参数顺序，并在末尾附加 `const int* ids, int count, int declared`。`nullptr, 0` 表示不绑定，`declared=0` 表示由图判断宽度。旧入口保持可用。建议将 Python 层与原生库配套部署，旧库无法执行新绑核请求。

## 接入同构模型

以 Qwen3.5 为例，先确认网络名、输入输出类型、外部表格式、实际分片、合批宽度、窗口和快照格式。只有满足同一契约的模型才能直接复用对应模块。

1. 在 `app/engine/volumes.py` 注册 `indexer`，用家族 `layout.py` 校验配置和外置文件，声明图清单与合法批宽。发现流程不加载 SDK 或 tokenizer。
2. 原生侧复用 `cv84x6_device.h`、`cv84x6_launch.h`、`cv84x6_lm_head.h` 和 Dense 或 MoE 模块。直接系数专家先校验各宽度的升序 M 档位，再按卷构建 `experts::StageIndex`。专家分组、执行槽位和 FP32 归约次序分别处理。
3. 同构 Qwen 卷参考 `qwen35/fused4_volume.py` 声明符号前缀、布局与内存预算，参考 `qwen35/backend.py` 绑定 `QwenBackend`、`QwenSession` 和快照类。其他架构可只复用 `FusedVolume`、`SlotSession` 和 `run_native`。保留 Qwen4 的 QSA/PLE、Qwen3.8 的 MTP-1 和 MiniCPM 的 SigLIP 处理。
4. 通过工作进程工厂转交 `core_list`，用公共 `open_native` 或 `open_aux` 打开引擎。复用 `tools/cv84x6_bench.py` 记录分段延迟、吞吐、ION 与 mailbox。基准与 trace 分开运行。

## 板端复测

使用独立空目录，设置 `PYTHONPATH` 指向服务仓根目录和配套 vendor，`CV84X6_LLM_LIB` 指向配套动态库。下面的 `VOLUME` 是双核 Qwen3.6 卷目录，每次复测都使用新的输出路径。先单独跑引擎，再测完整服务的流式请求。

```sh
python3 -m tools.cv84x6_bench "$VOLUME" run-engine --core-list 2,3 \
  --lengths 64,512,2048,4096 --batches 2,4,8 --steps 16 --repeat 3
python3 -m tools.qwen36.http_sse "$VOLUME" run-http.json --core-list 2,3 \
  --limit 4 --steps 32
```

SSE 工具在本地临时目录和独立环回端口启动服务，核对加载时回显的绑核列表，记录完整窗口的 token 数及重叠期间的分块速率。Qwen3.6 保留默认 25200 MiB 的内存上限，Qwen4 用 `tools.qwen4.http_sse` 沿用服务默认值。两者均可传 `--mem-limit-mb`。Qwen4 的 PLE、VPP 和 QSA 独立指标继续使用 `tools.qwen4.bench`。

## 回归检查

在有 SDK 头文件及测试依赖的环境运行以下命令。`LIBSOPHON_INCLUDE` 指向安装的 SDK 头文件目录。

```sh
bash tests/native/run_tests.sh "$LIBSOPHON_INCLUDE"
bash tests/native/run_table_sanitizers.sh "$LIBSOPHON_INCLUDE"
python -m pytest -q
ruff check --isolated --select E9,F63,F7,F82 .
```

在设备上对同一旧卷使用基线库和候选库做交错回放，覆盖完整 logits、视觉张量、混合长度合批、空槽、快照与 KV 扩窗。新核宽先测默认调度和显式绑定，在同一卷上对比首个请求的原始 logits、后续解码和视觉张量。仅验证绑定路径会漏掉跨核的读写依赖。再独立比对 FP32 参考和任务结果。不同编译宽度可能产生不同浮点舍入。核数、实际发核、推理正确性和吞吐须分别验证。
