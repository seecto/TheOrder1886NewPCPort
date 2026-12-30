import { t } from '../../i18n'
import { compactGpuName, el, replaceContent, tx } from '../../render'
import { state } from '../../state'
import { esc } from '../../ui'

/** The preset cards, with Custom for the player's own mix. */
function presetControls(graphics: NonNullable<ReturnType<NonNullable<typeof globalThis.theOrderGraphics>['graphics']>>) {
  const keep = 'Keep these settings and change them one by one'
  const current = state.hardwarePending ? undefined : graphics.presets.find(item => item.id === graphics.active)
  const entry = current ?? graphics.presets.find(item => item.id === graphics.base)
    ?? graphics.presets.find(item => item.id === 'balanced')
  const pending = state.hardwarePending || !state.settingsLoaded
  // Custom takes over the chosen preset's settings.
  const restore = !pending && current
  const buttons = graphics.presets.map(item => `<button type="button" class="look" role="radio" id="graphics-${item.id}"
      data-action="graphics-preset" data-profile="${item.id}" title="${tx(item.hint)}" aria-checked="${item === current}"
      tabindex="${item === entry ? 0 : -1}"${pending ? ' disabled' : ''}><canvas width="264" height="264" data-art="${item.id}" aria-hidden="true"></canvas><span>${tx(item.label)}</span></button>`).join('')
  const custom = `<button type="button" class="look custom" role="radio" id="graphics-custom"
    data-action="graphics-preset" data-profile="custom" aria-checked="${!current && !pending}" tabindex="-1"
    ${restore ? `title="${tx(keep)}"` : 'disabled'}><span>${tx('Custom')}</span></button>`
  const group = `<div class="looks" role="radiogroup" aria-label="${tx('Quality preset')}">${buttons}${custom}</div>`
  const undo = globalThis.theOrderGraphics!.canUndo()
    ? `<button type="button" class="link-btn" id="undo-preset" data-action="undo-preset"${pending ? ' disabled' : ''}>${tx('Undo')}</button>` : ''
  return { current, group, undo }
}

function verdict(vram: { verdict: string; budget: number }, preset?: string): string {
  if (!vram.budget) return t('Quality preset')
  const gpu = compactGpuName(state.hardware?.gpu)
  if (vram.verdict === 'over') {
    return preset ? t('{0} needs more VRAM than your {1} has', preset, gpu) : t('Your mix needs more VRAM than your {0} has', gpu)
  }
  if (vram.verdict === 'tight') {
    return preset ? t('{0} only just fits your {1}', preset, gpu) : t('Your mix only just fits your {0}', gpu)
  }
  return preset ? t('{0} fits your {1}', preset, gpu) : t('Your mix fits your {0}', gpu)
}

function renderGraphicsTop(): string {
  const graphics = globalThis.theOrderGraphics?.graphics()
  if (!graphics) return ''
  const { current, group, undo } = presetControls(graphics)
  const label = graphics.vram.budget ? `<div class="preset-label">${tx('Quality preset')}</div>` : ''
  return `<div class="verdict"><h1>${esc(verdict(graphics.vram, current && t(current.label)))}</h1>${undo}</div>
    ${label}${group}`
}

/** Describe a preset, or the player's own mix, in the side panel. */
export function showPreset(id?: string): void {
  const info = el('row-info')
  const order = info && globalThis.theOrderGraphics?.panel(id)
  if (!order) return
  document.querySelector('.setting-row.focused')?.classList.remove('focused')
  info.dataset.preset = order.preset
  info.innerHTML = order.html
}

// A plain seal, coarser or finer like the picture each preset gives.
const seal = 'M619 740a150 150 0 1 0 300 0a150 150 0 1 0 -300 0ZM651 740a118 118 0 1 1 236 0a118 118 0 1 1 -236 0Z'
  + 'M769 640Q785 724 869 740Q785 756 769 840Q753 756 669 740Q753 724 769 640Z'

function drawArt(): void {
  const path = new Path2D(seal)
  for (const canvas of document.querySelectorAll<HTMLCanvasElement>('.look canvas')) {
    const context = canvas.getContext('2d')
    const id = canvas.dataset.art!
    const size = canvas.width
    const grid = id === 'max-fps' || id === 'compatibility' ? 11 : id === 'performance' ? 20 : size
    const source = document.createElement('canvas')
    source.width = source.height = grid
    const draw = source.getContext('2d', { willReadFrequently: grid < size })
    if (!context || !draw) continue
    const look = canvas.closest<HTMLElement>('.look')!
    const color = getComputedStyle(look).color
    const alpha = look.getAttribute('aria-checked') === 'true' ? 0.24 : 0.15
    draw.scale(grid / 330, grid / 330)
    draw.translate(-604, -575)
    draw.fillStyle = draw.strokeStyle = color
    draw.fill(path)
    if (id === 'quality' || id === 'ultra') {
      draw.save()
      draw.clip(path)
      draw.globalCompositeOperation = 'destination-out'
      draw.lineWidth = 5
      draw.beginPath()
      for (let x = -40; x < 60; x++) {
        draw.moveTo(560 + x * 15, 900)
        draw.lineTo(640 + x * 15, 560)
      }
      draw.stroke()
      draw.restore()
      draw.lineWidth = 7
      draw.stroke(path)
    }
    context.clearRect(0, 0, size, size)
    context.globalAlpha = alpha
    if (grid === size) {
      context.drawImage(source, 0, 0)
      continue
    }
    const pixels = draw.getImageData(0, 0, grid, grid).data
    const step = size / grid
    context.fillStyle = color
    for (let x = 0; x < grid; x++) {
      for (let y = 0; y < grid; y++) {
        const cover = pixels[(y * grid + x) * 4 + 3] / 255
        if (cover <= 0.12) continue
        context.globalAlpha = alpha * cover
        context.fillRect(x * step + 0.5, y * step + 0.5, step - 1.5, step - 1.5)
      }
    }
  }
}

export function drawGraphicsTop(show: boolean): void {
  const host = el('graphics-top')
  if (!host) return
  host.hidden = !show
  replaceContent(host, show ? renderGraphicsTop() : '')
  if (show) drawArt()
}
