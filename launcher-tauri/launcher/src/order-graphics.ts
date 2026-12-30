// The Order: 1886. The presets and what a configuration costs. Every number comes from
// crates/order-settings (presets.rs, estimate.rs); this draws them in the launcher's own
// components and applies a preset. Nothing here is measured on the player's PC.
import { invoke } from '@tauri-apps/api/core'
import { icons } from './controls'
import { setNotice } from './feedback'
import { flushSettingWrites, reportSaveFailure } from './persistence'
import { state } from './state'
import type { Values } from './types'
import { views } from './views'

type Span = [number, number]
type Times = [number, number, number]

export type OrderPreset = {
  id: string; label: string; hint: string; values: Values
  facts: [string, string][]; vram: Span; ms: Times | null; same_as: string | null
}
type Part = { key: string; label: string; low: number | null; typical: number | null; high: number | null; basis: string }
type Memory = {
  low: number; high: number; budget: number; limit: number; total: number
  verdict: 'fits' | 'tight' | 'over' | 'unknown'; parts: Part[]; notes: string[]
}
type Frame = {
  low: number; typical: number; high: number; cap: number; times: number; fps: Span
  verdict: 'fits' | 'tight' | 'over'; parts: Part[]; notes: string[]
}
type Line = {
  mode: 'has' | 'adds' | 'difference' | 'none'; against: string | null
  vram: Span | null; ram: Span | null; ms: Times | null
  vram_level: string | null; ram_level: string | null; gpu_level: string | null; cpu_level: string | null
  vram_basis: string | null; ram_basis: string | null; ms_basis: string | null; note: string
  state?: string | null; reason?: string
}
type Override = { key: string; label: string; requested: string; effective: string; reason: string }
export type OrderGraphics = {
  active: string; base: string | null; machine: { gpu: string }; presets: OrderPreset[]
  vram: Memory; ram: Memory; frame: Frame | null; settings: Record<string, Line>; stored: Values
  overrides?: Override[]; warnings?: string[]
}

let orderParsed: { text: string; graphics?: OrderGraphics } = { text: '' }
/** What Undo restores, and what the profile held right after the preset. */
let orderUndo: { profile: string; before: Values; after: string } | undefined

function orderGraphics(): OrderGraphics | undefined {
  const text = state.values?.['order.graphics']
  if (!text) return undefined
  if (orderParsed.text !== text) orderParsed = { text, graphics: JSON.parse(text) }
  return orderParsed.graphics
}

function orderText(text: string): string {
  return text.replace(/[&<>"]/g, c => `&#${c.charCodeAt(0)};`)
}

const orderBasisWords: Record<string, string> = {
  calculated: 'calculated', official: 'official', measured: 'recorded on RTX 5080', estimated: 'estimated', unknown: 'not known',
}

/** One figure or a range, in `unit`; a difference carries its sign. */
function orderSpan(low: number, high: number, unit: string, signed = false): string {
  const write = (value: number) => {
    const text = value.toFixed(1)
    if (!signed || Number(text) === 0) return Number(text) === 0 ? '0.0' : text
    return value > 0 ? '+' + text : text
  }
  const [a, b] = [write(low), write(high)]
  if (signed && Number(a) === 0 && Number(b) === 0) return 'no change'
  // A real amount too small for one decimal is not nothing.
  if (!signed && high > 0 && Number(b) === 0) return `under 0.1 ${unit}`
  if (a === b) return `${a} ${unit}`
  return signed ? `${a} to ${b} ${unit}` : `${a}-${b} ${unit}`
}

function orderGb(low: number, high: number, signed = false): string {
  return orderSpan(low / 1024, high / 1024, 'GB', signed)
}

/** Everything about one setting, for the side panel: what it costs, how it stands on this PC.
 * `shown` is a reason the panel already gives. Empty outside The Order and for settings with none. */
function orderCost(key: string, graphics = orderGraphics(), shown = ''): string {
  const line = graphics?.settings[key]
  if (!line) return ''
  // How the setting stands on this PC; plain "supported" says nothing.
  const words: Record<string, string> = {
    recommended: 'Recommended', expensive: 'Expensive', memory: 'Memory pressure', experimental: 'Experimental',
    'missing-runtime': 'Missing runtime', unsupported: 'Unsupported', unknown: 'Unknown',
  }
  const rows: [string, string][] = []
  const signed = line.mode === 'difference'
  if (line.mode !== 'none') {
    const basis = (name: string | null) => name ? `, ${orderBasisWords[name] ?? name}` : ''
    // A difference that rounds to nothing needs no rating.
    const rated = (text: string, level: string | null, said = '') =>
      `${text}${said}${level && text !== 'no change' ? ` \u00b7 ${level}` : ''}`
    rows.push(['VRAM', line.vram
      ? rated(orderGb(line.vram[0], line.vram[1], signed), line.vram_level, basis(line.vram_basis)) : 'Not known'])
    rows.push(['System RAM', line.ram
      ? rated(orderGb(line.ram[0], line.ram[1], signed), line.ram_level, basis(line.ram_basis)) : 'Not known separately'])
    const times = line.ms
    if (times) {
      const range = signed ? orderSpan(times[0], times[2], 'ms', true) : `+${orderSpan(times[0], times[2], 'ms')}`
      const typical = signed ? '' : `, typical ${times[1].toFixed(1)} ms`
      rows.push(['GPU time', rated(range, line.gpu_level, typical + basis(line.ms_basis))])
    } else rows.push(['GPU time', 'Not known'])
  }
  if (line.cpu_level) rows.push(['CPU', `${line.cpu_level}, estimated`])
  const word = line.state ? words[line.state] : undefined
  if (word) rows.push(['On this PC', word])
  const lead = line.mode === 'adds' ? 'Would add' : signed ? `Against ${line.against}` : ''
  const note = (text: string) => text && text !== shown ? `<p class="order-reason">${orderText(text)}</p>` : ''
  return (line.mode === 'none' ? note(line.note) : '')
    + (lead ? `<p class="order-lead">${orderText(lead)}</p>` : '')
    + (rows.length ? `<dl class="costs">${rows.map(([name, value]) =>
      `<div><dt>${name}</dt><dd>${orderText(value)}</dd></div>`).join('')}</dl>` : '')
    + note(line.reason ?? '')
}

/** All that stays under a setting: why it cannot be used, and the way to the library it lacks. */
function orderWhy(key: string, graphics = orderGraphics(), rule = globalThis.theOrderRules?.rule(key)): string {
  const line = graphics?.settings[key]
  const missing = line && ['missing-runtime', 'unsupported'].includes(line.state ?? '') ? line.reason ?? '' : ''
  const reason = missing || (rule?.locked ? rule.note : '')
  if (!reason) return ''
  // A reason that names System > Runtimes gets a button that goes there, to the library itself.
  const goto = reason.includes('System > Runtimes') ? orderRuntimeButton(reason) : ''
  return `<p class="order-why">${orderText(reason)}${goto}</p>`
}

/** One meter in the VRAM card's own shape. `scale` is the track's full width. */
function orderMeter(meter: {
  id: string; name: string; range: string; tail: string; verdict: string; scale: number; limit: number
  parts: Part[]; value: (part: Part) => string; size: (part: Part) => number; spread: number
  shown: string[]; notes: string[]; open: boolean
}): string {
  const percent = (value: number) => meter.scale > 0 ? Math.max(0, Math.min(100, 100 * value / meter.scale)) : 0
  const sized = meter.parts.filter(part => meter.size(part) > 0).sort((a, b) => meter.size(b) - meter.size(a))
  const unsized = meter.parts.filter(part => part.typical == null)
  const used = sized.reduce((sum, part) => sum + meter.size(part), 0)
  const spread = Math.min(meter.spread, meter.scale - used)
  const tone = meter.verdict === 'over' ? 'over' : meter.verdict === 'tight' ? 'tight' : 'fits'
  const uses = `order-uses-${meter.id}`
  return `<section class="fit-meter ${tone}${meter.open ? ' open' : ''}" aria-label="${meter.name}">
    <button type="button" class="fit-toggle"${meter.id === 'vram' ? ' id="vram-toggle"' : ''} data-action="toggle-vram"
      aria-expanded="${meter.open}" aria-controls="${uses}" aria-label="${meter.name} · ${orderText(meter.range + meter.tail)}">
      <strong>${meter.name}</strong>
      <span class="fit-range"><b>${orderText(meter.range)}</b>${orderText(meter.tail)}</span>
      ${icons.chevron}
    </button>
    <div class="fit-track" aria-hidden="true" style="--limit:${percent(meter.limit)}%">${
      sized.map(part => `<i data-segment="${part.key}" style="width:${percent(meter.size(part))}%"></i>`).join('')
    }${spread > 0 ? `<i class="fit-spread" style="width:${percent(spread)}%"></i>` : ''}</div>
    ${meter.shown.map(note => `<p class="order-note">${orderText(note)}</p>`).join('')}
    <div class="fit-uses" id="${uses}"${meter.open ? '' : ' hidden'}>
      ${[...sized, ...unsized].map(part => `<button type="button" data-use="${part.key}">
        <span>${orderText(part.label)}</span> <bdi>${orderText(meter.value(part))}</bdi></button>`).join('')}
      ${meter.notes.map(note => `<p class="fit-history">${orderText(note)}</p>`).join('')}
    </div>
  </section>`
}

/** Video memory, system memory and frame time: the VRAM card and two more like it. */
function orderMeters(open: boolean, graphics = orderGraphics()): string | undefined {
  if (!graphics) return undefined
  const { vram, ram, frame } = graphics
  const word = (part: Part) => orderBasisWords[part.basis] ?? part.basis
  const memory = (part: Part) => part.low == null || part.high == null
    ? 'Not known' : `${orderGb(part.low, part.high)}, ${word(part)}`
  const middle = (part: Part) => part.low == null || part.high == null ? 0 : (part.low + part.high) / 2
  const video = orderMeter({
    id: 'vram', name: 'VRAM', range: orderGb(vram.low, vram.high),
    tail: vram.budget > 0 ? ` of ${orderGb(vram.budget, vram.budget)}` : ', budget not known',
    verdict: vram.verdict, scale: Math.max(vram.high, vram.total), limit: vram.limit || vram.high,
    parts: vram.parts, value: memory, size: middle, spread: (vram.high - vram.low) / 2,
    shown: vram.verdict === 'fits' ? [] : vram.notes.slice(0, 1), notes: vram.notes, open,
  })
  const system = orderMeter({
    id: 'ram', name: 'System RAM', range: orderGb(ram.low, ram.high),
    tail: ram.limit > 0 ? `, ${orderGb(ram.limit, ram.limit)} free` : ', free memory not known',
    verdict: ram.verdict, scale: Math.max(ram.high, ram.total), limit: ram.limit || ram.high,
    parts: ram.parts, value: memory, size: middle, spread: (ram.high - ram.low) / 2,
    shown: ram.verdict === 'fits' ? [] : ram.notes.slice(0, 1), notes: ram.notes, open,
  })
  if (!frame) {
    return video + system + `<section class="fit-meter" aria-label="GPU time"><p class="order-head"><strong>GPU time</strong>
      <span class="fit-range">Not known for this GPU</span></p></section>`
  }
  const budget = 1000 / frame.cap
  const [slowest, fastest] = frame.fps.map(Math.round)
  const fps = slowest === fastest ? `${fastest}` : `${slowest}-${fastest}`
  const shown = [
    `Real FPS: about ${fps}, GPU limit only${frame.times > 1 ? `; shown: x${frame.times}` : ''}`,
    ...frame.notes.filter(note => /^(Estimate|Scaled)/.test(note)),
  ]
  const time = orderMeter({
    id: 'frame', name: 'GPU time', range: orderSpan(frame.low, frame.high, 'ms'),
    tail: ` of ${budget.toFixed(1)} ms`, verdict: frame.verdict, scale: Math.max(budget, frame.high), limit: budget,
    parts: frame.parts, size: part => part.typical ?? 0, spread: frame.high - frame.typical,
    value: part => part.low == null || part.high == null ? 'Not known' : `${orderSpan(part.low, part.high, 'ms')}, ${word(part)}`,
    shown, notes: frame.notes.filter(note => !/^(Estimate|Scaled)/.test(note)), open,
  })
  return video + system + time
}

function orderRuntimeButton(reason: string): string {
  const id = reason.includes('openNR') ? 'neural-rendering-opennr' : reason.includes('MFG Unlocker') ? 'mfg-unlocker'
    : reason.includes('INT8') ? 'dlss-int8' : reason.includes('Frame Warp') ? 'frame-warp' : 'neural-rendering'
  const label = /stop using|Stop using/.test(reason) ? 'Open Runtimes' : 'Go to download'
  return ` <button type="button" class="btn sm" data-tab="Runtimes" data-runtime-goto="${id}">${label}</button>`
}

/** The side panel for a preset card, or for the player's own mix. */
function orderPanel(id?: string, graphics = orderGraphics()): { preset: string; html: string } | undefined {
  if (!graphics) return undefined
  const wanted = id ?? graphics.active
  const preset = graphics.presets.find(item => item.id === wanted)
  const list = (facts: [string, string][]) =>
    `<dl class="costs">${facts.map(([name, value]) => `<div><dt>${orderText(name)}</dt><dd>${orderText(value)}</dd></div>`).join('')}</dl>`
  if (preset) {
    return { preset: preset.id, html: `<h2>${orderText(preset.label)}</h2><p>${orderText(preset.hint)}</p>${list(preset.facts)}` }
  }
  const base = graphics.presets.find(item => item.id === graphics.base)
  const release = Object.entries(graphics.stored).every(([, value]) => value === 'default')
  const hint = base ? `Based on ${base.label}.` : release ? "This release's own settings." : 'Your own mix of the settings below.'
  const { vram, frame } = graphics
  const notes = [
    ...(graphics.overrides ?? []).map(item =>
      `${item.label}: saved as ${item.requested}, the game gets ${item.effective}. ${item.reason}`),
    ...(graphics.warnings ?? []),
  ].map(note => `<p class="order-note">${orderText(note)}</p>`).join('')
  return { preset: 'custom', html: `<h2>Custom</h2><p>${orderText(hint)}</p>${list([
    ['Video memory, estimated', orderGb(vram.low, vram.high)],
    [frame ? 'GPU time, estimated' : 'GPU time', frame ? orderSpan(frame.low, frame.high, 'ms') : 'Not known for this GPU'],
  ])}${notes}` }
}

/** One save through the launcher's own queue; the answer also sets the launcher's launch fields. */
async function orderSave(changes: Values): Promise<OrderGraphics | undefined> {
  await flushSettingWrites()
  const request = ++state.settingsRequest
  state.savingCount++
  const dataDir = state.config.paths.dataDir
  const write = state.settingsQueue.then(() => invoke<Values>('save_settings', { dataDir, changes }))
  let answer: OrderGraphics | undefined
  state.settingsQueue = write.then(result => {
    // The next save of the launcher's configuration must not write the old values back. This
    // was saved, so it holds also when a newer request supersedes the rest of the answer.
    const launch = state.config.launch
    launch.resolution = result.resolution ?? launch.resolution
    launch.dlssPreset = result.dlssPreset ?? launch.dlssPreset
    launch.dlss5 = result.dlss5 ?? launch.dlss5
    if (request !== state.settingsRequest) return
    state.values = result
    answer = orderGraphics()
  }).catch(error => reportSaveFailure(error)).finally(() => {
    state.savingCount = Math.max(0, state.savingCount - 1)
  })
  await state.settingsQueue
  return answer
}

function orderRedraw(): void {
  views.refreshSettingsViewPreservingFocus()
  // The Order tab and the profile bar read the store again.
  window.dispatchEvent(new CustomEvent('order-profile'))
}

/** Choose a preset card. Custom keeps every value and remembers the preset it started from. */
async function applyOrderPreset(id: string): Promise<void> {
  // An edit still waiting is saved first, so that what is read here includes it.
  await flushSettingWrites()
  const graphics = orderGraphics()
  if (!graphics || state.hardwarePending || !state.settingsLoaded || state.editingProfile) return
  const preset = graphics.presets.find(item => item.id === (id === 'custom' ? graphics.active : id))
  if (!preset) return
  const changes: Values = id === 'custom'
    ? { ...Object.fromEntries(Object.entries(preset.values).filter(([, value]) => value !== 'default')),
      preset: 'custom', preset_base: preset.id }
    : { ...preset.values, preset: id }
  const before = graphics.stored
  const after = await orderSave(changes)
  if (!after) return
  const [profile] = await invoke<[string, string[]]>('order_profiles')
  orderUndo = { profile, before, after: JSON.stringify(after.stored) }
  state.config.activeProfile = profile
  orderRedraw()
  if (await invoke<boolean>('order_running')) setNotice('Picture size and some effects change at the next start.')
}

/** Whether the last preset can still be taken back: nothing was changed since. */
function canUndoOrderPreset(graphics = orderGraphics()): boolean {
  return !!orderUndo && !!graphics && orderUndo.profile === state.config.activeProfile
    && JSON.stringify(graphics.stored) === orderUndo.after
}

async function undoOrderPreset(): Promise<void> {
  // As above: an edit still waiting is a change since the preset.
  await flushSettingWrites()
  if (!orderUndo || !canUndoOrderPreset() || state.editingProfile) return
  const { before } = orderUndo
  orderUndo = undefined
  if (await orderSave(before)) orderRedraw()
}

const theOrderPresets = {
  graphics: orderGraphics, cost: orderCost, why: orderWhy, meters: orderMeters, panel: orderPanel,
  apply: applyOrderPreset, undo: undoOrderPreset, canUndo: canUndoOrderPreset,
}

// The screens reach this the way they reach The Order's rules: it is only there in The Order.
declare global {
  var theOrderGraphics: typeof theOrderPresets | undefined
}
globalThis.theOrderGraphics = theOrderPresets
