import { neuralRenderingFields, settingsTabs } from '../../controls'
import type { SettingsTab } from '../../types'

export type Section = { id: SettingsTab; label: string; keys: string[] }

export type Group = [string, string[]]
export const groups: Record<SettingsTab, Group[]> = {
  graphics: [
    ['Image quality', ['upscaler', 'upscaler_mode', 'upscaler_sharpener', 'upscaler_sharpening', 'dlssPreset']],
    ['Frame generation', ['frame_generation', 'frame_generator']],
    ['Input delay', ['reflex', 'frame_warp']],
    ['Detail', ['anisotropic_filtering']],
    ['Effects', ['motion_blur', 'depth_of_field']],
    ['Experimental', neuralRenderingFields],
  ],
  display: [
    ['Screen', ['display_mode', 'resolution', 'vsync', 'frame_rate']],
    ['Overlays', ['perf_overlay']],
  ],
  advanced: [
    ['Rendering', ['frame_warp_reach']],
  ],
}

export function settingsSections(): Section[] {
  return settingsTabs.map(tab => ({ ...tab, keys: groups[tab.id].flatMap(([, keys]) => keys) }))
}
