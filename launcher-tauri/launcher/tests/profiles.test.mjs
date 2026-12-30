import assert from 'node:assert/strict'
import test from 'node:test'
import { runInNewContext } from 'node:vm'
import ts from 'typescript'
import { launcherScript, statements } from './launcher-source.mjs'

const handlers = statements.filter(node => ts.isFunctionDeclaration(node) && [
  'profileLabel', 'profileEditBlocked', 'profileError', 'editProfile', 'runProfileAction',
  'flushPendingWrites', 'forkDefaultProfile', 'saveConfig', 'flushSettingWrites',
  'reportSaveFailure',
].includes(node.name.text))
const script = launcherScript(handlers.map(node => node.getText()).join('\n'))

function fixture() {
  const calls = []
  const launch = { vsync: false }
  const select = { value: 'Next' }
  const app = {
    syncDropdowns() {}, dropdownTarget: field => field,
    calls, select, boot: { defaultLaunch: { ...launch }, platform: {} },
    config: { activeProfile: 'Default', profiles: { 'profile 1': {} }, launch, paths: { dataDir: 'data' } },
    pendingSettingWrites: {}, values: {}, settingsRequest: 0, savingCount: 0,
    definitions: new Map([['frame_rate', { inProfiles: true }], ['controller_speaker', { inProfiles: false }],
      ['controller_remap_cross', { inProfiles: false }], ['controller_remap_circle', { inProfiles: false }]]),
    settingsQueue: Promise.resolve(), configQueue: Promise.resolve(),
    window: { clearTimeout() {} }, document: { querySelectorAll: () => [select] },
    t: text => text, tx: text => text, el() {}, structuredClone,
    updateSyncPill() {}, updateChrome() {}, refreshSettings() {}, refreshProfileControls() {},
    renderPane() { calls.push('render') },
    setNotice(message) { app.notice = message },
    async invoke(command, args) {
      calls.push(command)
      if (command === 'save_settings') return args.changes
      if (command === 'edit_profile') return [{ ...args.config, activeProfile: args.action.name }, {}]
    },
  }
  runInNewContext(script, app)
  return app
}

test('changing a setting of Default forks a profile first, and saving the launch choices does not', async () => {
  const launch = fixture()
  launch.config.launch.vsync = true
  await launch.saveConfig()
  assert.equal(launch.config.activeProfile, 'Default')
  const app = fixture()
  app.pendingSettingWrites = { frame_rate: '60' }
  const invoke = app.invoke
  app.invoke = async (command, args) => {
    if (command === 'edit_profile') assert.equal(args.config.activeProfile, 'Profile 2')
    return invoke(command, args)
  }
  await app.editProfile({ kind: 'select', name: 'Next' })
  assert.deepEqual(app.calls, ['save_config', 'save_settings', 'edit_profile', 'render'])
  assert.equal(app.config.activeProfile, 'Next')
})

test('controller settings stay out of profiles, so they leave Default alone and save once', async () => {
  const app = fixture()
  const saved = []
  const invoke = app.invoke
  app.invoke = async (command, args) => {
    if (command === 'save_settings') saved.push(args.changes)
    return invoke(command, args)
  }
  const save = async changes => {
    app.calls.length = 0
    app.pendingSettingWrites = changes
    await app.flushSettingWrites()
    return [...app.calls]
  }
  // The first remap: every button of its place, in one write.
  const remap = { controller_remap_cross: 'circle', controller_remap_circle: 'cross' }
  assert.deepEqual(await save(remap), ['save_settings'])
  assert.deepEqual({ ...saved[0] }, remap)
  assert.deepEqual(await save({ controller_speaker: 'off' }), ['save_settings'])
  assert.deepEqual(await save({ frame_rate: 'default', controller_speaker: 'both' }), ['save_settings'])
  assert.equal(app.config.activeProfile, 'Default')
  // One that profiles carry among them, or one this launcher does not know.
  for (const changes of [{ controller_speaker: 'off', frame_rate: '60' }, { newer: 'on' }]) {
    app.config.activeProfile = 'Default'
    assert.deepEqual(await save(changes), ['save_config', 'save_settings'])
    assert.equal(app.config.activeProfile, 'Profile 2')
    assert.deepEqual({ ...saved.at(-1) }, changes)
  }
})

test('a queued save failure aborts the switch and leaves the original selection and Undo intact', async () => {
  const app = fixture()
  app.config.activeProfile = 'Original'
  app.pendingSettingWrites = { frame_rate: '60' }
  app.invoke = async command => { app.calls.push(command); throw new Error('write failed') }
  await app.editProfile({ kind: 'select', name: 'Next' })
  assert.deepEqual(app.calls, ['save_settings'])
  assert.equal(app.select.value, 'Original')
  assert.equal(app.editingProfile, false)
  assert.equal(app.notice, 'Could not save the profile.')
})

test('an edit in progress blocks other profile actions', async () => {
  const app = Object.assign(fixture(), { editingProfile: true })
  assert.ok(app.profileEditBlocked())
  await app.editProfile({ kind: 'delete' })
  await app.runProfileAction('profile-import')
  assert.deepEqual(app.calls, [])
  assert.equal(app.notice, undefined)
})

test('delete requires confirmation, import errors reset the selector, export waits for pending writes', async () => {
  const app = fixture()
  app.config.activeProfile = 'Original'
  app.confirmAction = async () => false
  await app.runProfileAction('profile-delete')
  assert.deepEqual(app.calls, [])
  app.open = async () => 'bad.json'
  const invoke = app.invoke
  app.invoke = async () => { throw 'invalid-profile' }
  await app.runProfileAction('profile-import')
  assert.match(app.notice, /256 KiB/)
  assert.equal(app.select.value, 'Original')
  app.invoke = invoke
  app.save = async options => options.defaultPath
  app.pendingSettingWrites = { frame_rate: '60' }
  await app.runProfileAction('profile-export')
  assert.deepEqual(app.calls, ['save_settings', 'export_profile'])
  assert.equal(app.notice, 'Profile exported.')
})

test('invisible names stay in the editor, while Unicode names keep their shaping characters', async () => {
  for (const kind of ['create', 'rename']) {
    const app = fixture()
    app.config.activeProfile = 'Original'
    for (const name of ['\u200b', '\ufeff', ' \u202e\u2066\u2069 ', '\u200c\u200d\ufe0f', '\u00ad\u034f\u3164\u2800']) {
      await app.editProfile({ kind, name })
      assert.equal(app.notice, 'Use a profile name of 1 to 40 characters.')
      assert.equal(app.config.activeProfile, 'Original')
      assert.deepEqual(app.calls, [])
    }
    const name = 'می\u200cخواهم'
    await app.editProfile({ kind, name })
    assert.equal(app.config.activeProfile, name)
    assert.equal(app.notice, undefined)
  }
})

test('import explains an invalid root and accepts the filename chosen by the backend on retry', async () => {
  const app = fixture()
  app.open = async () => 'Filename.json'
  app.invoke = async () => { throw 'profile-root' }
  await app.runProfileAction('profile-import')
  assert.equal(app.notice, 'The profile must be a JSON object.')
  assert.equal(app.select.value, 'Default')
  app.invoke = async (command, { config, action }) => {
    assert.equal(command, 'edit_profile')
    assert.equal(action.name, 'Filename.json')
    return [{ ...config, activeProfile: 'Filename' }, {}]
  }
  await app.runProfileAction('profile-import')
  assert.equal(app.select.value, 'Filename')
  assert.equal(app.notice, undefined)
})

