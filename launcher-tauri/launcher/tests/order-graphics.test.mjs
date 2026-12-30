import assert from 'node:assert/strict'
import test from 'node:test'
import vm from 'node:vm'
import ts from 'typescript'
import { launcherScript, statements } from './launcher-source.mjs'

// The presets and their numbers are tested in crates/order-settings; this is how the screens use them.
const named = names => names.map(name => {
  const found = statements.find(node => (ts.isFunctionDeclaration(node) && node.name?.text === name)
    || (ts.isVariableStatement(node) && node.declarationList.declarations.some(d => d.name.getText() === name)))
  assert.ok(found, name)
  return found.getText().replace(/^export /, '')
}).join('\n')

const KEYS = ['resolution', 'upscaler', 'upscaler_mode', 'dlssPreset', 'ray_traced_ambient', 'frame_generation']
const PRESETS = [['max-fps', 'Max FPS'], ['performance', 'Performance'], ['balanced', 'Balanced'], ['quality', 'Quality'],
  ['ultra', 'Ultra Quality']]

function graphics(extra = {}) {
  const values = id => ({ resolution: '3840x2160', upscaler: 'dlss', upscaler_mode: id === 'quality' ? 'native' : 'balanced',
    dlssPreset: 'K', ray_traced_ambient: 'default', frame_generation: '2x' })
  const meter = (low, high, budget) => ({ low, high, budget, limit: budget, total: budget, verdict: 'fits',
    parts: [{ key: 'ambient_occlusion', label: 'Ambient occlusion', low, typical: low, high, basis: 'calculated' },
      { key: 'ray_traced_ambient', label: 'Ray-tracing scene memory', low: null, typical: null, high: null, basis: 'unknown' }],
    notes: ['A note.'] })
  return {
    active: 'quality', base: null, machine: { gpu: 'NVIDIA GeForce RTX 5080' },
    presets: PRESETS.map(([id, label]) => ({ id, label, hint: `${label} hint.`, values: values(id),
      facts: [['Draws', '3840 x 1600, DLAA']], vram: [5000, 9000], ms: [11, 16, 21], same_as: null })),
    vram: meter(5268, 8965, 14185), ram: meter(10437, 12037, 13824),
    frame: { low: 11.4, typical: 16.6, high: 21.1, cap: 60, times: 2, fps: [47.4, 60], verdict: 'tight',
      parts: [{ key: 'reflections', label: 'Reflections', low: 1, typical: 1.2, high: 1.4, basis: 'measured' }],
      notes: ['Estimate from recordings on an RTX 5080.', 'GPU limit only.'] },
    settings: {
      reflections: { mode: 'has', against: null, vram: [320, 320], ram: null, ms: [1, 1.2, 1.4], vram_level: 'Low',
        ram_level: null, gpu_level: 'Medium', cpu_level: 'Low', vram_basis: 'calculated', ram_basis: null,
        ms_basis: 'measured', note: '' },
      upscaler_mode: { mode: 'difference', against: 'Ultra performance', vram: [2000, 2100], ram: [0, 0], ms: null,
        vram_level: 'High', ram_level: 'Low', gpu_level: null, cpu_level: 'Low', vram_basis: 'calculated',
        ram_basis: 'estimated', ms_basis: null, note: '' },
      film_grain: { mode: 'none', against: null, vram: null, ram: null, ms: null, vram_level: null, ram_level: null,
        gpu_level: null, cpu_level: 'Low', vram_basis: null, ram_basis: null, ms_basis: null, note: 'Not measured.' },
    },
    stored: { ...Object.fromEntries(KEYS.map(key => [key, 'default'])), preset: 'default', preset_base: 'default' },
    ...extra,
  }
}

function screens(found = graphics()) {
  const sent = []
  const context = {
    values: { 'order.graphics': JSON.stringify(found) }, config: { launch: { resolution: '1920x1080', dlssPreset: 'M', dlss5: 'off' },
      paths: { dataDir: 'x' }, activeProfile: 'Profile 1', profiles: {} }, settingsLoaded: true, hardwarePending: false,
    editingProfile: undefined, settingsQueue: Promise.resolve(), settingsRequest: 0, savingCount: 0,
    pendingSettingWrites: {}, hardware: { vramBytes: 8 * 2 ** 30 }, tab: 'Settings', icons: { chevron: '' },
    tx: text => text, t: text => text, sent, notices: [], events: [],
    flushSettingWrites: async () => {}, reportSaveFailure: assert.fail, refreshSettingsViewPreservingFocus: () => {},
    setNotice: text => context.notices.push(text),
    window: { dispatchEvent: event => context.events.push(event.type) }, CustomEvent: class { constructor(type) { this.type = type } },
    invoke: async (command, args) => {
      if (command === 'order_profiles') return ['Profile 1', ['Default', 'Profile 1']]
      if (command === 'order_running') return false
      sent.push([command, args.changes])
      const after = graphics({ active: args.changes.preset === 'default' ? 'custom' : args.changes.preset,
        stored: { ...found.stored, ...args.changes } })
      return { 'order.graphics': JSON.stringify(after), resolution: '3840x2160', dlssPreset: 'K', dlss5: 'off' }
    },
  }
  context.state = context
  vm.createContext(context)
  vm.runInContext(launcherScript(`var orderParsed = { text: '' }, orderUndo, orderBasisWords
    ${named(['orderGraphics', 'orderText', 'orderSpan', 'orderGb', 'orderCost', 'orderWhy', 'orderRuntimeButton', 'orderMeter', 'orderMeters',
      'orderPanel', 'orderSave', 'orderRedraw', 'applyOrderPreset', 'canUndoOrderPreset', 'undoOrderPreset'])}
    orderBasisWords = ${named(['orderBasisWords']).replace(/^[^=]*=/, '')}
    globalThis.theOrderGraphics = { graphics: orderGraphics, cost: orderCost, why: orderWhy, meters: orderMeters, panel: orderPanel,
      apply: applyOrderPreset, undo: undoOrderPreset, canUndo: canUndoOrderPreset }
    ${named(['presetControls'])}`), context)
  return context
}

const cards = at => at.presetControls(at.theOrderGraphics.graphics())
const apply = (at, id) => at.theOrderGraphics.apply(id)
const undoPreset = at => at.theOrderGraphics.undo()

const checked = html => [...html.matchAll(/data-profile="([^"]+)" (?:title="[^"]*" )?aria-checked="true"/g)].map(m => m[1])

test('six preset cards, the active one checked, Custom ready to take it over', () => {
  const at = screens()
  const { group, undo } = cards(at)
  const profiles = [...group.matchAll(/data-profile="([^"]+)"/g)].map(m => m[1])
  assert.deepEqual(profiles, ['max-fps', 'performance', 'balanced', 'quality', 'ultra', 'custom'])
  assert.deepEqual(checked(group), ['quality'])
  assert.ok(group.includes('title="Keep these settings and change them one by one"'))
  assert.doesNotMatch(group.slice(group.indexOf('graphics-custom')), /disabled/)
  assert.equal(undo, '')
  // Custom itself is checked once the profile is a mix.
  const mix = cards(screens(graphics({ active: 'custom', base: 'quality' }))).group
  assert.match(mix, /data-profile="custom" aria-checked="true"/)
  assert.doesNotMatch(mix, /data-profile="(quality|ultra)"[^>]*aria-checked="true"/)
})

test('a card sends one save with the preset and the launch fields follow the answer', async () => {
  const at = screens()
  apply(at, 'ultra')
  await new Promise(resolve => setTimeout(resolve, 10))
  assert.equal(at.sent.length, 1)
  const [command, changes] = at.sent[0]
  assert.equal(command, 'save_settings')
  assert.equal(changes.preset, 'ultra')
  // "default" goes along, so a stored value the preset does not want is dropped.
  assert.equal(changes.ray_traced_ambient, 'default')
  assert.deepEqual({ ...at.config.launch }, { resolution: '3840x2160', dlssPreset: 'K', dlss5: 'off' })
  assert.ok(at.events.includes('order-profile'))
  assert.equal(at.theOrderGraphics.canUndo(), true)
  undoPreset(at)
  await new Promise(resolve => setTimeout(resolve, 10))
  assert.equal(at.sent.length, 2)
  assert.equal(at.sent[1][1].preset, 'default')
  assert.equal(at.theOrderGraphics.canUndo(), false)
})

test('Custom keeps the values and names the preset it started from', async () => {
  const at = screens()
  apply(at, 'custom')
  await new Promise(resolve => setTimeout(resolve, 10))
  const changes = at.sent[0][1]
  assert.equal(changes.preset, 'custom')
  assert.equal(changes.preset_base, 'quality')
  assert.equal(changes.upscaler_mode, 'native')
  assert.ok(!Object.values(changes).includes('default'))
  assert.match(screens(graphics({ active: 'custom', base: 'quality' })).theOrderGraphics.panel().html, /Based on Quality\./)
  assert.match(screens(graphics({ active: 'custom' })).theOrderGraphics.panel().html, /This release's own settings\./)
})

const settle = () => new Promise(resolve => setTimeout(resolve, 10))
/** An edit still waiting in the queue, saved as `found` by the next flush. */
function pending(at, found) {
  at.flushSettingWrites = async () => {
    at.values = { 'order.graphics': JSON.stringify(found) }
    at.flushSettingWrites = async () => {}
  }
}

test('a waiting edit is saved before a card, Custom or Undo reads the settings', async () => {
  // Custom: the edit made the profile a mix, so the preset's old values must not go over it.
  const custom = screens()
  pending(custom, graphics({ active: 'custom', base: 'quality' }))
  apply(custom, 'custom')
  await settle()
  assert.deepEqual(custom.sent, [])

  // A card: Undo goes back to what the edit left.
  const card = screens()
  const edited = graphics()
  edited.stored.frame_generation = '3x'
  pending(card, edited)
  apply(card, 'balanced')
  await settle()
  undoPreset(card)
  await settle()
  assert.equal(card.sent[1][1].frame_generation, '3x')

  // Undo: an edit since the preset leaves nothing to take back.
  const undone = screens()
  apply(undone, 'balanced')
  await settle()
  pending(undone, graphics({ stored: { ...JSON.parse(undone.values['order.graphics']).stored, frame_generation: '3x' } }))
  undoPreset(undone)
  await settle()
  assert.equal(undone.sent.length, 1)
})

test('the launch fields follow a save that a newer request supersedes', async () => {
  const at = screens()
  const save = at.invoke
  const before = at.values['order.graphics']
  at.invoke = async (command, args) => {
    if (command === 'save_settings') at.settingsRequest++
    return save(command, args)
  }
  apply(at, 'ultra')
  await settle()
  assert.deepEqual({ ...at.config.launch }, { resolution: '3840x2160', dlssPreset: 'K', dlss5: 'off' })
  // The rest of the answer is the newer request's to give.
  assert.equal(at.values['order.graphics'], before)
})

test('costs say how they are known, and an unknown is never a number', () => {
  const at = screens()
  const has = at.theOrderGraphics.cost('reflections')
  assert.match(has, /<dt>VRAM<\/dt><dd>0\.3 GB, calculated/)
  assert.match(has, /<dt>System RAM<\/dt><dd>Not known separately<\/dd>/)
  assert.match(has, /<dt>GPU time<\/dt><dd>\+1\.0-1\.4 ms, typical [\d.]+ ms, recorded on RTX 5080 · Medium<\/dd>/)
  const against = at.theOrderGraphics.cost('upscaler_mode')
  assert.match(against, /Against Ultra performance<\/p>/)
  assert.match(against, /<dd>\+2\.0 to \+2\.1 GB/)
  assert.match(against, /<dt>System RAM<\/dt><dd>no change, \w[^·<]*<\/dd>|<dt>System RAM<\/dt><dd>no change/)
  assert.match(against, /<dt>GPU time<\/dt><dd>Not known<\/dd>/)
  assert.match(at.theOrderGraphics.cost('film_grain'), /Not measured\./)
  assert.equal(at.theOrderGraphics.cost('mouse_look'), '')
  const meters = at.theOrderGraphics.meters(true)
  assert.match(meters, /Ray-tracing scene memory<\/span> <bdi>Not known<\/bdi>/)
  assert.match(meters, /Real FPS: about 47-60, GPU limit only; shown: x2/)
  assert.match(meters, /Estimate from recordings on an RTX 5080\./)
  assert.match(screens(graphics({ frame: null })).theOrderGraphics.meters(false), /Not known for this GPU/)
  assert.doesNotMatch(has + against + meters, /NaN|null|undefined/)
})

test('the preset cards and the meters are not greyed', () => {
  const at = vm.createContext({ supported: new Map() })
  vm.runInContext(launcherScript(named(['NAVIGATION', 'allowed'])), at)
  for (const own of ['[data-action="graphics-preset"]', '[data-action="undo-preset"]', '[data-action="toggle-vram"]', '[data-use]']) {
    const control = { closest: selector => selector.includes(own) ? {} : null }
    assert.equal(at.allowed(control), true, own)
  }
})

test('a feature says how it stands, and a choice that does not run is told apart', () => {
  const found = graphics({ active: 'custom', warnings: ['Little memory.'], overrides: [{ key: 'neural_rendering',
    label: 'Neural rendering', requested: 'on', effective: 'not on this card', reason: 'Needs <RTX 50>.' }] })
  found.settings.neural_rendering = { mode: 'none', against: null, vram: null, ram: null, ms: null, vram_level: null,
    ram_level: null, gpu_level: null, cpu_level: null, vram_basis: null, ram_basis: null, ms_basis: null, note: '',
    state: 'unsupported', reason: 'Needs <RTX 50>.' }
  found.settings.reflections.state = 'supported'
  const at = screens(found)
  // The panel holds the details; under the setting stays only why it cannot be used.
  const cost = at.theOrderGraphics.cost('neural_rendering')
  assert.match(cost, /<dt>On this PC<\/dt><dd>Unsupported<\/dd>/)
  assert.match(cost, /Needs &#60;RTX 50&#62;\./)
  assert.doesNotMatch(at.theOrderGraphics.cost('neural_rendering', undefined, 'Needs <RTX 50>.'), /Needs/)
  assert.doesNotMatch(at.theOrderGraphics.cost('reflections'), /On this PC/)
  assert.equal(at.theOrderGraphics.why('neural_rendering'), '<p class="order-why">Needs &#60;RTX 50&#62;.</p>')
  assert.equal(at.theOrderGraphics.why('reflections'), '')
  const locked = { locked: true, note: 'Set it under System > Runtimes.' }
  assert.match(at.theOrderGraphics.why('reflections', undefined, locked),
    /Set it under System &#62; Runtimes\. <button|Runtimes\.<|Runtimes\. ?<button/)
  assert.match(at.theOrderGraphics.why('reflections', undefined, locked), /data-runtime-goto="[\w-]+">Go to download</)
  assert.equal(at.theOrderGraphics.why('reflections', undefined, { locked: false, note: 'Turns Reflex on.' }), '')
  const panel = at.theOrderGraphics.panel('custom').html
  assert.match(panel, /Neural rendering: saved as on, the game gets not on this card\./)
  assert.match(panel, /Little memory\./)
})
