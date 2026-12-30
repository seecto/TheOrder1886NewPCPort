import assert from 'node:assert/strict'
import { readFileSync } from 'node:fs'
import test from 'node:test'
import vm from 'node:vm'
import ts from 'typescript'
import { launcherScript, statements } from './launcher-source.mjs'

// The Order's rules themselves are tested in crates/order-settings; this is how the screens use them.
const list = JSON.parse(readFileSync(new URL('../../order-supported.json', import.meta.url), 'utf8'))
const named = names => names.map(name => {
  const found = statements.find(node => (ts.isFunctionDeclaration(node) && node.name?.text === name)
    || (ts.isVariableStatement(node) && node.declarationList.declarations.some(d => d.name.getText() === name)))
  assert.ok(found, name)
  return found.getText()
}).join('\n')

function screens(rules, values = {}) {
  const context = { list, real: { rules, own: { ao_power: '2.0' }, defaults: { ao_power: '1.2' } },
    values: { 'order.rules': JSON.stringify(rules), ...values }, config: { launch: {} }, pendingSettingWrites: {},
    t: text => text, isNvidiaGpu: () => true, friendlyDescriptions: {} }
  context.state = context
  vm.createContext(context)
  vm.runInContext(launcherScript(`var parsed = { text: '', rules: {} }
    ${named(['orderRule', 'orderShown', 'orderBlocked', 'orderDescription', 'escape', 'row'])}
    globalThis.theOrderRules = { rule: orderRule, shown: orderShown, blocked: orderBlocked, description: orderDescription }
    function orderGraphics() {}
    ${named(['orderText', 'orderRuntimeButton', 'orderWhy'])}
    globalThis.theOrderGraphics = { why: orderWhy }
    ${named(['getFieldDimState', 'flushSettingWrites'])}
    ${named(['renderLaunchFieldRow']).replace(/^export /gm, '')}`), context)
  return context
}

const rule = extra => ({ value: null, locked: false, note: '', blocked: {}, ...extra })

test('a locked row is dimmed with its reason and shows what the game gets', () => {
  const at = screens({ frame_warp: rule({ value: 'off', locked: true, note: 'Set Frame generation to Off.' }),
    reflex: rule({ note: 'Reflex stays on.', blocked: { off: 'Reflex stays on.' } }) })
  assert.deepEqual({ ...at.getFieldDimState('frame_warp') }, { disabled: true, offHint: 'Set Frame generation to Off.' })
  assert.equal(at.theOrderRules.shown('frame_warp'), 'off')
  assert.equal(at.getFieldDimState('reflex').disabled, false)
  assert.equal(at.theOrderRules.blocked('reflex', 'off'), ' disabled title="Reflex stays on."')
  assert.equal(at.theOrderRules.blocked('reflex', 'on'), '')
  // A supported row with no rule is free, whatever the launcher would say about it.
  assert.equal(at.getFieldDimState('upscaler_sharpener').disabled, false)
})

test('the DLSS 5 selector follows the neural rendering row and has a description', () => {
  const at = screens({}, { dlss5: 'builtin' })
  assert.equal(at.theOrderRules.shown('dlss5'), 'builtin')
  assert.equal(at.theOrderRules.shown('vsync'), undefined)
  assert.ok(at.theOrderRules.description('dlss5'))
})

test('The Order tab disables a locked setting and says why', () => {
  const spec = list.own.find(s => s.key === 'ao_power')
  const locked = screens({ ao_power: rule({ locked: true, note: 'Turn Ambient occlusion on first.' }) }).row(spec)
  assert.match(locked, /is-dimmed/)
  assert.match(locked, / disabled>/)
  assert.ok(locked.includes(spec.desc) && locked.includes('Turn Ambient occlusion on first.'))
  assert.doesNotMatch(screens({}).row(spec), /disabled/)
})

// Sharpness raised from Off: the filter stayed greyed, since the controls were drawn before the
// save returned the new rules and nothing drew them again.
test('rules that come back with a save redraw the controls', async () => {
  const off = { upscaler_sharpener: rule({ locked: true, note: 'Sharpness is off. Raise Sharpness to choose a filter.' }) }
  for (const held of [false, true]) {
    const at = screens(off, { upscaler_sharpening: 'off' })
    const drawn = []
    Object.assign(at, {
      pendingSettingWrites: {}, settingsQueue: Promise.resolve(), settingsRequest: 0, savingCount: 0,
      config: { launch: {}, paths: { dataDir: 'x' }, activeProfile: 'Profile 1' }, definitions: new Map(),
      window: { clearTimeout() {} }, document: { querySelector: () => held ? {} : null },
      updateSyncPill() {}, flashSaved() {}, reportSaveFailure: assert.fail,
      invoke: async () => ({ 'order.rules': '{}', upscaler_sharpening: '0.2' }),
      refreshSettingsViewPreservingFocus: () => drawn.push(at.getFieldDimState('upscaler_sharpener').disabled),
    })
    // What the slider does: the value at once, the old rules until the save is back.
    at.values.upscaler_sharpening = at.pendingSettingWrites.upscaler_sharpening = '0.2'
    assert.equal(at.getFieldDimState('upscaler_sharpener').disabled, true)
    await at.flushSettingWrites()
    assert.equal(at.getFieldDimState('upscaler_sharpener').disabled, false)
    // While the slider is still held, letting go draws it instead.
    assert.deepEqual(drawn, held ? [] : [false])
  }
})

test('the frame generation type is locked on a release with DLSS alone, and says why', () => {
  assert.deepEqual(list.settings.frame_generator, ['dlss', 'fsr'])
  const note = 'Only DLSS frame generation is supported yet. Other types are not supported yet.'
  const at = screens({ frame_generator: rule({ value: 'dlss', locked: true, note }) })
  assert.equal(at.theOrderRules.shown('frame_generator'), 'dlss')
  assert.deepEqual({ ...at.getFieldDimState('frame_generator') }, { disabled: true, offHint: note })
})

// Rows nothing carries to the game show what the port does, not the stored choice.
test('rows the game does not take show the truth, locked, with the reason', () => {
  const locked = value => rule({ value, locked: true, note: 'Not supported yet.' })
  const at = screens({ vsync: locked('off') }, { upscaler: 'dlss' })
  const drawn = []
  Object.assign(at, {
    icons: {}, esc: text => String(text), tx: text => text, isLaunchModified: () => false,
    renderSwitch: (kind, key, label, checked, disabled) => drawn.push([key, checked, disabled]),
    config: { launch: { vsync: true } },
  })
  const html = at.renderLaunchFieldRow({ key: 'vsync', label: 'VSync', description: '', control: 'toggle' })
  // Off and locked, though the stored choice is on.
  assert.deepEqual(drawn, [['vsync', false, true]])
  assert.match(html, /is-dimmed/)
  assert.ok(html.includes('Not supported yet.'))
  assert.equal(at.config.launch.vsync, true)
})

test('motion blur offers levels where the release scales it, else off and on', () => {
  const at = vm.createContext({})
  vm.runInContext(launcherScript(named(['orderBlurOptions'])), at)
  assert.deepEqual([...at.orderBlurOptions(true).map(o => o.value)], list.settings.motion_blur)
  assert.deepEqual([...at.orderBlurOptions(false).map(o => `${o.value}:${o.label}`)], ['off:Off', 'high:On'])
})

test('a slider at its default is not marked modified, however the number is written', () => {
  const spec = list.own.find(s => s.key === 'ao_power')
  const at = screens({})
  at.real.own.ao_power = '2'
  at.real.defaults.ao_power = '2.0'
  assert.doesNotMatch(at.row(spec), /is-modified|data-order-revert/)
  at.real.own.ao_power = '2.5'
  assert.match(at.row(spec), /is-modified/)
})
