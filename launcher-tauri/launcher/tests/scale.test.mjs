import assert from 'node:assert/strict'
import test from 'node:test'
import { runInNewContext, Script } from 'node:vm'
import ts from 'typescript'
import { launcherScript, modules, statements } from './launcher-source.mjs'

const scale = modules.find(file => file.fileName === 'scale.ts')
const source = scale.statements.filter(node => !ts.isImportDeclaration(node) && !ts.isExportDeclaration(node))
const script = new Script(launcherScript(source.map(node => node.getText()).join('\n')), { filename: 'launcher:scale' })

// The window sizes whose automatic zoom is each value.
const SIZES = { 1.15: { width: 1664, height: 1120 }, 1.3: { width: 2288, height: 1540 } }

function launcher() {
  const zooms = []
  const app = {
    zooms,
    size: { width: 1040, height: 700 },
    document: { documentElement: { style: { zoom: '' } } },
    getCurrentWindow: () => ({ innerSize: () => app.size, scaleFactor: () => 1 }),
    getCurrentWebview: () => ({ setZoom: zoom => zooms.push(zoom) }),
  }
  script.runInNewContext(app)
  // Resize the window and measure it, as a resize event does.
  app.resize = async zoom => {
    app.size = SIZES[zoom]
    const applied = app.applyUiScale()
    await new Promise(resolve => setImmediate(resolve))
    return { applied }
  }
  return app
}

function blocked() { throw new Error('Storage unavailable') }

test('auto UI zoom scales cleanly across compact, default, 1080p, 1440p and 4K windows', () => {
  const { computeAutoUiZoom } = launcher()
  // Compact / 720p / 768p shrinks proportionally down to 0.85
  assert.equal(computeAutoUiZoom(1000, 640, 1), 0.9)
  assert.equal(computeAutoUiZoom(820, 560, 1), 0.85)
  // Default 1040x700 stays exact 1:1 across OS DPI factors
  assert.equal(computeAutoUiZoom(1040, 700, 1), 1)
  assert.equal(computeAutoUiZoom(1560, 1050, 1.5), 1)
  // Maximized 1080p gets a gentle 1.10 bump (not 1.50)
  assert.equal(computeAutoUiZoom(1920, 1040, 1), 1.1)
  // Maximized 1440p (or 4K @ 150% OS scale) gets 1.25
  assert.equal(computeAutoUiZoom(2560, 1400, 1), 1.25)
  assert.equal(computeAutoUiZoom(3840, 2100, 1.5), 1.25)
  // Maximized 4K @ 100% caps cleanly at 1.35
  assert.equal(computeAutoUiZoom(3840, 2100, 1), 1.35)
  // Invalid inputs safely fall back to 1
  assert.equal(computeAutoUiZoom(0, 0, 1), 1)
  assert.equal(computeAutoUiZoom(1040, 700, 0), 1)
})

test('the top bar tightens as the window narrows and relaxes as space returns', () => {
  const fn = statements.find(node => ts.isFunctionDeclaration(node) && node.name?.text === 'fitTopBar')
  const classes = new Set()
  let available = 380
  const nav = {
    getBoundingClientRect: () => ({ width: available + (classes.has('icon-brand') ? 100 : 0) }),
    querySelectorAll: () => [
      { getBoundingClientRect: () => ({ left: 0, right: 80 }) },
      { getBoundingClientRect: () => ({ left: 220, right: classes.has('compact-nav') ? 290 : 360 }) },
    ],
  }
  const top = {
    querySelector: () => nav,
    classList: { add: name => classes.add(name), remove: (...names) => names.forEach(name => classes.delete(name)) },
  }
  const app = { app: { querySelector: () => top }, getComputedStyle: () => ({ paddingInlineStart: '5px' }) }
  runInNewContext(launcherScript(fn.getText()), app)
  for (const [width, expected] of [
    [380, []],
    [300, ['compact-nav']],
    [190, ['compact-nav', 'icon-brand']],
    [380, []],
  ]) {
    available = width
    app.fitTopBar()
    assert.deepEqual([...classes], expected)
  }
})

test('a newer measurement supersedes one still being taken', async () => {
  const app = launcher()
  app.size = SIZES[1.3]
  const first = app.applyUiScale()
  app.size = SIZES[1.15]
  await Promise.all([first, app.applyUiScale()])
  assert.deepEqual(app.zooms, [1.15])
})

test('a late webview failure cannot apply an old CSS zoom over a new size', async () => {
  const app = launcher()
  const first = Promise.withResolvers()
  const { style } = app.document.documentElement
  app.getCurrentWebview = () => ({ setZoom: zoom => zoom === 1.3 ? first.promise : blocked() })
  const pending = await app.resize(1.3)
  await (await app.resize(1.15)).applied
  assert.equal(style.zoom, '1.15')
  first.reject(new Error('Webview unavailable'))
  await pending.applied
  assert.equal(style.zoom, '1.15')
})

test('returning to the same size does not revive an older webview failure', async () => {
  const app = launcher()
  const first = Promise.withResolvers()
  const webview = app.getCurrentWebview()
  app.getCurrentWebview = () => ({ setZoom: () => first.promise })
  const pending = await app.resize(1.3)
  app.getCurrentWebview = () => webview
  for (const size of [1.15, 1.3]) await (await app.resize(size)).applied
  first.reject(new Error('Webview unavailable'))
  await pending.applied
  assert.deepEqual(app.zooms, [1.15, 1.3])
  assert.equal(app.document.documentElement.style.zoom, '')
})

test('a redraw preserves fallback until native zoom succeeds again', async () => {
  const app = launcher()
  const first = Promise.withResolvers()
  const { style } = app.document.documentElement
  let calls = 0
  app.getCurrentWebview = () => ({ setZoom: () => ++calls === 1 ? first.promise : undefined })
  const pending = await app.resize(1.3)
  await app.applyUiScale()
  first.reject(new Error('Webview unavailable'))
  await pending.applied
  assert.equal(calls, 1)
  assert.equal(style.zoom, '1.3')
  await (await app.resize(1.15)).applied
  assert.equal(style.zoom, '')
})

test('fallback scales relative to the last native zoom', async () => {
  const app = launcher()
  await (await app.resize(1.3)).applied
  app.getCurrentWebview = blocked
  await (await app.resize(1.15)).applied
  assert.equal(Number(app.document.documentElement.style.zoom) * 1.3, 1.15)
})

for (const fails of [true, false]) {
  test(`a delayed native success respects a newer ${fails ? 'fallback' : 'native'} zoom`, async () => {
    const app = launcher()
    const first = Promise.withResolvers()
    app.getCurrentWebview = () => ({
      setZoom(zoom) {
        if (zoom === 1.3) return first.promise
        if (fails) blocked()
      },
    })
    const pending = await app.resize(1.3)
    await (await app.resize(1.15)).applied
    first.resolve()
    await pending.applied
    const { zoom } = app.document.documentElement.style
    if (fails) assert.equal(Number(zoom) * 1.3, 1.15)
    else assert.equal(zoom, '')
  })
}
