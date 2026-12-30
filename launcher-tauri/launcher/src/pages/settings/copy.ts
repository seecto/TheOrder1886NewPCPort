// English copy is presentation metadata. Values, ranges, hardware gates and
// defaults always come from the native definitions.
export interface SettingCopy {
  label: string
  description?: string
  tag?: string
}

export const settingCopy: Record<string, SettingCopy> = {
  upscaler: {
    label: 'Upscaling',
    description:
      'Renders below your display resolution and rebuilds a sharp image from it. Auto picks the best method for your GPU.',
  },
  upscaler_mode: {
    label: 'Upscaling mode',
    description:
      'Lower modes render fewer pixels for higher frame rates. DLAA renders at full resolution for the sharpest image.',
  },
  upscaler_sharpening: {
    label: 'Sharpness',
    description: 'Raise for crisper detail. Too high adds bright halos around edges.',
  },
  frame_generation: {
    label: 'Frame generation',
    description:
      'Inserts generated frames between rendered ones for smoother motion. It adds some input latency, so turn it on only when the game already runs at 40 FPS or more.',
  },
  frame_generator: {
    label: 'Frame generation type',
    description:
      'Which technology generates the frames. DLSS needs an RTX GPU. FSR and XeSS run on most GPUs.',
  },
  reflex: {
    label: 'NVIDIA Reflex',
    description:
      'Reduces input latency by keeping the CPU from queuing frames ahead of the GPU. Boost also holds GPU clocks high, at the cost of more power.',
  },
  frame_warp: {
    label: 'Reflex Frame Warp',
    description:
      'Shifts each frame to your latest mouse movement just before it reaches the screen, so the camera responds faster. The edges of the screen may stretch.',
    tag: 'Beta',
  },
  anisotropic_filtering: {
    label: '16x anisotropic filtering',
    description: 'Keeps roads, floors and walls sharp when seen at a low angle. Off uses the game’s own, lower levels. After a change, the next start prepares some shaders again.',
  },
  motion_blur: { label: 'Motion blur' },
  depth_of_field: {
    label: 'Depth of field',
    description: 'Blurs whatever is outside the camera’s focus, mostly in cutscenes.',
  },
  neural_rendering: {
    label: 'Neural Rendering',
    description: 'AI-enhanced lighting for RTX GPUs. Uses a lot of performance and VRAM.',
    tag: 'DLSS 5',
  },
  neural_rendering_scale: {
    label: 'Neural Rendering resolution',
    description: 'Lower values raise the frame rate, with softer lighting detail.',
  },
  neural_rendering_passes: { label: 'Neural Rendering passes' },
  neural_rendering_style: { label: 'Neural Rendering style' },
  neural_rendering_strength: { label: 'Neural Rendering strength' },
  neural_rendering_detail: { label: 'Neural Rendering detail' },
  neural_rendering_local_tone: { label: 'Neural Rendering local tone' },
  neural_rendering_skin_detail: { label: 'Neural Rendering skin detail' },
  neural_rendering_auto_mask: { label: 'Neural Rendering auto mask' },
  neural_rendering_preset: { label: 'Neural Rendering preset' },
  display_mode: { label: 'Display mode', description: 'Alt+Enter switches between them in game.' },
  resolution: { label: 'Resolution' },
  vsync: {
    label: 'VSync',
    description: 'Matches frames to the display’s refresh rate to prevent tearing. Adds input latency.',
  },
  frame_rate: {
    label: 'Frame rate limit',
    description: 'A steady lower limit feels smoother than an unstable higher frame rate. 120 adds CPU load.',
  },
  perf_overlay: { label: 'Performance overlay' },
  dlssPreset: {
    label: 'DLSS SR preset',
    description: 'Selects the DLSS AI model. Each preset trades sharpness against stability differently.',
  },
  upscaler_sharpener: {
    label: 'Sharpening filter',
    description: 'RCAS looks most natural. CAS brings out fine detail. NIS sharpens edges hardest.',
  },
  frame_warp_reach: {
    label: 'Frame Warp reach',
    description: 'The most the camera can shift in one frame. Above 1.9° the screen edges can blur.',
  },
}
