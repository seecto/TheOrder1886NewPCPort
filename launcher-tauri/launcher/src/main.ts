import './order-mode'
import type { DiagnosticLogLine } from './api/diagnostics'
import { appendLogs, refreshLogs, setAutoScroll } from './pages/logs'
import { gameSwitchOff } from './controls'
import { dropdownTarget, installDropdowns } from './dropdown'
import { setNotice } from './feedback'
import { setLanguage, t } from './i18n'
import {
  selectSettingsSection,
  drawSettingsTabContent,
  handleSettingsShortcut,
  handleLaunchInput,
  revealSetting,
  refreshSettingsViewPreservingFocus,
  setLaunchOptionValue,
  syncSliderInPlace,
} from './pages/settings'
import { applyThemeToDocument } from './palette'
import { refreshSettings, saveGameSetting } from './persistence'
import { el, formatTimestamp } from './render'
import { applyUiScale } from './scale'
import {
  app,
  changeLanguage,
  getTopbarSubtitle,
  mountShell,
  playBrandIntro,
  renderPane,
  runAction,
  selectTab, navigate, selectSub,
  startBootSplash,
  syncWindowMaxState,
  updateChrome,
} from './shell'
import { editProfile, profileEditBlocked, showProfileEditor } from './profiles'
import { state } from './state'
import {
  type Bootstrap,
  type Hardware,
  type LaunchOptions,
  type LogFilter,
  type SettingsTab,
} from './types'
import { navigationIndex } from './ui'
import { invoke } from '@tauri-apps/api/core'
// The Order's presets, after the launcher's own modules it builds on.
import './order-graphics'
import './theme.css'
import './style.css'
import './shell.css'
import './redesign.css'
import './order-splash.css'
import { showRow, stepRow } from './pages/settings/selector'

function wireEvents(): void {
  app.addEventListener('click', async event => {
    const target = event.target as HTMLElement

    const profileForm = el('new-profile')
    if (profileForm && !target.closest('#profile-controls')) profileForm.hidden = true

    const button = target.closest<HTMLButtonElement>('button')
    const row = target.closest<HTMLElement>('#settings-content .setting-row')
    if (row) {
      if (!row.classList.contains('focused')) showRow(row)
      if (button?.dataset.step) {
        row.focus({ preventScroll: true })
        stepRow(row, Number(button.dataset.step))
        return
      }
      if (!button && !target.closest('label, input, select, .picker')) row.querySelector<HTMLButtonElement>('.sub-link')?.click()
    }
    if (!button) return

    try {
      if (button.dataset.rowReset !== undefined) document.querySelector<HTMLButtonElement>('.focused .revert-btn, .focused [data-clear-path]')?.click()
      else if (button.dataset.sub) selectSub(button.dataset.sub)
      else if (button.dataset.use) revealSetting(button.dataset.use)
      else if (button.dataset.settingsTab) {
        selectSettingsSection(button.dataset.settingsTab as SettingsTab, selectTab, button.dataset.focusPath)
      } else if (button.dataset.tab) {
        selectTab(button.dataset.tab, button.getAttribute('role') !== 'tab')
      } else if (button.dataset.action) {
        await runAction(button.dataset.action, button)
      } else if (button.dataset.segKind && button.dataset.segKey && button.dataset.segValue !== undefined) {
        const kind = button.dataset.segKind
        const key = button.dataset.segKey
        const val = button.dataset.segValue
        if (kind === 'setting') {
          saveGameSetting(key, val)
          refreshSettingsViewPreservingFocus()
        } else {
          setLaunchOptionValue(key as keyof LaunchOptions, val)
        }
      } else if (button.dataset.revertKind && button.dataset.revertKey) {
        const kind = button.dataset.revertKind
        const key = button.dataset.revertKey
        if (kind === 'setting') {
          saveGameSetting(key, 'default')
          refreshSettingsViewPreservingFocus()
        } else {
          setLaunchOptionValue(key as keyof LaunchOptions, state.boot.defaultLaunch[key as keyof LaunchOptions])
        }
      } else if (button.dataset.logFilter) {
        state.logFilter = button.dataset.logFilter as LogFilter
        for (const b of document.querySelectorAll<HTMLButtonElement>('[data-log-filter]')) {
          const selected = b.dataset.logFilter === state.logFilter
          b.setAttribute('aria-checked', String(selected))
          b.tabIndex = selected ? 0 : -1
        }
        refreshLogs()
      }
    } catch (error) {
      setNotice(error, true)
    }
  })

  app.addEventListener('focusout', event => {
    const form = el('new-profile')
    if (!state.editingProfile && form?.contains(event.target as Node) && !form.contains(event.relatedTarget as Node | null)) {
      form.hidden = true
    }
  })

  app.addEventListener('submit', event => {
    const form = event.target as HTMLFormElement
    if (form.id !== 'new-profile') return
    event.preventDefault()
    const input = el<HTMLInputElement>('profile-name')
    if (input) void editProfile({ kind: form.dataset.kind === 'rename' ? 'rename' : 'create', name: input.value })
  })

  app.addEventListener('change', event => {
    const target = event.target as HTMLInputElement | HTMLSelectElement
    if (target.dataset.profileSelect !== undefined) {
      const form = el('new-profile')
      if (target.value) {
        if (form) form.hidden = true
        void editProfile({ kind: 'select', name: target.value })
      } else {
        target.value = state.config.activeProfile
        if (profileEditBlocked()) return
        showProfileEditor('create')
      }
    } else if (target.dataset.autoscroll && target instanceof HTMLInputElement) {
      setAutoScroll(target.checked)
    } else if (target.dataset.launcherLanguage) {
      void changeLanguage(target.value).catch(error => setNotice(error, true))
    } else if (target.dataset.gameSwitch && target instanceof HTMLInputElement) {
      const key = target.dataset.gameSwitch
      const off = gameSwitchOff[key]
      if (off) {
        saveGameSetting(key, target.checked ? 'on' : off)
        refreshSettingsViewPreservingFocus()
      }
    } else if (target.dataset.setting) {
      saveGameSetting(target.dataset.setting, target.value)
      refreshSettingsViewPreservingFocus()
    } else if (target.dataset.option) {
      handleLaunchInput(target, target.dataset.option as keyof LaunchOptions)
    }
  })

  app.addEventListener('input', event => {
    const target = event.target as HTMLInputElement
    if (target.dataset.slider !== 'upscaler_sharpening') return
    const steps = ['off', '0.1', '0.2', '0.3', '0.4', '0.5', '0.6', '0.7', '0.8', '0.9', '1']
    saveGameSetting(target.dataset.slider, steps[Number.parseInt(target.value, 10)] ?? 'default', undefined, 180)
    syncSliderInPlace(target.dataset.slider)
  })

  document.addEventListener(
    'keydown',
    event => {
      if (event.target instanceof Element && event.target.closest('dialog')) return
      if (event.key === 'Escape' && document.querySelector('.action-menu:popover-open')) return
      const profileForm = el('new-profile')
      if (event.key === 'Escape' && profileForm && !profileForm.hidden) {
        event.preventDefault()
        profileForm.hidden = true
        dropdownTarget(el('settings-profile'))?.focus()
        return
      }
      if (navigate(event)) return
      if (handleSettingsShortcut(event)) return

      if (event.altKey || event.ctrlKey || event.metaKey || event.shiftKey) return
      const current = event.target
      if (!(current instanceof HTMLButtonElement)) return
      const group = current.closest('[role="tablist"], [role="radiogroup"]')
      if (!group) return
      const items = [...group.querySelectorAll<HTMLButtonElement>('button:not(:disabled)')]
      const next = navigationIndex(event.key, items.indexOf(current), items.length, document.documentElement.dir === 'rtl')
      if (next === null) return
      event.preventDefault()
      if (items[next] !== current) {
        items[next].focus()
        items[next].click()
      }
    },
    true,
  )

  // Stepping a picker must not take the focus from its row.
  document.addEventListener(
    'mousedown',
    event => {
      if ((event.target as HTMLElement | null)?.closest('#settings-content .picker .step')) event.preventDefault()
    },
    true,
  )

  window.addEventListener('focus', () => {
    void refreshSettings()
  })

  window.setInterval(() => {
    if (!document.hidden && state.tab === 'Settings') {
      void refreshSettings()
    }
  }, 2500)
}

// The Order: the release's build, runtime and launcher lines go to the Logs page.
window.addEventListener('order-log', event => {
  appendLogs((event as CustomEvent<DiagnosticLogLine[]>).detail, formatTimestamp())
})
// The Order: a change can move other settings' rules; its tab and release say when.
window.addEventListener('order-values', () => void refreshSettings())

async function main(): Promise<void> {
  // Start the splash as soon as the window paints while bootstrap runs underneath.
  startBootSplash()
  state.boot = await invoke<Bootstrap>('bootstrap')
  state.config = state.boot.config
  state.config.rememberWindowState ??= true
  await setLanguage(state.config.language, state.boot.systemLanguage).catch(() => setLanguage('en', null))
  mountShell()
  state.definitions = new Map(state.boot.definitions.map(def => [def.key, def]))

  applyThemeToDocument(state.config.theme)
  installDropdowns(app)
  wireEvents()
  renderPane()
  void syncWindowMaxState()
  await applyUiScale()
  playBrandIntro()
  window.addEventListener('resize', () => {
    void syncWindowMaxState()
    void applyUiScale()
  })

  if (state.boot.notice) {
    setNotice(state.boot.notice + '\n' + state.boot.configPath, true)
  }

  void refreshSettings()
  void detectHardware().catch(error => setNotice(error, true))
}

async function detectHardware(): Promise<void> {
  try {
    state.hardware = await invoke<Hardware>('hardware_info')
  } finally {
    state.hardwarePending = false
    if (state.tab === 'Settings') drawSettingsTabContent()
    else if (state.tab === 'System') renderPane()
    updateChrome()
    const meta = el('topbar-meta')
    if (meta && state.tab === 'Settings') meta.textContent = getTopbarSubtitle()
  }
}

void main().catch(error => {
  if (el('notice')) setNotice(error, true)
  else {
    // Bootstrap can fail before the config needed by mountShell exists.
    const notice = document.createElement('div')
    notice.className = 'notice error'
    notice.role = 'alert'
    notice.textContent = String(error)
    const close = document.createElement('button')
    close.className = 'btn sm'
    close.textContent = t('Close')
    close.onclick = () => void runAction('win-close')
    notice.append(close)
    app.replaceChildren(notice)
  }
  playBrandIntro()
})
