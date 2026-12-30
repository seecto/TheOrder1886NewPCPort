import { icons } from './controls'
import { invoke } from '@tauri-apps/api/core'
import { el, tx } from './render'

// One button with its whole life in it, the game's version and the shader progress.
function actionbar(): string {
  return `<footer class="actionbar">
    ${globalThis.theOrderUi?.versionMenu() ?? ''}
    <button type="button" class="support-btn" data-order data-order-support title="ko-fi.com/seecto">
      <svg viewBox="0 0 24 24" aria-hidden="true"><path d="M12 21s-7.5-4.6-9.5-9.2C1 8.3 3.2 4.5 6.9 4.5c2.1 0 3.9 1.1 5.1 2.9 1.2-1.8 3-2.9 5.1-2.9 3.7 0 5.9 3.8 4.4 7.3C19.500 16.400 12 21 12 21z"/></svg>
      <span><strong>Support the PC port</strong><small>Buy me a Ko-fi</small></span>
    </button>
    <div class="shader-progress" id="shader-progress" hidden>
      <div><span id="shader-pct" class="shader-pct">…</span><span id="shader-eta"></span></div>
      <div class="progress-track indeterminate" id="shader-track" role="progressbar" aria-label="${tx('Shader preparation progress')}">
        <div class="progress-fill" id="shader-fill"></div>
      </div>
    </div>
    <div class="key-hints" id="key-hints"></div>
    <div class="launch-group">
      <button type="button" class="btn primary btn-launch" id="topbar-launch" disabled>
        ${icons.shaders}<span>${tx('Prepare shaders')}</span>
      </button>
    </div>
  </footer>`
}

globalThis.window?.addEventListener?.('click', event => {
  if ((event.target as Element).closest?.('[data-order-support]')) void invoke('order_support')
})

function updateActionbar(): void {
  if (el('topbar-launch')) globalThis.theOrderUi?.actionbar()
}

export { actionbar, updateActionbar }
