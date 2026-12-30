export type Values = Record<string, string>
export type Language =
  | 'auto'
  | 'ar'
  | 'en'
  | 'zh-CN'
  | 'zh-TW'
  | 'es'
  | 'pt-BR'
  | 'fr'
  | 'de'
  | 'ru'
  | 'it'
  | 'pl'
  | 'tr'
  | 'ja'
  | 'ko'
  | 'vi'
export type Tab = 'Settings' | 'System' | 'Logs'
export type SettingsTab = 'graphics' | 'display' | 'advanced'
export type LogFilter = 'all' | 'game' | 'shaders' | 'launcher' | 'problems'
export type BackendPresetId = 'ember' | 'obsidian' | 'paper' | 'ocean' | 'zinc' | 'chalk'
export type PresetId = BackendPresetId | 'ink'

export interface Paths {
  gameDir: string
  runtimeExe: string
  dataDir: string
  cacheDir: string
  bindings: string
}

export interface LaunchOptions {
  resolution: string
  dlssPreset: string
  dlss5: string
  vsync: boolean
}

export interface Theme {
  preset: string
  colors: Values
}

export interface Config {
  rememberWindowState: boolean
  paths: Paths
  launch: LaunchOptions
  activeProfile: string
  profiles: Record<string, { launch: LaunchOptions; settings: Values }>
  theme: Theme
  language: Language
}

export interface Definition {
  key: string
  label: string
  description: string
  choices: string[]
  defaultDetail: string | null
  launchOnly: boolean
  /** Whether profiles carry it. */
  inProfiles: boolean
}


export interface Bootstrap {
  appVersion: string
  systemLanguage: string | null
  config: Config
  configPath: string
  defaultLaunch: LaunchOptions
  definitions: Definition[]
  notice: string | null
}



export interface Hardware {
  /** Of the display the game opens on. */
  displayWidth?: number
  displayHeight?: number
  arch: 'turing' | 'ampere' | 'ada' | 'blackwell' | 'rdna2' | 'rdna3' | 'rdna4' | 'arc' | 'unknown'
  gpu: string | null
  vendorId: number | null
  vramBytes: number | null
  driverVersion?: string
  additionalAdapters?: { gpu: string, vramBytes: number, driverVersion?: string }[]
  logicalCores: number
  os: string
}


export interface LogLine {
  source: string
  text: string
}
