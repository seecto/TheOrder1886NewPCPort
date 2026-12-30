import assert from 'node:assert/strict'
import { createContext, Script } from 'node:vm'
import test from 'node:test'
import ts from 'typescript'
import { launcherScript, statements } from './launcher-source.mjs'
import { launchFields, gameSwitchOff, segmentedGameControls } from '../src/controls.ts'
import { settingCopy } from '../src/pages/settings/copy.ts'

// Evaluate the real launcher handlers without booting Tauri.
const names = [
  'saveGameSetting', 'formatChoiceLabel', 'settingValue', 'frameGenerationOptions', 'vendor', 'isNvidiaGpu',
  'isIntelGpu', 'getFieldDimState', 'refreshSettings', 'decorateRow',
]
const variables = ['CHOICE_LABELS']
const parts = statements.filter(node =>
  (ts.isFunctionDeclaration(node) && names.includes(node.name?.text)) ||
  (ts.isVariableStatement(node) && variables.includes(node.declarationList.declarations[0].name.getText())))
assert.equal(parts.length, names.length + variables.length)
const script = new Script(launcherScript(parts.map(node => node.getText().replace(/^export /, '')).join('\n')), { filename: 'launcher:settings' })

function launcher(hardware, saved) {
  const state = {
    values: { ...saved }, pendingSettingWrites: {}, settingsRequest: 0, settingFlushTimer: undefined,
    definitions: new Map(), settingCopy, segmentedGameControls, gameSwitchOff, t: text => text, flashes: [],
    hardware, hardwarePending: false,
    flushSettingWrites(message) {
      state.flashes.push(message)
      state.batch = { ...state.pendingSettingWrites }
      state.pendingSettingWrites = {}
    },
    window: {
      clearTimeout() { state.timer = undefined },
      setTimeout(callback) { state.timer = callback },
    },
  }
  script.runInContext(createContext(state))
  return state
}

const intel = { vendorId: 0x8086 }, amd = { vendorId: 0x1002 }, nvidia = { vendorId: 0x10de }

// A row's standing as the rules give it; keys they do not name are free.
const rulesFor = rows => ({ rule: key => rows[key] && { value: null, locked: false, note: '', blocked: {}, ...rows[key] } })

test('rows follow the rules: locked ones carry the reason and DLSS rows need an RTX card', () => {
  const rows = { vsync: { locked: true, note: 'Always on.' }, dlssPreset: {}, upscaler: { note: 'Applies at once.' } }
  for (const [gpu, rtx] of [[nvidia, true], [amd, false], [intel, false]]) {
    const app = launcher(gpu, {})
    app.theOrderRules = rulesFor(rows)
    const dim = key => ({ ...app.getFieldDimState(key) })
    assert.deepEqual(dim('vsync'), { disabled: true, offHint: 'Always on.' })
    assert.deepEqual(dim('upscaler'), { disabled: false, offHint: 'Applies at once.' })
    assert.equal(dim('dlssPreset').disabled, !rtx)
  }
  // Before the settings arrive there are no rules, and nothing is ruled out.
  assert.equal(launcher(amd, {}).getFieldDimState('dlssPreset').disabled, false)
})

test('the per-row reset shortcut cannot clear a locked DLSS choice', () => {
  const app = launcher(amd, {})
  app.theOrderRules = rulesFor({ dlssPreset: {} })
  const revert = { disabled: true }
  const row = { querySelector: () => ({ querySelector: () => revert }) }
  app.decorateRow(row, 'dlssPreset')
  assert.equal(revert.disabled, true)
})

test('DLSS model choices match the shipped presets', () => {
  const choices = Object.fromEntries(launchFields.find(field => field.key === 'dlssPreset').choices)
  assert.deepEqual(choices, {
    auto: 'Auto', M: 'M · Transformer Gen 2', L: 'L · Transformer Gen 2', K: 'K · Transformer Gen 1', J: 'J · Transformer Gen 1',
  })
})

test('a debounced edit invalidates an older read and keeps its timer', async () => {
  const app = launcher(nvidia, { frame_generation: '3x' })
  const read = Promise.withResolvers()
  Object.assign(app, {
    tab: 'Settings', savingCount: 0, config: { paths: { dataDir: 'A' }, launch: {} }, setNotice() {},
    refreshSettingsViewPreservingFocus() {},
    invoke(command) {
      assert.equal(command, 'load_settings')
      return read.promise
    },
  })
  const loading = app.refreshSettings()
  app.saveGameSetting('upscaler_sharpening', '0.5', undefined, 180)
  read.resolve({ upscaler_sharpening: '0.1', frame_generation: '4x' })
  await loading
  assert.deepEqual(app.values, { upscaler_sharpening: '0.5', frame_generation: '3x' })
  assert.equal(app.flashes.length, 0)
  app.timer()
  assert.deepEqual(app.batch, { upscaler_sharpening: '0.5' })
})

test('Auto on AMD and explicit FSR clamp high multipliers', () => {
  for (const [gpu, generator] of [[amd, 'default'], [intel, 'fsr'], [nvidia, 'fsr']]) {
    const app = launcher(gpu, { frame_generator: 'dlss', frame_generation: '3x' })
    app.saveGameSetting('frame_generator', generator)
    assert.deepEqual(app.batch, { frame_generator: generator, frame_generation: '2x' })
    assert.equal(app.settingValue('frame_generation'), '2x')
  }
})

test('Auto preserves the multiplier on NVIDIA and unknown GPUs, and valid choices stay untouched', () => {
  for (const [gpu, generator, amount] of [
    [nvidia, 'default', '4x'], [undefined, 'default', '4x'], [{ gpu: 'Unknown' }, 'default', '4x'],
    [amd, 'default', '2x'], [amd, 'default', 'off'],
  ]) {
    const app = launcher(gpu, { frame_generator: 'dlss', frame_generation: amount })
    app.saveGameSetting('frame_generator', generator)
    assert.equal(app.settingValue('frame_generation'), amount)
    assert.deepEqual(app.batch, { frame_generator: generator })
  }
})

test('the save confirmation names the selected default option', () => {
  for (const [key, label] of [['frame_generation', 'Frame generation'], ['display_mode', 'Display mode']]) {
    const app = launcher(nvidia, {})
    const clicked = segmentedGameControls[key].find(opt => opt.value === 'default')
    assert.notEqual(clicked.label, 'Auto')
    app.saveGameSetting(key, clicked.value)
    assert.deepEqual(app.flashes, [label + ': ' + clicked.label])
  }
})

test('switching Frame Warp off confirms Off, the label of the switch position', () => {
  const app = launcher(nvidia, { frame_warp: 'on' })
  app.saveGameSetting('frame_warp', gameSwitchOff.frame_warp)
  assert.deepEqual(app.flashes, [settingCopy.frame_warp.label + ': Off'])
})

test('save feedback follows non-default option labels and retains ordinary Auto labels', () => {
  for (const [key, value, label] of [['frame_rate', '60', '60'], ['motion_blur', 'default', 'Auto']]) {
    const app = launcher(nvidia, {})
    app.saveGameSetting(key, value)
    assert.deepEqual(app.flashes, [settingCopy[key].label + ': ' + label])
    assert.equal(app.batch[key], value)
  }
})

test('the save flash uses the short label and keeps the full detail in the tooltip', () => {
  const pill = { classList: { add() {}, remove() {}, toggle() {} } }
  const state = {
    el: () => pill, tab: 'Settings', savingCount: 0, tx: String, t: String,
    saveFlashText: 'Saved · Frame generation: 3×',
  }
  const update = statements.find(node => ts.isFunctionDeclaration(node) && node.name?.text === 'updateSyncPill')
  new Script(launcherScript(update.getText())).runInNewContext(state)
  state.updateSyncPill()
  assert.match(pill.innerHTML, /<span>Saved<\/span>/)
  assert.doesNotMatch(pill.innerHTML, /Frame generation/)
  assert.equal(pill.title, state.saveFlashText)
  state.saveFlashText = ''
  state.updateSyncPill()
  assert.equal(pill.title, 'Changes save automatically')
})

test('the FPS cap control offers exactly the runtime frame_rate choices, 120 included', async () => {
  const { readFileSync } = await import('node:fs')
  const shipped = JSON.parse(readFileSync(new URL('../src-tauri/src/setting-definitions.json', import.meta.url), 'utf8'))
  const { choices } = shipped.find(def => def.key === 'frame_rate')
  assert.deepEqual(choices, ['20', '30', '40', '60', '120'])
  assert.deepEqual(segmentedGameControls.frame_rate.map(option => option.value), ['default', ...choices])
  assert.deepEqual(segmentedGameControls.frame_rate.slice(1).map(option => option.label), choices)
})

const writeHandlers = ['flushSettingWrites', 'reportSaveFailure', 'saveConfig', 'listenForClose',
  'closeAfterSaving', 'flushPendingWrites', 'runAction']
const writesScript = new Script(launcherScript(statements
  .filter(node => ts.isFunctionDeclaration(node) && writeHandlers.includes(node.name?.text))
  .map(node => node.getText().replace(/^export /, '')).join('\n')))

function writeFixture() {
  const calls = [], notices = []
  const appWindow = {
    async onCloseRequested(handler) { appWindow.request = handler; return () => calls.push('unlisten') },
    async close() { calls.push('close') },
  }
  const app = {
    config: { activeProfile: 'Mine', paths: { dataDir: 'data' }, launch: {} },
    values: {}, pendingSettingWrites: {}, settingsRequest: 0, savingCount: 0,
    tab: 'System', structuredClone, t: String, el() {}, updateSyncPill() {},
    configQueue: Promise.resolve(), settingsQueue: Promise.resolve(),
    renderPane() {}, refreshSettings() {}, flashSaved() {}, window: { clearTimeout() {} },
    setTimeout, clearTimeout, CLOSE_FLUSH_TIMEOUT_MS: 5000,
    setNotice(error) { notices.push(String(error)) }, notices, calls, appWindow,
    closing: false, closeFlushFailed: false, closeListener: undefined,
    isTauri: () => true, getCurrentWindow: () => appWindow,
    async invoke(cmd, args) {
      if (cmd === 'save_settings') {
        calls.push({ ...args.changes })
        return app.saveIni()
      } else if (cmd === 'finish_close') {
        calls.push('finish_close')
        return app.finishClose ? app.finishClose() : true
      } else assert.fail(cmd)
    },
  }
  writesScript.runInNewContext(app)
  return app
}

test('custom and native close drain debounce timers and call finish_close without unlistening', async () => {
  for (const native of [false, true]) {
    const app = writeFixture()
    const ini = Promise.withResolvers()
    app.saveIni = () => ini.promise
    app.settingFlushTimer = 1
    app.pendingSettingWrites.upscaler_sharpening = '0.5'
    app.listenForClose()
    const close = native
      ? app.appWindow.request({ preventDefault() { app.calls.push('prevented') } })
      : app.runAction('win-close')
    await new Promise(resolve => setImmediate(resolve))
    assert.equal(app.settingFlushTimer, undefined)
    assert.deepEqual(app.calls, [...(native ? ['prevented'] : []), { upscaler_sharpening: '0.5' }])
    app.pendingSettingWrites.upscaler_sharpening = '0.6'
    app.settingFlushTimer = 3
    ini.resolve({ upscaler_sharpening: '0.5' })
    await close
    // Listener stays registered and window closes via finish_close (safe across F5 reload and busy refusals).
    assert.deepEqual(app.calls.slice(-2), [{ upscaler_sharpening: '0.6' }, 'finish_close'])
    assert.ok(!app.calls.includes('unlisten'))
    assert.ok(!app.calls.includes('close'))
    assert.ok(app.closeListener)
  }
})

test('a failed close flush keeps the window open, skips finish_close, and lets a second close exit', async () => {
  const app = writeFixture()
  app.saveIni = () => { throw Error('write failed') }
  app.pendingSettingWrites.upscaler_sharpening = '0.5'
  app.listenForClose()
  await app.appWindow.request({ preventDefault() { app.calls.push('prevented') } })
  assert.deepEqual(app.calls, ['prevented', { upscaler_sharpening: '0.5' }])
  assert.match(app.notices.at(-1), /write failed/)
  assert.ok(!app.calls.includes('finish_close'))
  // Second close after failure exits without getting stuck forever.
  await app.runAction('win-close')
  assert.equal(app.calls.at(-1), 'finish_close')
})
