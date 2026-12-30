import { closeDropdown, dropdownTarget, syncDropdowns } from './dropdown'
import {
  automaticSwitchOptions,
  friendlyDescriptions,
  icons,
  isBinarySwitchDef,
  launchFields,
  pathFields,
  outputSize,
  displayAspect,
  resolutionAspect,
  resolutionChoices,
  resolutionGroups,
  renderDimensions,
  segmentedGameControls,
  gameSwitchOff,
  DEFAULT_UPSCALER_MODE,
  type LaunchFieldMeta,
  type SegmentedOption,
} from './controls'
import { t } from './i18n'
import { state } from './state'
import { type Definition, type Hardware, type LaunchOptions, type Paths, type Values } from './types'
import { esc, renderChoices, renderSwitch } from './ui'

const CHOICE_LABELS: Values = {
  default: 'Auto',
  pageup: 'Page Up',
  pagedown: 'Page Down',
  scrolllock: 'Scroll Lock',
  printscreen: 'Print Screen',
  borderless: 'Borderless',
  windowed: 'Windowed',
  dlss: 'DLSS',
  fsr: 'FSR',
  xess: 'XeSS',
  rcas: 'RCAS',
  cas: 'CAS',
  usb: 'USB',
  nis: 'NIS',
  off: 'Off',
  on: 'On',
  boost: 'Boost',
  hardware: 'Hardware',
  native: 'Native / DLAA',
  quality: 'Quality',
  balanced: 'Balanced',
  performance: 'Performance',
  'ultra quality': 'Ultra Quality',
  'ultra performance': 'Ultra Performance',
  '1x': '1×',
  '2x': '2×',
  '3x': '3×',
  '4x': '4×',
  low: 'Low',
  medium: 'Medium',
  high: 'High',
  ultra: 'Ultra',
  full: 'Full',
  '1 level down': 'Half',
  '2 levels down': 'Quarter',
  natural: 'Natural',
  standard: 'Standard',
  cinematic: 'Cinematic',
  auto: 'Auto',
}

function el<T extends HTMLElement = HTMLElement>(id: string): T | null {
  return document.getElementById(id) as T | null
}

function tx(source: string, ...args: (string | number)[]): string {
  return esc(t(source, ...args))
}

function formatTimestamp(): string {
  const d = new Date()
  const pad = (n: number) => String(n).padStart(2, '0')
  return `${pad(d.getHours())}:${pad(d.getMinutes())}:${pad(d.getSeconds())}`
}

function compactGpuName(gpu: string | null | undefined): string {
  if (!gpu) return state.hardwarePending ? t('Detecting…') : t('No GPU reported')
  return gpu
    .replace(/\bNVIDIA\s+GeForce\s+/i, '')
    .replace(/\bAMD\s+Radeon\s+/i, 'Radeon ')
    .replace(/\bIntel\(R\)\s+/i, 'Intel ')
    .replace(/\(TM\)|\(R\)/g, '')
    .replace(/\s+/g, ' ')
    .trim()
}

function vendor(gpu?: Hardware): 'nvidia' | 'amd' | 'intel' | 'unknown' {
  switch (gpu?.vendorId) {
    case 0x10de: return 'nvidia'
    case 0x1002: return 'amd'
    case 0x8086: return 'intel'
  }
  const name = gpu?.gpu ?? ''
  if (/nvidia|geforce|rtx|gtx/i.test(name)) return 'nvidia'
  if (/amd|radeon/i.test(name)) return 'amd'
  if (/intel|\barc\b/i.test(name)) return 'intel'
  return 'unknown'
}

function isNvidiaGpu(): boolean {
  return vendor(state.hardware) === 'nvidia'
}

function isIntelGpu(): boolean {
  return vendor(state.hardware) === 'intel'
}

function frameGenerationOptions(): SegmentedOption[] {
  const gen = settingValue('frame_generator')
  const xessNonIntel = gen === 'xess' && !isIntelGpu()
  const fsrOnly2x = gen === 'fsr' || (!isNvidiaGpu() && gen === 'default')
  if (!xessNonIntel && !fsrOnly2x) return segmentedGameControls.frame_generation
  const reason = fsrOnly2x
    ? 'FSR Frame Generation supports 2× only.'
    : 'Intel XeSS Frame Generation runs at 2× on NVIDIA/AMD GPUs (3×/4× require Intel Arc).'
  return segmentedGameControls.frame_generation.map(opt =>
    opt.value === '3x' || opt.value === '4x' ? { ...opt, disabled: true, title: reason } : opt,
  )
}

// The Order scales motion blur in levels; a release that cannot has off and on only.
function orderBlurOptions(levels: boolean): SegmentedOption[] {
  const off = { value: 'off', label: 'Off' }
  return levels
    ? [off, { value: 'low', label: 'Low' }, { value: 'medium', label: 'Medium' }, { value: 'high', label: 'High' },
      { value: 'auto', label: 'Auto' }]
    : [off, { value: 'high', label: 'On' }]
}

function profileEditBlocked(): boolean {
  return state.editingProfile
}

function settingValue(key: string, source: 'effective' | 'saved' = 'effective'): string {
  const value = state.pendingSettingWrites[key] ?? state.values[key] ?? 'default'
  // Imported NVIDIA profiles use Auto (FSR) on known non-NVIDIA GPUs. Keep the INI intact for Undo and reset.
  if (source === 'effective' && key === 'frame_generator' && value === 'dlss' && !!state.hardware && !isNvidiaGpu()) return 'default'
  return value
}

function isGameSettingModified(key: string): boolean {
  // The Order shows the game's real value in every row: changed means not the release's own.
  const release = state.values['order.release']
  if (release !== undefined) {
    const real = (JSON.parse(release) as Record<string, string>)[key]
    const value = settingValue(key, 'saved')
    return real !== undefined && value !== 'default' && value !== real
  }
  const saved = settingValue(key, 'saved')
  // These switches save an explicit Off at their default position.
  if (saved === 'off' && ['neural_rendering', 'frame_warp'].includes(key)) return false
  const same = segmentedGameControls[key]?.find(option => option.value === 'default')?.matches
  return saved !== 'default' && !same?.includes(saved)
}

function isLaunchModified(key: keyof LaunchOptions): boolean {
  return state.config.launch[key] !== state.boot.defaultLaunch[key]
}

// Which rows cannot be used now, and why (`offHint`).
function getFieldDimState(key: string): { disabled: boolean; offHint?: string } {
  const order = globalThis.theOrderRules?.rule(key)
  // The rules arrive with the settings; until then nothing is ruled out.
  if (!order) return { disabled: false }
  if (order.locked) return { disabled: true, offHint: order.note }
  const needsRtx = /^(dlssPreset|dlss5|reflex|frame_generation|frame_warp|neural_rendering)/.test(key)
  if (needsRtx && !isNvidiaGpu()) return { disabled: true, offHint: t('DLSS needs an RTX card. FSR works on most GPUs.') }
  return { disabled: false, offHint: order.note || undefined }
}

/** What a setting nobody changed says. */
function defaultChoiceLabel(def: Definition): string {
  return def.defaultDetail ? t('Auto ({0})', formatChoiceLabel(def.defaultDetail)) : t('Auto')
}

function formatChoiceLabel(value: string): string {
  if (CHOICE_LABELS[value]) return t(CHOICE_LABELS[value])
  if (/^\d+x\d+$/.test(value)) return value.replace('x', '×')
  return t(value.charAt(0).toUpperCase() + value.slice(1))
}

function renderSegmentedHtml(
  kind: 'setting' | 'option',
  key: string,
  current: string,
  options: SegmentedOption[],
  disabled = false,
): string {
  const label = kind === 'setting' ? state.definitions.get(key)?.label : launchFields.find(f => f.key === key)?.label
  if (!isNvidiaGpu() && (key === 'upscaler' || key === 'frame_generator')) {
    options = options.filter(option => option.value !== 'dlss')
    if (key === 'upscaler' && current === 'dlss') current = 'default'
  }
  if (key === 'frame_generation' && options.some(opt => opt.value === current && opt.disabled)) current = '2x'
  if (key === 'upscaler_sharpener' && (settingValue('upscaler') === 'fsr' || !isNvidiaGpu())) {
    // FSR uses its built-in RCAS for saved DLSS CAS profiles.
    options = options.filter(option => option.value !== 'cas')
    if (current === 'cas') current = 'default'
  }
  const blocked = globalThis.theOrderRules?.rule(key)?.blocked
  if (blocked) options = options.map(option =>
    blocked[option.value] ? { ...option, disabled: true, title: blocked[option.value] } : option)
  return renderChoices(kind, key, label ?? key, current, options, disabled)
}

function formatSliderReadout(
  val: string,
): { text: string; isDefault: boolean; index: number; min: number; max: number; pct: number } {
  const steps = ['off', '0.1', '0.2', '0.3', '0.4', '0.5', '0.6', '0.7', '0.8', '0.9', '1']
  if (val === 'default') return { text: t('Auto (0.2)'), isDefault: true, index: 2, min: 0, max: 10, pct: 20 }
  if (val === 'off') return { text: t('Off'), isDefault: false, index: 0, min: 0, max: 10, pct: 0 }
  const idx = Math.max(0, steps.indexOf(val))
  const numeric = Number.parseFloat(val)
  return {
    text: Number.isFinite(numeric) ? numeric.toFixed(1) : val,
    isDefault: false,
    index: idx,
    min: 0,
    max: 10,
    pct: (idx / 10) * 100,
  }
}

function defaultResolutionLabel(): string {
  return t('Auto ({0})', formatChoiceLabel(outputSize('default', state.hardware)))
}

function resolutionHints(size: string): string {
  const { displayWidth: width, displayHeight: height } = state.hardware ?? {}
  if (!width || !height) return ''
  const output = outputSize(size, state.hardware)
  const [w, h] = output.split('x').map(Number)
  const picture = resolutionAspect(output)
  const screen = displayAspect(state.hardware)
  const hints = []
  if (picture && screen && picture !== screen) hints.push(tx('Black bars: {0} picture on a {1} display', picture, screen))
  if (w > width || h > height) hints.push(tx('Larger than display (downsampled)'))
  return hints.map(text => `<p class="setting-desc">${text}</p>`).join('')
}

function resolutionOptions(current: string, filter?: string): string {
  const groups = resolutionGroups(resolutionChoices(state.definitions), state.hardware)
  const options = (sizes: string[]) => sizes.map(size =>
    `<option value="${esc(size)}"${current === size ? ' selected' : ''}>${esc(formatChoiceLabel(size))}</option>`,
  ).join('')
  if (filter) return options(groups.find(group => group.aspect === filter)?.sizes ?? [])
  return groups.map(group => `<optgroup label="${group.aspect}">${options(group.sizes)}</optgroup>`).join('')
}

function renderResolutionSelectHtml(id: string, disabled = false): string {
  const current = state.config.launch.resolution
  const aspect = resolutionAspect(current)
  return `
    <div class="select-wrap">
      <select id="${id}" class="select-native" aria-label="${tx('Resolution')}" data-option="resolution"${disabled ? ' disabled' : ''}>
        ${aspect ? '' : `<option value="default" selected>${esc(defaultResolutionLabel())}</option>`}
        ${resolutionOptions(current, aspect)}
      </select>
      <span class="select-chevron">${icons.chevron}</span>
    </div>`
}

function displayChoice(key: string): string {
  return globalThis.theOrderRules?.shown(key) ?? settingValue(key)
}

function renderUpscalerModeSelectHtml(id: string, disabled = false): string {
  const def = state.definitions.get('upscaler_mode')
  const choices = def?.choices ?? ['native', 'ultra quality', 'quality', 'balanced', 'performance', 'ultra performance']
  const current = displayChoice('upscaler_mode')
  const { resolution } = state.config.launch
  const backend = settingValue('upscaler')
  const opts = ['default', ...choices].map(mode => {
    const size = renderDimensions(resolution, mode, backend, isNvidiaGpu(), state.hardware)
    const label = mode === 'default' && size
      ? t('Auto ({0})', formatChoiceLabel(DEFAULT_UPSCALER_MODE)) : formatChoiceLabel(mode)
    return [mode, size ? `${label} · \u2066${size}\u2069` : label]
  })
  return `
    <div class="select-wrap">
      <select id="${id}" class="select-native" aria-label="${tx(def?.label ?? 'Upscaler mode')}" data-setting="upscaler_mode"${disabled ? ' disabled' : ''}>
        ${opts.map(([v, l]) => `<option value="${esc(v)}"${current === v ? ' selected' : ''}${globalThis.theOrderRules?.blocked('upscaler_mode', v) ?? ''}>${esc(l)}</option>`).join('')}
      </select>
      <span class="select-chevron">${icons.chevron}</span>
    </div>`
}

function renderGameSettingRow(def: Definition): string {
  const label = def.label
  const isRes = def.launchOnly && def.key === 'resolution'
  const current = isRes ? state.config.launch.resolution : displayChoice(def.key)
  const modified = isRes ? isLaunchModified('resolution') : isGameSettingModified(def.key)
  const dim = getFieldDimState(def.key)
  const id = 'setting-' + def.key
  // An enabled row can carry a hint too, such as a saved preference that is paused.
  // The launcher's words for the passes name its own cards' limits.
  const desc = dim.offHint ? dim.offHint
    : def.key === 'neural_rendering_passes' && globalThis.theOrderGraphics?.graphics()
      ? globalThis.theOrderRules!.description(def.key)
    : friendlyDescriptions[def.key] ?? def.description

  let controlHtml = ''
  let cellClass = 'setting-control-cell'

  if (isRes) {
    cellClass += ' wide'
    controlHtml = renderResolutionSelectHtml(id, dim.disabled)
  } else if (def.key === 'upscaler_sharpening') {
    const sl = formatSliderReadout(current)
    controlHtml = `
      <div class="slider-control">
        <input type="range" id="${id}" class="slider-input ${sl.isDefault ? 'is-default' : ''}"
          data-slider="${esc(def.key)}" min="${sl.min}" max="${sl.max}" step="1" value="${sl.index}"
          style="--fill:${sl.pct}%" aria-label="${tx(label)}" aria-valuetext="${esc(sl.text)}"${dim.disabled ? ' disabled' : ''}>
        <span class="slider-readout ${sl.isDefault ? 'is-default' : ''}" id="slider-readout-${esc(def.key)}">${esc(sl.text)}</span>
      </div>`
  } else if (def.key === 'upscaler_mode') {
    cellClass += ' wide'
    controlHtml = renderUpscalerModeSelectHtml(id, dim.disabled)
  } else if (gameSwitchOff[def.key]) {
    controlHtml = renderSwitch('game-switch', def.key, label, current === 'on', dim.disabled)
  } else if (segmentedGameControls[def.key]) {
    const order = def.key === 'motion_blur' ? globalThis.theOrderRules?.rule(def.key) : undefined
    const segOptions = def.key === 'frame_generation' ? frameGenerationOptions()
      : order ? orderBlurOptions(!order.blocked.low) : segmentedGameControls[def.key]
    controlHtml = renderSegmentedHtml('setting', def.key, current, segOptions, dim.disabled)
  } else if (isBinarySwitchDef(def)) {
    controlHtml = renderSegmentedHtml('setting', def.key, current, automaticSwitchOptions, dim.disabled)
  } else {
    cellClass += ' wide'
    const defaultLabel = defaultChoiceLabel(def)
    const opts: [string, string][] = [
      ['default', defaultLabel],
      ...def.choices.map(choice => [choice, formatChoiceLabel(choice)] as [string, string]),
    ]
    const attr = `data-setting="${esc(def.key)}"`
    controlHtml = `
      <div class="select-wrap">
        <select id="${id}" class="select-native" ${attr}${dim.disabled ? ' disabled' : ''}>
          ${opts.map(([v, l]) => `<option value="${esc(v)}"${current === v ? ' selected' : ''}${globalThis.theOrderRules?.blocked(def.key, v) ?? ''}>${tx(l)}</option>`).join('')}
        </select>
        <span class="select-chevron">${icons.chevron}</span>
      </div>`
  }

  return `
    <div class="setting-row ${modified ? 'is-modified' : ''} ${dim.disabled ? 'is-dimmed' : ''}" data-row-key="${esc(def.key)}">
      <div class="setting-info">
        <div class="setting-label-row">
          ${!isRes && !gameSwitchOff[def.key] && (segmentedGameControls[def.key] || isBinarySwitchDef(def))
            ? `<span class="setting-label">${tx(label)}</span>`
            : `<label class="setting-label" for="${id}">${tx(label)}</label>`}
          <span class="mod-dot" title="${esc(t('Modified from default'))}"></span>
        </div>
        ${desc ? '<p class="setting-desc">' + tx(desc) + '</p>' : ''}
        ${isRes ? resolutionHints(current) : ''}
      </div>
      <div class="${cellClass}">
        <button type="button" class="btn sm icon-only ghost revert-btn"
          data-revert-kind="${isRes ? 'option' : 'setting'}" data-revert-key="${esc(def.key)}"
          title="${tx('Reset {0}', t(label))}" aria-label="${tx('Reset {0}', t(label))}"${dim.disabled ? ' disabled' : ''}>${icons.revert}</button>
        ${controlHtml}
      </div>
    </div>`
}

function renderLaunchFieldRow(field: LaunchFieldMeta): string {
  const id = 'option-' + field.key
  const val = globalThis.theOrderRules?.shown(field.key) ?? state.config.launch[field.key]
  const modified = isLaunchModified(field.key)
  const dim = getFieldDimState(field.key)

  // The launcher's words for the DLSS 5 selector name choices The Order does not have.
  const desc = dim.disabled && dim.offHint ? dim.offHint
    : field.key === 'dlss5' && globalThis.theOrderRules?.rule(field.key)
      ? globalThis.theOrderRules.description(field.key) : field.description

  let controlHtml = ''
  let cellClass = 'setting-control-cell'

  if (field.control === 'segmented' && field.choices) {
    controlHtml = renderSegmentedHtml(
      'option',
      field.key,
      String(val),
      field.choices.map(([v, l]) => ({ value: v, label: l })),
      dim.disabled,
    )
  } else if (field.control === 'select' && field.choices) {
    cellClass += ' wide'
    controlHtml = `
      <div class="select-wrap">
        <select id="${id}" class="select-native" data-option="${esc(field.key)}"${dim.disabled ? ' disabled' : ''}>
          ${field.choices.map(([v, l]) => `<option value="${esc(v)}"${String(val) === v ? ' selected' : ''}${globalThis.theOrderRules?.blocked(field.key, v) ?? ''}>${tx(l)}</option>`).join('')}
        </select>
        <span class="select-chevron">${icons.chevron}</span>
      </div>`
  } else {
    // The Order's rules spell a switch "off".
    const checked = val !== 'off' && Boolean(val)
    controlHtml = renderSwitch('option', field.key, field.label, checked, dim.disabled)
  }

  return `
    <div class="setting-row ${modified ? 'is-modified' : ''} ${dim.disabled ? 'is-dimmed' : ''}" data-row-key="${esc(field.key)}">
      <div class="setting-info">
        <div class="setting-label-row">
          ${field.control === 'segmented'
            ? `<span class="setting-label">${tx(field.label)}</span>`
            : `<label class="setting-label" for="${id}">${tx(field.label)}</label>`}
          <span class="mod-dot" title="${esc(t('Modified from default'))}"></span>
        </div>
        ${desc ? '<p class="setting-desc">' + tx(desc) + '</p>' : ''}
      </div>
      <div class="${cellClass}">
        <button type="button" class="btn sm icon-only ghost revert-btn"
          data-revert-kind="option" data-revert-key="${esc(field.key)}"
          title="${tx('Reset {0}', t(field.label))}" aria-label="${tx('Reset {0}', t(field.label))}"${dim.disabled ? ' disabled' : ''}>${icons.revert}</button>
        ${controlHtml}
      </div>
    </div>`
}

// The folders of The Order: order-mode.ts writes their values and states, and takes the buttons.
function renderPathSettingRow(key: keyof Paths): string {
  const field = pathFields.find(f => f.key === key)!
  const val = state.config.paths[key]
  const clearBtn =
    field.optional && val
      ? `<button type="button" class="btn sm icon-only ghost" data-clear-path="${field.key}" title="${tx('Clear {0}', t(field.label))}" aria-label="${tx('Clear {0}', t(field.label))}">${icons.close}</button>`
      : ''

  return `
    <div class="setting-row is-path-row" data-path-row="${field.key}">
      <div class="setting-path-head">
        <div class="setting-info">
          <div class="setting-label-row">
            <span class="dot hollow" id="path-dot-${field.key}"></span>
            <label class="setting-label" for="path-${field.key}">${tx(field.label)}</label>
            <span class="path-state-inline" id="path-state-${field.key}"></span>
          </div>
        </div>
      </div>
      <div class="path-input-group">
        <input class="input" dir="ltr" id="path-${field.key}" readonly spellcheck="false"
          aria-describedby="path-state-${field.key}" value="${esc(val)}" title="${esc(val)}">
        ${clearBtn}
        ${field.key === 'cacheDir' ? `<button type="button" class="btn sm" id="open-cache">${tx('Open shader cache')}</button>` : ''}
        <button type="button" class="btn sm" id="browse-${field.key}" data-pick="${field.key}">${icons.folder}<span>${tx('Browse')}</span></button>
      </div>
    </div>`
}

function renderFieldByKey(key: string): string {
  const def = state.definitions.get(key)
  if (def) return renderGameSettingRow(def)
  const lf = launchFields.find(f => f.key === key)
  if (lf) return renderLaunchFieldRow(lf)
  return ''
}

// Keep the same keyboard target through synchronous UI redraws. A reset button
// disappears when the value returns to its default, so focus its control instead.
function replaceContent(host: HTMLElement, html: string | DocumentFragment): void {
  const active = document.activeElement
  const previous = active instanceof HTMLElement && host.contains(active) ? active : null
  const rowKey = previous?.dataset.revertKey ?? previous?.dataset.clearPath
  closeDropdown(host)
  if (typeof html === 'string') host.innerHTML = html
  else host.replaceChildren(html)
  syncDropdowns(host)
  if (!previous) return
  const next = rowKey
    ? el('path-' + rowKey) ?? host.querySelector<HTMLElement>(`[data-row-key="${CSS.escape(rowKey)}"] :is(input, select, [role="radio"][tabindex="0"])`)
    : previous.id ? el(previous.id) : null
  dropdownTarget(next)?.focus({ preventScroll: true })
}

function focusPath(key: string): void {
  const input = el('path-' + key)
  input?.focus({ preventScroll: true })
  input?.closest('.setting-row')?.scrollIntoView({ block: 'center' })
}

export {
  compactGpuName,
  displayChoice,
  el,
  focusPath,
  formatChoiceLabel,
  formatSliderReadout,
  formatTimestamp,
  frameGenerationOptions,
  getFieldDimState,
  isIntelGpu,
  isNvidiaGpu,
  isLaunchModified,
  isGameSettingModified,
  profileEditBlocked,
  renderFieldByKey,
  renderLaunchFieldRow,
  renderPathSettingRow,
  renderResolutionSelectHtml,
  resolutionOptions,
  renderSegmentedHtml,
  renderGameSettingRow,
  renderUpscalerModeSelectHtml,
  replaceContent,
  settingValue,
  tx,
  vendor,
}
