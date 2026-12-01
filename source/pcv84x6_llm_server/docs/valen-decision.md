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

5.3 的 R3 只把 `assign` 包进了 try/catch，**失败之后**的处理仍然会分配内存：

| 环节 | 为什么会分配 |
|---|---|
| `llm_engine.cpp` 的 OOM 诊断 | `"out of memory holding a " + std::to_string(rows) + "x" + ...` 每次都新建 `std::string` |
| `Engine::last_error()` | 返回 `std::string` 副本，C 入口一读就复制一次 |
| `c_api.cpp` 的 `set_error` | `g_last_error = msg` 是 `std::string` 赋值；容量不够时重新分配 |

三条都在 `extern "C"` 入口的失败路径上。一旦分配持续失败，本该"已处理"的
`std::bad_alloc` 会从 `extern "C"` 函数抛出 —— 那是 `std::terminate`，不是 `-1`。
所以"分配失败被捕获了"和"分配失败时接口还能用"是两件事。

现在这三处都不再分配：

- `Impl::last_error` / `fault_reason` 改成固定 `char[512]`；`fail_literal()` 用只做字符与
  整数运算的写入器拼消息（`"%dx%d"`），`fail_text()` 拼接两个字面量；
- `Engine::last_error_c_str()` 返回指向该缓冲区的指针，C 入口的失败路径只读它，
  不构造 `std::string`；`Engine::last_error()` 保留给已经能正常分配内存的调用方；
- `c_api.cpp` 的 `g_last_error` 改成 `thread_local char[1024]`，`set_error` 做有界 memcpy。

**契约**：`*err` 指向本线程的固定缓冲区，有效期到本线程下一次 `c_api` 调用；
超出容量时截断并补 `...`，不切在半个字符上。前两个指针参数（`err` 为 `NULL`）同样适用。

**负向验证**（`tests/native/test_mask_c_api.cpp`，替换全局 `operator new` 来计数并注入失败）：

| 回退的改动 | 结果 |
|---|---|
| OOM 诊断改回 `std::string` 拼接 | `terminate called after throwing an instance of 'std::bad_alloc'` |
| C 入口读回 `last_error()`（`std::string` 副本） | 同上 |
| `g_last_error` 改回 `std::string` | 同上 |
| 三处全部按 5.3 的原样 | 同上（`287 checks` 通过后 abort） |

即三处**各自独立**都会让整条路径抛异常，只修一处不够。改动后主机用例 38 项全过。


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

## 8. 版本

- tpu-mlir `1.30.2-38`（镜像内有 `num_split_fused_moe=2` 的手工改动，Valen 是稠密模型不受影响；
  沿用 `docs/qwen35-small.md` 的做法，转换前应比对 `.orig`）
- libsophon 0.4.15，芯片 bm1684x2，4 core
