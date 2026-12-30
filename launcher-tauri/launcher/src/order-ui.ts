// The Order: 1886. What the launcher shows of the launcher's screens, where The Order's own settings go,
// and what the main button does. No DOM and no imports, so that the tests can run it as it is.

/** `order-supported.json`'s settings: each row The Order takes and its choices. */
export type Supported = Record<string, string[]>

export const ORDER_PAGES = ['Settings', 'System']
export const ORDER_TABS = ['graphics', 'display', 'advanced']
/** System's sub-pages. "Health" is shown as Parameters: language, folders and this PC. */
export const ORDER_SYSTEM = ['Health', 'Runtimes', 'Logs']

// The launcher's own rows that work although the list of game settings does not name them.
const LAUNCHER_ROWS = ['language', 'gameDir', 'runtimeExe', 'dataDir', 'cacheDir', 'bindings']

/** A row is shown when it can change something. A single choice is a fixed value, not a setting. */
export function orderKeeps(key: string, supported: Supported): boolean {
  if (LAUNCHER_ROWS.includes(key)) return true
  // The launcher's Aspect ratio row only mirrors The Order's own Framing, which is under Display.
  if (key === 'aspectRatio') return false
  return (supported[key]?.filter(value => value !== 'default').length ?? 0) > 1
}

/** Whether a picker offers a choice: one the game does not take is neither listed nor stepped to. */
export function orderChoice(key: string, value: string, supported: Supported): boolean {
  return !supported[key] || supported[key].includes(value)
}

/**
 * The value a picker's button stands for. The launcher writes one of a row's values as "default"
 * (`matches` names it); to The Order "default" is the release's own value, which may be another
 * one, so a button saves the value it shows.
 */
export function orderValue(key: string, value: string, supported: Supported, matches?: readonly string[]): string {
  if (value !== 'default' || supported[key]?.includes(value)) return value
  return matches?.find(name => name !== value && supported[key]?.includes(name)) ?? value
}

const FINE_TUNING = ['ao_length', 'ao_rays', 'ao_specular', 'ao_march', 'ao_normals', 'ao_passes', 'ao_radius']
const ON_DISPLAY = ['aspect_ratio', 'bar_fill', 'presentation_filter']

/**
 * Framing is one row over two settings: the game's own aspect (16:9 patches the game) and, for
 * the original wide picture, how its cinematic bars are filled on the screen.
 */
export const FRAMING: [value: string, label: string, help: string, warning: string][] = [
  ['original', 'Original (cinematic)',
    'The game’s own wide picture with black bars above and below. Nothing is cut or distorted.', ''],
  ['zoom', 'Zoom',
    'Fills a 16:9 screen with the middle of the picture. Shapes stay correct, but about 13% is cut from each side, so prompts near the edges can be lost.', ''],
  ['stretch', 'Stretch',
    'Fills a 16:9 screen with the whole picture. Nothing is cut, but everything looks about 35% taller.', ''],
  ['16:9', '16:9, experimental',
    'Patches the game to render a full-height picture. Applies at the next start of the game.',
    'Warning: 16:9 brings back bright flashing and blinking, and menus and effects are not checked. Use Original, Zoom or Stretch instead.'],
]

export function framingValue(own: Record<string, string>): string {
  if (own.aspect_ratio === '16:9') return '16:9'
  return own.bar_fill === '1' ? 'zoom' : own.bar_fill === '2' ? 'stretch' : 'original'
}

export function framingChanges(value: string): Record<string, string> {
  if (value === 'default') return { aspect_ratio: 'default', bar_fill: 'default' }
  if (value === '16:9') return { aspect_ratio: '16:9', bar_fill: '0' }
  return { aspect_ratio: 'original', bar_fill: value === 'zoom' ? '1' : value === 'stretch' ? '2' : '0' }
}

/** The settings tab that holds one of The Order's own settings. */
export function orderTabOf(spec: { key: string; group: string }): string {
  if (ON_DISPLAY.includes(spec.key)) return 'display'
  return FINE_TUNING.includes(spec.key) || ['Performance', 'Controls'].includes(spec.group) ? 'advanced' : 'graphics'
}

/** A row of the block about this PC: its English key, the label shown and the value. */
export type Fact = [key: string, label: string, value: string]

/**
 * One block from the launcher's facts and The Order's: the card the game renders on stands for
 * the launcher's graphics and memory rows, the processor for its thread count. A fact with no
 * counterpart, and every launcher fact until The Order's answer is there, stays.
 */
export function orderHardware(own: Fact[], found: [string, string][]): Fact[] {
  const theirs = new Map(found)
  const mine = new Map(own.map(fact => [fact[0], fact]))
  const take = (key: string, label = key): Fact[] =>
    theirs.has(key) ? [[key, label, theirs.get(key)!]] : []
  const keep = (key: string): Fact[] => mine.has(key) ? [mine.get(key)!] : []
  const graphics = theirs.has('Game renders on') ? take('Game renders on', 'Graphics (the game renders on)')
    : [...keep('gpu'), ...keep('vram')]
  const listed = ['Game renders on', 'Adapter choice', 'Also installed', 'Processor', 'System memory', 'Display', 'NVIDIA files']
  return [...graphics, ...take('Adapter choice'), ...keep('driver'), ...take('Also installed'),
    ...(theirs.has('Processor') ? take('Processor') : keep('cpu')), ...take('System memory'),
    ...take('Display'), ...keep('os'), ...take('NVIDIA files'),
    ...found.filter(([key]) => !listed.includes(key)).map(([key, value]): Fact => [key, key, value])]
}

export type MainState = {
  /** The chosen version and whether its shaders are prepared are known. */
  known: boolean
  prepared: boolean
  /** Shaders are being built or compiled; the game is not playable yet. */
  preparing: boolean
  share: number | null
  starting: boolean
  running: boolean
  stopping: boolean
}
export type MainButton = { action: 'play' | 'prepare' | 'stop' | null; label: string }

/** The one button's life: Prepare shaders, preparing, Play, Stop game. */
export function orderMain(state: MainState): MainButton {
  if (state.stopping) return { action: null, label: 'Stopping…' }
  if (state.preparing) {
    return { action: null, label: state.share === null ? 'Preparing shaders…' : `Preparing shaders ${state.share}%` }
  }
  if (state.running) return { action: 'stop', label: 'Stop game' }
  if (state.starting) return { action: null, label: 'Starting…' }
  if (!state.known) return { action: null, label: 'Prepare shaders' }
  return state.prepared ? { action: 'play', label: 'Play' } : { action: 'prepare', label: 'Prepare shaders' }
}
