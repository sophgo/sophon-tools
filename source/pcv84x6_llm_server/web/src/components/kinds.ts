import { kindOf, type ModelKind } from '../api'

/** The model page's sub-tabs in v1.0.0 (unified pure-GGUF 5 modalities). */
export type KindTab = 'chat' | 'embedding' | 'rerank' | 'asr' | 'ocr'

export const KIND_TABS: { id: KindTab; label: string; kinds: ModelKind[]; blurb: string }[] = [
  { id: 'chat', label: '大语言模型', kinds: ['chat'],
    blurb: '基于 llama.cpp + libggml-cv84x6.so，支持对话、视觉理解（VLM）、真实采样、工具调用、思考模式与 1/2/4 核及多芯并行，走 /v1/chat/completions。' },
  { id: 'embedding', label: 'Embedding', kinds: ['embedding'],
    blurb: '文本与多模态（WeMM）向量编码，基于 llama-server --embeddings，走 /v1/embeddings。' },
  { id: 'rerank', label: 'Reranker', kinds: ['rerank'],
    blurb: '给「查询 + 候选文档」逐对打分并排序，基于 llama-server --reranking，走 /v1/rerank（Jina/Cohere 格式）。' },
  { id: 'asr', label: '语音识别', kinds: ['asr'],
    blurb: '支持 Qwen3-ASR GGUF 与 Whisper.cpp，音频转文字与时间轴，走 /v1/audio/transcriptions（OpenAI 格式）。' },
  { id: 'ocr', label: 'OCR', kinds: ['ocr'],
    blurb: '基于 VLM GGUF（如 PaddleOCR-VL、Qwen3.5-VL）统一视觉管线提供文档、版面、表格与公式识别，走 /v1/ocr。' },
]

export function tabOf(kind: ModelKind): KindTab {
  return KIND_TABS.find((t) => t.kinds.includes(kind))?.id ?? 'chat'
}

export function tabOfModel(m: { kind?: string | null }): KindTab {
  return tabOf(kindOf(m))
}

/** Short label for one kind, for pills and the playground's model list. */
export const KIND_LABEL: Record<ModelKind, string> = {
  chat: '大语言模型',
  embedding: 'Embedding',
  rerank: 'Reranker',
  asr: '语音识别',
  ocr: 'OCR',
}

/** The /v1 route a kind is served on, as the docs page names it. */
export const KIND_ROUTE: Record<ModelKind, string> = {
  chat: '/v1/chat/completions',
  embedding: '/v1/embeddings',
  rerank: '/v1/rerank',
  asr: '/v1/audio/transcriptions',
  ocr: '/v1/ocr',
}
