import { icons } from '../../controls'
import { optionAvailable, syncDropdowns } from '../../dropdown'
import { t } from '../../i18n'
import { el, formatSliderReadout, getFieldDimState, tx } from '../../render'
import { state } from '../../state'
import { esc } from '../../ui'
import { settingCopy } from './copy'

const radioSelector = '[role=radio]'
const choices = (row: Element) => [...row.querySelectorAll<HTMLButtonElement>(radioSelector)]
const checked = (item: Element) => item.matches('[aria-checked=true], [aria-pressed=true]')

function switchLabels(): string[] {
  return [t('Off'), t('On')]
}

export function prepareRow(row: HTMLElement, key: string): void {
  const copy = settingCopy[key]
  const label = row.querySelector<HTMLElement>('.setting-label')
  if (!label) return
  row.tabIndex = -1
  row.id = 'row-' + key
  if (copy) {
    label.textContent = t(copy.label)
    if (copy.tag) label.insertAdjacentHTML('afterend', `<small class="row-tag">${tx(copy.tag)}</small>`)
    row
      .querySelector('[role=radiogroup], [role=switch], .slider-input, select')
      ?.setAttribute('aria-label', t(copy.label))
  }
  row.setAttribute('role', 'group')
  row.setAttribute('aria-label', label.textContent ?? key)
  const items = choices(row)
  relabel(key, items)
  const group = row.querySelector<HTMLElement>('.segmented')
  const toggle = row.querySelector<HTMLInputElement>('.switch input')
  // A switch stays a switch; anything else is a stepper.
  if (toggle) return
  if (group && defaultSwitch(key, items)) {
    mirrorSwitch(row, key, group)
    return
  }
  const wrap = row.querySelector<HTMLElement>('.select-wrap')
  const control = group ?? wrap
  if (!control) return
  const picker = document.createElement('div')
  picker.className = 'picker'
  const button = (dir: number) => `<button type="button" class="step" tabindex="-1" data-step="${dir}"
      aria-label="${tx(dir < 0 ? 'Previous' : 'Next')}">${icons.chevron}</button>`
  control.before(picker)
  picker.innerHTML = button(-1) + '<div class="choice"><span></span><div class="pips" aria-hidden="true"></div></div>' + button(1)
  const choice = picker.querySelector('.choice')!
  choice.prepend(control)
  // Keep the original save handlers for radios.
  if (!wrap) {
    const list = document.createElement('select')
    list.id = 'list-' + key
    list.className = 'choice-list'
    list.setAttribute('aria-label', label.textContent ?? key)
    items.forEach((item, index) => {
      const option = new Option(item.textContent?.trim() ?? '', String(index))
      option.disabled = item.disabled
      list.add(option)
    })
    list.onchange = () => items[list.selectedIndex]?.click()
    control.hidden = true
    choice.prepend(list)
  }
  globalThis.theOrderUi?.choices(row, key, items)
  syncPicker(row)
}

function relabel(key: string, items: HTMLButtonElement[]): void {
  // Off is listed after the upscalers.
  if (key === 'upscaler') {
    const off = items.find((item) => item.dataset.segValue === 'off')
    if (off) {
      off.parentElement!.append(off)
      items.push(...items.splice(items.indexOf(off), 1))
    }
  }
  const labels: Record<string, string[]> = {
    reflex: ['Auto', 'Off', 'On', 'On + Boost'],
  }
  if (key === 'frame_rate' && items.length) items[0].textContent = t('Auto ({0})', 60)
  items.forEach((item, index) => {
    if (labels[key]?.[index]) item.textContent = t(labels[key][index])
  })
}

// Auto, Off and On collapse into a switch only when the game itself says
// which of the two Auto means. Unknown defaults stay lists.
function defaultSwitch(key: string, items: HTMLButtonElement[]): 'on' | 'off' | undefined {
  const def = state.definitions.get(key)
  const base = def?.defaultDetail
  return (base === 'on' || base === 'off') && items.length === 3 &&
    ['default', 'off', 'on'].every(value => items.some(item => item.dataset.segValue === value)) ? base : undefined
}

function mirrorSwitch(row: HTMLElement, key: string, group: HTMLElement): void {
  const items = choices(row)
  const base = defaultSwitch(key, items)
  const pick = (value: string) => items.find(item => item.dataset.segValue === value)
  const current = items.find(checked)?.dataset.segValue
  const mirror = document.createElement('span')
  mirror.className = 'switch'
  mirror.innerHTML = `<input type="checkbox" role="switch" id="list-${esc(key)}"><span class="switch-track" aria-hidden="true"></span>`
  const input = mirror.querySelector('input')!
  input.setAttribute('aria-label', row.querySelector('.setting-label')?.textContent ?? key)
  input.checked = (current === 'default' ? base : current) === 'on'
  input.disabled = items.every(item => item.disabled)
  input.onchange = () => {
    const value = input.checked ? 'on' : 'off'
    pick(value === base ? 'default' : value)?.click()
  }
  group.hidden = true
  group.before(mirror)
}

export function syncPicker(row: HTMLElement): void {
  const picker = row.querySelector<HTMLElement>('.picker')
  if (!picker) return
  const items = choices(row)
  const select = picker.querySelector('select')!
  const toggle = picker.querySelector('input')
  if (toggle) {
    select.selectedIndex = Number(toggle.checked)
    select.disabled = toggle.disabled
  } else if (items.length) select.selectedIndex = items.findIndex(checked)
  if (select.isConnected) syncDropdowns(select)
}

/** Move one choice and stop at either end. A switch turns off to the left and on to the right. */
export function stepRow(row: HTMLElement, dir: number): void {
  const picker = row.querySelector('.picker')
  const select = picker?.querySelector('select')
  const input = row.querySelector('input')
  if (select) {
    if (select.disabled) return
    const options = [...select.options].filter(optionAvailable)
    const index = options.findIndex((option) => option.selected)
    const next = options[index < 0 ? (dir > 0 ? 0 : options.length - 1) : index + dir]
    if (!next) return
    next.selected = true
    select.dispatchEvent(new Event('change', { bubbles: true }))
    return
  }
  const items = choices(row).filter((item) => !item.disabled && item.getClientRects().length)
  if (items.length) {
    const next = items[items.findIndex(checked) + dir]
    if (!next) return
    const id = next.id
    next.click()
    el(id)?.focus({ preventScroll: true })
  } else if (input && !input.disabled) {
    if (input.type === 'checkbox' && input.checked !== dir > 0) input.click()
    if (input.type === 'range') {
      input.stepUp(dir)
      input.dispatchEvent(new Event('input', { bubbles: true }))
      input.dispatchEvent(new Event('change', { bubbles: true }))
    }
  }
}

function defaultText(row: HTMLElement, key: string): string {
  const launch = state.boot.defaultLaunch
  const value = Object.hasOwn(launch, key) ? launch[key as keyof typeof launch] : undefined
  if (typeof value === 'boolean') return switchLabels()[Number(value)]
  if (row.querySelector('[data-slider]')) return formatSliderReadout('default').text
  if (row.querySelector('[data-game-switch]')) return t('Off')
  const option = [...row.querySelectorAll('option')].find((o) => o.value === (value ?? 'default'))
  if (option) return option.textContent ?? ''
  const item = choices(row).find((button) =>
    Object.values(button.dataset).includes(String(value ?? 'default')),
  )
  if (item) return item.textContent?.trim() ?? ''
  if (value != null && value !== '') return String(value)
  return row.querySelector('.revert-btn:not([data-order-revert])') ? t('Auto') : ''
}

export function showRow(row?: HTMLElement): void {
  const info = el('row-info')
  if (!info) return
  delete info.dataset?.preset
  const announcement = el('row-announcement')!
  const previous = document.querySelector('.setting-row.focused')
  previous?.classList.remove('focused')
  const inspector = info.closest<HTMLElement>('.inspector')
  if (inspector && inspector.dataset.rowKey !== row?.dataset.rowKey) {
    inspector.scrollTop = 0
    if (row) inspector.dataset.rowKey = row.dataset.rowKey
    else delete inspector.dataset.rowKey
  }
  if (!row) {
    info.replaceChildren()
    announcement.textContent = ''
    return
  }
  row.classList.add('focused')
  const key = row.dataset.rowKey!
  const copy = settingCopy[key]
  // The Order's own rows are `order:<key>`; its rules and figures go by the plain key.
  const bare = key.replace(/^order:/, '')
  const own = bare === key ? undefined : globalThis.theOrderRules?.rule(bare)
  const hint = own?.locked ? own.note : getFieldDimState(key).offHint
  const original = row.querySelector<HTMLElement>('.setting-desc')?.textContent?.trim()
  // A locked row carries its reason where its words were: The Order has its own.
  const words = hint && original === hint ? globalThis.theOrderRules?.description(key) || undefined : original
  const description = copy?.description ? t(copy.description) : words || t(state.definitions.get(key)?.description ?? '')
  const reason = hint ?? (row.classList.contains('is-dimmed') ? original || t('Unavailable') : '')
  const costs = globalThis.theOrderGraphics?.graphics() ? globalThis.theOrderGraphics!.cost(bare, undefined, reason) : ''
  // The Order's rows carry no tags of their own: the panel says when a change applies.
  const tags = globalThis.theOrderGraphics?.graphics()
    ? [...row.querySelectorAll('.row-tag')].map(tag => tag.textContent?.trim() ?? '') : []
  const applies = tags.map(tag => tag === 'Live' ? 'Applies at once, also while the game runs.'
    : tag === 'Restart' ? 'Applies at the next start of the game.' : tag === 'Beta' ? 'Beta feature.' : tag).filter(Boolean)
  const fallback = defaultText(row, key)
  const fact = key === 'upscaler_mode' ? row.querySelector('select')?.selectedOptions[0]?.textContent : ''
  const input = row.querySelector('input')
  const value = choices(row).find(checked)?.textContent?.trim()
    || row.querySelector('.choice > span:last-of-type')?.textContent?.trim()
    || (input?.type === 'checkbox' ? switchLabels()[Number(input.checked)] : '')
    || input?.getAttribute('aria-valuetext') || input?.value
    || ''
  const label = row.querySelector('.setting-label')?.textContent?.trim() ?? ''
  const summary = value ? label + ' · ' + value : label
  if (announcement.textContent !== summary) announcement.textContent = summary
  info.innerHTML = `<h2>${esc(label)}</h2>
    ${description && description !== reason ? `<p>${esc(description)}</p>` : ''}
    ${fact ? `<p>${esc(fact)}</p>` : ''}
    ${costs}
    ${applies.map(note => `<p>${esc(note)}</p>`).join('')}
    ${reason ? `<p class="reason">${esc(reason)}</p>` : ''}
    ${row.dataset.warning ? `<p class="reason">${esc(row.dataset.warning)}</p>` : ''}
    <button type="button" class="btn sm" id="row-reset" data-row-reset${row.classList.contains('is-modified') ? '' : ' hidden'}>${
      fallback ? tx('Reset to {0}', fallback) : tx('Reset')}</button>`
  for (const extra of row.querySelectorAll('.setting-desc ~ .setting-desc'))
    info.append(extra.cloneNode(true))
  const reset = el<HTMLButtonElement>('row-reset')
  if (reset) {
    reset.disabled = !!row.querySelector('.revert-btn:disabled')
    info.append(reset)
  }
}

export function rowShortcut(event: KeyboardEvent): boolean {
  if (event.ctrlKey || event.altKey || event.metaKey || event.shiftKey) return false
  const target = event.target as HTMLElement
  if (target.closest('input:not([type=range],[type=checkbox]), textarea, :is([contenteditable], :popover-open)'))
    return false
  const key = event.key
  const rows = [...document.querySelectorAll<HTMLElement>('#settings-content .setting-row')].filter(
    (r) => r.getClientRects().length,
  )
  const focused = document.activeElement?.closest<HTMLElement>('#settings-content .setting-row')
  const index = focused ? rows.indexOf(focused) : rows.findIndex((r) => r.classList.contains('focused'))
  const row = target.closest('.looks') ? undefined : rows[index]
  if (!row) {
    // Presets keep left and right. Down enters the list.
    if (key !== 'ArrowDown' || !rows.length) return false
    rows[0].focus({ preventScroll: true })
    rows[0].scrollIntoView({ block: 'nearest' })
    event.preventDefault()
    return true
  }
  if (key === 'Enter' && event.repeat) {
    event.preventDefault()
    return true
  }
  if (focused && !row.classList.contains('focused') && /^(Arrow|Enter|r$)/i.test(key)) showRow(row)
  if (key === 'ArrowUp' || key === 'ArrowDown') {
    const preset = key === 'ArrowUp' && index === 0 && document.querySelector<HTMLElement>('.look[tabindex="0"]')
    const next = preset || rows[(index + (key === 'ArrowUp' ? -1 : 1) + rows.length) % rows.length]
    next.focus({ preventScroll: true })
    next.scrollIntoView({ block: 'nearest' })
  } else if (key.toLowerCase() === 'r') {
    row.querySelector<HTMLButtonElement>('.revert-btn, [data-clear-path]')?.click()
  } else if (key === 'ArrowLeft' || key === 'ArrowRight' || key === 'Enter') {
    if (target.closest('[role=tablist]') && target.matches(':focus-visible')) return false
    if (key !== 'Enter' && !row.querySelector('.picker, .switch, .segmented, input[type=range]')) return false
    if (key === 'Enter' && target.closest('button,select')) return false
    if (key === 'Enter') {
      const list = row.querySelector<HTMLSelectElement>('.picker select')
      const toggle = row.querySelector<HTMLInputElement>('.switch input')
      const action = row.querySelector<HTMLElement>('[data-pick]')
        ?? row.querySelector<HTMLElement>('button:not(.revert-btn, [data-clear-path]), input')
      if (list) {
        if (list.disabled) return false
        const trigger = row.querySelector<HTMLButtonElement>('.picker .dropdown-trigger')
        if (trigger) trigger.click()
        else {
          list.focus({ preventScroll: true })
          list.showPicker?.()
        }
      } else if (toggle) toggle.click()
      else {
        const items = choices(row)
        if (items.length) {
          const enabled = items.filter(item => !item.disabled)
          const current = enabled.find(checked) ?? enabled[0]
          current?.focus({ preventScroll: true })
        } else if (action instanceof HTMLInputElement) action.focus()
        else action?.click()
      }
    } else
      stepRow(
        row,
        (key === 'ArrowLeft' ? -1 : 1) * (document.documentElement.dir === 'rtl' ? -1 : 1),
      )
  } else return false
  event.preventDefault()
  return true
}
