# 原生引擎库的构建记录

## Valen 执行器使用的共享库（v0.6.39）

固定输入 `build/inputs/lib/libcv84x6_llm.so` 来自本仓库**源码提交 A**
`e1036713fb352c60311f3a99b7d1db7a9167d0bd` 的完整 `native/` 目录，
子树为 `536de3cced707599d672444eb9d45ef8a3d9079a`。在 CV84X6（aarch64）使用
GCC 11.4.0、CMake 3.22.1 构建。库的 SHA256 为
`1eb80fa25314a4bcf90ac33c58b493cdaa7602befe29ea4924329ffb11e2ef01`（934,440 字节）。

按 `build/README.md` 的约定，源码与产物分两次提交：**A** 是引擎源码（本文件与
`source-commit.txt` 指向它），**B** 在其上加入 `libcv84x6_llm.so` 与 `SHA256SUMS`。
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

**导出表**：完整保留 v0.6.38 的全部 80 个 C 入口，`llm_session_set_prefill_visibility` 仍在。
按符号全量对比，旧库导出无一丢失，新增 2 个（`Session::prefill_alignment()`，以及
`Impl::zero_tail` 由 `void` 改为 `bool` 带来的符号）。`readelf -d` 的 `NEEDED`/`RUNPATH`
与上一版逐项相同：

```
NEEDED  libbmrt.so.1.0 libbmlib.so.0 libjpeg.so.8 libz.so.1
        libstdc++.so.6 libm.so.6 libgcc_s.so.1 libc.so.6 ld-linux-aarch64.so.1
RUNPATH /opt/sophon/libsophon-current/lib
```

**板端验证（10184，CV84X6 ASIC，libsophon 0.4.15）**：原生 250 + 292 + 761 项检查全通过；
10 个有效公开请求（7 图文 + 3 文本）对官方 CPU FP32 ONNX 参考的 36 项数值比较通过，
最大绝对误差 0.008801；两条错误路径（视频、缺图）与上一轮逐字一致；因果隔离探针
（串行、逐步交错、新建会话）8 个 token 与已验收的 v0.6.38 轮次**逐 token 相同**。
既有服务全程 `active`、PID 5547、`/health` 200 未变。

`r4_shelf_change` 与 `r4_small_image` 换的是另外两张图（shelf.png / small512.png），
官方参考里没有同输入用例，因此只作为覆盖记录，不与 scene.png 的参考比较。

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
