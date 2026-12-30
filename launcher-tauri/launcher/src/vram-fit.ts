import './vram-fit.css'

/** The memory and frame time meters; The Order works out every figure (order-graphics.ts). */
export function renderMeters(open = false): string {
  return globalThis.theOrderGraphics?.meters(open) ?? ''
}
