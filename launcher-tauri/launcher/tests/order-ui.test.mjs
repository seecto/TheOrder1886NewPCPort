import assert from 'node:assert/strict'
import { readFileSync } from 'node:fs'
import test from 'node:test'
import { runInNewContext } from 'node:vm'
import ts from 'typescript'
import { launcherScript, modules } from './launcher-source.mjs'
import { orderChoice, orderValue, orderKeeps, orderHardware, orderMain, orderTabOf, ORDER_PAGES, ORDER_SYSTEM, ORDER_TABS, FRAMING, framingChanges, framingValue } from '../src/order-ui.ts'

const supported = JSON.parse(readFileSync(new URL('../../order-supported.json', import.meta.url))).settings
const idle = {
  known: true, prepared: false, preparing: false, share: null, starting: false, running: false, stopping: false,
}
const button = change => orderMain({ ...idle, ...change })

test('one button: prepare the shaders, preparing, play, stop the game', () => {
  assert.deepEqual(button({}), { action: 'prepare', label: 'Prepare shaders' })
  assert.deepEqual(button({ preparing: true }), { action: null, label: 'Preparing shaders…' })
  assert.deepEqual(button({ preparing: true, share: 40 }), { action: null, label: 'Preparing shaders 40%' })
  assert.deepEqual(button({ prepared: true }), { action: 'play', label: 'Play' })
  assert.deepEqual(button({ prepared: true, starting: true }), { action: null, label: 'Starting…' })
  assert.deepEqual(button({ prepared: true, running: true }), { action: 'stop', label: 'Stop game' })
  assert.deepEqual(button({ running: true, stopping: true }), { action: null, label: 'Stopping…' })
})

test('the game cannot be started before every preparation step is done', () => {
  for (const change of [
    { known: false }, { known: false, prepared: true }, {}, { preparing: true },
    // A stamp left from before does not count while the shaders are being made again.
    { preparing: true, prepared: true }, { preparing: true, running: true },
  ]) assert.notEqual(button(change).action, 'play', JSON.stringify(change))
})

test('The Order has two pages, three settings tabs and no page it does not fill', () => {
  assert.deepEqual(ORDER_PAGES, ['Settings', 'System'])
  assert.deepEqual(ORDER_TABS, ['graphics', 'display', 'advanced'])
  assert.deepEqual(ORDER_SYSTEM, ['Health', 'Runtimes', 'Logs'])
})

test('a row is shown only when it can change something', () => {
  for (const key of ['language', 'gameDir', 'cacheDir', 'upscaler', 'upscaler_mode', 'frame_generation']) {
    assert.ok(orderKeeps(key, supported), key)
  }
  for (const key of ['aspectRatio', 'uiScale', 'theme', 'useMfgUnlocker', 'asyncCompute', 'gameLanguage']) {
    assert.ok(!orderKeeps(key, supported), key)
  }
})

test("The Order's own settings are spread over Graphics, Display and Advanced", () => {
  const tab = (key, group) => orderTabOf({ key, group })
  assert.equal(tab('ao', 'Ambient occlusion'), 'graphics')
  assert.equal(tab('ao_rays', 'Ambient occlusion'), 'advanced')
  assert.equal(tab('presentation_filter', 'Picture'), 'display')
  assert.equal(tab('aspect_ratio', 'Picture'), 'display')
  assert.equal(tab('frames_queued', 'Performance'), 'advanced')
  assert.equal(tab('mouse_look', 'Controls'), 'advanced')
})

// The arrows step the list behind a picker. A choice the game does not take used to stay in that
// list: one press moved onto it, the launcher refused it and the old value came back.
const fn = (file, name) => modules.find(module => module.fileName === file).statements
  .find(node => ts.isFunctionDeclaration(node) && node.name.text === name)
  .getText().replace(/^export /, '')
const script = launcherScript([
  fn('dropdown.ts', 'optionAvailable'), fn('pages/settings/selector.ts', 'stepRow'), fn('order-mode.ts', 'choices'),
].join('\n'))

function picker(key, values, current, made = false, matches = undefined) {
  let selected = values.indexOf(current)
  const sent = []
  const options = values.map((value, at) => ({
    // A list made for a row of buttons holds their positions.
    value: made ? String(at) : value, hidden: false, disabled: false, closest: () => null,
    get selected() { return selected === at },
    set selected(on) { if (on) selected = at },
  }))
  const select = {
    disabled: false, options, classList: { contains: name => made && name === 'choice-list' },
    dispatchEvent: () => sent.push(values[selected]),
  }
  const row = { querySelector: query => query === '.picker' ? { querySelector: () => select } : query === '.picker select' ? select : null }
  const state = {
    orderChoice, orderValue, list: { settings: supported }, Event: class {}, row,
    segmentedGameControls: { [key]: [{ value: 'default', matches }] },
  }
  runInNewContext(script, state)
  const items = values.map(value => ({ dataset: { segValue: value } }))
  runInNewContext('choices', state)(row, key, items)
  return { step: dir => state.stepRow(row, dir), value: () => values[selected], saves: () => items[selected].dataset.segValue, sent }
}

for (const made of [false, true]) {
  test(`picker arrows move between the choices the game takes (${made ? 'row of buttons' : 'list'})`, () => {
    const mode = picker('upscaler_mode',
      ['default', 'native', 'ultra quality', 'quality', 'balanced', 'performance', 'ultra performance'], 'native', made)
    mode.step(1)
    assert.equal(mode.value(), 'quality')
    mode.step(1)
    assert.equal(mode.value(), 'balanced')
    mode.step(-1)
    mode.step(-1)
    assert.equal(mode.value(), 'native')
    // Nothing the game takes lies further left.
    mode.step(-1)
    assert.equal(mode.value(), 'native')
    assert.deepEqual(mode.sent, ['quality', 'balanced', 'quality', 'native'])
  })
}

test('frame generation steps from Off to 2x', () => {
  const generation = picker('frame_generation', ['default', 'off', '2x', '3x', '4x'], 'off')
  generation.step(1)
  assert.equal(generation.value(), '2x')
  assert.deepEqual(generation.sent, ['2x'])
})

// The launcher spells one value of a row "default". To The Order that is the release's own value, so
// Borderless used to save "windowed" and could not be chosen at all.
test('a button saves the value it shows, not the release default', () => {
  for (const [key, shown, value] of [
    ['display_mode', 'windowed', 'borderless'], ['frame_generation', '2x', 'off'],
    ['anisotropic_filtering', 'off', 'on'],
  ]) {
    const row = picker(key, ['default', shown], shown, true, ['default', value])
    row.step(-1)
    assert.equal(row.saves(), value, key)
  }
  // "Auto" that names no value of its own stays out of the way.
  const generator = picker('frame_generator', ['default', 'dlss', 'fsr'], 'dlss', true)
  generator.step(-1)
  assert.equal(generator.saves(), 'dlss')
  // Where The Order takes "default" itself, it stays.
  assert.equal(orderValue('neural_rendering_style', 'default', supported, ['default', 'natural']), 'default')
})

test('the block about this PC is one, without repeats, and loses nothing', () => {
  const own = [['gpu', 'Graphics', 'RTX 5080'], ['vram', 'VRAM', '16 GB'], ['driver', 'Driver', '621.14'],
    ['cpu', 'CPU', '24 threads'], ['os', 'OS', 'Windows 11']]
  assert.deepEqual(orderHardware(own, []), own)
  const found = [['Game renders on', 'NVIDIA RTX 5080, 15.9 GB'], ['Also installed', 'AMD Radeon'],
    ['Processor', 'Ryzen, 12 cores, 24 threads'], ['System memory', '31.9 GB, 20 GB free'],
    ['Display', '3840 x 2160'], ['NVIDIA files', 'DLSS'], ['Something new', 'x']]
  assert.deepEqual(orderHardware(own, found).map(([key]) => key), ['Game renders on', 'driver', 'Also installed',
    'Processor', 'System memory', 'Display', 'os', 'NVIDIA files', 'Something new'])
})

test('Parameters starts with this PC and ends with the key bindings', () => {
  const source = readFileSync(new URL('../src/pages/system.ts', import.meta.url), 'utf8')
  const page = source.slice(source.indexOf('function renderParameters'), source.indexOf('function renderSetup()'))
  const at = text => page.indexOf(text)
  assert.ok(at('renderHardware()') > 0 && at('renderHardware()') < at('renderLanguageRow()'))
  assert.ok(at("renderPathSettingRow('bindings')") > at('open-logs'))
  assert.ok(at("renderPathSettingRow('bindings')") > at('theOrderRuntimes'))
})

test('Framing is one choice over the aspect and the bar fill, and only 16:9 warns', () => {
  for (const [value, , help, warning] of FRAMING) {
    assert.equal(framingValue(framingChanges(value)), value)
    assert.ok(help)
    assert.equal(Boolean(warning), value === '16:9')
  }
  assert.equal(framingValue({}), 'original')
  assert.deepEqual(framingChanges('default'), { aspect_ratio: 'default', bar_fill: 'default' })
})
