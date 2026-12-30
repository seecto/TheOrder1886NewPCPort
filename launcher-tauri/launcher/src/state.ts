import {
  type Bootstrap,
  type Config,
  type Definition,
  type Hardware,
  type LogFilter,
  type SettingsTab,
  type Tab,
  type Values,
} from './types'

type NoticeAction = { label: string; action: string; primary?: boolean }

// Bootstrap supplies boot and config before any page is mounted.
class LauncherState {
  boot!: Bootstrap
  config!: Config
  tab: Tab = 'Settings'
  subTab = ''
  hardware: Hardware | undefined
  hardwarePending = true
  settingsLoaded = false
  values: Values = {}
  definitions = new Map<string, Definition>()
  editingProfile = false
  settingsRequest = 0
  configQueue: Promise<void> = Promise.resolve()
  settingsQueue: Promise<void> = Promise.resolve()
  pendingSettingWrites: Values = {}
  settingFlushTimer: number | undefined
  savingCount = 0
  saveError: { message: string; retry?: () => Promise<void> } | undefined
  saveFlashText = ''
  saveFlashTimer: number | undefined
  notice: { text: string; error: boolean; actions?: NoticeAction[] } | undefined
  logSearch = ''
  logFilter: LogFilter = 'all'
  autoScroll = true
  settingsTab: SettingsTab = 'graphics'
  lastSaveFailure: { error: unknown } | undefined
}

const state = new LauncherState()

export { state, type NoticeAction }
