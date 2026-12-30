import { closeDropdown, dropdownTarget, syncDropdowns } from './dropdown'
import { actionbar, updateActionbar } from './actionbar'
import { icons } from './controls'
import { renderNotice, setNotice, updateSyncPill } from './feedback'
import { setLanguage, t } from './i18n'
import { logsPage, renderLogActions, runLogAction } from './pages/logs'
import {
  drawSettingsTabContent,
  flushPendingWrites,
  refreshSettingsViewPreservingFocus,
  syncSettingsRows,
  settingsPage,
  toggleVramDetails,
} from './pages/settings'
import { systemPage } from './pages/system'
import { refreshSettings, saveConfig } from './persistence'
import {
  el,
  replaceContent,
  tx,
} from './render'
import { profileEditBlocked, refreshProfileControls, runProfileAction } from './profiles'
import { state } from './state'
import { type Tab } from './types'
import { esc } from './ui'
import { connectViews, type Page } from './views'
import { invoke, isTauri } from '@tauri-apps/api/core'
import { getCurrentWindow } from '@tauri-apps/api/window'

const pages: Record<Tab, { label: string; icon: string; page: Page }> = {
  Settings: { label: 'Settings', icon: icons.settings, page: settingsPage },
  System: { label: 'System', icon: icons.setup, page: systemPage },
  Logs: { label: 'Logs', icon: icons.console, page: logsPage },
}

const app = document.querySelector<HTMLDivElement>('#app')!
let splashStartedAt: number | null = null
let splashDismissRequested = false
let splashDismissed = false

function dismissSplashNow(): void {
  if (splashDismissed) return
  splashDismissed = true
  const splash = el('boot-splash')
  if (!splash) return
  if (window.matchMedia?.('(prefers-reduced-motion: reduce)').matches) {
    splash.remove()
    return
  }
  splash.classList.add('is-leaving')
  const cleanup = () => splash.remove()
  splash.addEventListener('transitionend', cleanup, { once: true })
  window.setTimeout(cleanup, 240)
}

function scheduleSplashDismiss(): void {
  if (!splashDismissRequested || splashDismissed) return
  if (window.matchMedia?.('(prefers-reduced-motion: reduce)').matches) {
    dismissSplashNow()
    return
  }
  if (splashStartedAt === null) return
  // Dissolve as soon as the splash animation completes (no extra hold).
  const remaining = Math.max(0, 900 - (performance.now() - splashStartedAt))
  window.setTimeout(dismissSplashNow, remaining)
}

function startBootSplash(): void {
  const splash = el('boot-splash')
  if (!splash || splashDismissed || splashStartedAt !== null) return
  if (window.matchMedia?.('(prefers-reduced-motion: reduce)').matches) {
    splashStartedAt = performance.now()
    scheduleSplashDismiss()
    return
  }
  const begin = () => {
    if (splashDismissed || splashStartedAt !== null) return
    splash.classList.add('is-playing')
    splashStartedAt = performance.now()
    scheduleSplashDismiss()
  }
  const kick = () => requestAnimationFrame(begin)
  if (document.visibilityState === 'hidden') {
    document.addEventListener('visibilitychange', () => {
      if (document.visibilityState !== 'hidden') kick()
    }, { once: true })
  } else {
    kick()
  }
}

function getPageTitleHtml(): string {
  return esc(t(state.tab))
}

function getTopbarSubtitle(): string {
  if (state.tab !== 'Settings') return ''
  return state.settingsTab === 'advanced'
    ? t('For troubleshooting and testing. The defaults are best for most players.') : ''
}

function updateChrome(): void {
  const profileSelect = el<HTMLSelectElement>('play-profile')
  const profileControls = el<HTMLFieldSetElement>('profile-controls')
  if (profileSelect) profileSelect.disabled = profileEditBlocked()
  if (profileControls) profileControls.disabled = profileEditBlocked()
  const pane = el('pane')
  if (pane) pane.inert = state.editingProfile
  for (const btn of document.querySelectorAll<HTMLButtonElement>('.nav [role="tab"][data-tab]')) {
    const selected = btn.dataset.tab === primaryTab()
    btn.setAttribute('aria-selected', String(selected))
    btn.tabIndex = selected ? 0 : -1
  }

  positionMarks()
  updateHints()
  updateActionbar()
  const titleEl = el('topbar-title')
  const metaEl = el('topbar-meta')
  if (titleEl) titleEl.innerHTML = getPageTitleHtml()
  if (metaEl) metaEl.textContent = getTopbarSubtitle()
  pages[state.tab].page.update?.()
  updateSyncPill()
  drawVersion()
}

// The version button at the bottom left, and its menu above it.
function drawVersion(): void {
  globalThis.theOrderUi?.drawVersion()
}

function positionUpdateMenu(): void {
  const menu = el('update-menu')
  const trigger = el('rail-update-btn')
  if (!menu?.matches(':popover-open') || !trigger) return
  const anchor = trigger.getBoundingClientRect()
  const { width, height } = menu.getBoundingClientRect()
  const margin = 12
  const gap = 6
  const left = document.documentElement.dir === 'rtl' ? anchor.right - width : anchor.left
  const above = anchor.top - height - gap
  const below = anchor.bottom + gap
  const top = above >= margin || anchor.top > window.innerHeight - anchor.bottom ? above : below
  menu.style.left = Math.max(margin, Math.min(left, window.innerWidth - width - margin)) + 'px'
  menu.style.top = Math.max(margin, Math.min(top, window.innerHeight - height - margin)) + 'px'
}

// A held key must not press the version menu's buttons over and over.
function guardRepeat(event: KeyboardEvent): void {
  if (event.repeat && (event.key === 'Enter' || event.key === ' ')) event.preventDefault()
}

const primary = (): Tab[] => (globalThis.theOrderUi?.pages as Tab[] | undefined)
  ?? ['Settings', 'System']
const subTabs: Partial<Record<Tab, string[]>> = {
  get System() {
    return globalThis.theOrderUi?.system ?? ['Health', 'Runtimes', 'Logs']
  },
}

function primaryTab(): Tab {
  return state.tab === 'Logs' ? 'System' : state.tab
}

function sectionTabs(): string {
  const tabs = subTabs[primaryTab()]
  if (!tabs) return ''
  return `<div class="tab-track" role="tablist" aria-label="${tx(primaryTab())}">
    <span class="ul"></span>${tabs.map(label => `<button class="tab" role="tab" aria-controls="pane"
      data-sub="${label}" tabindex="${state.subTab === label ? 0 : -1}" aria-selected="${state.subTab === label}">${
      tx(globalThis.theOrderUi?.subLabel(label) ?? label)}</button>`).join('')}
    </div>`
}

export function selectSub(label: string): void {
  if (primaryTab() === 'System') selectTab(label === 'Health' ? 'Setup' : label)
  else {
    state.subTab = label
    renderPane()
    el('canvas')?.scrollTo(0, 0)
  }
  document.querySelector<HTMLElement>('[data-sub][aria-selected=true]')?.focus()
}

export function positionMarks(): void {
  for (const mark of document.querySelectorAll<HTMLElement>('.slab, .ul')) {
    const selected = mark.parentElement?.querySelector<HTMLElement>('[aria-selected=true]')
    mark.style.setProperty('--x', (selected ? selected.offsetLeft : 0) + 'px')
    mark.style.setProperty('--w', (selected ? selected.offsetWidth : 0) + 'px')
    // Paint the initial selection at full width. Only subsequent moves slide.
    if (selected && !mark.classList.contains('placed')) {
      mark.getBoundingClientRect()
      mark.classList.add('placed')
    }
    if (selected && mark.parentElement && mark.parentElement.scrollWidth > mark.parentElement.clientWidth) {
      selected.scrollIntoView({ block: 'nearest', inline: 'nearest' })
    }
  }
}

// Most players use the mouse. Name the shortcuts only once a key is used.
let usingKeyboard = false
let lastKey = 0

function setKeyboardHints(on: boolean): void {
  // Scrolling a row into view can move it under a resting pointer.
  if (on) lastKey = performance.now()
  else if (performance.now() - lastKey < 400) return
  if (usingKeyboard === on) return
  usingKeyboard = on
  updateHints()
}

document.addEventListener('keydown', event => {
  if (/^(Arrow\w+|Tab|[qer])$/i.test(event.key) && !event.ctrlKey && !event.altKey && !event.metaKey &&
      !(event.target as Element).closest('input:not([type=range],[type=checkbox]), textarea, [contenteditable]')) setKeyboardHints(true)
}, true)
for (const type of ['pointermove', 'pointerdown'] as const) {
  document.addEventListener(type, () => setKeyboardHints(false), { passive: true })
}

function updateHints(): void {
  const hints = el('key-hints')
  if (!hints) return
  hints.innerHTML = state.tab !== 'Settings' || !usingKeyboard ? '' : `
    <span><kbd>Q</kbd><kbd>E</kbd>${tx('Tab')}</span>
    <span><kbd>↑</kbd><kbd>↓</kbd>${tx('Select')}</span>
    <span><kbd>←</kbd><kbd>→</kbd>${tx('Change')}</span>
    <button data-row-reset><kbd>R</kbd>${tx('Default')}</button>`
}

export function navigate(event: KeyboardEvent): boolean {
  if (event.isComposing || event.altKey || state.editingProfile) return false
  if (event.ctrlKey && /^[1-4]$/.test(event.key)) {
    const destination = primary()[Number(event.key) - 1]
    if (destination) selectTab(destination, true)
  } else if (!event.ctrlKey && !event.metaKey && !event.shiftKey && /^[qe]$/i.test(event.key) &&
      !(event.target as Element).closest('input:not([type=range],[type=checkbox]), textarea, select, :is([contenteditable], :popover-open)')) {
    const items = [...document.querySelectorAll<HTMLButtonElement>('.tab-track [role=tab]')]
    if (!items.length) return false
    const index = items.findIndex(item => item.getAttribute('aria-selected') === 'true')
    items[(index + (event.key.toLowerCase() === 'q' ? -1 : 1) + items.length) % items.length].click()
  } else return false
  event.preventDefault()
  return true
}

function renderPane(): void {
  const canvas = el('canvas')
  const pane = el('pane')
  if (!canvas || !pane) return
  canvas.dataset.screen = state.tab
  canvas.dataset.sub = state.subTab
  const sub = el('section-tabs')!
  // Keep the track mounted so the underline can slide and focus survives refreshes.
  const section = primaryTab()
  if (sub.dataset.section !== section) {
    sub.innerHTML = sectionTabs()
    sub.dataset.section = section
  } else {
    for (const tab of sub.querySelectorAll<HTMLButtonElement>('[data-sub]')) {
      const active = tab.dataset.sub === state.subTab
      tab.tabIndex = active ? 0 : -1
      tab.setAttribute('aria-selected', String(active))
    }
  }
  sub.hidden = !sub.innerHTML

  canvas.classList.toggle('is-console', state.tab === 'Logs')
  pane.setAttribute('aria-labelledby', 'tab-' + primaryTab())

  const { page } = pages[state.tab]
  const html = page.render()
  if (page.restoreFocus) replaceContent(pane, html)
  else {
    closeDropdown(pane)
    pane.innerHTML = html
    syncDropdowns(pane)
  }
  page.mounted?.()

  updateChrome()
}

function normalizeTab(value: string): Tab {
  switch (value) {
    case 'Setup':
    case 'Runtimes': return 'System'
    case 'Console': return 'Logs'
    case 'Settings':
    case 'System':
    case 'Logs': return value
    default: return 'Settings'
  }
}

function selectTab(destination: string, focus = false): void {
  const next = normalizeTab(destination)
  const sub = destination === 'Runtimes' ? 'Runtimes' : destination === 'Setup' ? 'Health'
    : next === 'Logs' ? next
    : next === state.tab ? state.subTab : subTabs[next]?.[0] ?? ''
  if (state.tab !== next || sub !== state.subTab) {
    state.subTab = sub
    state.tab = next
    if (state.notice && !state.notice.error) setNotice()
    renderPane()
    const canvas = el('canvas')
    if (canvas) canvas.scrollTop = 0
    if (state.tab === 'Settings') void refreshSettings()
    if (state.tab === 'System') void globalThis.theOrderRuntimes?.load()
  }
  if (focus) el('tab-' + primaryTab())?.focus()
  if (destination === 'Runtimes' && focus) el('runtime-section')?.scrollIntoView({ block: 'start' })
  if (destination === 'Setup') {
    const canvas = el('canvas')
    if (canvas) canvas.scrollTop = 0
  }
}

let closing = false
let closeFlushFailed = false
let closeListener: Promise<() => void> | undefined
const CLOSE_FLUSH_TIMEOUT_MS = 5000

function listenForClose(): void {
  if (closeListener || !isTauri()) return
  const appWindow = getCurrentWindow()
  if (!appWindow.onCloseRequested) return
  closeListener = appWindow.onCloseRequested(async event => {
    // Keep the JS listener permanently registered so reloading (F5/Ctrl+R) or a
    // cancelled close never leaves stale listeners blocking exit. Rust's
    // finish_close command enforces the busy guards and calls destroy().
    event.preventDefault()
    await closeAfterSaving()
  })
  void closeListener.catch(error => {
    closeListener = undefined
    setNotice(error, true)
  })
}

async function closeAfterSaving(): Promise<void> {
  if (closing) return
  closing = true
  let timer: ReturnType<typeof setTimeout> | undefined
  try {
    if (!closeFlushFailed) {
      await Promise.race([
        flushPendingWrites(),
        new Promise<never>((_, reject) => {
          timer = setTimeout(
            () => reject(new Error(t('Save failed'))),
            CLOSE_FLUSH_TIMEOUT_MS,
          )
        }),
      ])
    }
    closeFlushFailed = false
    await invoke<boolean>('finish_close')
  } catch (error) {
    closeFlushFailed = true
    setNotice(error, true)
  } finally {
    if (timer !== undefined) clearTimeout(timer)
    closing = false
  }
}

async function runAction(name: string, triggerBtn?: HTMLButtonElement): Promise<void> {
  if (name.startsWith('profile-')) return runProfileAction(name)
  switch (name) {
    case 'dismiss-notice':
      setNotice()
      break
    case 'win-min':
      await getCurrentWindow().minimize()
      break
    case 'win-max':
      await getCurrentWindow().toggleMaximize()
      await syncWindowMaxState()
      break
    case 'win-close':
      await closeAfterSaving()
      break
    case 'toggle-vram':
      toggleVramDetails()
      break
    case 'graphics-preset':
      void globalThis.theOrderGraphics?.apply(triggerBtn?.dataset.profile ?? '')
      break
    case 'undo-preset':
      void globalThis.theOrderGraphics?.undo()
      break
    case 'jump-latest':
    case 'copy-logs':
    case 'clear-logs':
      await runLogAction(name, triggerBtn)
      break
  }
}

async function syncWindowMaxState(): Promise<void> {
  try {
    const maximized = await getCurrentWindow().isMaximized()
    const frame = el('app-frame')
    if (frame) frame.classList.toggle('is-maximized', maximized)
    const btn = el<HTMLButtonElement>('win-max-btn')
    if (btn) {
      btn.innerHTML = maximized ? icons.winRestore : icons.winMax
      btn.setAttribute('aria-label', maximized ? t('Restore window') : t('Maximize window'))
      btn.title = maximized ? t('Restore') : t('Maximize')
    }
  } catch {
    // Ignore when running outside Tauri window context
  }
}

let shellObserver: ResizeObserver | undefined

function fitTopBar(): void {
  const top = app.querySelector<HTMLElement>('.top')
  const nav = top?.querySelector<HTMLElement>('.nav')
  if (!top || !nav) return
  // Measure only tab boxes. The animated slab and badge can extend beyond them.
  const tabs = nav.querySelectorAll<HTMLElement>('.nv')
  const overflows = () => {
    const first = tabs[0].getBoundingClientRect()
    const last = tabs[tabs.length - 1].getBoundingClientRect()
    const span = Math.max(first.right, last.right) - Math.min(first.left, last.left)
    const padding = parseFloat(getComputedStyle(nav).paddingInlineStart)
    return span + 2 * padding > nav.getBoundingClientRect().width + 0.5
  }
  top.classList.remove('compact-nav', 'icon-brand')
  if (!overflows()) return
  top.classList.add('compact-nav')
  if (overflows()) top.classList.add('icon-brand')
}

function fitShell(): void {
  fitTopBar()
  positionMarks()
  positionUpdateMenu()
}

function mountShell(): void {
  state.tab = normalizeTab(state.tab)
  listenForClose()
  window.addEventListener('resize', fitShell)
  void document.fonts.ready.then(fitShell)
  closeDropdown(app)
  app.innerHTML = `
    <div class="app-frame" id="app-frame">
      <div class="titlebar" data-tauri-drag-region>
        <div class="win-controls" role="group" aria-label="${tx('Window controls')}">
          <button type="button" class="win-btn" data-action="win-min" title="${tx('Minimize')}" aria-label="${tx('Minimize window')}">${icons.winMin}</button>
          <button type="button" class="win-btn" id="win-max-btn" data-action="win-max" title="${tx('Maximize')}" aria-label="${tx('Maximize window')}">${icons.winMax}</button>
          <button type="button" class="win-btn close" data-action="win-close" title="${tx('Close')}" aria-label="${tx('Close window')}">${icons.winClose}</button>
        </div>
      </div>

      <header class="top" data-tauri-drag-region>
        <div class="brand" data-tauri-drag-region role="img" aria-label="The Order: 1886"></div>
        <nav class="nav" role="tablist" aria-label="${tx('Primary views')}">
          <span class="slab"></span>
          ${primary().map(id => `<button class="nv" id="tab-${id}" role="tab" data-tab="${id}" aria-controls="pane"
            aria-selected="${id === primaryTab()}">${tx(id)}</button>`).join('')}
        </nav>
        <div class="grow" data-tauri-drag-region></div>
      </header>
      <div id="section-tabs" class="tabs" hidden></div>
      <main class="canvas" id="canvas">
        <div class="canvas-inner">
          <div class="notice" id="notice" role="status" hidden></div>
          ${renderLogActions()}
          <div id="pane" role="tabpanel"></div>
        </div>
      </main>

      ${actionbar()}
    </div>`

  const menu = el('update-menu')!
  menu.addEventListener('beforetoggle', drawVersion)
  menu.addEventListener('toggle', positionUpdateMenu)
  el('canvas')!.addEventListener('scroll', positionUpdateMenu)
  shellObserver?.disconnect()
  shellObserver = new ResizeObserver(entries => {
    if (entries.some(entry => entry.target !== menu)) fitShell()
    else positionUpdateMenu()
  })
  shellObserver.observe(app.querySelector('.top')!)
  shellObserver.observe(menu)
  fitShell()
  for (const menu of app.querySelectorAll<HTMLElement>('.action-menu')) {
    menu.onclick = event => {
      const button = (event.target as Element).closest('button')
      if (button && button.id !== 'menu-check') {
        menu.hidePopover()
        el('rail-update-btn')?.focus({ preventScroll: true })
      }
    }
  }
  app.onkeydown = event => {
    if ((event.target as Element).closest('#update-menu, #rail-update-btn')) guardRepeat(event)
  }
}

function playBrandIntro(): void {
  splashDismissRequested = true
  startBootSplash()
  scheduleSplashDismiss()
}

async function changeLanguage(value: string): Promise<void> {
  const scroll = el('canvas')?.scrollTop ?? 0
  const preference = await setLanguage(value, state.boot.systemLanguage)
  if (!preference) return
  state.config.language = preference
  state.saveFlashText = ''
  if (state.notice && !state.notice.error) state.notice = undefined
  mountShell()
  renderPane()
  renderNotice()
  void syncWindowMaxState()
  const canvas = el('canvas')
  if (canvas) canvas.scrollTop = scroll
  dropdownTarget(el('launcher-language'))?.focus({ preventScroll: true })
  void saveConfig().catch(() => { /* saveConfig already reports errors. */ })
}

connectViews({
  renderPane,
  refreshProfileControls,
  updateChrome,
  drawSettingsTabContent,
  syncSettingsRows,
  refreshSettingsViewPreservingFocus,
})

export {
  app,
  changeLanguage,
  getTopbarSubtitle,
  mountShell,
  playBrandIntro,
  renderPane,
  runAction,
  selectTab,
  startBootSplash,
  syncWindowMaxState,
  updateChrome,
}
