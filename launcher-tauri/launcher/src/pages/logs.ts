import type { DiagnosticLogLine } from '../api/diagnostics'
import { flashCopied } from '../feedback'
import { t } from '../i18n'
import { el, tx } from '../render'
import { state } from '../state'
import { icons } from '../controls'
import { esc, renderChoices, renderSwitch } from '../ui'
import { type Page } from '../views'
import { LogBuffer, logSearch, matchesLog, type StoredLogLine } from './log-buffer'

const filters = [
  { value: 'all', label: 'All' },
  { value: 'game', label: 'Game' },
  { value: 'shaders', label: 'Shaders' },
  { value: 'launcher', label: 'Launcher' },
  { value: 'problems', label: 'Problems' },
] as const

let logBuffer = new LogBuffer()
let nextToRender = 0
let pendingFrame: number | undefined

function renderLogActions(): string {
  return `<div class="console-actions log-header-actions">
    <button type="button" class="btn sm" data-action="open-logs">${icons.folder}<span>${tx('Open Logs Folder')}</span></button>
  </div>`
}

function renderLogs(): string {
  return `
    <div class="console-shell">
      <div class="console-toolbar">
        ${renderChoices('log-filter', 'logs', 'Log filter', state.logFilter,
          filters.map(option => ({ ...option, count: logBuffer.counts[option.value] })))}
        <label class="search-wrap">
          <span class="search-icon">${icons.search}</span>
          <input class="input" type="search" id="log-search" value="${esc(state.logSearch)}"
            placeholder="${tx('Filter lines…')}" aria-label="${tx('Filter log lines')}" autocomplete="off" spellcheck="false">
        </label>
      </div>
      <div class="console-surface">
        <div class="console-output" id="log-console" role="log" aria-label="${tx('Process output')}" tabindex="0">
          <div class="console-empty" id="log-empty" hidden></div>
          <div id="log-rows"></div>
        </div>
        <button type="button" class="btn sm primary jump-latest" id="jump-latest" data-action="jump-latest" hidden>${tx('Jump to latest')}</button>
      </div>
      <div class="console-actions log-footer">
        <label class="console-autoscroll">
          ${tx('Auto-scroll')}
          ${renderSwitch('autoscroll', 'logs', 'Auto-scroll', state.autoScroll)}
        </label>
        <button type="button" class="btn sm" id="copy-logs-btn" data-action="copy-logs">${icons.copy}<span>${tx('Copy')}</span></button>
        <button type="button" class="btn sm" id="clear-logs-btn" data-action="clear-logs">${tx('Clear')}</button>
      </div>
    </div>`
}

function formatPlainLog(line: StoredLogLine): string {
  return `[${line.timestamp}] [${line.source}] ${line.text}\n`
}

function createLogRowElement(line: StoredLogLine, highlights?: RegExp): HTMLDivElement {
  const row = document.createElement('div')
  row.className = 'log-row'
  row.dataset.index = String(line.index)
  row.dataset.level = line.level

  const time = document.createElement('span')
  time.className = 'log-time'
  time.textContent = line.timestamp

  const src = document.createElement('span')
  src.className = 'log-src'
  src.textContent = line.category
  src.title = line.source
  if (line.level === 'warn' || line.level === 'error') {
    const warning = line.level === 'warn'
    const marker = document.createElement('span')
    marker.className = 'log-severity'
    marker.title = warning ? t('Warning') : t('Error')
    marker.setAttribute('role', 'img')
    marker.setAttribute('aria-label', marker.title)
    marker.innerHTML = `<svg viewBox="0 0 16 16" fill="none" stroke="currentColor" stroke-width="1.5" stroke-linejoin="round" stroke-linecap="round" aria-hidden="true">
      ${warning ? '<path d="M8 1.5 15 14H1Z M8 6v3 M8 11.5v.1"/>' : '<circle cx="8" cy="8" r="6.5"/><path d="m5.5 5.5 5 5m0-5-5 5"/>'}
    </svg>`
    src.append(marker)
  }

  const msg = document.createElement('span')
  msg.className = 'log-msg'
  let start = 0
  if (highlights) {
    for (const match of line.text.matchAll(highlights)) {
      const mark = document.createElement('mark')
      mark.textContent = match[0]
      msg.append(line.text.slice(start, match.index), mark)
      start = match.index + match[0].length
    }
    msg.append(line.text.slice(start))
  } else {
    msg.textContent = line.text
  }
  row.append(time, src, msg)
  return row
}

function appendLogs(batch: DiagnosticLogLine[], timestamp: string): void {
  logBuffer.append(batch, timestamp)
  // Normalize complete CSI controls once on ingestion so search, highlighting
  // and copy share identical text even for older hosts.
  const lines = logBuffer.lines
  for (let i = Math.max(0, lines.length - batch.length); i < lines.length; i++) {
    const line = lines[i]
    if (/[\x1b\x9b]/.test(line.text)) {
      const suffix = line.text.endsWith(' [truncated]') ? ' [truncated]' : ''
      const body = line.text.slice(0, line.text.length - suffix.length)
      line.text = body.replace(/(?:\x1b\[|\x9b)[0-?]*[ -/]*[@-~]/g, '') + suffix
    }
  }
  if (state.tab !== 'Logs' || pendingFrame !== undefined) return
  pendingFrame = requestAnimationFrame(() => {
    pendingFrame = undefined
    if (state.tab === 'Logs') paintLogs(false)
  })
}

function refreshLogs(): void {
  paintLogs(true)
}

function paintLogs(reset: boolean): void {
  const output = el('log-console')
  const rows = el('log-rows')
  const placeholder = el('log-empty')
  if (!output || !rows || !placeholder) return
  const { lines, counts, nextIndex } = logBuffer
  const firstIndex = nextIndex - lines.length
  if (reset) {
    rows.replaceChildren()
    nextToRender = firstIndex
  }
  for (const { value } of filters) {
    const count = el('log-count-' + value)
    if (count) count.textContent = String(counts[value])
  }

  // The oldest visible line need not be the oldest line in the buffer.
  while (rows.firstElementChild && Number(rows.firstElementChild.getAttribute('data-index')) < firstIndex) {
    rows.firstElementChild.remove()
  }
  const search = logSearch(state.logSearch)
  const highlights = search && new RegExp(search, 'giu')
  const fragment = document.createDocumentFragment()
  for (let i = Math.max(0, nextToRender - firstIndex); i < lines.length; i++) {
    const line = lines[i]
    if (matchesLog(line, state.logFilter, search)) fragment.append(createLogRowElement(line, highlights))
  }
  nextToRender = nextIndex
  rows.append(fragment)
  const empty = !rows.childElementCount
  placeholder.hidden = !empty
  if (empty) {
    const message = lines.length ? t('No lines match.') : t('No logs yet. Start the game or prepare shaders.')
    if (placeholder.textContent !== message) placeholder.textContent = message
  }
  const copy = el<HTMLButtonElement>('copy-logs-btn')
  if (copy) copy.disabled = empty
  const clear = el<HTMLButtonElement>('clear-logs-btn')
  if (clear) clear.disabled = !lines.length
  if (state.autoScroll) output.scrollTop = output.scrollHeight
  updateJumpButton(output)
}

function atBottom(output: HTMLElement): boolean {
  return output.scrollHeight - output.scrollTop - output.clientHeight <= 2
}

function updateJumpButton(output: HTMLElement): void {
  const jump = el('jump-latest')
  if (jump) jump.hidden = state.autoScroll || atBottom(output)
}

function setAutoScroll(enabled: boolean): void {
  state.autoScroll = enabled
  const toggle = el<HTMLInputElement>('autoscroll-logs')
  if (toggle) toggle.checked = enabled
  const output = el('log-console')
  if (!output) return
  if (enabled) output.scrollTop = output.scrollHeight
  updateJumpButton(output)
}

function mountLogs(): void {
  refreshLogs()
  const input = el<HTMLInputElement>('log-search')
  input?.addEventListener('input', () => {
    state.logSearch = input.value
    refreshLogs()
  })
  const output = el('log-console')
  output?.addEventListener('scroll', () => {
    const follow = atBottom(output)
    if (follow !== state.autoScroll) setAutoScroll(follow)
  })
}

const logsPage: Page = {
  render: renderLogs, mounted: mountLogs,
}

async function runLogAction(name: string, triggerBtn?: HTMLButtonElement): Promise<void> {
  switch (name) {
    case 'jump-latest':
      setAutoScroll(true)
      el('log-console')?.focus()
      break
    case 'copy-logs': {
      const search = logSearch(state.logSearch)
      const visible = logBuffer.lines.filter(line => matchesLog(line, state.logFilter, search))
      if (!visible.length) break
      await navigator.clipboard.writeText(visible.map(formatPlainLog).join(''))
      if (triggerBtn) flashCopied(triggerBtn, 1400)
      break
    }
    case 'clear-logs':
      logBuffer = new LogBuffer()
      refreshLogs()
      break
  }
}

export {
  appendLogs,
  logsPage,
  refreshLogs,
  renderLogActions,
  runLogAction,
  setAutoScroll,
}
