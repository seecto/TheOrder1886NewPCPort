import { icons } from '../controls'
import { LAUNCHER_LANGUAGES, t } from '../i18n'
import {
  compactGpuName,
  renderPathSettingRow,
  tx,
} from '../render'
import { state } from '../state'
import { esc } from '../ui'
import { type Page } from '../views'

import './system.css'

/** The launcher's language picker, as a settings row. */
function renderLanguageRow(): string {
  const currentLang = state.config.language
  return `<div class="setting-row" data-row-key="language">
          <div class="setting-info">
            <div class="setting-label-row">
              <label class="setting-label" for="launcher-language">${esc(t('Launcher Language'))}</label>
            </div>
          </div>
          <div class="setting-control-cell wide">
    <div class="select-wrap">
      <select id="launcher-language" class="select-native" data-launcher-language="1">
        ${LAUNCHER_LANGUAGES.map(([code, label]) => `<option value="${esc(code)}"${currentLang === code ? ' selected' : ''}>${esc(code === 'auto' ? t(label) : label)}</option>`).join('')}
      </select>
      <span class="select-chevron">${icons.chevron}</span>
    </div></div>
        </div>`
}

function renderHardware(): string {
  const hw = state.hardware
  const unknown = state.hardwarePending ? t('Detecting…') : t('Not reported')
  const facts = [
    ['gpu', t('Graphics'), compactGpuName(hw?.gpu)],
    ['vram', t('VRAM'), hw?.vramBytes ? t('{0} GB', Math.round(hw.vramBytes / 2 ** 30)) : unknown],
    ['driver', t('Driver'), hw?.driverVersion || t('Not reported')],
    ['cpu', t('CPU'), hw?.logicalCores ? t('{0} threads', hw.logicalCores) : unknown],
    ['os', t('OS'), hw?.os || unknown],
  ]
  return `<dl class="system-hardware">${facts.map(([key, label, value]) =>
    `<div data-fact="${key}"><dt>${esc(label)}</dt><dd><bdi>${esc(value)}</bdi></dd></div>`).join('')}</dl>`
}

/** The System page: this PC, the language, the folders and the runtimes; the key bindings come last. */
function renderParameters(): string {
  return `
    <div class="runtimes-stack system-page">
      ${renderHardware()}
      <div class="adv-section"><div class="flat-rows">${renderLanguageRow()}</div></div>
      <div class="adv-section"><h3 class="adv-section-title">${tx('Folders')}</h3><div class="flat-rows">${
        (['gameDir', 'runtimeExe', 'dataDir', 'cacheDir'] as const).map(key => renderPathSettingRow(key)).join('')
      }</div></div>
      <div><button type="button" class="btn" data-action="open-logs">${icons.folder}<span>${tx('Open Logs Folder')}</span></button></div>
      ${globalThis.theOrderRuntimes?.render() ?? ''}
      <div class="adv-section"><div class="flat-rows">${renderPathSettingRow('bindings')}</div></div>
    </div>`
}

const systemPage: Page = {
  render: renderParameters,
  restoreFocus: true,
}

export {
  systemPage,
}
