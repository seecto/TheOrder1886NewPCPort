import { open as pickFolder } from '@tauri-apps/plugin-dialog'
// The Order: 1886. The launcher shows only what works for The Order (order-ui.ts); any control
// left over that is not in order-supported.json is grayed and does nothing. The backend refuses
// every command that is not on the same list, so a missed control still has no effect.
import { invoke } from '@tauri-apps/api/core'
import type { DiagnosticLogLine } from './api/diagnostics'
import list from '../../order-supported.json'
import './order-rules'
import './order-runtimes'
import type { OrderRule } from './order-rules'
import type { OrderGraphics } from './order-graphics'
import { ORDER_PAGES, ORDER_SYSTEM, ORDER_TABS, orderChoice, orderHardware, orderKeeps, orderMain, orderTabOf, orderValue, FRAMING, framingChanges, framingValue, type Fact } from './order-ui'
import { icons, segmentedGameControls } from './controls'
import { setNotice } from './feedback'
import { state } from './state'
import { views } from './views'

const CONTROLS = 'button, input, select, textarea, [role="slider"], [role="switch"], [data-action], [data-preset]:not(#row-info), [data-option]'
// Moving around the launcher and its window, plus The Order's own controls.
const NAVIGATION = '[data-process="shaders"], [data-order-clean], #browse-gameDir, #browse-runtimeExe, #browse-dataDir, #browse-cacheDir, #browse-bindings, [data-clear-path="bindings"], #open-cache, [data-tab], [data-settings-tab], button[data-sub], [data-action^="win-"], [data-action^="close"], [data-order], '
  // The folder rows, the language and the panel's Reset for the focused row.
  + '[data-path-row], [data-row-key="language"], [data-row-reset], '
  // The launcher's own profile bar, its name box and its delete question.
  + '#profile-controls, [data-profile-select], .select-wrap:has([data-profile-select]), [data-action^="profile-"], .save-confirm'
  // The buttons that open it: at the top right of Settings.
  + ', [popovertarget="settings-profile-bar"]'
  // The preset cards, their Undo and the meters under them.
  + ', [data-action="graphics-preset"], [data-action="undo-preset"], [data-action="toggle-vram"], [data-use]'
  // The Logs page.
  + ', [data-log-filter], #autoscroll-logs, [data-action="copy-logs"], [data-action="clear-logs"], [data-action="jump-latest"], [data-action="open-logs"]'
const supported = new Map<string, string[]>(Object.entries(list.settings))

type Spec = { key: string; group: string; label: string; desc: string; applies: string; choices?: string[][]; min?: number; max?: number; step?: number }
const specs = list.own as Spec[]

type Release = { id: string; detail: string; candidate?: boolean }
type Map_ = Record<string, string>
type Values = { rows: Map_; own: Map_; defaults: Map_; rules: Record<string, OrderRule>; graphics?: OrderGraphics }
let real: Values = { rows: {}, own: {}, defaults: {}, rules: {} }
type Versions = { current: string; selected: string; versions: string[] }
let versions: Versions = { current: '', selected: '', versions: [] }
let releases: Release[] = []
let chosen = ''
/** What this PC is, in rows for the System page's hardware list. */
let hardware: [string, string][] = []

function allowed(control: Element): boolean {
  if (control.closest(NAVIGATION)) return true
  const row = control.closest('[data-row-key]')
  if (!row) return false
  const choices = supported.get(row.getAttribute('data-row-key')!)
  if (!choices) return false
  const value = control.getAttribute('data-seg-value')
  // A picker spells its default choice "default": that goes back to the release's own value.
  return value === null || value === 'default' || choices.includes(value)
}

function gray(): void {
  for (const control of document.querySelectorAll<HTMLElement>(CONTROLS)) {
    if (allowed(control)) continue
    if (!control.hasAttribute('data-order-off')) {
      control.setAttribute('data-order-off', '')
      control.setAttribute('aria-disabled', 'true')
      control.title = list.hint
    }
    if ('disabled' in control && !(control as HTMLButtonElement).disabled) (control as HTMLButtonElement).disabled = true
  }
}

function escape(text: string): string {
  return text.replace(/[&<>"]/g, c => `&#${c.charCodeAt(0)};`)
}

const FOLDERS = ['gameDir', 'runtimeExe', 'dataDir', 'cacheDir', 'bindings'] as const
const HINTS: Record<typeof FOLDERS[number], string> = {
  gameDir: 'CUSA00076\\eboot.bin', runtimeExe: 'order1886-runtime.exe', dataDir: 'Saves folder',
  cacheDir: 'Shader folder', bindings: 'Optional key-bindings.json file'
}
const HELP: Record<typeof FOLDERS[number], string> = {
  gameDir: 'Your copy of the game (CUSA00076). The game starts from its eboot.bin.',
  runtimeExe: 'The program that runs the game. It comes with the release.',
  dataDir: 'Where your saves and settings are kept. Choosing another folder copies your saves there.',
  cacheDir: 'Prepared shaders, to reduce stutter. Each game version keeps its own folder, shaders\\<version>. Clean deletes only that folder, never saves.',
  bindings: 'Optional. Your own keyboard and controller layout, as a JSON file.'
}
type Folders = Record<typeof FOLDERS[number], string>
  & { prepared: boolean; recorded: boolean; customShaders: boolean; buildable: boolean }
let folders: Folders = { gameDir: '', runtimeExe: '', dataDir: '', cacheDir: '', bindings: '', prepared: false,
  recorded: false, customShaders: false, buildable: false }
/** The shaders Play, Prepare and Clean work on, as said on a button or in a log line. */
const shaderName = () => folders.customShaders ? 'the shaders in the chosen folder' : `${versions.selected}'s shaders`
type Build = {
  phase: string; outcome: '' | 'stopped' | 'failed'; done: number; total: number
  secondsLeft: number | null; active: boolean; error: string; stop: string; lines: DiagnosticLogLine[]
}
// The four steps from Prepare to the game, as the release reports them.
const STEPS = [
  { phase: 'reading', name: 'Reading game files',
    help: 'Taking the shader programs out of your own copy of the game. The game folder is only read.' },
  { phase: 'translating', name: 'Building shaders',
    help: 'Translating the programs for your graphics card.' },
  { phase: 'preparing', name: 'Preparing',
    help: 'Your graphics driver compiles them now, so they do not stutter during play. A small window in the corner of the desktop does the work.' },
  { phase: 'done', name: 'Starting the game',
    help: 'Shaders are ready. The game is starting; the first picture can take a minute.' }
]
const FIRST_RUN = 'The first time takes about 7 minutes; you can leave it, the game starts by itself.'
let build: Build | null = null // shown at the top of the page and in the bottom bar
let asked = false // Prepare was asked for here
let watched = false // a start of this launcher, or a build found running
let stopSaid = '' // the runtime's "STOP:" line already put on the status line
let watching = 0
let polling = false
let confirmClean = false
let cleaned = '' // what the last Clean did, shown on its button for a while
// What the main button follows.
let loaded = false // the chosen version's folders and preparation mark have been read
let starting = false
let running = false
let stopping = false

async function loadFolders(): Promise<void> {
  if (!chosen) return
  try {
    folders = await invoke('order_folders', { release: chosen })
    loaded = true
  } catch (error) {
    loaded = false
    log(String(error), 'error')
  }
  redraw()
}

// The launcher's shader controls, pointed at The Order's caches. Only writes what differs:
// this runs on every change of the page, including its own.
function shaderControls(): void {
  const set = <K extends keyof HTMLInputElement>(node: HTMLInputElement | null, key: K, value: HTMLInputElement[K]) => {
    if (node && node[key] !== value) node[key] = value
  }
  for (const key of FOLDERS) {
    const path = document.querySelector<HTMLInputElement>(`#path-${key}`)
    const value = folders[key]
    // The game is shown as the file it starts, the core as the runtime's name.
    const shown = !value ? '' : key === 'gameDir' ? `${value}\\eboot.bin`
      : key === 'runtimeExe' ? value.slice(value.lastIndexOf('\\') + 1) : value
    set(path, 'value', shown)
    set(path, 'placeholder', HINTS[key])
    set(path, 'readOnly', true)
    set(path, 'title', value)
    if (path?.getAttribute('aria-invalid') === 'true') path.setAttribute('aria-invalid', 'false')
    const label = document.querySelector('#path-state-' + key)
    const state = key === 'cacheDir' ? (folders.prepared ? 'Prepared' : folders.recorded ? 'Not prepared' : 'Empty')
      : key === 'runtimeExe' ? 'Bundled with the release'
      : key === 'gameDir' && value ? 'CUSA00076' : value ? 'Ready' : 'Optional'
    if (label && label.textContent !== state) {
      label.textContent = state
      label.className = 'path-state-inline ok'
      const dot = document.querySelector('#path-dot-' + key)
      if (dot) dot.className = 'dot ok'
    }
    const info = document.querySelector(`[data-path-row="${key}"] .setting-info`)
    if (info && !info.querySelector('[data-order-help]')) {
      const help = document.createElement('p')
      help.className = 'setting-desc'
      help.setAttribute('data-order-help', '')
      help.textContent = HELP[key]
      info.append(help)
    }
    // The launcher's own line under the label describes another game's folders.
    info?.querySelector('.setting-desc:not([data-order-help])')?.remove()
    const button = document.querySelector<HTMLButtonElement>('#browse-' + key)
    if (button?.disabled) button.disabled = false
    // The core is the release's own runtime: the button opens its folder.
    const text = button?.querySelector('span')
    if (key === 'runtimeExe' && text && text.textContent !== 'Open folder') text.textContent = 'Open folder'
  }
  defaultShaderFolder()
  const anchor = document.querySelector<HTMLButtonElement>('#open-cache')
  if (!anchor) return
  if (anchor.disabled) anchor.disabled = false
  const extra: [string, string][] = [['data-process', 'Prepare shaders'],
    ['data-order-clean', confirmClean ? `Click again to delete ${shaderName()}` : cleaned || 'Clean shaders']]
  let after: Element = anchor
  for (const [attribute, text] of extra) {
    let button = anchor.parentElement!.querySelector<HTMLButtonElement>(`[data-order-added][${attribute}]`)
    if (!button) {
      button = document.createElement('button')
      button.type = 'button'
      button.className = 'btn sm'
      button.setAttribute('data-order-added', '')
      button.setAttribute(attribute, attribute === 'data-process' ? 'shaders' : '')
      after.after(button)
    }
    if (button.textContent !== text) button.textContent = text
    after = button
  }
}

// Back from a folder picked with Browse to the package's own.
function defaultShaderFolder(): void {
  const group = document.querySelector('[data-path-row="cacheDir"] .path-input-group')
  if (!group) return
  const button = group.querySelector('[data-order-default-shaders]')
  if (folders.customShaders === !!button) return
  if (button) button.remove()
  else {
    group.insertAdjacentHTML('beforeend',
      '<button type="button" class="btn sm" data-order data-order-default-shaders>Use the default folder</button>')
  }
}

async function setFolder(key: string, value: string): Promise<void> {
  try {
    await invoke('order_set_folder', { release: chosen, key, value })
    log(`Folder ${key} set to ${value || "the package's own"}`)
  } catch (error) {
    log(String(error), 'error')
    window.alert(String(error))
  }
  await loadFolders()
}

async function browse(key: string): Promise<void> {
  if (key === 'runtimeExe') return void invoke('order_open_folder', { release: chosen, key })
  const picked = await pickFolder(key === 'bindings'
    ? { filters: [{ name: 'JSON', extensions: ['json'] }] } : { directory: true })
  if (typeof picked === 'string') await setFolder(key, picked)
}

async function cleanShaders(): Promise<void> {
  confirmClean = !confirmClean
  cleaned = ''
  if (confirmClean) return redraw()
  const which = shaderName()
  try {
    const bytes = await invoke<number>('order_clean_shaders', { release: chosen })
    log(`Deleted ${which}. Prepare shaders builds them again. (${Math.round(bytes / 1048576)} MB)`)
    cleaned = `Deleted ${which}, ${Math.round(bytes / 1048576)} MB`
  } catch (error) {
    log(`Shaders not deleted: ${String(error)}`, 'error')
    cleaned = 'Not deleted'
    window.alert(String(error))
  }
  setTimeout(() => { cleaned = ''; redraw() }, 8000)
  await loadFolders()
}

// The one button: Prepare shaders, preparing, Play, Stop game.
function mainButton(): void {
  const main = document.getElementById('topbar-launch') as HTMLButtonElement | null
  if (!main) return
  const preparing = busy()
  const view = orderMain({ known: loaded && !!releases.length, prepared: folders.prepared, preparing,
    share: preparing ? counts().share : null, starting, running, stopping })
  const icon = view.action === 'stop' || stopping ? icons.stop
    : view.action === 'prepare' || preparing ? icons.shaders : icons.play
  const html = `${icon}<span>${view.label}</span>`
  if (main.dataset.orderHtml !== html) {
    main.dataset.orderHtml = html
    main.innerHTML = html
  }
  if (main.dataset.orderAction !== (view.action ?? '')) main.dataset.orderAction = view.action ?? ''
  if (main.disabled !== !view.action) main.disabled = !view.action
  main.classList.toggle('is-running', running && !preparing)
  if (!main.hasAttribute('data-order')) main.setAttribute('data-order', '')
}

// The game's version at the bottom left, and the others this package holds.
function versionMenu(): string {
  return `<button type="button" class="rail-update-btn" id="rail-update-btn" data-order popovertarget="update-menu"
      aria-label="Game version"></button>
    <div class="action-menu" popover id="update-menu" role="group" aria-label="Game version" data-order>
      <p id="order-version-now"></p>
      <div id="order-versions"></div>
      <button type="button" id="menu-check" disabled>${icons.refresh}Check for updates</button>
    </div>`
}

function drawVersion(): void {
  const rail = document.getElementById('rail-update-btn')
  const list = document.getElementById('order-versions')
  if (!rail || !list) return
  const locked = running || busy() || starting
  const stamp = `${versions.selected}|${versions.versions.join()}|${locked}`
  if (rail.dataset.order === stamp) return
  rail.dataset.order = stamp
  const shown = versions.selected || '…'
  rail.innerHTML = `<bdi dir="ltr" class="rail-update-ver">${escape(shown)}</bdi>`
    + '<span class="rail-update-label" style="opacity:.45">Check for updates</span>'
  rail.title = `Game version ${shown}`
  rail.setAttribute('aria-label', rail.title)
  put(document.getElementById('order-version-now'), `Game version ${shown}`)
  list.innerHTML = versions.versions.map(name => `<button type="button" data-order-version="${escape(name)}"
    aria-pressed="${name === versions.selected}"${locked ? ' disabled' : ''}>${
      name === versions.selected ? icons.check : icons.revert}${escape(name)}${
      name === versions.current ? ' (current)' : ''}</button>`).join('')
}

async function loadVersions(): Promise<void> {
  try {
    versions = await invoke<Versions>('order_versions')
  } catch (error) {
    log(String(error), 'error')
  }
}

async function selectVersion(name: string): Promise<void> {
  if (name === versions.selected) return
  try {
    await invoke('order_select_version', { version: name })
  } catch (error) {
    setNotice(String(error), true)
    return
  }
  // The other version has shaders of its own: nothing is known until they are read.
  loaded = false
  build = null
  watched = false
  redraw()
  await loadVersions()
  log(`Game version ${versions.selected}`)
  await load()
}

// One of The Order's settings, drawn with the launcher's own row and controls.
function row(spec: Spec): string {
  if (spec.key === 'aspect_ratio') return framingRow()
  const rule = real.rules[spec.key]
  const value = rule?.value ?? real.own[spec.key] ?? ''
  const id = `order-${spec.key}`
  // A slider's "2" and "2.0" are the same value.
  const same = (a: string, b: string) => spec.min === undefined ? a === b : Number(a) === Number(b)
  const changed = !same(real.own[spec.key] ?? '', real.defaults[spec.key])
  const off = rule?.locked ? ' disabled' : ''
  let control: string
  if (spec.choices && spec.choices.length === 2 && ['1', 'on'].includes(spec.choices[0][0])) {
    control = `<span class="switch"><input type="checkbox" role="switch" id="${id}" data-order-key="${spec.key}"
      data-on="${spec.choices[0][0]}" data-off="${spec.choices[1][0]}" aria-label="${escape(spec.label)}"${value === spec.choices[0][0] ? ' checked' : ''}${off}>
      <span class="switch-track" aria-hidden="true"></span></span>`
  } else if (spec.choices) {
    // A width set by the upscaling mode need not be one of the list's.
    const choices = spec.choices.some(([v]) => v === value) ? spec.choices : [...spec.choices, [value, value]]
    control = `<div class="select-wrap"><select id="${id}" class="select-native" data-order-key="${spec.key}" aria-label="${escape(spec.label)}"${off}>${
      choices.map(([v, label]) => `<option value="${v}"${v === value ? ' selected' : ''}>${escape(label)}</option>`).join('')
    }</select><span class="select-chevron">&#9662;</span></div>`
  } else {
    const fill = ((Number(value) - spec.min!) / (spec.max! - spec.min!)) * 100
    control = `<div class="slider-control"><input type="range" id="${id}" class="slider-input" data-order-key="${spec.key}"
      min="${spec.min}" max="${spec.max}" step="${spec.step}" value="${value}" style="--fill:${fill}%" aria-label="${escape(spec.label)}"${off}>
      <span class="slider-readout">${value}</span></div>`
  }
  return `<div class="setting-row${changed ? ' is-modified' : ''}${off ? ' is-dimmed' : ''}" data-row-key="order:${spec.key}">
    <div class="setting-info"><div class="setting-label-row"><label class="setting-label" for="${id}">${escape(spec.label)}</label>
      <small class="row-tag">${spec.applies === 'live' ? 'Live' : 'Restart'}</small><span class="mod-dot"></span></div>
      ${spec.desc ? `<p class="setting-desc">${escape(spec.desc)}</p>` : ''}
      ${rule?.note && !rule.locked ? `<p class="setting-desc">${escape(rule.note)}</p>` : ''}
      ${globalThis.theOrderGraphics?.why(spec.key, real.graphics, rule) ?? ''}</div>
    <div class="setting-control-cell">${changed
      ? `<button type="button" class="btn sm ghost revert-btn" data-order-revert="${spec.key}">Reset</button>` : ''}${control}</div></div>`
}

// Framing: the four ways to show the picture, with the chosen one's help and warning.
function framingRow(): string {
  const value = framingValue(real.own)
  const [, , help, warning] = FRAMING.find(([name]) => name === value)!
  const changed = value !== framingValue(real.defaults)
  return `<div class="setting-row${changed ? ' is-modified' : ''}" data-row-key="order:aspect_ratio"${
    warning ? ` data-warning="${escape(warning)}"` : ''}>
    <div class="setting-info"><div class="setting-label-row"><label class="setting-label" for="order-framing">Framing</label>
      <small class="row-tag">${value === '16:9' ? 'Restart' : 'Live'}</small><span class="mod-dot"></span></div>
      <p class="setting-desc">${escape(help)}</p></div>
    <div class="setting-control-cell">${changed
      ? '<button type="button" class="btn sm ghost revert-btn" data-order-revert="framing">Reset</button>' : ''}<div class="select-wrap"><select id="order-framing" class="select-native" data-order-key="framing" aria-label="Framing">${
    FRAMING.map(([name, label]) => `<option value="${name}"${name === value ? ' selected' : ''}>${escape(label)}</option>`).join('')
  }</select><span class="select-chevron">&#9662;</span></div></div></div>`
}

// The Order's own settings that belong on one of the launcher's tabs.
function section(tab: string): string {
  if (!Object.keys(real.defaults).length) return ''
  // bar_fill is chosen in the Framing row.
  const own = specs.filter(spec => spec.key !== 'bar_fill' && orderTabOf(spec) === tab)
  const groups = [...new Set(own.map(spec => spec.group))]
  return groups.map(group => `<div class="adv-section" data-order><h3 class="adv-section-title">${
    escape(group === 'Controls' ? 'Mouse and prompts' : group)}</h3><div class="flat-rows">${
    own.filter(spec => spec.group === group).map(row).join('')}</div></div>`).join('')
}

// The rows' choices the game does not take are not offered, by the list or by the arrows.
function choices(settingRow: HTMLElement, key: string, items: HTMLButtonElement[]): void {
  const select = settingRow.querySelector<HTMLSelectElement>('.picker select')
  if (!select) return
  // A list made for a row of buttons holds their positions, not their values.
  const positions = select.classList.contains('choice-list')
  const matches = segmentedGameControls[key]?.find(option => option.value === 'default')?.matches
  Array.from(select.options).forEach((option, at) => {
    const item = positions ? items[at] : undefined
    let value = positions ? item?.dataset.segValue : option.value
    if (value === undefined) return
    if (item) value = item.dataset.segValue = orderValue(key, value, list.settings, matches)
    if (!orderChoice(key, value, list.settings)) option.hidden = option.disabled = true
  })
}

// Where a link to a folder leads now: System, Parameters.
function parameters(path?: string): void {
  document.getElementById('tab-System')?.click()
  document.querySelector<HTMLElement>('[data-sub="Health"]')?.click()
  if (!path) return
  setTimeout(() => {
    const input = document.getElementById(`path-${path}`)
    input?.focus({ preventScroll: true })
    input?.closest('.setting-row')?.scrollIntoView({ block: 'center' })
  }, 100)
}

// A change to one of our rows goes through the launcher's own save, then redraws.
async function set(key: string, value: string): Promise<void> {
  const changes = key === 'framing' ? framingChanges(value) : { [key]: value }
  await invoke('save_settings', { dataDir: '', changes })
  await load()
}

// Notices from calls that are refused on purpose.
function identity(): void {
  const notice = document.getElementById('notice')
  if (notice && !notice.hidden && notice.textContent?.includes(list.hint)) notice.hidden = true
}

// A line of the launcher's own for the Logs page.
function log(text: string, level: DiagnosticLogLine['level'] = 'info'): void {
  send([{ category: 'launcher', level, source: 'launcher', text }])
}

function send(lines: DiagnosticLogLine[]): void {
  window.dispatchEvent(new CustomEvent('order-log', { detail: lines }))
}

// Text is written only when it changes: every write runs decorate() again.
function put(node: Element | null, text: string): void {
  if (node && node.textContent !== text) node.textContent = text
}

/** The step that is running, or where a run ended: 0 to 3, or -1 before the first report. */
function step(): number {
  return build!.phase === 'playing' ? STEPS.length : STEPS.findIndex(s => s.phase === build!.phase)
}

function busy(): boolean {
  return !!build && !build.outcome && build.phase !== 'playing'
}

function stepTitle(): string {
  const at = step()
  return at < 0 ? 'Checking what is already built' : `Step ${at + 1} of ${STEPS.length}: ${STEPS[at].name}`
}

// One bar for the whole run. Each step's part of it follows roughly how long the step takes.
const PARTS = [10, 30, 60]
let reached = 0 // the bar never goes back

function overall(): number | null {
  const at = step()
  if (at < 0) {
    reached = 0
    return null
  }
  const { done, total } = build!
  const before = PARTS.slice(0, at).reduce((sum, part) => sum + part, 0)
  const within = total ? Math.min(1, done / total) * (PARTS[at] ?? 0) : 0
  reached = Math.max(reached, Math.min(100, Math.floor(before + within)))
  return reached
}

function counts(): { count: string, left: string, share: number | null } {
  const { done, total, secondsLeft } = build!
  const share = overall()
  if (!total || step() > 2) return { count: '', left: '', share }
  const left = done >= total ? 'finishing this step'
    : secondsLeft === null ? 'estimating time left'
    : secondsLeft < 90 ? `about ${secondsLeft} s left in this step` : `about ${Math.round(secondsLeft / 60)} min left in this step`
  return { count: `Step ${step() + 1} of ${STEPS.length}: ${done.toLocaleString('en-US')} of ${total.toLocaleString('en-US')} shaders`, left, share }
}

function heading(): string {
  if (build!.outcome === 'stopped') return 'Shader preparation stopped'
  if (build!.outcome === 'failed') return 'Shader preparation failed'
  return build!.phase === 'playing' ? 'Finished: shaders are ready and the game is running' : stepTitle()
}

function fill(track: HTMLElement | null, share: number | null): void {
  if (!track) return
  track.classList.toggle('indeterminate', share === null)
  const bar = track.firstElementChild as HTMLElement
  const width = share === null ? '' : `${share}%`
  if (bar.style.width !== width) bar.style.width = width
}

// The whole run at the top of every page, in the launcher's own notice style.
function banner(): void {
  let box = document.getElementById('order-build')
  if (!build) return void box?.remove()
  if (!box) {
    const pane = document.getElementById('pane')
    if (!pane) return
    pane.insertAdjacentHTML('beforebegin', `<div class="notice" id="order-build" data-order role="status">
      <div class="order-build-head"><strong></strong>
        <button type="button" class="btn sm" data-tab="Logs">Show logs</button>
        <button type="button" class="btn sm ghost" data-order-close>Close</button></div>
      <ol>${STEPS.map((s, i) => `<li>${i + 1}. ${s.name}</li>`).join('')}</ol>
      <div class="progress-track" role="progressbar" aria-label="Shader progress"><div class="progress-fill"></div></div>
      <div class="runtime-progress-meta"><span></span><span></span></div>
      <p></p></div>`)
    box = document.getElementById('order-build')!
  }
  const at = step()
  const { count, left, share } = counts()
  const over = !busy()
  box.classList.toggle('error', build.outcome === 'failed')
  box.classList.toggle('busy', !over)
  put(box.querySelector('strong'), heading())
  box.querySelectorAll('li').forEach((item, i) => {
    const now = i < at ? 'done' : i === at ? (build!.outcome ? 'stopped' : 'now') : 'waiting'
    if (item.getAttribute('data-state') !== now) item.setAttribute('data-state', now)
  })
  const close = box.querySelector<HTMLButtonElement>('[data-order-close]')!
  if (close.hidden === over) close.hidden = !over
  const track = box.querySelector<HTMLElement>('.progress-track')!
  if (track.hidden !== over) track.hidden = over
  fill(track, share)
  const meta = box.querySelectorAll('.runtime-progress-meta span')
  put(meta[0], count)
  put(meta[1], build.outcome ? '' : left)
  put(box.querySelector('p'), build.outcome === 'stopped'
    ? `${build.error} Nothing is lost: press Prepare shaders and it continues from where it stopped.`
    : build.outcome === 'failed'
    ? `${build.error} The Logs page has the details (Problems). Press Prepare shaders to try again; finished work is kept.`
    : build.phase === 'playing' ? 'Next time Play starts straight away.'
    : `${at < 0 ? '' : STEPS[at].help + ' '}${at < 3 ? FIRST_RUN : ''}`)
}

// The bar beside the status line: the launcher's own shader progress bar.
function footBar(): void {
  const box = document.getElementById('shader-progress')
  if (!box) return
  const show = busy()
  if (box.hidden === show) box.hidden = !show
  if (!show) return
  const { count, left, share } = counts()
  put(document.getElementById('shader-pct'), count || 'Working')
  put(document.getElementById('shader-eta'), left)
  fill(document.getElementById('shader-track'), share)
}

// The System page's list and what it does not show, as one block without repeats.
function hardwareRows(): void {
  const list = document.querySelector('dl.system-hardware')
  if (!list || !hardware.length || list.hasAttribute('data-order-hardware-block')) return
  const own = [...list.querySelectorAll<HTMLElement>('[data-fact]')].map((row): Fact =>
    [row.dataset.fact!, row.querySelector('dt')!.textContent!, row.querySelector('dd')!.textContent!])
  list.setAttribute('data-order-hardware-block', '')
  list.innerHTML = orderHardware(own, hardware).map(([, label, value]) =>
    `<div><dt>${escape(label)}</dt><dd><bdi>${escape(value)}</bdi></dd></div>`).join('')
}

function decorate(): void {
  mainButton()
  drawVersion()
  hardwareRows()
  banner()
  footBar()
  gray()
  identity()
}

// Changing something on Default starts a profile; the launcher's own bar then shows it.
async function syncProfiles(): Promise<void> {
  const [active, names] = await invoke<[string, string[]]>('order_profiles')
  const others = names.filter(name => name !== active)
  if (state.config.activeProfile === active && Object.keys(state.config.profiles).join() === others.join()) return
  state.config.activeProfile = active
  state.config.profiles = Object.fromEntries(others.map(name => [name, { launch: state.config.launch, settings: {} }]))
  views.refreshProfileControls()
}

async function load(): Promise<void> {
  void loadFolders()
  if (!chosen) return
  // The releases can be listed before the launcher has its configuration.
  if (!state.config) return void setTimeout(() => void load(), 300)
  await syncProfiles()
  // A game started before this launcher was opened can be stopped from it too.
  if (!running && await invoke<boolean>('order_running')) {
    running = true
    watch()
  }
  void invoke<[string, string][]>('order_hardware', { release: chosen }).then(rows => {
    hardware = rows
    hardwareRows()
  }, () => {}) // the list then shows the launcher's own facts only
  void globalThis.theOrderRuntimes?.load(chosen)
  const next = await invoke<Values>('order_values', { release: chosen })
  if (JSON.stringify(next) === JSON.stringify(real)) return void redraw()
  real = next
  redraw()
  views.refreshSettingsViewPreservingFocus()
  // The launcher's own pages show the same rules.
  window.dispatchEvent(new CustomEvent('order-values'))
}

function redraw(): void {
  decorate()
  shaderControls()
}

async function start(prepare = false): Promise<void> {
  if (starting || running || busy()) return
  starting = true
  redraw()
  try {
    await invoke('order_start', { release: chosen, prepare })
    running = true
    asked = prepare
    watched = true
    stopSaid = ''
    build = prepare ? { phase: '', outcome: '', done: 0, total: 0, secondsLeft: null, active: true, error: '', stop: '', lines: [] } : null
    log(prepare ? `Prepare shaders with ${versions.selected}. ${FIRST_RUN}` : `Play ${versions.selected}`)
    watch()
  } catch (error) {
    log(String(error), 'error')
    if (prepare) {
      build = { phase: '', outcome: 'failed', done: 0, total: 0, secondsLeft: null, active: false, error: String(error), stop: '', lines: [] }
    } else {
      setNotice(String(error), true)
      void loadFolders()
    }
  }
  starting = false
  redraw()
}

async function stop(): Promise<void> {
  stopping = true
  redraw()
  try {
    await invoke('order_stop')
    log('Stop game')
  } catch (error) {
    stopping = false
    log(String(error), 'error')
    setNotice(String(error), true)
  }
  watch()
}

// What one report of the release changes on the screen.
function follow(next: Build): void {
  if (next.lines.length) send(next.lines)
  // Why the runtime did not run, also after a Play with no preparation to report on.
  if (next.stop && next.stop !== stopSaid && !next.outcome) setNotice(next.stop, true)
  stopSaid = next.stop
  const was = build ? `${build.phase} ${build.outcome}` : ''
  if (next.outcome) {
    if (watched) build = next
  } else if (next.active && (STEPS.some(s => s.phase === next.phase) || asked && !next.phase)) {
    watched = true
    build = next
  } else if (build && next.phase === 'playing') {
    build = next
  } else if (build && busy() && !next.active) {
    build = null // the game came and went between two reports
  }
  if (!build || `${build.phase} ${build.outcome}` === was) return
  log(build.outcome ? `${heading()}. ${build.error}` : heading(), build.outcome === 'failed' ? 'error' : build.outcome ? 'warn' : 'info')
  if (build.outcome || build.phase === 'playing') {
    asked = false
    void loadFolders()
  }
}

// Follow the started release: its shader steps, then the game's log while it runs.
function watch(): void {
  clearInterval(watching)
  const tick = async () => {
    if (polling) return
    polling = true
    try {
      const own = await invoke<boolean>('order_running')
      const next = await invoke<Build>('order_build')
      running = own || next.active
      follow(next)
      if (!running) {
        stopping = false
        clearInterval(watching)
        void loadFolders()
      }
      redraw()
    } finally {
      polling = false
    }
  }
  watching = window.setInterval(() => void tick(), 1000)
  void tick()
}

function installOrderMode(): void {
  if (document.documentElement?.dataset) document.documentElement.dataset.orderMode = ''
  const block = (event: Event) => {
    if (!(event.target as Element).closest?.('[data-order-off]')) return
    if (event instanceof KeyboardEvent && !['Enter', ' ', 'ArrowLeft', 'ArrowRight', 'ArrowUp', 'ArrowDown'].includes(event.key)) return
    event.preventDefault()
    event.stopImmediatePropagation()
  }
  for (const type of ['click', 'pointerdown', 'input', 'change', 'keydown']) window.addEventListener(type, block, true)
  // A meter's line opens its setting, which may be one of The Order's own.
  window.addEventListener('click', event => {
    const use = (event.target as Element).closest<HTMLElement>('.fit-meter [data-use]')?.dataset.use
    const spec = specs.find(own => own.key === use)
    if (!spec) return
    event.stopImmediatePropagation() // the launcher has no row for it
    document.querySelector<HTMLElement>(`[data-settings-tab="${orderTabOf(spec)}"]`)?.click()
    const control = document.getElementById(`order-${spec.key}`)
    control?.scrollIntoView({ block: 'center' })
    control?.closest<HTMLElement>('.setting-row')?.focus()
  }, true)
  window.addEventListener('click', event => {
    const main = (event.target as Element).closest<HTMLElement>('#topbar-launch')
    if (!main) return
    event.stopImmediatePropagation() // never the launcher's own launch
    const action = main.dataset.orderAction
    if (action === 'stop') void stop()
    else if (action) void start(action === 'prepare')
  }, true)
  window.addEventListener('click', event => {
    const name = (event.target as Element).closest<HTMLElement>('[data-order-version]')?.dataset.orderVersion
    if (name) void selectVersion(name)
  }, true)
  window.addEventListener('click', event => {
    if (!(event.target as Element).closest('[data-process="shaders"]')) return
    event.stopImmediatePropagation() // never the launcher's own preparation
    void start(true)
  }, true)
  window.addEventListener('click', event => {
    if (!(event.target as Element).closest('[data-order-close]')) return
    build = null
    watched = false
    redraw()
  })
  window.addEventListener('click', event => {
    if (!(event.target as Element).closest('[data-action="open-logs"]')) return
    event.stopImmediatePropagation() // the release's own logs, not the launcher's
    void invoke('order_open_folder', { release: chosen, key: 'logs' })
  }, true)
  window.addEventListener('click', event => {
    const target = (event.target as Element).closest<HTMLElement>(
      '#browse-gameDir, #browse-runtimeExe, #browse-dataDir, #browse-cacheDir, #browse-bindings, [data-clear-path="bindings"], #open-cache, [data-order-clean], [data-order-default-shaders]')
    if (!target) return
    event.stopImmediatePropagation() // never the launcher's own folders
    if (target.dataset.clearPath) void setFolder('bindings', '')
    else if (target.hasAttribute('data-order-default-shaders')) void setFolder('cacheDir', '')
    else if (target.id.startsWith('browse-')) void browse(target.id.slice(7))
    else if (target.id === 'open-cache') void invoke('order_open_folder', { release: chosen, key: 'cacheDir' })
    else void cleanShaders()
  }, true)
  window.addEventListener('change', event => {
    const control = event.target as HTMLInputElement
    if (control.dataset.orderKey) {
      const value = control.type === 'checkbox'
        ? (control.checked ? control.dataset.on! : control.dataset.off!) : control.value
      void set(control.dataset.orderKey, value)
    }
  })
  window.addEventListener('input', event => {
    const slider = event.target as HTMLInputElement
    if (slider.type !== 'range' || !slider.dataset.orderKey) return
    slider.style.setProperty('--fill', `${((Number(slider.value) - Number(slider.min)) / (Number(slider.max) - Number(slider.min))) * 100}%`)
    slider.nextElementSibling!.textContent = slider.value
  })
  window.addEventListener('click', event => {
    const key = (event.target as Element).closest<HTMLElement>('[data-order-revert]')?.dataset.orderRevert
    if (key) void set(key, 'default')
  })
  // Changes made on the launcher's own pages show in the bottom bar too.
  window.addEventListener('change', () => setTimeout(() => void load(), 600))
  window.addEventListener('order-profile', () => void load())
  window.addEventListener('click', event => {
    if ((event.target as Element).closest('[data-seg-value], .picker .step, .revert-btn')) setTimeout(() => void load(), 600)
  })
  new MutationObserver(() => { decorate(); shaderControls() }).observe(document.body,
    { childList: true, subtree: true, attributes: true, attributeFilter: ['disabled', 'aria-selected', 'hidden'] })
  void invoke<Release[]>('order_releases').then(async found => {
    releases = found
    chosen = found.find(r => !r.candidate)?.id ?? ''
    await loadVersions()
    void load()
    watch() // a build may already be running
  }, error => { log(String(error), 'error'); redraw() })
}

const theOrder = {
  pages: ORDER_PAGES, tabs: ORDER_TABS, system: ORDER_SYSTEM,
  subLabel: (label: string) => label === 'Health' ? 'Parameters' : label,
  keeps: (key: string) => orderKeeps(key, list.settings),
  choices, section, parameters, actionbar: mainButton, versionMenu, drawVersion,
}

// The launcher's screens reach this the way they reach The Order's rules.
declare global {
  var theOrderUi: typeof theOrder | undefined
}
globalThis.theOrderUi = theOrder

installOrderMode()
