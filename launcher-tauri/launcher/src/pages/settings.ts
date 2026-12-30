import { prepareRow, rowShortcut, showRow, syncPicker } from './settings/selector'
import { settingsSections } from './settings/sections'
import { profileLabel, renderProfileControls } from '../profiles'
import { icons, launchFields, settingsTabs } from '../controls'
import { renderMeters } from '../vram-fit'
import { updateSyncPill } from '../feedback'
import { t } from '../i18n'
import { saveConfig, saveGameSetting } from '../persistence'
import {
  el, focusPath, formatChoiceLabel, formatSliderReadout, isLaunchModified, isGameSettingModified,
  replaceContent, settingValue, tx,
} from '../render'
import { state } from '../state'
import type { LaunchOptions, SettingsTab } from '../types'
import { esc } from '../ui'
import { type Page, views } from '../views'
import { drawGraphicsTop, showPreset } from './settings/graphics-top'
import { renderSection } from './settings/rows'
import './settings/settings.css'

export { flushPendingWrites } from '../flush'

function syncSliderInPlace(key: string): void {
  const current = settingValue(key)
  const slider = document.querySelector<HTMLInputElement>(`input[data-slider="${CSS.escape(key)}"]`)
  if (!slider) return
  // Keep pointer capture during input. On commit rebuild dependent controls and
  // filters, restoring the range by its stable ID through replaceContent.
  slider.onchange = refreshSettingsViewPreservingFocus
  const sl = formatSliderReadout(current)
  slider.value = String(sl.index)
  slider.setAttribute('aria-valuetext', sl.text)
  slider.style.setProperty('--fill', `${sl.pct}%`)
  slider.classList.toggle('is-default', sl.isDefault)
  const readout = el('slider-readout-' + key)
  if (readout) {
    readout.textContent = sl.text
    readout.classList.toggle('is-default', sl.isDefault)
  }
  syncSettingsRows()
  const row = slider.closest<HTMLElement>('.setting-row.focused')
  if (row) showRow(row)
}

function refreshSettingsViewPreservingFocus(): void {
  if (state.tab !== 'Settings') return
  drawSettingsTabContent()
}

function setLaunchOptionValue(key: keyof LaunchOptions, value: string | boolean): void {
  Object.assign(state.config.launch, { [key]: value })
  // The game reads the built-in switch from settings.ini; keep it in step so its sliders follow.
  if (key === 'dlss5') saveGameSetting('neural_rendering', value === 'builtin' ? 'on' : 'off')
  const field = launchFields.find(f => f.key === key)
  const label = key === 'resolution' ? t('Resolution') : t(field?.label ?? key)
  const choice = field?.choices?.find(([id]) => id === String(value))
  const valStr = choice ? t(choice[1])
    : typeof value === 'boolean' ? (value ? t('On') : t('Off'))
    : formatChoiceLabel(value)
  void saveConfig(`${label}: ${valStr}`).catch(() => undefined)
  refreshSettingsViewPreservingFocus()
}

function handleLaunchInput(target: HTMLInputElement | HTMLSelectElement, key: keyof LaunchOptions): void {
  if (!target.reportValidity()) return
  setLaunchOptionValue(key, target instanceof HTMLInputElement && target.type === 'checkbox' ? target.checked : target.value)
}

function renderSettings(): string {
  return `<div class="settings-shell">
    <div class="tabs">
      <div class="tab-track" role="tablist" aria-label="${tx('Settings categories')}">
        <span class="ul"></span>
        ${settingsTabs.map(({ id, label }) => `<button type="button" role="tab" class="tab" id="category-${id}"
          aria-controls="settings-content" data-settings-tab="${id}">${tx(label)}</button>`).join('')}
      </div>
      <div class="grow"></div>
      <button class="pf" popovertarget="settings-profile-bar" aria-label="${tx('Manage profiles')}" title="${tx('Settings profile')}">
        <bdi id="profile-caption">${esc(profileLabel(state.config.activeProfile))}</bdi>${icons.chevron}
      </button>
      <div popover id="settings-profile-bar">${renderProfileControls()}</div>
    </div>
    <div class="settings-scroll" id="settings-scroll">
    <div id="topbar-meta" class="settings-note"></div>
    <div id="graphics-top" hidden></div>
    <div class="settings-layout">
      <div class="settings-content" id="settings-content"></div>
      <aside class="inspector">
        <div id="vram-card" hidden></div>
        <div id="row-info"></div>
        <span id="row-announcement" class="spoken-value" aria-live="polite" aria-atomic="true"></span>
        <p id="next-launch" hidden>${tx('Applies on next launch')}</p>
        <div class="settings-tools">
          <span class="sync-pill" id="settings-sync-pill" role="status"></span>
        </div>
      </aside>
    </div>
    </div>
  </div>`
}

/** Mark the chosen tab and the changed rows. */
export function syncSettingsRows(): void {
  if (!el('settings-content')) return
  for (const { id } of settingsSections()) {
    const btn = el('category-' + id)
    if (!btn) continue
    const active = id === state.settingsTab
    btn.tabIndex = active ? 0 : -1
    btn.setAttribute('aria-selected', String(active))
  }
  for (const row of document.querySelectorAll<HTMLElement>('#settings-content [data-row-key]')) {
    // The Order's own rows mark themselves.
    const key = row.dataset.rowKey!
    if (!key.startsWith('order:')) row.classList.toggle('is-modified', isRowModified(key))
    syncPicker(row)
  }
  const rowReset = el('row-reset')
  if (rowReset) rowReset.hidden = !document.querySelector('#settings-content .setting-row.focused.is-modified')
}

function isRowModified(key: string): boolean {
  const def = state.definitions.get(key)
  if (def && !def.launchOnly) return isGameSettingModified(key)
  return (def !== undefined || Object.hasOwn(state.boot.defaultLaunch, key)) && isLaunchModified(key as keyof LaunchOptions)
}

let vramOpen = false

function drawVramCard(): void {
  const host = el('vram-card')
  if (!host) return
  const html = renderMeters(vramOpen)
  host.hidden = !html
  replaceContent(host, html)
  host.closest('.inspector')?.classList.toggle('vram-open', !!html && vramOpen)
}

export function toggleVramDetails(): void {
  vramOpen = !vramOpen
  drawVramCard()
}

/** Open the setting behind a VRAM contributor, even from another tab. */
export function revealSetting(key: string): void {
  if (!el('row-' + key)) {
    const section = settingsSections().find(item => item.keys.includes(key))
    if (!section) return
    state.settingsTab = section.id
    drawSettingsTabContent()
  }
  const row = el('row-' + key)
  if (!row) return
  showRow(row)
  row.scrollIntoView({ block: 'center' })
  row.focus({ preventScroll: true })
}

function decorateRow(row: HTMLElement, key: string): void {
  const revert = row.querySelector<HTMLButtonElement>('.revert-btn')
  // A locked model is still the saved fallback, including for the R shortcut.
  // A disabled dependency can still have an explicit preference to clear.
  if (revert && key !== 'dlssPreset' && (key !== 'frame_generator' || !state.hardwarePending)) revert.disabled = false
}

function focusRow(event: Event): void {
  const target = event.target as Element
  const use = target.closest<HTMLElement>('[data-use]')?.dataset.use
  for (const part of document.querySelectorAll<HTMLElement>('.fit-track [data-segment]')) {
    part.classList.toggle('hot', part.dataset.segment === use)
  }
  const look = target.closest<HTMLElement>('.look')?.dataset.profile
  if (look && el('row-info')?.dataset.preset !== look) showPreset(look)
  const row = target.closest<HTMLElement>('.setting-row')
  if (row && !row.classList.contains('focused')) showRow(row)
}

function replaceSettingsRows(host: HTMLElement, fragment: DocumentFragment, fallback: string) {
  const previous = host.querySelector<HTMLElement>('.focused')?.dataset.rowKey
  const wasEditing = host.contains(document.activeElement)
  replaceContent(host, fragment)
  if (wasEditing && document.activeElement === document.body) el(fallback)?.focus({ preventScroll: true })
  return (previous && el('row-' + previous)) || host.querySelector<HTMLElement>('.setting-row') || undefined
}

function drawSettingsTabContent(): void {
  const host = el('settings-content')
  if (!host) return
  const order = globalThis.theOrderUi
  const scroller = host.closest?.<HTMLElement>('.settings-scroll') ?? host
  const viewKey = state.settingsTab
  const sameView = host.dataset.viewKey === viewKey
  const prevScrollTop = scroller.scrollTop
  const prevRow = sameView ? host.querySelector<HTMLElement>('.setting-row.focused') : null
  const prevRowKey = prevRow?.dataset.rowKey
  const prevHostRect = sameView && typeof scroller.getBoundingClientRect === 'function' ? scroller.getBoundingClientRect() : null
  const prevRowRect = prevRow && prevHostRect && prevHostRect.height > 0 && typeof prevRow.getBoundingClientRect === 'function'
    ? prevRow.getBoundingClientRect()
    : null
  const prevRowOffset = prevRowRect && prevHostRect ? prevRowRect.top - prevHostRect.top : null
  host.dataset.viewKey = viewKey
  const fragment = document.createDocumentFragment()
  const section = settingsSections().find(item => item.id === state.settingsTab)!
  const block = document.createElement('section')
  block.className = 'settings-group'
  block.innerHTML = renderSection(section)
  for (const row of block.querySelectorAll<HTMLElement>('.setting-row')) {
    const key = row.dataset.rowKey!
    // What The Order cannot change is not shown.
    if (order && !order.keeps(key)) {
      row.remove()
      continue
    }
    prepareRow(row, key)
    // The Order keeps the figures for the side panel; a row only says why it cannot be used.
    const why = globalThis.theOrderGraphics?.why(key)
    if (why) row.querySelector('.setting-info')?.insertAdjacentHTML('beforeend', why)
    decorateRow(row, key)
  }
  for (const group of block.querySelectorAll('.adv-section, .flat-rows')) {
    if (!group.querySelector('.setting-row')) group.remove()
  }
  fragment.append(block)
  const own = order?.section(state.settingsTab)
  if (own) {
    const block = document.createElement('section')
    block.className = 'settings-group'
    block.innerHTML = own
    for (const row of block.querySelectorAll<HTMLElement>('.setting-row')) prepareRow(row, row.dataset.rowKey!)
    fragment.append(block)
  }
  host.setAttribute('role', 'tabpanel')
  host.setAttribute('aria-labelledby', 'category-' + state.settingsTab)
  const fallback = 'category-' + state.settingsTab
  const top = state.settingsTab === 'graphics'
  drawGraphicsTop(top)
  const selected = replaceSettingsRows(host, fragment, fallback)
  syncSettingsRows()
  // Start on the current mix and follow keyboard focus through preset changes.
  if (top && !prevRow) showPreset(document.activeElement?.closest<HTMLElement>('.look')?.dataset.profile)
  else showRow(selected)
  drawVramCard()
  if (sameView) {
    if (prevScrollTop > 0 && selected && prevRowKey && selected.dataset.rowKey === prevRowKey && prevRowOffset !== null
        && typeof selected.getBoundingClientRect === 'function' && typeof scroller.getBoundingClientRect === 'function'
        && scroller.getBoundingClientRect().height > 0) {
      const delta = selected.getBoundingClientRect().top - scroller.getBoundingClientRect().top - prevRowOffset
      const targetScroll = Math.max(0, scroller.scrollTop + delta)
      if (Math.abs(scroller.scrollTop - targetScroll) > 0.5) scroller.scrollTop = targetScroll
    } else if (scroller.scrollTop !== prevScrollTop) {
      scroller.scrollTop = prevScrollTop
    }
  }
  scroller.onpointermove = focusRow
  scroller.addEventListener('focusin', focusRow)
  updateSyncPill()
  views.updateChrome()
}

/** Show a settings tab, or, for a folder, its row on the System page. */
export function selectSettingsSection(section: SettingsTab, selectTab: (tab: 'Settings') => void, path?: string): void {
  if (globalThis.theOrderUi && path) return globalThis.theOrderUi.parameters(path)
  state.settingsTab = section
  el('settings-content')?.querySelector('.focused')?.classList.remove('focused')
  if (state.tab === 'Settings') drawSettingsTabContent()
  else selectTab('Settings')
  const canvas = el('canvas')
  if (canvas) canvas.scrollTop = 0
  el('settings-scroll')?.scrollTo(0, 0)
  if (path) focusPath(path)
  else document.querySelector<HTMLElement>('.setting-row.focused, .look[tabindex="0"]')?.focus({ preventScroll: true })
}

export function handleSettingsShortcut(event: KeyboardEvent): boolean {
  if (state.tab !== 'Settings' || event.isComposing || event.shiftKey || event.ctrlKey || event.metaKey || event.altKey) return false
  return rowShortcut(event)
}

const settingsPage: Page = {
  render: renderSettings, mounted: drawSettingsTabContent,
}

export {
  drawSettingsTabContent,
  handleLaunchInput,
  refreshSettingsViewPreservingFocus,
  setLaunchOptionValue,
  settingsPage,
  syncSliderInPlace,
}
