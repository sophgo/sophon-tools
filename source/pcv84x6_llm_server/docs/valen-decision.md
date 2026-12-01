# Valen-Decision-1.5-0.8B on CV84X6（MYS-3180）

Valen-Decision-1.5-0.8B 是**决策模型**，不是生成模型：一次前向直接给出 predicate 概率、
choice 分布、score 期望和 bbox 坐标，`output_tokens` 恒为 0。backbone 是 Qwen3.5-0.8B，
与本服务已移植的 `qwen3.5-4b/9b` 同一架构族（`qwen3_5_text`）。

本文记录三件在别处看不到的事：**为什么默认转换会产出数值错误的 bmodel**、
**掩码必须怎样构造**，以及**读出行必须全部走 prefill**。

| 项 | Valen 0.8B |
|---|---|
| 层 | 24（18 线性注意力 + 6 全注意力） |
| hidden / FFN | 1024 / 3584 |
| 全注意力 | 8 Q 头 / 2 KV 头，head_dim 256 |
| 视觉 | depth 12，hidden 768，patch 16，merge 2，out 1024 |
| 决策头 | Mixer 256×2 + Grounding 512（FP32） |
| bmodel | 1.6 GB，`_seq2048_bm1684x2_4core_dynamic` |

## 1. ★ 默认转换会静默丢掉 Valen 的掩码

官方 `block_attention.py` 把 6 个全注意力层的掩码从因果改成**分块双向**：
状态前缀内部双向且看不到题目区，题目区按块隔离。18 个线性注意力层仍因果。

`Qwen3_5Converter` 强制 `dynamic=True`，而 `LlmConverter.use_small_mask()` 返回
`self.dynamic`，于是 `get_fattention_mask_op()` 把一张 256×256 **因果掩码烤进权重**：

| 模式 | prefill 图输入 | `mask_size` |
|---|---|---|
| 默认 | `input_states`, `position_ids` | 64（烤死因果） |
| 覆写 `use_small_mask()`→False | 再加 `[1,1,L,L]` 真实 mask | **0** |

**bmodel 照样能跑，数值全错且不报错。** `tools/valen/convert.py` 只覆写这一处：

```python
class MaskedQwen35(Qwen3_5Converter):
    def use_small_mask(self):
        return False
```

为什么不用 static（看似更直接）：`ChunkGatedDeltaRuleOp` 是 `tpuc-opt` 里**唯一**
"No Support static global codegen" 的算子，而 24 层里 18 层是它。**保留 dynamic 才是唯一
能同时满足"线性注意力可编"和"真实掩码"的方案** —— 两者不冲突，只看 `use_small_mask()`。

## 2. 掩码必须按 `bbox_blocks` 折叠段号

`forward_kwargs(mask="bbox_blocks")` 在 `segment_mask` **之前**先改写段号：
所有 **非 bbox 的题段**折叠成段 1（共用一个块），每道 bbox 题保留自己的段号并隔离。
`tools/valen/valen_mask.py` 照此实现：

```python
segs = collapse_bbox_blocks(segments, bbox_segments)   # 先折叠
visible = segment_mask(segs, prefix)                   # 再算可见性
```

漏掉折叠（按"每题各自一块"算）会让多问用例整体错位：`mixed_intents` 在 192×192 的
graph head 上有 **16,004** 个位置与官方不同。

★ **折叠必须发生在执行器真正提交掩码的地方。** 曾经出现"helper 与官方逐位一致、
但执行器自己另写了一份可见性函数"的情况：`run_case` 直接按原始段号算，
`mixed_intents` / `chinese_ticket` / `scene_box_and_checks` 在补齐后的完整矩阵上
分别差 **19,036 / 6,156 / 9,964** 个位置。`run_valen.visibility()` 现在只做转发：

```python
segs = vm.collapse_bbox_blocks(segments, bbox_segments)
return vm.segment_mask(segs, prefix, valid)
```

`tests/test_valen_executor_mask.py` 按**执行器提交的形状**（64 对齐补齐、PADDING 段号、
有效列）与官方逐位比对，6 个用例差异全为 0。

补齐行用 **PADDING(-2)** 且不是有效键：它们只看到前缀和公共胶水，
看不到任何题目、也看不到别的补齐行，所以不会改变真实读出的可见集合。

★ **空行规则在列不在行**：官方是 `visible[:, :, 0] |= ~visible.any(-1)`
（空 query 行保留 **key 列 0**）。写成 `visible[0] |= ...` 会加宽第一行、
却让补齐行保持全空。这个 bug 只有在传入有效列之后才暴露。

## 3. ★ 读出行必须全部落在 prefill 图内

dynamic prefill 只跑 **64 对齐的头部**（`llm_engine.cpp`: `L = cur / 64 * 64`），剩余行
逐行走 **decode 图回放**。decode 图按 KV 槽逐 token 因果推进：第 i 行只能看到
`[0, i]` 的 KV。

而 Valen 的块内是**双向**的 —— 读出行必须能看到**同块内排在它后面的 token**，
那些 KV 在回放路径上还没写。结果：所有读出行（本模型每个用例的读出行都在尾部）
走回放时会拿到不完整上下文。

`tools/valen/run_valen.py` 因此把 prompt 补齐到 64 的倍数，**让所有读出行留在 prefill 图内**：

```python
pad = (-len(ids)) % 64
ids += [IMAGE_PAD] * pad          # 读出行之后的位置，语义上无影响
segments += [PADDING] * pad       # 不是有效键，别人看不到
```

★ **M-RoPE 三个轴的长度必须等于补齐后的行数**，不是原始 prompt 长度：
引擎按下发的 `pos3` 行数切片，短矩阵会被读过末尾，补齐行拿到越界值。
`rope_positions(lib, ids, grids, pad)` 把补齐行当普通文本位置续号，
图像块保持绝对位置不变。

效果（同一引擎，交错请求）：

| | 修复前 | 修复后 |
|---|---|---|
| `urgency_score` 交错后漂移 | 2.52405 → 2.62796 | **0.000000** |
| `urgency_score` vs FP32 2.71925 | 2.52405（差 0.195） | **2.72322（差 0.004）** |
| 最高档概率差 | 0.09061 | **0.0050** |

## 4. 图像由请求媒体决定，不由题目类型决定

`has_mug` 这种**只问 predicate 的图片请求**，prompt 里仍有 576 个图像占位 token。
早期原型按"问项是否带 bbox 读出行"决定是否编码图像，于是这种请求 `images=0`，
占位行拿到的是 embedding 的 pad 向量，输出 0.0317（官方 0.9135）。

现在按**请求是否带媒体**决定（`plan["has_image"]`）：

```python
needs_image = bool(entry.get("has_image"))
```

### 4.1 每个请求用自己的图，不用全局 `--image`

`--request` 入口现在**按请求**预处理媒体（`prepare_image` → `request.image_media`）：
图像占位数量、grounding 头要打分的 merged 网格、bbox 读出用的图像行，全部来自
该请求自己的那张图。一个全局 `--image` 曾让 `--request` 里的图全部失效
（`images=0`，bbox 因 `image_grid=None` 崩），现在 `--image` 只在回放预编译计划时兜底。

```python
media = [prepare_image(lib, path, ...) for path in resolve_media(request, media_root)]
plan = compile_request(tokenizer, request, media)   # pad / 网格 / bbox 网格都随之而来
```

`prepare_image` 返回的 `pad` 就是 `patches / merge²`，与官方 `_image_tokens`
的 `rows, cols = h // merge, w // merge` 一致。不支持的媒体（视频、远程 URL、
文件不存在）在入口处返回明确错误，且**只影响该条请求**，同批其他请求照常出结果。

### 4.2 角色 span 必须按官方"重叠"规则取

角色 span 决定 Mixer 池化哪些 hidden 行。官方 `_compile_shared` 用
`return_offsets_mapping=True` 取**与字符区间重叠**的全部 token：

```python
indices = [i for i, (a, b) in enumerate(encoded["offset_mapping"]) if a < span[1] and b > span[0]]
```

按"重编码前缀"近似会在词首空格处差一个 token（`" Is"` 从空格**前**那个字符开始），
例如 `instruction_span` 得到 `[598,605]` 而非官方的 `[597,605]`，predicate 概率因此偏
0.010。`request.py` 现在直接复现重叠规则；`candidate_spans` 也只覆盖描述文本、
不含 `key: ` 前缀（与官方 `(len(prefix), len(prefix)+len(description))` 一致）。

## 5. 引擎侧的三处修复

这三处不是 Valen 专属，是引擎在"非因果掩码"下暴露出来的缺陷；默认因果路径行为不变
（新增逻辑全部由 `mask_override_*` 开关控制）。

| # | 缺陷 | 影响 |
|---|---|---|
| 1 | `s2d` 失败不写 `last_error` | 上传失败只报 "unknown error"，无从定位 |
| 2 | ViT 输入直接从调用方大缓冲区上传 | 本板驱动拒绝（`user buffer is not accessible`）；改 C++ 暂存 |
| 3 | fresh prefill 跳过清零 FA KV、`unpark` 只恢复自己的 `[0,history)`、decode 尾部用固定因果掩码 | 自定义掩码会让前缀看到陈旧 KV 槽 → 跨请求漂移；因果掩码把这三处都掩盖住了 |

`Session::set_prefill_visibility()` 是一次性覆盖 prefill 掩码的入口；
配合 `prefill_visible_rows` 让回放行也拿到同一结构。

### 5.1 ★ 一次性覆盖必须真正是一次性、且属于设置它的那个会话

上面三处修复把"掩码能不能生效"解决了，但把覆盖矩阵放在 `Engine::Impl` 里就是错的：
同一个引擎上有多个会话，而 `Engine::Impl` 是它们共享的。头文件写的是
"Override the prefill attention mask for **the next prefill() only**"，实现却有两个问题：

| 问题 | 后果 |
|---|---|
| 矩阵存在 `Engine::Impl`，`prefill_visible_rows` 由 `Session::decode()` 的 `decode_layers()` 读取 | 一次没清掉的矩阵会改变**别的会话**的普通 decode，让它对不该看见的 KV 槽做注意力 |
| 只有 prefill 的**成功**路径清矩阵 | `prefill_impl` 有 16 处提前返回；任一失败（非法 token、launch 失败、超长 prompt）都会把矩阵留在引擎上，下一次任何会话的调用都吃到它 |
| `mask_override_used` 是引擎级粘性标志 | 一次 Valen 请求之后，**每次** fresh prefill 都永久清零 2.50 GiB FA KV（板上 44 ms），普通因果模型也不例外 |

修法是把状态搬回 `Session::Impl` 并用作用域守卫消费：

```cpp
bool Session::prefill_impl(...) {
  std::lock_guard<std::mutex> guard(e->mu);
  struct MaskScope {                       // 所有出口都清，包括以后的 return
    Impl* s;
    ~MaskScope() { s->prefill_visible.clear(); s->prefill_visible_rows.clear(); }
  } mask_scope(s);
  ...
}
```

`decode_layers()` 不再读共享状态，而是收一个 `const std::vector<std::vector<unsigned char>>*`：
prefill 的尾部回放传本会话自己的行，普通 `decode()` 传 `nullptr`（只能提交因果掩码）。
`mask_override_used` 整个删掉 —— "这个会话可能读到陈旧槽"是**会话**的属性，不是引擎的。

`tests/native/test_decode_submit.cpp` 的 14a–14f 按每条契约各写一个用例，其中 14d 复现的正是
跨会话泄漏：会话 B（history 8）在会话 A 的 prefill 被拒之后 decode，掩码可见 65 个 key 而不是 8 个。

### 5.2 掩码契约的边界：能表达什么、不能表达什么（MYS-3193 R1/R2/R5）

上节的修复解决了"掩码属于谁、用几次"，但没有解决"这个掩码这台硬件能不能真跑出来"。
三处遗留问题：

| 问题 | 现象 | 修法 |
|---|---|---|
| **R1 尾部回放** | 头文件承诺一次 prefill 的尾部回放"看到同一结构"。实际上尾部行走 decode 图，逐行只能看见**已写入**的 KV 槽，所以块内双向的 readout 行拿到的是因果掩码，而 prefill **返回成功** | 矩阵按**整段 prompt** 给。超出执行能力的可见关系在改动会话状态**之前**拒绝，报错点名 row/key 与补救方式（补齐到 64 的倍数） |
| **R2 尺寸契约** | 接口收调用方的方阵，prefill 却按内部 64 对齐后的图长校验，报错里出现调用方从未指定的 `L` | 矩阵尺寸 = prompt 长度；长度不符时两个数都写进错误信息。多 chunk 的带掩码 prompt 直接拒绝（掩码 prefill 图没有 past-KV 形式） |
| **R3 C 接口分配** | `rows²` 无上界、无 try/catch，ctypes 调用方拿到 `std::bad_alloc` 展开而不是 `-1` | 分配前校验 `rows <= seq_len-1`，两个 `assign` 包 try/catch 转成 `fail()`，失败不改会话状态 |
| **R4 尾部清零** | `zero_tail()` 丢弃 `bm_memset_device_ext` 返回值（`zero()` 是检查的），清尾失败后推理继续 | 检查返回值并置 `fault`，停止本次推理，保留首个错误 |
| **R5 重复清理** | `mask_override_session` 置位后无复位路径，同一 session 之后每次普通 prefill 都清 2.50 GiB FA KV（44 ms） | 改成 `mask_override_pending`：只覆盖"下一次 prefill"，被作用域守卫在**所有出口**清掉；`set_prefill_visibility(0)` 取消覆盖也复位。`restore()` 的清零由 `Reset::kRestore` 驱动，与本标志无关 |

矩阵的支持范围因此是明确的：

- `n <= 64`（预填充对齐长度）：整段 prompt 走 prefill 图，矩阵**逐行原样生效**，包括双向；
- `n > 64`：对齐的头走 prefill 图，其余行逐行走 decode 图。这些行只能看见**自己位置及之前**的 key，
  所以任何"看见后面 token"的请求会被拒绝而不是降级。Valen 的做法是把 prompt 补到 64 的倍数
  （`tools/valen/run_valen.py`），让全部 readout 留在 prefill 图内。

`Session::prefill_alignment()` 暴露对齐长度，调用方据此决定补齐多少，不必再猜。

新增 7 条主机用例（15–21）分别覆盖：拒绝与不影响状态、可表达矩阵确实传到 prefill 图与尾部、
尺寸报错带两个数、2,000,000 行不抛异常、清尾失败停止推理、一次性标志不粘、`restore()` 仍清零。
`fake_bm` 增加 `fail_memset_after` 钩子，用于精确命中**尾部**清零（而不是 `activate()` 的整缓冲区清零）。

### 5.3 首轮复验退回的三处补齐（同一 PR）

负责人复验确认 R2/R5 语义正确，但指出 R1 的**物理落点**、R3 的**上限一致性**、R4 的**首因留存**
仍有缺口。三条都成立，已修：

| # | 复验指出的问题 | 修法 |
|---|---|---|
| **R1** | decode 图的掩码不是"一个 KV 槽一格"。真实 bmodel 是 `attention_mask [1,1,1,2049]` 配 `history_k [1,2048,...]`：前 2048 格是历史 KV，**最后一格才是本次嵌入的当前 token**。原实现把逻辑 key c 直接写到物理第 c 格，于是"这一行看不看自己"落到了历史槽 `cur_pos` 上 —— 隐藏自己的行仍然看得见自己，显示自己的行反而多暴露了一个历史位置 | `decode_layers` 按图的真实布局写：逻辑 key `c < cur_pos` → 历史格 `c`，逻辑 key `cur_pos` → **末格**。评审探针（100 token 第 64 行分别显示/隐藏自身）现在得到 `(历史64,末格)=(0,0)/(0,1)`，与期望一致 |
| **R3** | setter 只按 `seq_len` 限制，实际执行还要求单分块能容纳矩阵；内存不足时 C 接口要能返回 `-1` 且不分配 | 抽出 `Impl::prefill_mask_rows() = min(max_input, seq_len-1)`，**setter 与 prefill 共用同一表达式**，并在分配前校验。上限内的小规模矩阵分配失败时返回 `-1` + 消息，原先待用的矩阵保持不变 |
| **R4** | 单次清尾失败确实立刻停止，但后续被拒请求把 `last_error` 覆盖成通用 "NPU fault earlier in this process"，首因丢失 | 引擎新增 `fault_reason`，所有置 `fault` 的路径统一走 `fault_out()`（首个原因留存）；`Engine::last_error()` 在 fault 状态下返回该原因。后续 decode/prefill 被拒、读会话状态都不再覆盖它 |

R1 的负向验证：把映射改回旧写法，新增用例立即报 3 处失败（末格不跟随、历史格被污染），
说明用例打的是真目标。

R3 的负向验证更直接：旧上限下传 `max_input+1 = 513` 的矩阵，旧代码会在校验前解引用调用方
缓冲区并**段错误**（`run_tests.sh` 报 `Segmentation fault`）。这既证明用例有效，也说明
"上限必须在分配前校验"不是风格问题。

R4 的负向验证：把 `last_error()` 退回读原始字段，新增用例报 3 处失败（被拒的 decode/prefill
分别报告 `decode before prefill` 和通用 fault 消息），首因确实丢了。

### 5.4 二轮复验：内存持续不足时 C 接口必须仍返回 -1（MYS-3195）

掩码 setter 在空矩阵、图不支持掩码、尺寸越界和矩阵拷贝失败时返回 `-1`，保留已挂起的矩阵。这些诊断仅含固定 ASCII 文本与整数，直接写入预留空间。普通接口仍保留完整诊断，包括长 UTF-8 文件路径。

`*err` 和 `llm_last_error()` 指向调用线程保存的同一份文本。该指针有效至本线程下一次记录 C 接口错误或线程退出。需要更久时应提前复制。传入 `err == NULL` 时仍返回 `-1`，可通过 `llm_last_error()` 读取原因。

若引擎已有设备故障，接口优先报告最初的故障原因。仅当该原因超出 setter 的预留空间且完整复制也因内存不足失败时，才在 UTF-8 字符边界截断并追加 `...`。

## 6. 决策头在 CPU

Mixer / Grounding 是普通 MLP/GELU/Softplus，几 k FLOP × 几十行，放 NPU 得不偿失。
`tools/valen/valen_heads.py` 是 numpy 实现，与 checkpoint 自带 torch 头对比
**max abs diff ≤ 1.5e-7**（Mixer 9.5e-8、Grounding logits 1.5e-7、boxes 1.0e-7）。

## 6.5 对拍基准：官方 FP32 ONNX 与原生 PyTorch 两条路径

官方同时发布原生权重（PyTorch）和 ONNX 导出，两者都是"官方实现"，
所以板上对拍必须先说清基准是哪一条：

| 参考 | 跑法 | 与板端的关系 |
|---|---|---|
| 原生 PyTorch FP32 | checkpoint 自带 `modeling_valen.py::predict`，CPU | 历史对拍基准 |
| 官方 FP32 ONNX | `valen_onnx.json` 的 `fp32` 变体，ORT `CPUExecutionProvider` | 与板上 bmodel 同源（bmodel 也由同一份导出/权重转来） |

`tools/valen/run_onnx_reference.py` 用官方 `valen-sdk[onnx]==0.5.1` 跑第二条，
**不重写请求编译、掩码、视觉前处理或响应公式**——那些重写一遍就等于拿板上结果
和第三份实现比。`reference_delta.py` 逐项列出两条官方路径之间的差，
这个差是移植无法做得更好的下限：板端误差小于它，说明板端与参考的差异已经落在
官方两条实现自身的分歧之内。

`valen_sdk` 的 fp32 变体在 `valen_onnx.json` 里声明 `minimum_onnxruntime: 1.31.0`，
低于此版本的 ORT 会在加载前被 SDK 拒绝；`decision` 图实际用到 6 个
`com.microsoft` 算子，所以 ORT 版本是复跑的一部分，必须记录（见参考 JSON 的
`runtime` 段）。

两条参考都**按请求本身解析媒体**：请求点名的图片找不到时以非零退出并列出用例与路径，
不会退回默认图。否则算出的参考对应的是另一张图，板端永远对不上——而"只问 predicate
的图片请求"拿不到分数，本来就是图片没被送进引擎造成的。

## 7. 复跑

```bash
# 1) 权重按 tpu-mlir 的命名重打包（backbone.* -> model.*，丢弃 CPU 侧头）
python3 tools/valen/repack_for_tpumlir.py <ckpt>/model.safetensors <model>
# 2) 转换
python3 tools/valen/convert.py <model> <out> --seq 2048
# 3) 官方参考计划（x86，需 transformers + torch）
python3 tools/valen/run_reference.py ref.json
python3 tools/valen/run_onnx_reference.py --model <onnx-fp32> --out onnx.json \
    --cases requests.json --verify-sha256
python3 tools/valen/dump_official_plan.py
# 4) 板上执行
python3 tools/valen/run_valen.py --bmodel <bmodel> --lib <libcv84x6_llm.so> \
    --plans official_plans.json --heads heads.npz --image scene.png --out board.json
# 5) 对拍
python3 tools/valen/compare.py ref.json board.json
```

`tools/valen/order_probe.py` 是状态隔离回归：固定交错顺序跑两遍同一计划，
打印分数漂移（应为 0）。

## 7.5 服务接入：`decisions` 类型、`/v1/decisions` 与控制台（MYS-3181）

上面七节是**模型怎么跑对**。本节是**服务怎么把它提供出去**：一个模型类型、一个
HTTP 路由、一个控制台面板。执行器本身没有改动 —— `app/engine/valen.py` 直接调用
`tools/valen/run_valen.py` 的 `prepare_image` / `compile_request` / `run_case` /
`evaluate`，也就是 10184 对拍跑过的那几个文件，所以两个入口不会给出两种答案。

### 7.5.1 为什么要一个独立的模型类型

Valen 不是生成模型：一次前向回答整个请求，`output_tokens` 恒为 0。如果它落在
`chat` 类型里，就会出现在 agent 的模型菜单里，并对每一轮对话回一个空串 —— 一个
能加载、能调用、永远答非所问的模型。所以它有：

| 项 | 值 | 位置 |
| --- | --- | --- |
| 类型名 | `decisions` | `core.models.KINDS` |
| 识别前缀 | bmodel 文件名以 `valen` 开头 | `core.models.KIND_PREFIXES` |
| 兜底配置目录 | `model-config/valen_decision` | `core.models.KIND_CONFIG_DIRS` |
| 空闲卸载范围 | 属于 `AUX_KINDS`（无跨请求 KV） | `core.models.AUX_KINDS` |
| 内存额度 | 192 MiB 工作缓冲，不是会话 KV | `mem_limit.AUX_WORKING_BYTES` |
| 路由 | `POST /v1/decisions` | `api/openai_api.py` |

★ **编译器产出的文件名不带这个前缀**：`model_bf16_seq2048_…_20261130_132748.bmodel`
匹配不到任何前缀，会**静默落成 `chat`**。所以模型目录必须按下面的方式组装，
`tools/valen/package_model.py` 就是干这件事的（改名 + 放 `heads.npz` + 放
`config/tokenizer.json`），并且打印每个文件的 SHA256：

```bash
python3 tools/valen/package_model.py \
    --bmodel /data/valen_test/model_bf16_seq2048_bm1684x2_4core_dynamic_20261130_132748.bmodel \
    --heads  /data/valen_test/heads.npz \
    --config /path/to/Valen-Decision-1.5-0.8B \
    --out    /data/cv84x6_llm_server/models
# -> /data/cv84x6_llm_server/models/valen-decision-1.5-0.8b/
#      valen-bf16_seq2048_bm1684x2_4core_dynamic_20261130_132748.bmodel
#      heads.npz
#      config/tokenizer.json …
```

已经装成 `chat` 的目录不需要重装：`GET /api/models` 会按新规则重扫，改完文件名
之后刷新页面即可；正在服务的同名进程不会被接管（`--kind` 不同，见
`ModelManager._match_survivor`），先点「卸载」再加载。

### 7.5.2 tokenizer 必须是这个模型自己的

`model-config/valen_decision/tokenizer.json` 与 `qwen3_5-config/tokenizer.json`
**词表相同、切分不同**：Qwen3.5 那份的 Split 正则包含 `\p{M}`，Valen 那份不含。
拉丁文和中文逐 token 一致（8 个参考请求全部相同），所以这个差别很容易被当成
"可以复用"；但含组合记号的文字会切出不同的 id（`कि` 在 Valen 下是
`[62516, 37565]`，在 qwen3_5 下是 `[153895]`），而用错 tokenizer **不会报错**，
只会让板和参考回答不同的题面。

`app/engine/valen.py` 因此在配置目录缺 `tokenizer.json` 时**直接拒绝加载**，不退回
对话模型的配置。来源与摘要见 `model-config/valen_decision/SOURCE.md`；
`tests/test_decisions_contract.py` 同时钉住摘要和"两者确实不同"这个事实。

### 7.5.3 请求契约与媒体

请求体是官方 Valen 契约 `{input, questions[, temperature[, model]]}`，
`app/api/decisions.py` 的 `validate()` 是 `valen_sdk.protocol.to_internal`（0.5.1）
的逐条复现 —— 包括"无名题按序号命名"、"choice 的值可以是布尔"、"布尔不是
temperature"这些看起来琐碎的规则。不直接依赖 SDK：它需要 torch，板上没有，
而这段代码要跑在**没有 NPU 库的 API 进程**里，在请求到达 worker 之前就拒掉。

**图片只收内联 `data:` URL**，不收路径、不抓远程：

| 输入 | 结果 |
| --- | --- |
| `data:image/png;base64,…` | 解码后随 RPC 发给 worker |
| `https://…/a.png` | 400：这块板离线，让**服务**去取一个调用方指定的 URL 是 SSRF 面 |
| `/data/scene.png` | 400：带一句"改发 data URL" |

单张上限 24 MiB（官方 SDK 自己的上限），整请求 48 MiB。图片以 base64 走
worker 的 socket 而不是共享路径：写文件再让 worker 去读，等于在两个进程之间
开了一条"任何能写那个路径的东西都能改"的通道。

★ **图片在请求里的位置决定它配哪道题**。API 把每张图的字节按内容顺序解出来，
worker 用同一个函数（`decisions.image_parts`）走一遍请求把它们贴回去，所以
一道指向图 0 的 bbox 题不会拿到图 1 的像素。

`temperature` 与官方**同义**：按 `valen_sdk.responses.answer` 的写法把候选 logits
除以它再做 softmax（`softmax(logits / T)`）。默认值 1.0 是恒等变换 —— 已验收的
板端对拍不传这个字段，所以那组数字不受影响；传非默认值时得到的是参考实现会给的
分布。`bbox` 题没有候选，不受它影响（grounding 头选的是框，不是候选）。

> 上一轮这里写的是「接受并校验但不参与计算」。本轮按复验意见改成真正生效，
> 并补了测试：`tests/test_decisions_contract.py::test_temperature_reshapes_the_distribution`。

### 7.5.4 响应

一题一条，顺序与提问顺序一致，只带该类型有的字段 —— 与官方 `to_public` 相同：

```json
{
  "id": "decisions-…", "object": "decisions", "model": "valen-decision-1.5-0.8b",
  "answers": [
    {"name": "refund",  "type": "predicate", "probability": 0.916244},
    {"name": "intent",  "type": "choice", "choice": "billing",
     "probabilities": [{"value": "billing", "probability": 0.9967}, …],
     "confidence": 0.9951},
    {"name": "urgency", "type": "score", "score": 2.721165,
     "probabilities": [{"label": "none", "value": 0, "probability": 0.0327}, …],
     "confidence": 0.7193},
    {"name": "mug",     "type": "bbox", "bbox": [0.5612, 0.3938, 0.7542, 0.6521],
     "point": [0.6577, 0.5230], "confidence": 0.98}
  ],
  "usage": {"input_tokens": 206, "output_tokens": 0}
}
```

`usage.output_tokens` 恒为 0 而不是省略：官方响应带这个字段，客户端相加时应该加 0。

**错误码**沿用 `/v1` 的约定：请求不合契约 400（说明写清是哪一题、哪个字段），
队列满 429，模型未加载 409，worker 故障 503。

### 7.5.5 可运行的 curl 示例

下面两条都在 10184 上实际跑过（服务 `0.6.38` + `build/inputs/lib/libcv84x6_llm.so`），
输出就是 §7.5.4 里那两组数字。`KEY` 从控制台「API Key」页新建一个 inference key 取。

**文本多问**（两道判断题 + 一道选择题）：

```bash
curl -sS http://127.0.0.1:8000/v1/decisions \
  -H "Authorization: Bearer $KEY" -H 'Content-Type: application/json' \
  -d @- <<'JSON' | python3 -m json.tool
{
  "model": "valen-decision-1.5-0.8b",
  "input": "I was charged twice for order 88213 and I want a refund, but keep the subscription active.",
  "questions": [
    {"name": "refund", "type": "predicate",
     "instructions": "Is the customer asking for a refund?"},
    {"name": "cancel", "type": "predicate",
     "instructions": "Is the customer cancelling the subscription?"},
    {"name": "intent", "type": "choice",
     "instructions": "What is the customer's primary intent?",
     "choices": [
       {"value": "billing",  "description": "Payment, invoice or refund issues."},
       {"value": "delivery", "description": "Shipping, tracking or address issues."},
       {"value": "account",  "description": "Login, profile or subscription changes."}]}
  ]
}
JSON
```

板端实测（与官方 FP32 ONNX 的差见 §6.5）：

```
refund  probability = 0.916244      （ONNX 0.915057，差 0.00119）
cancel  probability = 0.009028      （ONNX 0.008336，差 0.00069）
intent  choice = billing  confidence = 0.994939
```

**图片定位 + 判断**：同一张图，一道定位题、一道判断题、一道选择题。图片必须是
内联 `data:` URL，所以先用 `base64` 拼好 JSON 再发。

★ **题集就是这三道题，图前不要加文字** —— 这样才复现已验收的数字。同一张
`scene.png` 实测：本节这组给出 `bbox [0.5612, 0.3938, 0.7542, 0.6521]`、
`has_mug 0.932143`，与 MYS-3180 的板端验收**逐位相同**；只问前两道题得到
`[0.5641, 0.3986, 0.7534, 0.6489]` / `0.925746`（IoU 0.9505，仍在容差内，但不是
公布的那个数）；在图前再加一句话会继续偏移。决策模型的题集属于 prompt 的一部分，
不是可以随意增删的装饰。控制台的图片示例按这一组固定（`DECISION_IMAGE_QUESTIONS`）。面板还会带上列表里已有的
文本题，题集变长会让数字小幅移动：默认四道文本题 + 这三道图题时，同一张图给出
`[0.5577, 0.3927, 0.7557, 0.6458]` / `0.9356`（相对上面的框 IoU 0.9475、概率差 0.0035），
仍远在公布的容差（IoU 0.9 / 0.05）之内。

```bash
IMG=$(base64 -w0 /data/valen_test/scene.png)
python3 -c '
import json, sys
print(json.dumps({
  "model": "valen-decision-1.5-0.8b",
  "input": [{"role": "user", "content": [
    {"type": "input_image", "image_url": "data:image/png;base64," + sys.argv[1]}]}],
  "questions": [
    {"name": "mug", "type": "bbox", "instructions": "The red mug.", "image": 0},
    {"name": "has_mug", "type": "predicate",
     "instructions": "Is there a mug on the table?"},
    {"name": "scene_type", "type": "choice",
     "instructions": "What kind of scene is this?",
     "choices": [{"value": "indoor", "description": "An indoor scene."},
                 {"value": "outdoor", "description": "An outdoor scene."}]}]},
  ensure_ascii=False))' "$IMG" > /tmp/decisions.json

curl -sS http://127.0.0.1:8000/v1/decisions \
  -H "Authorization: Bearer $KEY" -H 'Content-Type: application/json' \
  --data-binary @/tmp/decisions.json | python3 -m json.tool
```

板端实测（10184，本轮从控制台下载的全新安装）：

```
mug         bbox = [0.5612, 0.3938, 0.7542, 0.6521]  confidence = 0.8736
has_mug     probability = 0.932143
scene_type  choice = indoor
```

**两条拒绝**（都是 400，说明在 `error.message`）：

```bash
# 视频：这个端口不支持
curl -sS http://127.0.0.1:8000/v1/decisions \
  -H "Authorization: Bearer $KEY" -H 'Content-Type: application/json' \
  -d '{"model":"valen-decision-1.5-0.8b",
       "input":[{"role":"user","content":[{"type":"input_video","video_url":"data:video/mp4;base64,AA"}]}],
       "questions":[{"name":"a","type":"predicate","instructions":"x"}]}'
# -> 400 video is not supported by this port; send an image or text

# 远程图片：不抓
curl -sS http://127.0.0.1:8000/v1/decisions \
  -H "Authorization: Bearer $KEY" -H 'Content-Type: application/json' \
  -d '{"model":"valen-decision-1.5-0.8b",
       "input":[{"role":"user","content":[{"type":"input_image","image_url":"https://example.com/a.png"}]}],
       "questions":[{"name":"a","type":"predicate","instructions":"x"}]}'
# -> 400 remote media is not supported: https://example.com/a.png. Send the image inline as a data URL
```

### 7.5.6 与其它类型的边界

| 场景 | 结果 |
| --- | --- |
| 拿对话模型调 `/v1/decisions` | 400，指名该去 `/v1/chat/completions` |
| 拿 decisions 模型调 `/v1/chat/completions` | 400，指名该去 `/v1/decisions` |
| agent 的模型菜单 | 不出现（`AGENT_MODEL_KINDS` 只有 `chat`） |
| 知识库回答 | 不作为候选（同上） |
| 空闲自动卸载 / 按需自动加载 | 适用（属于 `AUX_KINDS`，默认仍是关闭，逐模型可开） |

### 7.5.7 控制台

「对话测试」页按模型类型出面板：选一个 `decisions` 模型，得到的是文本输入、可增删的
问题列表（四种类型各自带候选编辑）、可选一张图，结果区按题显示概率条 / 结论 / 期望分 /
定位框（框画在原图上，鼠标移到某条答案会高亮对应框）。

面板全部走 `/api/test/decisions`，它直接调用 `/v1/decisions` 的处理函数 ——
和 `/api/test/ocr`、`/api/test/embeddings` 同一个做法，所以面板看到的校验、错误码和
响应形状就是 API 客户端拿到的，不存在第二份实现。

### 7.5.8 内置一键下载

Valen 在 `CATALOG` 里是一条三件套条目（`app/core/downloader.py`），控制台「模型」页
「决策」页签上的 **dfss 下载** 按钮就是它。三份资源、地址、MD5 与字节数如下
（负责人已回下载核验；本轮又在 10184 上用真实 DFSS 拉取复核了一遍）：

| 文件 | 地址（均以 `open@sophgo.com:/tools/cv84x6_llm_server/` 开头） | 字节 | MD5 |
| --- | --- | --- | --- |
| bmodel | `valen-decision-1.5-0.8b_bf16_seq2048_bm1684x2_4core_dynamic_20261130_132748.bmodel` | 1,715,707,904 | `0f875663c912fc575b5358493cd19ab2` |
| 决策头 | `valen-decision-1.5-0.8b/e079395f/heads.npz` | 17,927,586 | `cf93a8b3f10b91f5a31321282bfc4149` |
| 分词器 | `valen-decision-1.5-0.8b/e079395f/tokenizer.json` | 19,989,325 | `4010c9c068169f29bca5d89c5d8e967c` |

★ **安装布局是 worker 要的那一种，不是 DFSS 存的那一种。** 下载器过去只会把每个文件
按自己的文件名平铺进 `models/<id>/`，而 `ModelManager.config_dir_for` 只在
`config/` 下找 tokenizer —— 于是三件套会"下载成功、显示已安装、加载时拒绝"。所以
`files` 的每一项现在可以声明 `install_as`（相对模型目录的路径），Valen 的三项分别是
原文件名、`heads.npz`、`config/tokenizer.json`：

```
models/valen-decision-1.5-0.8b/
    valen-decision-1.5-0.8b_bf16_seq2048_…_dynamic_20261130_132748.bmodel
    heads.npz
    config/tokenizer.json
```

`install_as` 会被校验（拒绝绝对路径、`..`、空路径），因为它决定下载的字节落到哪里。

控制台首次识别已有安装时，会核对 bmodel、决策头和分词器的大小与 MD5；三项通过后显示「已在磁盘」。后续轮询复用校验结果，文件被修改或替换后会重新校验。

`GET /api/catalog` 的 `missing_files` 列出缺件，`invalid_files` 列出校验失败的文件。两种情况下均可在「决策」页签点击 **dfss 下载** 修复。下载器在暂存目录逐项核验，通过后安装到模型目录。

注意 **空间**：三件套合计约 1.75 GB。10184 的 `/data` 只剩 1.6 GB，放不下，所以本轮
板端实测把隔离数据放在根分区（`/srv/mys3181`，当时可用 5.2 GB）；服务用
`--data-root` 指过去，既有服务与模型不受影响。

### 7.5.9 包内容

`scripts/package.sh` 随包带上 `tools/valen/{run_valen,request,valen_mask,valen_heads,package_model}.py`
与 `model-config/valen_decision/tokenizer.json`，并把后者加进必需文件清单：
少了它，decisions 类型的 worker 启动时就会拒绝加载（见 7.5.2），而这一点必须在出包时
就失败，不能等到板上。

bmodel 与 `heads.npz` **不进包**（1.6 GB 的板端编译产物 + 导出权重）：它们由上面的
一键下载取得。手工组装模型目录（离线、或用自己的构建）仍然可以用
`tools/valen/package_model.py`，它打印每个文件的 SHA256。

## 8. 版本

- tpu-mlir `1.30.2-38`（镜像内有 `num_split_fused_moe=2` 的手工改动，Valen 是稠密模型不受影响；
  沿用 `docs/qwen35-small.md` 的做法，转换前应比对 `.orig`）
- libsophon 0.4.15，芯片 bm1684x2，4 core
