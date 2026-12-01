# Valen-Decision-1.5-0.8B 的 tokenizer 与处理器配置

本目录是 `decisions` 类型模型的**兜底配置**：模型目录自带 `config/tokenizer.json`
时用自带的那份（`ModelManager.config_dir_for`），否则用这里。

| 文件 | 来源 | SHA256 |
| --- | --- | --- |
| `tokenizer.json` | `Valen-Team/Valen-Decision-1.5-0.8B` 修订 `e079395fe9b8e0763b384af403e636e91c1a1559` 的 `tokenizer.json` | `06b9509352d2af50381ab2247e083b80d32d5c0aba91c272ca9ff729b6a0e523` |
| `tokenizer_config.json` | 同上 | 随上游提供 |
| `processor_config.json` | 同上 | 随上游提供 |
| `chat_template.jinja` | 同上 | 随上游提供（本服务的执行器自己拼 prompt，不渲染模板；留着是为了对照） |

## 为什么不能复用 `qwen3_5-config/tokenizer.json`

词表相同（248044 个 BPE 条目 + 同样的特殊 token id），但**合并表与预分词器不同**：
Qwen3.5 那份的 Split 正则包含 `\p{M}`（组合记号）并把合并表写成空格分隔的字符串，
Valen 那份不含 `\p{M}` 且合并表是数组。拉丁文与中文文本两者逐 token 一致（8 个
参考请求全部相同），但含组合记号的文字会切出不同的 token —— 实测
`कि` 在 Valen 下是 `[62516, 37565]`、在 qwen3_5 下是 `[153895]`；天城文整句同理。

用错 tokenizer 不会报错，只会让板和官方参考回答**不同的题面**。所以 `decisions`
类型必须有自己的一份，`app/engine/valen.py` 在配置目录缺 `tokenizer.json` 时直接
拒绝加载而不是退回对话模型的配置。

## 重新取得

```bash
huggingface-cli download Valen-Team/Valen-Decision-1.5-0.8B \
  --revision e079395fe9b8e0763b384af403e636e91c1a1559 \
  tokenizer.json tokenizer_config.json processor_config.json chat_template.jinja \
  --local-dir model-config/valen_decision
sha256sum model-config/valen_decision/tokenizer.json   # 应为上表的摘要
```

模型本体（bmodel 与 `heads.npz`）**不入库**：bmodel 是 1.6 GB 的板端编译产物，
`heads.npz` 由 `tools/valen/export_heads.py` 从官方 checkpoint 导出。两者的取得与
校验见 `docs/valen-decision.md` §7。
