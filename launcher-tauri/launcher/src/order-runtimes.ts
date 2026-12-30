// The Order: 1886. System > Runtimes: the pinned runtimes the launcher can keep in its own
// folder. crates/order-settings holds the catalogue and order_runtimes.rs does the work; this only
// shows it and passes on what was pressed. Nothing here runs without a press.
import { invoke } from '@tauri-apps/api/core'
import { listen } from '@tauri-apps/api/event'
import { open as pickFile } from '@tauri-apps/plugin-dialog'
import { state } from './state'
import { views } from './views'

type Row = {
  id: string; name: string; line: string; unsupported: boolean; downloadable: boolean; archive: boolean
  consent: boolean; usable: boolean; mode: string | null; version: string
  installed: { version: string; bytes: number; state: string }[]; selected: string | null; rollback: string | null
  group: 'recommended' | 'optional' | 'unused'; warning: string; displaces: string; releaseInfo: string | null
  recommended: boolean; size: number
  /** Its library comes with the game. */
  included: boolean
}
type View = { root: string; release: string; rows: Row[] }
type Progress = { id: string; bytes: number; total: number | null }

const GROUPS = [['recommended', 'Recommended for your GPU'], ['optional', 'Optional'],
  ['unused', 'Installed but currently unused']] as const
// The DLSS INT8 package's modes, as the game takes them.
const MODES = [['M-INT8', 'Preset M, INT8'], ['L-INT8', 'Preset L, INT8'],
  ['M-FP16', 'Preset M, FP16'], ['L-FP16', 'Preset L, FP16']] as const

let view: View | null = null
let release = ''
/** The action running, as "action id". */
let busy = ''
let message = ''
let progress: Progress | null = null
let listening = false
/** The row the message is about; it is shown there, where the press was. */
let about = ''
/** The message tells of something that did not work. */
let alarm = false
/** "Install all" while it runs: which of how many, and the bytes of those already done. */
let batch: { item: Row; index: number; count: number; done: number; total: number } | null = null
let cancelled = false

function escape(text: string): string {
  return text.replace(/[&<>"]/g, c => `&#${c.charCodeAt(0)};`)
}

const megabytes = (bytes: number) => `${(bytes / 1048576).toFixed(1)} MB`

/** The pinned version is here and undamaged. */
const ready = (item: Row) => item.installed.some(found => found.version === item.version && found.state === 'Verified')
/** What "Install all" still has to do. */
const wanted = (rows: Row[]) => rows.filter(item => item.recommended && !(ready(item) && item.selected === item.version))

function bar(label: string, share: number | null): string {
  return `<div class="progress-track${share === null ? ' indeterminate' : ''}" role="progressbar" aria-label="${label}"${
    share === null ? '' : ` aria-valuemin="0" aria-valuemax="100" aria-valuenow="${share}"`}>
    <div class="progress-fill"${share === null ? '' : ` style="width:${share}%"`}></div></div>`
}

/** The share of the running download, and what to say about it. */
function current(id: string): [number | null, string] {
  if (progress?.id !== id || !progress.total) return [null, 'Connecting…']
  if (progress.bytes >= progress.total) return [null, 'Checking and installing…']
  const share = Math.floor(progress.bytes * 100 / progress.total)
  return [share, `${share}% of ${megabytes(progress.total)}`]
}

/** The top of the page: the one button, or its progress. */
function installAll(): string {
  if (batch) {
    const [share, said] = current(batch.item.id)
    const got = progress?.id === batch.item.id ? Math.min(progress.bytes, batch.item.size) : 0
    const overall = batch.total ? Math.min(100, Math.floor((batch.done + got) * 100 / batch.total)) : null
    return `<div class="runtime-batch" data-order-batch>
      <p class="runtime-detail" role="status">Installing ${batch.index} of ${batch.count}: ${escape(batch.item.name)}</p>
      ${bar('Overall progress', overall)}
      <p class="runtime-detail">Overall: ${overall ?? 0}% of ${megabytes(batch.total)}</p>
      ${bar('Current download', share)}
      <p class="runtime-detail">This download: ${said}</p>
      <div>${button('cancel', '', 'Cancel')}</div></div>`
  }
  const all = view?.rows.filter(item => item.recommended) ?? []
  if (!all.length) return ''
  const left = wanted(all)
  const bytes = left.filter(item => !ready(item)).reduce((sum, item) => sum + item.size, 0)
  const said = !left.length ? 'Everything recommended for this PC is installed and in use.'
    : `${bytes ? `Downloads about ${megabytes(bytes)} and puts` : 'Puts'} into use: ${left.map(item => item.name).join(', ')}.`
  return `<div class="runtime-batch">
    <div>${button('install-all', '', 'Install all recommended for my hardware', '', !left.length)}</div>
    <p class="runtime-detail">${escape(said)}</p></div>`
}

function button(action: string, id: string, label: string, version = '', off = false): string {
  // Cancel is the one press that must work while something runs.
  return `<button type="button" class="btn sm" data-order-runtime="${action}" data-id="${escape(id)}" data-version="${escape(version)}"${
    off || busy && action !== 'cancel' ? ' disabled' : ''}>${escape(label)}</button>`
}

function row(item: Row): string {
  const pinned = item.installed.find(found => found.version === item.version)
  const damaged = pinned && pinned.state !== 'Verified'
  const running = busy === `download ${item.id}` || batch?.item.id === item.id
  const status = running ? 'Downloading' : item.selected ? 'In use' : damaged ? 'Needs repair'
    : item.included ? 'Included with the game' : !item.installed.length ? 'Not installed' : item.usable ? 'Installed, not used' : 'Installed'
  const actions: string[] = []
  // Each installed version's own presses; the number only where there is more than one to tell apart.
  for (const found of item.installed) {
    const which = item.installed.length > 1 ? ` ${found.version}` : ''
    actions.push(button('verify', item.id, `Verify${which}`, found.version))
    if (found.version !== item.selected) actions.push(button('remove', item.id, `Remove${which}`, found.version))
  }
  if (running) actions.push(button('cancel', item.id, 'Cancel'))
  // Installed but not in use: the same Download puts it into use, without fetching it again.
  if (ready(item) && item.usable && !item.unsupported && item.selected !== item.version) {
    actions.push(button('download', item.id, item.downloadable ? 'Download' : 'Activate'))
  }
  if (!pinned || damaged) {
    const word = damaged ? 'Repair' : item.installed.length ? 'Update' : 'Download'
    // Without a link the press is greyed and says so; what the game ships needs no file of yours.
    actions.push(button('download', item.id, word, '', !item.downloadable))
    if (!item.downloadable) actions.push('<span class="runtime-detail">Download link not set yet</span>')
    if (item.downloadable || !item.included) {
      actions.push(button('import', item.id, item.downloadable ? 'Import files…' : damaged ? 'Repair from your file…' : 'Import your file…'))
    }
  }
  if (item.selected) actions.push(button('stop', item.id, 'Stop using'))
  if (item.mode) {
    actions.push(`<select data-order-runtime-mode data-id="${escape(item.id)}" title="Makes DLSS presets M/L cheaper"
      aria-label="Makes DLSS presets M/L cheaper"${busy ? ' disabled' : ''}>${MODES.map(([value, label]) =>
        `<option value="${value}"${value === item.mode ? ' selected' : ''}>${label}</option>`).join('')}</select>`)
  }
  if (item.rollback !== null) {
    actions.push(button('rollback', item.id, `Roll back to ${item.rollback || "the release's own files"}`))
  }
  if (item.releaseInfo) actions.push(button('info', item.id, 'View release information'))
  const [share, said] = current(item.id)
  const note = message && about === item.id
    ? `<p class="runtime-detail${alarm ? ' runtime-alarm' : ''}" role="${alarm ? 'alert' : 'status'}">${escape(message)}</p>` : ''
  return `<article class="runtime-row" data-order-runtime-row="${escape(item.id)}"${item.unsupported ? ' data-unsupported' : ''}>
    <div class="runtime-info">
      <div class="runtime-title-line"><h3 class="runtime-title">${escape(item.name)}</h3></div>
      <p class="runtime-detail">${escape(item.line)}</p>
      ${running ? `${bar('Download progress', share)}
        <p class="runtime-detail">${said}</p>` : ''}
      ${note}
    </div>
    <div class="runtime-actions" role="group" aria-label="${escape(item.name)}">
      <span class="component-status" data-status="${item.selected || item.included ? 'Verified' : ''}">${status}</span>
      ${actions.join('')}
    </div>
  </article>`
}

function render(): string {
  const installed = view?.rows.some(item => item.installed.length)
  return `<div id="runtime-section" class="runtimes-stack" data-order>
    <div class="card-head"><h2 class="card-title">Runtimes</h2>
      ${installed ? button('verify-all', '', 'Verify all') : ''}</div>
    <p class="runtime-detail">DLSS and frame generation come with the game. Other features need their library
      downloaded here. Download fetches a runtime, checks it and puts it into use. Your own files are
      never replaced, moved or deleted. Play never uses the network.</p>
    ${installAll()}
    ${message && !view?.rows.some(item => item.id === about) ? `<p class="runtime-detail${alarm ? ' runtime-alarm' : ''}" role="${alarm ? 'alert' : 'status'}">${escape(message)}</p>` : ''}
    ${GROUPS.map(([group, title]) => {
      // A library the game does not take is not listed, unless it was installed and can be removed.
      const rows = view?.rows.filter(item => item.group === group && (item.usable || item.installed.length)) ?? []
      return rows.length ? `<section aria-label="${title}"><div class="card-head"><h2 class="card-title">${title}</h2></div>
        ${rows.map(row).join('')}</section>` : ''
    }).join('')}
    ${view ? `<div class="runtimes-dir"><bdi dir="ltr" class="runtimes-dir-text" title="${escape(view.root)}">${escape(view.root)}</bdi>
      ${button('open', '', 'Open runtime folder')}</div>` : '<p class="runtime-detail">Reading…</p>'}
  </div>`
}

function redraw(): void {
  if (state.tab === 'System') views.renderPane()
}

async function load(next = release): Promise<void> {
  release = next
  if (!release) return
  try {
    view = await invoke<View>('order_runtimes', { release })
  } catch (error) {
    message = String(error)
  }
  redraw()
}

async function run(action: string, id: string, version: string): Promise<void> {
  view = await invoke<View>('order_runtime', { release, action, id, version: version || null, files: null })
}

async function listenProgress(): Promise<void> {
  if (listening) return
  listening = true
  await listen<Progress>('order-runtime-progress', ({ payload }) => {
    progress = payload
    redraw()
  })
}

/** An unsigned runtime comes in, or into use, only after this answer; so does one that takes something away. */
function agreed(item: Row): boolean {
  if (item.consent && !window.confirm(`${item.name} is not signed.\n\n${item.warning}\n\nContinue?`)) return false
  return !item.displaces || window.confirm(`${item.displaces}\n\nContinue?`)
}

/** Every recommended runtime, one after the other. A failure is named; the others still go on. */
async function install(): Promise<void> {
  const list = wanted(view?.rows ?? [])
  if (!list.length) return
  busy = 'install-all'
  about = ''
  message = ''
  alarm = false
  cancelled = false
  const done: string[] = []
  const failed: string[] = []
  const skipped: string[] = []
  const total = list.filter(item => !ready(item)).reduce((sum, item) => sum + item.size, 0)
  let bytes = 0
  try {
    await listenProgress()
    for (const [at, item] of list.entries()) {
      if (cancelled) break
      if (!agreed(item)) {
        skipped.push(item.name)
        continue
      }
      progress = null
      batch = { item, index: at + 1, count: list.length, done: bytes, total }
      redraw()
      try {
        view = await invoke<View>('order_runtime',
          { release, action: 'download', id: item.id, version: null, files: null, confirmed: item.consent })
        const now = view.rows.find(row => row.id === item.id)
        if (now?.selected === now?.version) done.push(item.name)
        else failed.push(`${item.name}: installed, but not put into use`)
      } catch (error) {
        if (!cancelled) failed.push(`${item.name}: ${String(error)}`)
      }
      if (!ready(item)) bytes += item.size
    }
  } catch (error) {
    failed.push(String(error))
  }
  const left = list.length - done.length - failed.length - skipped.length
  alarm = done.length !== list.length
  message = !alarm ? `Installed and in use from the next start: ${done.join(', ')}.` : [
    cancelled ? 'Cancelled.' : 'Not everything was installed.',
    failed.length ? `Failed: ${failed.join('; ')}.` : '',
    skipped.length ? `Not confirmed: ${skipped.join(', ')}.` : '',
    left ? `${left} not finished; press the button again to go on.` : '',
    done.length ? `Installed and in use: ${done.join(', ')}.` : ''
  ].filter(Boolean).join(' ')
  busy = ''
  batch = null
  progress = null
  // The settings' rules and the hardware list follow the choice.
  window.dispatchEvent(new CustomEvent('order-profile'))
  await load()
}

async function act(action: string, id: string, version: string): Promise<void> {
  if (action === 'cancel') {
    cancelled = true
    return void invoke('order_runtime_cancel')
  }
  if (busy || !release) return
  if (action === 'install-all') return install()
  about = id
  const item = view?.rows.find(row => row.id === id)
  const name = item?.name ?? ''
  if (action === 'remove' && !window.confirm(`Remove ${name} ${version} from the launcher's folder?`)) return
  const brings = action === 'download' || action === 'import'
  if (brings && item && !agreed(item)) return
  const confirmed = brings && !!item?.consent
  let files: string[] | null = null
  if (action === 'import') {
    const extensions = item?.archive ? ['dll', 'zip', 'txt'] : ['dll']
    const picked = await pickFile({ multiple: true, filters: [{ name: 'Runtime files', extensions }] })
    if (!picked) return
    files = Array.isArray(picked) ? picked : [picked]
  }
  busy = `${action} ${id}`
  message = ''
  alarm = false
  progress = null
  redraw()
  try {
    if (action === 'download') await listenProgress()
    if (action === 'verify-all') {
      let checked = 0
      for (const item of view!.rows) for (const found of item.installed) {
        await run('verify', item.id, found.version)
        checked++
      }
      message = `${checked} installed version(s) verified: the pinned hashes and publisher signatures match.`
    } else {
      view = await invoke<View>('order_runtime', { release, action, id, version: version || null, files, confirmed })
      const installed = !item?.usable ? `${name} is installed and verified. It is not used by this release yet.`
        : item.unsupported ? `${name} is installed and verified. This PC cannot use it.`
          : `${name} is installed, verified and in use from the next start.`
      message = {
        download: installed,
        import: installed,
        verify: `${name} ${version}: ${item?.consent ? 'the pinned hashes match' : 'hash and signature match'}.`,
        stop: `${name}: the release's own files are used from the next start.`,
        rollback: `${name}: rolled back, from the next start.`,
        mode: `${name}: ${version} is used from the next start.`,
        remove: `${name} ${version} was removed.`
      }[action] ?? ''
    }
    // The settings' rules and the hardware list follow the choice.
    if (['download', 'import', 'stop', 'rollback', 'remove'].includes(action)) window.dispatchEvent(new CustomEvent('order-profile'))
  } catch (error) {
    message = String(error)
    alarm = true
  }
  busy = ''
  progress = null
  redraw()
  // A download can be here although it was not put into use.
  if (alarm && brings) await load()
}

globalThis.window?.addEventListener?.('click', event => {
  // The button under a setting: the page changes as for any tab link, then shows the library's row.
  const goto = (event.target as Element).closest?.<HTMLElement>('[data-runtime-goto]')?.dataset?.runtimeGoto
  if (goto) return void setTimeout(() =>
    document.querySelector(`[data-order-runtime-row="${goto}"]`)?.scrollIntoView({ block: 'center' }), 100)
  const target = (event.target as Element).closest?.<HTMLElement>('[data-order-runtime]')
  if (!target) return
  event.stopImmediatePropagation()
  void act(target.dataset.orderRuntime!, target.dataset.id!, target.dataset.version!)
}, true)

globalThis.window?.addEventListener?.('change', event => {
  const target = (event.target as Element).closest?.<HTMLSelectElement>('[data-order-runtime-mode]')
  if (!target) return
  event.stopImmediatePropagation()
  void act('mode', target.dataset.id!, target.value)
}, true)

const theOrder = { render, load }

// The System page reaches this the way the other screens reach The Order's: only there in The Order.
declare global {
  var theOrderRuntimes: typeof theOrder | undefined
}
globalThis.theOrderRuntimes = theOrder
