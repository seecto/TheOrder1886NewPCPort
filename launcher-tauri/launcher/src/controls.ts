import type { Definition, Hardware, LaunchOptions, Paths, SettingsTab } from './types'

export interface PathFieldMeta {
  key: keyof Paths
  label: string
  shortLabel: string
  optional?: boolean
  ext?: string
  help: string
}

export const pathFields: PathFieldMeta[] = [
  {
    key: 'gameDir',
    label: 'Game Folder',
    shortLabel: 'Game',
    help: 'Folder containing eboot.bin',
  },
  {
    key: 'runtimeExe',
    label: 'The Order core',
    shortLabel: 'The Order core',
    ext: 'exe',
    help: 'Path to the The Order core',
  },
  {
    key: 'dataDir',
    label: 'Data Directory',
    shortLabel: 'Data',
    help: 'Saves and settings.ini',
  },
  {
    key: 'cacheDir',
    label: 'Shader Cache Directory',
    shortLabel: 'Cache',
    help: 'Compiled shaders and pipeline cache',
  },
  {
    key: 'bindings',
    label: 'Mouse & Keyboard Bindings',
    shortLabel: 'Bindings',
    optional: true,
    ext: 'ini',
    help: 'Optional custom bindings.ini file',
  },
]

export type LaunchControlType = 'segmented' | 'select' | 'toggle'

export interface LaunchFieldMeta {
  key: keyof LaunchOptions
  label: string
  description: string
  control: LaunchControlType
  choices?: [string, string][]
}

export const launchFields: LaunchFieldMeta[] = [
  {
    key: 'vsync',
    label: 'VSync',
    description: 'Prevents screen tearing but can add input delay.',
    control: 'toggle',
  },
  {
    key: 'dlssPreset',
    label: 'DLSS SR preset',
    description: 'Changes how DLSS rebuilds the image. Leave on Auto if unsure.',
    control: 'select',
    choices: [
      ['auto', 'Auto'],
      ['M', 'M · Transformer Gen 2'],
      ['L', 'L · Transformer Gen 2'],
      ['K', 'K · Transformer Gen 1'],
      ['J', 'J · Transformer Gen 1'],
    ],
  },
  {
    key: 'dlss5',
    label: 'DLSS 5 Neural Rendering',
    description: 'Built-in uses The Order\'s own Neural Rendering. Uplift uses the ReShade add-on, set up in its overlay (Home key). Applies at the next start.',
    control: 'segmented',
    choices: [
      ['off', 'Off'],
      ['builtin', 'Built-in'],
      ['uplift', 'Uplift'],
    ],
  },
]

export const settingsTabs: { id: SettingsTab; label: string }[] = [
  { id: 'graphics', label: 'Graphics' },
  { id: 'display', label: 'Display' },
  { id: 'advanced', label: 'Advanced' },
]

export const neuralRenderingFields = [
  'dlss5',
  'neural_rendering',
  'neural_rendering_scale',
  'neural_rendering_passes',
  'neural_rendering_style',
  'neural_rendering_strength',
  'neural_rendering_detail',
  'neural_rendering_local_tone',
  'neural_rendering_skin_detail',
  'neural_rendering_auto_mask',
  'neural_rendering_preset',
]

/** Friendly player-facing description overrides for common settings.ini fields. */
export const friendlyDescriptions: Record<string, string> = {
  perf_overlay: 'Show the performance overlay when the game starts.',
  display_mode: 'Press Alt+Enter to switch between windowed and borderless.',
  resolution: '',
  frame_rate: '',
  upscaler: '',
  upscaler_mode: 'Higher quality looks sharper. Performance gives more FPS.',
  neural_rendering: 'Experimental AI lighting boost for RTX GPUs. Heavy on FPS and VRAM.',
  neural_rendering_scale: 'Lower values boost FPS with softer AI lighting.',
  neural_rendering_passes: 'Stacks multiple DLSS 5 passes per frame. 2× and 3× deepen the look but cost more GPU time and VRAM (capped at 1× on 8 GB GPUs).',
  neural_rendering_style: 'Natural preserves original exposure and colours. Standard and Cinematic add stronger contrast.',
  neural_rendering_strength: 'Blends the neural result with the original picture in linear light.',
  neural_rendering_detail: 'Controls fine surface micro-contrast without lowering resolution.',
  neural_rendering_local_tone: 'Adjusts local contrast and tone mapping applied by DLSS 5.',
  neural_rendering_skin_detail: 'Controls character skin detail independently of world micro-contrast.',
  neural_rendering_auto_mask: 'Automatically masks characters and foreground elements.',
  neural_rendering_preset: 'Preset B is lighter and faster than Preset A.',
  upscaler_sharpening: '',
  upscaler_sharpener: 'RCAS looks natural, CAS (DLSS) boosts detail, NIS sharpens edges.',
  frame_generation: 'Adds extra frames for smoother motion.',
  frame_generator: 'DLSS needs an RTX card. FSR works on most GPUs.',
  reflex: 'Lowers input lag. Boost keeps GPU clocks high.',
  frame_warp: 'Experimental RTX camera warp for snappier aim. Needs an upscaler.',
  frame_warp_reach: 'Max camera shift per frame. Above 1.9 deg may blur screen edges.',
  anisotropic_filtering: 'Keeps roads, floors and walls sharp when seen at a low angle. Off uses the game’s own, lower levels. After a change, the next start prepares some shaders again.',
  motion_blur: '',
  depth_of_field: 'Blurs objects outside the focus area.',
}

export interface SegmentedOption {
  value: string
  label: string
  matches?: string[]
  disabled?: boolean
  title?: string
}

// These settings present "default" and "off" as one position.
// Keep their distinct write values. Other off/on definitions also expose Auto.
export const gameSwitchOff: Partial<Record<string, string>> = {
  neural_rendering: 'off',
  frame_warp: 'off',
}

export const automaticSwitchOptions: SegmentedOption[] = [
  { value: 'default', label: 'Auto' },
  { value: 'off', label: 'Off' },
  { value: 'on', label: 'On' },
]

export const segmentedGameControls: Record<string, SegmentedOption[]> = {
  display_mode: [
    { value: 'default', label: 'Borderless', matches: ['default', 'borderless'] },
    { value: 'windowed', label: 'Windowed' },
  ],
  frame_rate: [
    { value: 'default', label: 'Auto' },
    { value: '20', label: '20' },
    { value: '30', label: '30' },
    { value: '40', label: '40' },
    { value: '60', label: '60' },
    { value: '120', label: '120' },
  ],
  perf_overlay: [
    { value: 'off', label: 'Off', matches: ['default', 'off'] },
    { value: 'simple', label: 'Simple' },
    { value: 'full', label: 'Full' },
  ],
  upscaler: [
    { value: 'auto', label: 'Auto', matches: ['default', 'auto'] },
    { value: 'off', label: 'Off' },
    { value: 'dlss', label: 'DLSS' },
    { value: 'fsr', label: 'FSR' },
    { value: 'xess', label: 'XeSS' },
  ],
  neural_rendering_scale: [
    { value: 'default', label: '100%', matches: ['default', '100%'] },
    { value: '75%', label: '75%' },
    { value: '50%', label: '50%' },
    { value: '25%', label: '25%' },
  ],
  neural_rendering_passes: [
    { value: 'default', label: '1×', matches: ['default', '1x'] },
    { value: '2x', label: '2×' },
    { value: '3x', label: '3×' },
  ],
  neural_rendering_style: [
    { value: 'default', label: 'Natural', matches: ['default', 'natural'] },
    { value: 'standard', label: 'Standard' },
    { value: 'cinematic', label: 'Cinematic' },
  ],
  neural_rendering_strength: [
    { value: 'default', label: '100%', matches: ['default', '100%'] },
    { value: '80%', label: '80%' },
    { value: '60%', label: '60%' },
    { value: '40%', label: '40%' },
    { value: '20%', label: '20%' },
  ],
  neural_rendering_detail: [
    { value: 'default', label: '100%', matches: ['default', '100%'] },
    { value: '75%', label: '75%' },
    { value: '50%', label: '50%' },
    { value: '25%', label: '25%' },
    { value: '0%', label: '0%' },
  ],
  neural_rendering_local_tone: [
    { value: 'default', label: '0%', matches: ['default', '0%'] },
    { value: '25%', label: '25%' },
    { value: '50%', label: '50%' },
    { value: '75%', label: '75%' },
    { value: '100%', label: '100%' },
  ],
  neural_rendering_skin_detail: [
    { value: 'default', label: 'Auto', matches: ['default', 'auto'] },
    { value: '0%', label: '0%' },
    { value: '25%', label: '25%' },
    { value: '50%', label: '50%' },
    { value: '75%', label: '75%' },
    { value: '100%', label: '100%' },
  ],
  neural_rendering_auto_mask: [
    { value: 'default', label: 'On', matches: ['default', 'on'] },
    { value: 'off', label: 'Off' },
  ],
  neural_rendering_preset: [
    { value: 'default', label: 'Auto', matches: ['default', 'auto'] },
    { value: 'A', label: 'A' },
    { value: 'B', label: 'B' },
  ],
  upscaler_sharpener: [
    { value: 'default', label: 'RCAS', matches: ['default', 'rcas'] },
    { value: 'cas', label: 'CAS' },
    { value: 'nis', label: 'NIS' },
  ],
  frame_generation: [
    { value: 'default', label: 'Off', matches: ['default', 'off'] },
    { value: '2x', label: '2×' },
    { value: '3x', label: '3×' },
    { value: '4x', label: '4×' },
  ],
  frame_generator: [
    { value: 'default', label: 'Auto' },
    { value: 'dlss', label: 'DLSS' },
    { value: 'fsr', label: 'FSR' },
    { value: 'xess', label: 'XeSS' },
  ],
  reflex: [
    { value: 'auto', label: 'Auto', matches: ['default', 'auto'] },
    { value: 'off', label: 'Off' },
    { value: 'on', label: 'On' },
    { value: 'boost', label: 'Boost' },
  ],
  anisotropic_filtering: [
    { value: 'default', label: 'On', matches: ['default', 'on'] },
    { value: 'off', label: 'Off' },
  ],
  motion_blur: automaticSwitchOptions,
}

export function isBinarySwitchDef(def: Definition): boolean {
  return def.choices.length === 2 && def.choices[0] === 'off' && def.choices[1] === 'on'
}

/* Crisp 1.5px stroke monochrome SVG icons (100% inline, CSP 'self' compliant) */
export const icons = {
  setup: `<svg viewBox="0 0 16 16" fill="none" stroke="currentColor" stroke-width="1.4" stroke-linecap="round" stroke-linejoin="round" aria-hidden="true"><path d="M8 1.8 13.2 4v3.6c0 3.1-2.2 5.6-5.2 6.6-3-1-5.2-3.5-5.2-6.6V4L8 1.8Z"/><path d="m5.6 8 1.7 1.7 3.2-3.4"/></svg>`,
  play: `<svg viewBox="0 0 16 16" fill="currentColor" aria-hidden="true"><path d="M4.2 2.8a.6.6 0 0 1 .9-.52l8.1 4.8a.6.6 0 0 1 0 1.04l-8.1 4.8a.6.6 0 0 1-.9-.52V2.8Z"/></svg>`,
  stop: `<svg viewBox="0 0 16 16" fill="currentColor" aria-hidden="true"><rect x="3.5" y="3.5" width="9" height="9" rx="1.2"/></svg>`,
  shaders: `<svg viewBox="0 0 16 16" fill="none" stroke="currentColor" stroke-width="1.4" stroke-linecap="round" stroke-linejoin="round" aria-hidden="true"><path d="M8 2.2 13.5 5.4v5.2L8 13.8 2.5 10.6V5.4L8 2.2Z"/><path d="M2.5 5.4 8 8.6l5.5-3.2M8 8.6v5.2"/></svg>`,
  settings: `<svg viewBox="0 0 16 16" fill="none" stroke="currentColor" stroke-width="1.4" stroke-linecap="round" aria-hidden="true"><path d="M2.5 4.2h11M2.5 8h11M2.5 11.8h11"/><circle cx="5.5" cy="4.2" r="1.5" fill="var(--bg-elevated)"/><circle cx="10.5" cy="8" r="1.5" fill="var(--bg-elevated)"/><circle cx="6.8" cy="11.8" r="1.5" fill="var(--bg-elevated)"/></svg>`,
  console: `<svg viewBox="0 0 16 16" fill="none" stroke="currentColor" stroke-width="1.4" stroke-linecap="round" stroke-linejoin="round" aria-hidden="true"><rect x="2" y="2.5" width="12" height="11" rx="1.8"/><path d="M4.8 6.4 7 8.4l-2.2 2M8.4 10.4h2.8"/></svg>`,
  search: `<svg viewBox="0 0 16 16" fill="none" stroke="currentColor" stroke-width="1.4" stroke-linecap="round" aria-hidden="true"><circle cx="7.2" cy="7.2" r="4.5"/><path d="m10.8 10.8 2.8 2.8"/></svg>`,
  revert: `<svg viewBox="0 0 16 16" fill="none" stroke="currentColor" stroke-width="1.4" stroke-linecap="round" stroke-linejoin="round" aria-hidden="true"><path d="M4 5.5H10a3.5 3.5 0 1 1 0 7H6.5"/><path d="M6.2 3.2 3.8 5.5l2.4 2.3"/></svg>`,
  folder: `<svg viewBox="0 0 16 16" fill="none" stroke="currentColor" stroke-width="1.4" stroke-linecap="round" stroke-linejoin="round" aria-hidden="true"><path d="M2 4.2A1.2 1.2 0 0 1 3.2 3h3l1.3 1.5h5.3A1.2 1.2 0 0 1 14 5.7v6.1a1.2 1.2 0 0 1-1.2 1.2H3.2A1.2 1.2 0 0 1 2 11.8V4.2Z"/></svg>`,
  copy: `<svg viewBox="0 0 16 16" fill="none" stroke="currentColor" stroke-width="1.4" stroke-linecap="round" stroke-linejoin="round" aria-hidden="true"><rect x="5.5" y="5.5" width="8" height="8" rx="1.2"/><path d="M10.5 5.5V3.7A1.2 1.2 0 0 0 9.3 2.5H3.7a1.2 1.2 0 0 0-1.2 1.2v5.6a1.2 1.2 0 0 0 1.2 1.2h1.8"/></svg>`,
  check: `<svg viewBox="0 0 16 16" fill="none" stroke="currentColor" stroke-width="1.6" stroke-linecap="round" stroke-linejoin="round" aria-hidden="true"><path d="m3.5 8.4 3 3 6-6.4"/></svg>`,
  chevron: `<svg viewBox="0 0 16 16" fill="none" stroke="currentColor" stroke-width="1.5" stroke-linecap="round" stroke-linejoin="round" aria-hidden="true"><path d="m4.5 6.2 3.5 3.6 3.5-3.6"/></svg>`,
  close: `<svg viewBox="0 0 16 16" fill="none" stroke="currentColor" stroke-width="1.5" stroke-linecap="round" aria-hidden="true"><path d="m4.2 4.2 7.6 7.6M11.8 4.2l-7.6 7.6"/></svg>`,
  edit: `<svg viewBox="0 0 16 16" fill="none" stroke="currentColor" stroke-width="1.4" stroke-linecap="round" stroke-linejoin="round" aria-hidden="true"><path d="m3 10.5-.5 3 3-.5 7.5-7.5-2.5-2.5L3 10.5Zm6-6 2.5 2.5"/></svg>`,
  trash: `<svg viewBox="0 0 16 16" fill="none" stroke="currentColor" stroke-width="1.4" stroke-linecap="round" stroke-linejoin="round" aria-hidden="true"><path d="M2.5 4.5h11M6 4.5V2.8h4v1.7m2 0-.6 8.5H4.6L4 4.5m2.5 2.5v3.5m3-3.5v3.5"/></svg>`,
  refresh: `<svg viewBox="0 0 16 16" fill="none" stroke="currentColor" stroke-width="1.4" stroke-linecap="round" stroke-linejoin="round" aria-hidden="true"><path d="M13 8a5 5 0 1 1-1.3-3.4L13 6"/><path d="M13 2.8V6H9.8"/></svg>`,
  download: `<svg viewBox="0 0 16 16" fill="none" stroke="currentColor" stroke-width="1.4" stroke-linecap="round" stroke-linejoin="round" aria-hidden="true"><path d="M8 2.5v7.8M5 7.5 8 10.6l3-3.1M3 13h10"/></svg>`,
  upload: `<svg viewBox="0 0 16 16" fill="none" stroke="currentColor" stroke-width="1.4" stroke-linecap="round" stroke-linejoin="round" aria-hidden="true"><path d="M8 10.5V2.7M5 5.6 8 2.5l3 3.1M3 13h10"/></svg>`,
  winMin: `<svg viewBox="0 0 16 16" fill="none" stroke="currentColor" stroke-width="1.4" stroke-linecap="round" aria-hidden="true"><path d="M3.5 8.5h9"/></svg>`,
  winMax: `<svg viewBox="0 0 16 16" fill="none" stroke="currentColor" stroke-width="1.35" aria-hidden="true"><rect x="3.5" y="3.5" width="9" height="9" rx="1"/></svg>`,
  winRestore: `<svg viewBox="0 0 16 16" fill="none" stroke="currentColor" stroke-width="1.35" aria-hidden="true"><rect x="3.2" y="5" width="7.8" height="7.8" rx="1"/><path d="M5.5 5V3.8a1 1 0 0 1 1-1h5.8a1 1 0 0 1 1 1v5.8a1 1 0 0 1-1 1H11"/></svg>`,
  winClose: `<svg viewBox="0 0 16 16" fill="none" stroke="currentColor" stroke-width="1.45" stroke-linecap="round" aria-hidden="true"><path d="m4 4 8 8M12 4l-8 8"/></svg>`,
}

type Display = Pick<Hardware, 'displayWidth' | 'displayHeight'>

const fallbackResolutions = [
  '5120x2160', '5120x1440', '3840x2400', '3840x2160', '3840x1600', '3840x1080',
  '3440x1440', '2880x1920', '2880x1800', '2560x1600', '2560x1440', '2560x1080',
  '2160x1440', '1920x1200', '1920x1080', '1680x1050', '1664x936', '1600x1200',
  '1600x900', '1440x1080', '1440x900', '1280x960', '1280x800', '1280x720',
]

export function resolutionChoices(definitions: ReadonlyMap<string, Definition>): readonly string[] {
  return definitions.get('resolution')?.choices ?? fallbackResolutions
}

const aspectRatios = ['16:9', '16:10', '21:9', '32:9', '3:2', '4:3'] as const
type Aspect = typeof aspectRatios[number]

// Match settings::aspect_group, including rounded and ultrawide display modes.
export function aspectGroup(width?: number | null, height?: number | null): Aspect | undefined {
  if (!width || !height) return
  return aspectRatios.find(ratio => {
    const [x, y] = ratio.split(':').map(Number)
    const a = width * y, b = height * x
    return Math.max(a, b) * 100 <= Math.min(a, b) * 103
  })
}

export function resolutionAspect(size: string): Aspect | undefined {
  const [w, h] = size.split('x').map(Number)
  return aspectGroup(w, h)
}

export function displayAspect(display?: Display): Aspect | undefined {
  return aspectGroup(display?.displayWidth, display?.displayHeight)
}

export function resolutionGroups(sizes: readonly string[], display?: Display) {
  const first = displayAspect(display)
  const order = first ? [first, ...aspectRatios.filter(a => a !== first)] : aspectRatios
  return order.map(aspect => ({ aspect, sizes: sizes.filter(size => resolutionAspect(size) === aspect) }))
    .filter(group => group.sizes.length)
}

// Keep new presets manual-only, matching AUTO_SIZES in hardware.rs.
const autoSizes = [
  '3840x2400', '3840x2160', '3440x1440', '2560x1600', '2560x1440', '1920x1200',
  '1920x1080', '1680x1050', '1664x936', '1280x800', '1280x720',
]

// Same result as hardware::auto_output: choices are ranked in descending pixel count.
export function outputSize(resolution: string, display?: Display): string {
  if (resolution !== 'default') return resolution
  const { displayWidth: width, displayHeight: height } = display ?? {}
  if (width == null || height == null) return '3840x2160'
  let largest: string | undefined
  for (const size of autoSizes) {
    const [w, h] = size.split('x').map(Number)
    if (w > width || h > height) continue
    if (w * height === h * width) return size
    largest ??= size
  }
  return largest ?? '1280x720'
}

const renderScales = new Map([
  ['native', 1], ['ultra quality', 0.77], ['quality', 2 / 3],
  ['balanced', 0.58], ['performance', 0.5], ['ultra performance', 1 / 3],
])

/** What Auto renders at. */
export const DEFAULT_UPSCALER_MODE = 'performance'

// Preview the requested size. F9 reports the actual dispatch after any backend fallback.
export function renderDimensions(resolution: string, mode: string, upscaler: string, nvidia: boolean, display?: Display): string {
  const output = outputSize(resolution, display)
  const backend = upscaler === 'default' || upscaler === 'auto' ? (nvidia ? 'dlss' : 'fsr') : upscaler
  const effective = mode === 'default' || mode === 'auto' ? DEFAULT_UPSCALER_MODE : mode
  const scale = renderScales.get(effective)
  if (!scale || !/^\d+x\d+$/.test(output) || !['dlss', 'fsr', 'xess'].includes(backend)) return ''
  const unit = backend === 'dlss' && scale === 1 ? 1 : 16
  return output.split('x').map(Number).map(side =>
    Math.max(1, Math.min(Math.floor(side / unit), Math.round(side * Math.fround(scale) / unit))) * unit
  ).join('×')
}
