import { segmentedGameControls, gameSwitchOff } from './controls'
import { flashSaved, setNotice, updateSyncPill } from './feedback'
import { t } from './i18n'
import { settingCopy } from './pages/settings/copy'
import { el, formatChoiceLabel, frameGenerationOptions, settingValue, vendor } from './render'
import { state } from './state'
import type { Values } from './types'
import { views } from './views'
import { invoke } from '@tauri-apps/api/core'

function reportSaveFailure(error: unknown, retry?: () => Promise<void>): void {
  // flushPendingWrites tracks failure identity independently of the visible feedback.
  state.lastSaveFailure = { error }
  if (state.saveFlashTimer !== undefined) window.clearTimeout(state.saveFlashTimer)
  state.saveFlashText = ''
  const hasStatus = !!el('settings-sync-pill')
  if (hasStatus) {
    state.saveError = { message: String(error), retry }
    updateSyncPill()
  }
  // Keep detailed instructions for failures that need a manual fix.
  if (!hasStatus || !retry) setNotice(error, true)
}

type ConfigEdit = { key: 'dataDir' | 'cacheDir' | 'runtimeExe' | 'gameDir', value: string }

function forkDefaultProfile(): void {
  const names = Object.keys(state.config.profiles).map(name => name.toLowerCase())
  let index = 1
  while (names.includes(`profile ${index}`)) index++
  state.config.activeProfile = `Profile ${index}`
  views.refreshProfileControls()
}

function saveConfig(flashLabel?: string, edit?: ConfigEdit, retryEdit?: () => Promise<void>): Promise<void> {
  const duringProfileEdit = !!state.editingProfile
  const snapshot = structuredClone(state.config)
  state.saveError = undefined
  state.savingCount++
  updateSyncPill()
  const write = state.configQueue.then(async () => {
    // Resolve staged fields when the queued write starts. A failed edit must
    // never redirect an update or leak into a later, unrelated save.
    if (duringProfileEdit) {
      snapshot.activeProfile = state.config.activeProfile
      snapshot.profiles = structuredClone(state.config.profiles)
      snapshot.launch = structuredClone(state.config.launch)
    }
    snapshot.paths.dataDir = state.config.paths.dataDir
    snapshot.paths.cacheDir = state.config.paths.cacheDir
    snapshot.paths.runtimeExe = state.config.paths.runtimeExe
    snapshot.paths.gameDir = state.config.paths.gameDir
    snapshot.rememberWindowState = state.config.rememberWindowState
    if (edit) snapshot.paths[edit.key] = edit.value
    await invoke<void>('save_config', { config: snapshot })
    if (edit) state.config.paths[edit.key] = edit.value
  })
  state.configQueue = write
    .then(() => {
      if (flashLabel) flashSaved(t('Saved · {0}', t(flashLabel)))
    })
    .catch(error => {
      // Paths and runners require their own validation and follow-up effects.
      // Retry ordinary changes against the latest config, never the old snapshot.
      const retry = edit ? retryEdit : () => saveConfig(flashLabel ?? t('Settings')).catch(() => undefined)
      reportSaveFailure(error, retry)
    })
    .finally(() => {
      state.savingCount = Math.max(0, state.savingCount - 1)
      updateSyncPill()
    })
  return write
}

function flushSettingWrites(flashLabel?: string): Promise<void> {
  window.clearTimeout(state.settingFlushTimer)
  state.settingFlushTimer = undefined
  const batch = { ...state.pendingSettingWrites }
  const keys = Object.keys(batch)
  if (!keys.length) return state.settingsQueue
  state.pendingSettingWrites = {}

  if (!state.config.paths.dataDir) {
    reportSaveFailure(t('Set the data folder in Settings → Launcher → Folders to save settings.ini.'))
    return Promise.resolve()
  }

  state.saveError = undefined
  state.savingCount++
  const request = ++state.settingsRequest
  updateSyncPill()
  const dataDir = state.config.paths.dataDir
  const write = state.settingsQueue.then(async () => {
    // As the backend's migrate_profiles: settings that profiles do not carry leave Default as it is.
    if (state.config.activeProfile === 'Default' && Object.entries(batch)
      .some(([key, value]) => value !== 'default' && state.definitions.get(key)?.inProfiles !== false)) {
      forkDefaultProfile()
      await saveConfig()
    }
    return invoke<Values>('save_settings', { dataDir, changes: batch })
  })
  let failed = false
  state.settingsQueue = write
    .then(result => {
      if (request !== state.settingsRequest) return
      // The Order's rules come back with the save, after the controls were already drawn.
      const stale = result['order.rules'] !== undefined && JSON.stringify(result) !== JSON.stringify(state.values)
      state.values = result
      if (flashLabel) flashSaved(t('Saved · {0}', t(flashLabel)))
      // A slider still held keeps the pointer; letting go redraws it (see syncSliderInPlace).
      if (stale && !globalThis.document?.querySelector('input[type="range"]:active')) {
        views.refreshSettingsViewPreservingFocus()
      }
    })
    .catch(error => {
      failed = true
      // Never offer an older batch over an edit that has already superseded it.
      const retry = request !== state.settingsRequest ? undefined : async () => {
        if (dataDir !== state.config.paths.dataDir || Object.keys(state.pendingSettingWrites).length) return
        state.pendingSettingWrites = { ...batch }
        await flushSettingWrites(flashLabel ?? t('Settings'))
        views.refreshSettingsViewPreservingFocus()
      }
      reportSaveFailure(error, retry)
    })
    .finally(() => {
      state.savingCount = Math.max(0, state.savingCount - 1)
      updateSyncPill()
      if (failed) void refreshSettings()
    })
  return state.settingsQueue
}

function saveGameSetting(key: string, nextValue: string, label?: string, debounceMs = 0): void {
  state.settingsRequest++ // Invalidate older reads and writes even while this edit is debounced.
  if (nextValue === 'default') delete state.values[key]
  else state.values[key] = nextValue
  state.pendingSettingWrites[key] = nextValue

  // An unidentified GPU may still support DLSS. Preserve its multiplier on Auto.
  if (key === 'frame_generator' && (nextValue !== 'default' || vendor(state.hardware) !== 'unknown')) {
    const fg = settingValue('frame_generation')
    if (frameGenerationOptions().some(opt => opt.value === fg && opt.disabled)) {
      state.values.frame_generation = '2x'
      state.pendingSettingWrites.frame_generation = '2x'
    }
  }

  const readable = label ?? settingCopy[key]?.label ?? state.definitions.get(key)?.label ?? key
  // A default write can mean Off, Borderless or Full depending on the control.
  const option = segmentedGameControls[key]?.find(opt => opt.matches?.includes(nextValue) ?? opt.value === nextValue)
  const valLabel = option ? t(option.label)
    : gameSwitchOff[key] === nextValue ? t('Off') : formatChoiceLabel(nextValue)
  const flashMsg = `${t(readable)}: ${valLabel}`

  if (debounceMs > 0) {
    window.clearTimeout(state.settingFlushTimer)
    state.settingFlushTimer = window.setTimeout(() => {
      void flushSettingWrites(flashMsg)
    }, debounceMs)
  } else {
    void flushSettingWrites(flashMsg)
  }
}

async function refreshSettings(report = false): Promise<void> {
  if (state.savingCount > 0 || Object.keys(state.pendingSettingWrites).length > 0 || (!state.config.paths.dataDir && !globalThis.theOrderGraphics)) return
  const request = ++state.settingsRequest
  try {
    const args = { dataDir: state.config.paths.dataDir }
    const snapshot = await invoke<Values>('load_settings', args)
    if (request !== state.settingsRequest) return
    const changed = !state.settingsLoaded || JSON.stringify(snapshot) !== JSON.stringify(state.values)
    state.settingsLoaded = true
    state.values = snapshot
    if (changed) {
      if (state.tab === 'Settings') views.refreshSettingsViewPreservingFocus()
    }
    if (report) setNotice(t('Reloaded settings.ini from disk.'))
  } catch (error) {
    if (report && request === state.settingsRequest) setNotice(error, true)
  }
}

export {
  flushSettingWrites,
  forkDefaultProfile,
  refreshSettings,
  reportSaveFailure,
  saveConfig,
  saveGameSetting,
}
