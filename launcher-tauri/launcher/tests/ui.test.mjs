import assert from 'node:assert/strict'
import { registerHooks } from 'node:module'
import test from 'node:test'
import {
  automaticSwitchOptions, isBinarySwitchDef, launchFields, segmentedGameControls, gameSwitchOff,
} from '../src/controls.ts'
import { setLanguage, t } from '../src/i18n.ts'

// Vite resolves extensionless local modules. Keep the tests independent of Tauri.
registerHooks({
  resolve(specifier, context, next) {
    return next(specifier.startsWith('./locales/') || specifier === './i18n' ? specifier + '.ts' : specifier, context)
  },
})
const { navigationIndex, renderChoices, renderSwitch, esc } = await import('../src/ui.ts')

test('binary switches preserve the exact Off writes and never absorb an Auto position', () => {
  assert.equal(gameSwitchOff.neural_rendering, 'off')
  assert.equal(gameSwitchOff.frame_warp, 'off')
  assert.equal(gameSwitchOff.motion_blur, undefined)
  assert.equal(isBinarySwitchDef({ choices: ['off', 'on'] }), true)
  assert.equal(isBinarySwitchDef({ choices: ['off', 'on', 'boost'] }), false)
  assert.deepEqual(automaticSwitchOptions.map(opt => opt.value), ['default', 'off', 'on'])
  assert.deepEqual(segmentedGameControls.motion_blur, automaticSwitchOptions)
  for (const field of launchFields.filter(f => f.control === 'toggle')) {
    const html = renderSwitch('option', field.key, field.label, true)
    assert.ok(html.includes(`id="option-${field.key}" data-option="${field.key}"`))
    assert.ok(html.includes(`aria-label="${esc(field.label)}" checked`))
    assert.match(html, /type="checkbox" role="switch"/)
  }
  const disabled = renderSwitch('game-switch', 'frame_warp', 'Frame warp', false, true)
  assert.match(disabled, /id="setting-frame_warp" data-game-switch="frame_warp"/)
  assert.match(disabled, / disabled>/)
  assert.doesNotMatch(disabled, / checked/)
})

test('one enabled radio is tabbable even with an unavailable or unknown selection', () => {
  const options = [
    { value: 'default', matches: ['default', 'off'], label: 'Off' },
    { value: '2x', label: '2×' },
    { value: '3x', label: '3×', disabled: true, title: 'A & B' },
  ]
  for (const [value, selected, entry] of [['off', 0, 0], ['2x', 1, 1], ['3x', 2, 0], ['unknown', -1, 0]]) {
    const html = renderChoices('setting', 'frame_generation', 'Frame generation', value, options)
    const buttons = html.match(/<button[^>]*>/g)
    assert.equal(buttons.length, 3)
    assert.match(html, /role="radiogroup" aria-label="Frame generation"/)
    assert.doesNotMatch(html, /aria-pressed/)
    assert.match(buttons[2], /title="A &amp; B" disabled/)
    for (const [i, button] of buttons.entries()) {
      assert.ok(button.includes('role="radio"'))
      assert.ok(button.includes(`aria-checked="${i === selected}"`))
      assert.ok(button.includes(`tabindex="${i === entry ? 0 : -1}"`))
      assert.ok(button.includes(`data-seg-value="${options[i].value}"`))
    }
  }
  const disabled = renderChoices('setting', 'frame_generator', 'Frame generator', 'default', options, true)
  assert.doesNotMatch(disabled, /tabindex="0"/)
  assert.equal(disabled.match(/ disabled>/g).length, 3)
})

test('arrow navigation wraps and mirrors only horizontal keys in RTL', () => {
  for (const rtl of [false, true]) {
    const move = (key, index) => navigationIndex(key, index, 4, rtl)
    assert.equal(move('ArrowLeft', 0), rtl ? 1 : 3)
    assert.equal(move('ArrowRight', 3), rtl ? 2 : 0)
    assert.equal(move('ArrowUp', 0), 3)
    assert.equal(move('ArrowDown', 3), 0)
    assert.equal(move('Home', 2), 0)
    assert.equal(move('End', 2), 3)
    for (const key of ['Tab', 'Enter', ' ', 'Escape']) assert.equal(move(key, 1), null)
  }
  assert.equal(navigationIndex('Home', -1, 0, false), null)
})

test('Arabic labels and console data bindings survive shared rendering', async () => {
  globalThis.document = { documentElement: {} }
  await setLanguage('ar', null)
  try {
    const toggle = renderSwitch('game-switch', 'motion_blur', 'Motion blur', true)
    assert.ok(toggle.includes(`aria-label="${esc(t('Motion blur'))}"`))
    assert.match(toggle, /data-game-switch="motion_blur"/)
    assert.match(toggle, /\p{Script=Arabic}/u)
    const group = renderChoices('log-filter', 'console', 'Console output filter', 'all', [
      { value: 'all', label: 'All', count: 42 },
    ])
    assert.ok(group.includes(`aria-label="${esc(t('Console output filter'))}"`))
    assert.match(group, /data-log-filter="all"/)
    assert.match(group, /id="log-count-all">42</)
  } finally {
    await setLanguage('en', null)
    delete globalThis.document
  }
})
