import { useEffect, useState } from 'react'
import { api, fmtBytes, type ModelSettingsRaw, type ModelSettingsView } from '../api'

/** One model's own settings: idle unload, on-demand load, device-memory ceiling,
 *  and v1.0.0 GGUF hardware placement (1/2/4-core affinity, multi-chip TP/PP,
 *  and context length override). */

const AUX = ['embedding', 'rerank', 'asr', 'ocr']

type IdleMode = 'default' | 'off' | 'custom'
type LoadMode = 'default' | 'on' | 'off'
type MemMode = 'default' | 'custom'

const CORE_PRESETS: { value: string; label: string; cores: number[] | null }[] = [
  { value: 'default', label: '默认（4 核 0,1,2,3）', cores: null },
  { value: '0,1,2,3', label: '4 核 [0,1,2,3]', cores: [0, 1, 2, 3] },
  { value: '0,1', label: '2 核 [0,1]', cores: [0, 1] },
  { value: '2,3', label: '2 核 [2,3]', cores: [2, 3] },
  { value: '0', label: '1 核 [0]', cores: [0] },
  { value: '1', label: '1 核 [1]', cores: [1] },
  { value: '2', label: '1 核 [2]', cores: [2] },
  { value: '3', label: '1 核 [3]', cores: [3] },
]

const MULTI_PRESETS: { value: string; label: string; mode: string | null; devices: number[] | null }[] = [
  { value: 'none', label: '单芯（默认）', mode: null, devices: null },
  { value: 'tp:0,1', label: '双芯 TP=2 [0,1]', mode: 'tp', devices: [0, 1] },
  { value: 'pp:0,1', label: '双芯 PP=2 [0,1]', mode: 'pp', devices: [0, 1] },
  { value: 'tp:0,1,2,3', label: '四芯 TP=4 [0,1,2,3]', mode: 'tp', devices: [0, 1, 2, 3] },
  { value: 'pp:0,1,2,3', label: '四芯 PP=4 [0,1,2,3]', mode: 'pp', devices: [0, 1, 2, 3] },
]

function multiKey(mode?: string | null, devices?: number[] | null): string {
  if (!mode || mode === 'none') return 'none'
  const devStr = (devices && devices.length ? devices : [0, 1]).join(',')
  const candidate = `${mode}:${devStr}`
  return MULTI_PRESETS.some((p) => p.value === candidate) ? candidate : `${mode}:0,1`
}

export default function ModelSettings({ id, onSaved, onClose }: {
  id: string
  onSaved: () => void
  onClose: () => void
}) {
  const [view, setView] = useState<ModelSettingsView | null>(null)
  const [globals, setGlobals] = useState<{ idle: number; auto: boolean } | null>(null)
  const [idleMode, setIdleMode] = useState<IdleMode>('default')
  const [idleMin, setIdleMin] = useState('10')
  const [loadMode, setLoadMode] = useState<LoadMode>('default')
  const [memMode, setMemMode] = useState<MemMode>('default')
  const [memMb, setMemMb] = useState('')
  const [coreKey, setCoreKey] = useState('default')
  const [multiPreset, setMultiPreset] = useState('none')
  const [ppSplit, setPpSplit] = useState('')
  const [ctxLen, setCtxLen] = useState('')
  const [err, setErr] = useState('')
  const [busy, setBusy] = useState(false)

  const fill = (v: ModelSettingsView) => {
    setView(v)
    const s = v.settings
    if (s.idle_unload_min === null) setIdleMode('default')
    else if (s.idle_unload_min === 0) setIdleMode('off')
    else { setIdleMode('custom'); setIdleMin(String(s.idle_unload_min)) }
    setLoadMode(s.auto_load === null ? 'default' : s.auto_load ? 'on' : 'off')
    if (s.mem_limit_mb === null) {
      setMemMode('default')
      setMemMb(v.mem_limit_default_bytes ? String(Math.round(v.mem_limit_default_bytes / 2 ** 20)) : '')
    } else { setMemMode('custom'); setMemMb(String(s.mem_limit_mb)) }
    setCoreKey(s.core_list && s.core_list.length ? s.core_list.join(',') : 'default')
    setMultiPreset(multiKey(s.multi_mode, s.multi_devices))
    setPpSplit(s.pp_split ?? '')
    setCtxLen(s.context_length ? String(s.context_length) : '')
  }

  useEffect(() => {
    api.modelSettings(id).then(fill).catch((e) => setErr(e instanceof Error ? e.message : '读取失败'))
    api.getSettings().then((s) => setGlobals({ idle: s.aux_idle_unload_min ?? 0, auto: Boolean(s.aux_auto_load) }))
      .catch(() => undefined)
  }, [id])

  if (!view) {
    return <div className="model-settings">{err ? <p className="err-text">{err}</p> : <span className="spin" />}</div>
  }

  const aux = AUX.includes(view.kind)
  const dIdle = aux ? (globals?.idle ?? 0) : 0
  const dAuto = aux ? Boolean(globals?.auto) : false
  const dMem = view.mem_limit_default_bytes
  const lim = view.limits
  const chosenMulti = MULTI_PRESETS.find((p) => p.value === multiPreset) ?? MULTI_PRESETS[0]

  const save = async () => {
    setBusy(true)
    setErr('')
    try {
      const chosenCore = CORE_PRESETS.find((p) => p.value === coreKey) ?? CORE_PRESETS[0]
      const body: Partial<ModelSettingsRaw> = {
        idle_unload_min: idleMode === 'default' ? null : idleMode === 'off' ? 0 : Math.trunc(Number(idleMin)),
        auto_load: loadMode === 'default' ? null : loadMode === 'on',
        mem_limit_mb: memMode === 'default' ? null : Math.trunc(Number(memMb)),
        core_list: chosenCore.cores,
        multi_mode: chosenMulti.mode,
        multi_devices: chosenMulti.devices,
        pp_split: chosenMulti.mode === 'pp' && ppSplit.trim() ? ppSplit.trim() : null,
        context_length: ctxLen.trim() ? Math.trunc(Number(ctxLen)) : null,
      }
      if (idleMode === 'custom' && !(body.idle_unload_min! >= 1 && body.idle_unload_min! <= lim.idle_unload_min_max)) {
        throw new Error(`空闲时间需要 1–${lim.idle_unload_min_max} 分钟`)
      }
      if (memMode === 'custom' && !(body.mem_limit_mb! >= lim.mem_limit_mb_min && body.mem_limit_mb! <= lim.mem_limit_mb_max)) {
        throw new Error(`内存上限需要 ${lim.mem_limit_mb_min}–${lim.mem_limit_mb_max} MiB`)
      }
      if (body.context_length !== null && body.context_length !== undefined
        && !(body.context_length >= 256 && body.context_length <= 262144)) {
        throw new Error('上下文长度需要在 256–262144 之间')
      }
      fill(await api.saveModelSettings(id, body))
      onSaved()
      onClose()
    } catch (e) {
      setErr(e instanceof Error ? e.message : '保存失败')
    } finally {
      setBusy(false)
    }
  }

  const staticB = view.mem_static_bytes
  const usedB = view.mem_used_bytes
  return (
    <div className="model-settings" data-testid={`model-settings-${id}`}>
      <div className="ms-row">
        <div className="ms-label">物理核组（1/2/4-core）</div>
        <div className="ms-control">
          <select value={coreKey} onChange={(e) => setCoreKey(e.target.value)} data-testid="ms-core-list">
            {CORE_PRESETS.map((p) => (
              <option key={p.value} value={p.value}>{p.label}</option>
            ))}
          </select>
        </div>
        <p className="note ms-help">
          指定 CV84X6_CORE_LIST 物理核组：如 2 核 [0,1] 跑主对话 + 2 核 [2,3] 跑辅助模型，实现多模型并行无干扰（下次加载生效）。
        </p>
      </div>

      <div className="ms-row">
        <div className="ms-label">多芯并行（TP / PP）</div>
        <div className="ms-control">
          <select value={multiPreset} onChange={(e) => setMultiPreset(e.target.value)} data-testid="ms-multi-mode">
            {MULTI_PRESETS.map((p) => (
              <option key={p.value} value={p.value}>{p.label}</option>
            ))}
          </select>
          {chosenMulti.mode === 'pp' && (
            <span className="ms-inline">
              <input type="text" placeholder="分层比例，如 50,50" value={ppSplit}
                     onChange={(e) => setPpSplit(e.target.value)}
                     aria-label="PP 分层比例" data-testid="ms-pp-split" style={{ width: 140 }} />
            </span>
          )}
        </div>
        <p className="note ms-help">
          多芯整机可选张量并行（TP=2/4）或流水线并行（PP=2/4），单芯 EVB 请保持「单芯（默认）」（下次加载生效）。
        </p>
      </div>

      <div className="ms-row">
        <div className="ms-label">上下文长度覆盖</div>
        <div className="ms-control">
          <input type="number" min={256} max={262144} step={1024} placeholder="留空跟随 GGUF 默认"
                 value={ctxLen} onChange={(e) => setCtxLen(e.target.value)}
                 aria-label="上下文长度" data-testid="ms-context-length" style={{ width: 180 }} />
          <span className="note">token</span>
        </div>
        <p className="note ms-help">
          传给 llama-server -c 参数；留空时按模型默认上下文自动设置（下次加载生效）。
        </p>
      </div>

      <div className="ms-row">
        <div className="ms-label">空闲自动卸载</div>
        <div className="ms-control">
          <select value={idleMode} onChange={(e) => setIdleMode(e.target.value as IdleMode)} data-testid="ms-idle-mode">
            <option value="default">跟随默认（{dIdle ? `${dIdle} 分钟` : '不卸载'}）</option>
            <option value="off">不自动卸载</option>
            <option value="custom">空闲一段时间后卸载</option>
          </select>
          {idleMode === 'custom' && (
            <span className="ms-inline">
              <input type="number" min={1} max={lim.idle_unload_min_max} value={idleMin}
                     onChange={(e) => setIdleMin(e.target.value)} aria-label="空闲分钟数" data-testid="ms-idle-min" />
              <span className="note">分钟</span>
            </span>
          )}
        </div>
        <p className="note ms-help">
          {(aux ? '全局默认在「设置 → 辅助模型自动卸载」。' : '大模型默认不自动卸载，只有在这里单独开启才会生效。')
            + '没有请求在处理、并且超过这段时间没被用过，才会卸载。'}
        </p>
      </div>

      <div className="ms-row">
        <div className="ms-label">按需自动加载</div>
        <div className="ms-control">
          <select value={loadMode} onChange={(e) => setLoadMode(e.target.value as LoadMode)} data-testid="ms-load-mode">
            <option value="default">跟随默认（{dAuto ? '开启' : '关闭'}）</option>
            <option value="on">开启</option>
            <option value="off">关闭</option>
          </select>
        </div>
        <p className="note ms-help">
          未加载时有请求用到它，就先加载再处理；关闭时返回「未加载」。{!aux && view.auto_load_note}
        </p>
      </div>

      <div className="ms-row">
        <div className="ms-label">设备内存上限</div>
        <div className="ms-control">
          <select value={memMode} onChange={(e) => {
            const m = e.target.value as MemMode
            setMemMode(m)
            if (m === 'custom' && !memMb && dMem) setMemMb(String(Math.round(dMem / 2 ** 20)))
          }} data-testid="ms-mem-mode">
            <option value="default">推算默认（{dMem ? fmtBytes(dMem) : '未知'}）</option>
            <option value="custom">自定义</option>
          </select>
          {memMode === 'custom' && (
            <span className="ms-inline">
              <input type="number" min={lim.mem_limit_mb_min} max={lim.mem_limit_mb_max} step={64} value={memMb}
                     onChange={(e) => setMemMb(e.target.value)} aria-label="内存上限 MiB" data-testid="ms-mem-mb" />
              <span className="note">MiB</span>
            </span>
          )}
        </div>
        <p className="note ms-help">
          {`静态占用 ${staticB ? fmtBytes(staticB) : '加载后可知'}${usedB !== null ? ` · 当前占用 ${fmtBytes(usedB)}` : ''}。`
            + '静态占用超过上限时拒绝加载；会话和前缀缓存只能用「上限 − 静态占用」。'}
        </p>
      </div>

      {err && <p className="err-text" data-testid="ms-error">{err}</p>}
      <div className="row" style={{ marginTop: 'var(--s-3)' }}>
        <button className="btn sm" onClick={() => void save()} disabled={busy} data-testid="ms-save">
          {busy ? '保存中…' : '保存'}
        </button>
        <button className="btn ghost sm" onClick={onClose} disabled={busy}>取消</button>
        <div className="spacer" />
        <span className="note">核组/多芯/上下文下次加载生效；卸载与内存设置立即生效</span>
      </div>
    </div>
  )
}
