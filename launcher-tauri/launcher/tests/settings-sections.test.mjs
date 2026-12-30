import assert from 'node:assert/strict'
import { readFileSync } from 'node:fs'
import { registerHooks } from 'node:module'
import test from 'node:test'
import { runInNewContext } from 'node:vm'
import ts from 'typescript'
import { settingCopy } from '../src/pages/settings/copy.ts'
import * as controls from '../src/controls.ts'
import { launcherScript, statements } from './launcher-source.mjs'
import { t } from '../src/i18n.ts'
registerHooks({
  resolve(specifier, context, next) {
    return next(specifier.startsWith('.') && !specifier.endsWith('.ts') ? specifier + '.ts' : specifier, context)
  },
})
const { settingsSections } = await import('../src/pages/settings/sections.ts')
const source = path => readFileSync(new URL(path, import.meta.url), 'utf8')
const shipped = JSON.parse(source('../src-tauri/src/setting-definitions.json'))
const supported = JSON.parse(source('../../order-supported.json'))

function runHandlers(context, ...names) {
  const handlers = statements.filter(node => ts.isFunctionDeclaration(node) && names.includes(node.name?.text))
  assert.equal(handlers.length, names.length)
  runInNewContext(launcherScript(handlers.map(node => node.getText().replace(/^export /, '')).join('\n')), context)
}

test('Resolution fallback matches the native catalog and prefers the live definitions', () => {
  const sizes = shipped.find(def => def.key === 'resolution').choices
  assert.equal(sizes.length, 24)
  assert.deepEqual([...controls.resolutionChoices(new Map())].sort(), [...sizes].sort())
  const definitions = new Map([['resolution', { choices: ['1920x1080'] }]])
  assert.deepEqual(controls.resolutionChoices(definitions), ['1920x1080'])
  const groups = controls.resolutionGroups(sizes)
  assert.deepEqual(groups.map(group => group.aspect), ['16:9', '16:10', '21:9', '32:9', '3:2', '4:3'])
  assert.deepEqual(groups.map(group => group.sizes.length), [6, 7, 4, 2, 2, 3])
  assert.equal(controls.aspectGroup(1366, 768), '16:9')
  assert.equal(controls.aspectGroup(1920, 1920), undefined)
  assert.equal(controls.aspectGroup(0, 0), undefined)
})

test('the resolution list groups by aspect, leads with the display and warns about misfits', () => {
  const launch = { resolution: 'default' }
  const saves = []
  const app = {
    ...controls, config: { launch }, hardware: { displayWidth: 3440, displayHeight: 1440 },
    definitions: new Map(), t, tx: t, esc: String, formatChoiceLabel: String, HTMLInputElement: class {},
    saveConfig: async () => saves.push({ ...launch }), refreshSettingsViewPreservingFocus() {},
    launchFields: controls.launchFields,
  }
  runHandlers(app, 'handleLaunchInput', 'setLaunchOptionValue', 'renderResolutionSelectHtml',
    'defaultResolutionLabel', 'resolutionHints', 'resolutionOptions')
  const change = value => app.handleLaunchInput({ reportValidity: () => true, value }, 'resolution')
  const select = () => app.renderResolutionSelectHtml('size')
  assert.match(select(), /<optgroup label="21:9">/)
  assert.equal(select().match(/<option /g).length, 25)
  change('3840x2160')
  assert.deepEqual(saves, [{ resolution: '3840x2160' }])
  assert.match(app.resolutionHints(launch.resolution), /Black bars: 16:9 picture on a 21:9 display.*Larger than display/)
  assert.doesNotMatch(select(), /optgroup|3440x1440|default/)
  change('3440x1440')
  assert.equal(app.resolutionHints(launch.resolution), '')
  change('default')
  assert.equal(launch.resolution, 'default')
  app.hardware = { displayWidth: 2560, displayHeight: 1080 }
  assert.match(select(), /Auto \(1920x1080\)/)
  assert.match(app.resolutionHints('default'), /Black bars: 16:9 picture on a 21:9 display/)
  app.hardware = undefined
  assert.equal(app.resolutionHints('3440x1440'), '')
})

test('every row sits in exactly one section and has a definition or a launch field', () => {
  const keys = settingsSections().flatMap(section => section.keys)
  assert.equal(keys.length, new Set(keys).size)
  const known = new Set([...shipped, ...controls.launchFields].map(item => item.key))
  for (const key of keys) {
    assert.ok(known.has(key), key)
    assert.ok(Object.hasOwn(supported.settings, key), key)
  }
  for (const key of controls.neuralRenderingFields) assert.ok(keys.includes(key), key)
})

test('settings shortcuts follow keyboard focus even after hover and ignore modified keys', () => {
  const handlers = statements.filter(node => ts.isFunctionDeclaration(node) && ['rowShortcut', 'navigate'].includes(node.name?.text))
  const calls = []
  const rows = ['first', 'second', 'hovered'].map(name => ({
    name, classList: { contains: () => name === 'hovered' }, getClientRects: () => [1],
    focus: () => calls.push(name), scrollIntoView() {},
    querySelector: () => ({ click: () => calls.push('reset ' + name) }),
  }))
  const state = {
    document: { documentElement: {}, activeElement: { closest: () => rows[0] }, querySelectorAll: () => rows },
    stepRow: row => calls.push('step ' + row.name), showRow() {},
  }
  runInNewContext(launcherScript(handlers.map(node => node.getText().replace(/^export /, '')).join('\n')), state)
  const event = { target: { closest: () => null }, preventDefault() {} }
  for (const modifier of ['ctrlKey', 'altKey', 'metaKey', 'shiftKey']) {
    for (const key of ['r', 'ArrowRight', 'ArrowDown', 'q', 'e']) {
      const modified = { ...event, key, [modifier]: true }
      assert.equal(state.rowShortcut(modified), false)
      assert.equal(state.navigate(modified), false)
    }
  }
  for (const key of ['r', 'ArrowRight', 'ArrowDown']) assert.ok(state.rowShortcut({ ...event, key }))
  assert.deepEqual(calls, ['reset first', 'step first', 'second'])
})

function enterRow(buttons, list, { querySelector, repeat = false } = {}) {
  const selector = statements.find(node => ts.isFunctionDeclaration(node) && node.name?.text === 'rowShortcut').getSourceFile()
  const source = selector.statements.filter(node => !ts.isImportDeclaration(node))
    .map(node => node.getText().replace(/^export /, '')).join('\n')
  const row = {
    classList: { contains: () => true }, getClientRects: () => [1],
    closest: selector => selector === '#settings-content .setting-row' ? row : null,
    querySelector: querySelector ?? (selector => selector === '.picker select' ? list : selector.includes('button:not') ? buttons[0] : null),
    querySelectorAll: selector => selector === '[role=radio], .theme-chip' ? buttons : [],
  }
  const app = { document: { activeElement: row, querySelectorAll: () => [row] }, HTMLInputElement: class {} }
  runInNewContext(launcherScript(source), app)
  app.rowShortcut({ target: row, key: 'Enter', repeat, preventDefault() {} })
}

test('Enter opens only enabled native pickers', () => {
  const calls = []
  const list = {
    disabled: true, focus() { calls.push('focus') },
    showPicker() {
      if (this.disabled) throw new DOMException('Disabled', 'InvalidStateError')
      calls.push('show')
    },
  }
  enterRow([], list)
  assert.deepEqual(calls, [])
  list.disabled = false
  enterRow([], list)
  assert.deepEqual(calls, ['focus', 'show'])
})

test('setting announcements include just the label and value while the visible description stays available', () => {
  const page = source('../src/pages/settings.ts')
  assert.match(page, /id="row-info"><\/div>/)
  assert.match(page, /id="row-announcement"[^>]*aria-live="polite"/)
  const fn = statements.find(node => ts.isFunctionDeclaration(node) && node.name?.text === 'showRow')
  const inspector = { dataset: {}, scrollTop: 100 }
  const info = { closest: () => inspector, append() {} }, live = {}
  const s = {
    el: id => id === 'row-info' ? info : live, document: { querySelector: () => null },
    settingCopy: { gamma: { description: 'Override active.' } }, getFieldDimState: () => ({}),
    t: String, tx: String, esc: String, defaultText: () => '', choices: () => [{ textContent: 'Off' }], checked: () => true,
  }
  runInNewContext(launcherScript(fn.getText().replace(/^export /, '')), s)
  const row = { dataset: { rowKey: 'gamma' }, classList: { add() {}, contains: () => false },
    querySelector: selector => selector === '.setting-label' ? { textContent: 'Gamma' } : null,
    querySelectorAll: () => [] }
  s.showRow(row)
  assert.equal(live.textContent, 'Gamma · Off')
  assert.match(info.innerHTML, /Override active/)
  assert.equal(inspector.scrollTop, 0)
  inspector.scrollTop = 50
  s.showRow({ ...row })
  assert.equal(inspector.scrollTop, 50)
  s.settingCopy.hdr = { description: 'Different row.' }
  s.showRow({ ...row, dataset: { rowKey: 'hdr' } })
  assert.equal(inspector.scrollTop, 0)
})

test('settings redraw stays at the top and keeps the selected row in place once scrolled', () => {
  const row = top => ({ dataset: { rowKey: 'frame_warp' }, getBoundingClientRect: () => ({ top, bottom: top + 40 }) })
  let next = row(290)
  const host = {
    dataset: { viewKey: 'graphics' }, scrollTop: 0, setAttribute() {}, addEventListener() {},
    getBoundingClientRect: () => ({ top: 100, bottom: 300, height: 200 }),
    querySelector: selector => selector === '.setting-row.focused' ? row(250) : null,
  }
  const s = {
    settingsTab: 'graphics', definitions: new Map(),
    el: id => id === 'settings-content' ? host : {}, settingsSections: () => [{ id: 'graphics', keys: [] }],
    renderSection: () => '',
    document: {
      createDocumentFragment: () => ({ append() {} }),
      createElement: () => ({ querySelectorAll: () => [] }),
    },
    replaceSettingsRows: () => next, syncSettingsRows() {}, showRow() {},
    drawGraphicsTop() {}, showPreset() {}, drawVramCard() {},
    focusRow() {}, updateSyncPill() {}, updateChrome() {},
  }
  runHandlers(s, 'drawSettingsTabContent')
  s.drawSettingsTabContent()
  assert.equal(host.scrollTop, 0, 'first mount keeps the presets visible')
  s.drawSettingsTabContent()
  assert.equal(host.scrollTop, 0, 'a redraw does not move the page from the top')
  host.scrollTop = 30
  s.drawSettingsTabContent()
  assert.equal(host.scrollTop, 70, 'already scrolled views retain the relative row offset')
})

test('sliders keep pointer capture during input and restore focus when dependent rows refresh on commit', () => {
  for (const key of ['upscaler_sharpening']) {
    let renders = 0, counts = 0, focused
    const slider = () => ({
      id: 'setting-' + key, dataset: { slider: key }, setAttribute() {}, style: { setProperty() {} },
      classList: { toggle() {} }, closest: () => null,
      focus(options) { assert.equal(options.preventScroll, true); focused = this },
    })
    const initial = slider()
    let current = initial
    const host = { contains: node => node === current, replaceChildren() { current = slider() } }
    const s = {
      closeDropdown() {}, syncDropdowns() {}, dropdownTarget: field => field,
      tab: 'Settings', CSS: { escape: String }, HTMLElement: Object,
      document: { querySelector: () => current, activeElement: initial },
      el: id => id === current.id ? current : null, settingValue: () => 'default',
      formatSliderReadout: () => ({ index: 3, text: 'Auto', isDefault: true, pct: 30 }),
      syncSettingsRows() { counts++ },
      drawSettingsTabContent() { renders++; s.replaceContent(host, {}) },
    }
    runHandlers(s, 'syncSliderInPlace', 'refreshSettingsViewPreservingFocus', 'replaceContent')
    s.syncSliderInPlace(key)
    s.syncSliderInPlace(key)
    assert.equal(renders, 0)
    assert.equal(counts, 2)
    assert.equal(current, initial)
    initial.onchange()
    assert.equal(renders, 1)
    assert.notEqual(current, initial)
    assert.equal(focused, current)
  }
})

test('index.html avoids inline <style> tags and Tauri CSP explicitly allows style-src-attr so VRAM bar inline styles always apply', () => {
  const html = source('../index.html')
  const tauriConf = JSON.parse(source('../src-tauri/tauri.conf.json'))
  assert.doesNotMatch(html, /<style[\s>]/i)
  assert.match(html, /<link\s+rel="stylesheet"\s+href="\/boot-splash\.css"/)
  assert.match(tauriConf.app.security.csp, /style-src-attr\s+'unsafe-inline'/)
})
