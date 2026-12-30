import assert from 'node:assert/strict'
import { readFileSync } from 'node:fs'
import test from 'node:test'
import vm from 'node:vm'
import ts from 'typescript'

// The store itself is tested in src-tauri/src/order_runtimes; this is what the page offers.
const source = readFileSync(new URL('../src/order-runtimes.ts', import.meta.url), 'utf8')
  .replace(/^import .*$/gm, '').replace(/^declare global \{[\s\S]*?^\}$/m, '')

async function page(rows, context = { state: { tab: 'Play' }, views: {} }) {
  context.invoke ??= async () => ({ root: 'C:\\L\\runtimes', release: 'R', rows })
  context.globalThis = context
  vm.createContext(context)
  vm.runInContext(ts.transpile(source, { target: ts.ScriptTarget.ES2022 }), context)
  await context.theOrderRuntimes.load('R')
  return context.theOrderRuntimes.render()
}

const item = extra => ({ id: 'dlss', name: 'DLSS', line: 'Upscaling. Optional.', unsupported: false, downloadable: true,
  version: '2', installed: [], selected: null, rollback: null, group: 'recommended', warning: '', displaces: '',
  releaseInfo: null, included: false, archive: false, consent: false, usable: true, mode: null, recommended: false, size: 1048576, ...extra })
const offered = html => [...html.matchAll(/data-order-runtime="([^"]+)"/g)].map(found => found[1])

test('a component without a download link greys Download and offers import', async () => {
  assert.deepEqual(offered(await page([item({})])), ['download', 'import', 'open'])
  const own = await page([item({ downloadable: false, group: 'optional' })])
  assert.deepEqual(offered(own), ['download', 'import', 'open'])
  assert.match(own, /data-order-runtime="download" data-id="dlss" data-version="" disabled>/)
  assert.match(own, /Download link not set yet/)
  assert.match(own, /Optional/)
})

test('a library the game ships says so, with Download greyed until there is a link', async () => {
  const shipped = await page([item({ id: 'frame-warp', downloadable: false, included: true, group: 'optional' })])
  assert.match(shipped, /data-status="Verified">Included with the game</)
  assert.match(shipped, /data-order-runtime="download" data-id="frame-warp" data-version="" disabled>Download</)
  assert.match(shipped, /Download link not set yet/)
  assert.deepEqual(offered(shipped), ['download', 'open'])
  assert.ok(!(await page([item({ included: true })])).includes('Download link not set yet'))
})

test('Download puts an installed version into use, and the version in use cannot be removed', async () => {
  const installed = [{ version: '2', bytes: 1, state: 'Verified' }]
  const unused = await page([item({ installed, group: 'unused' })])
  assert.deepEqual(offered(unused), ['verify-all', 'verify', 'remove', 'download', 'open'])
  const used = await page([item({ installed, selected: '2', rollback: '' })])
  assert.deepEqual(offered(used), ['verify-all', 'verify', 'stop', 'rollback', 'open'])
  assert.match(used, /Roll back to the release&#39;s own files|Roll back to the release's own files/)
})

test('a runtime shows exactly one line under its name', async () => {
  const installed = [{ version: '2', bytes: 1, state: 'Verified' }]
  const html = await page([item({ installed, line: 'Upscaling. Needed for your GPU.', selected: '2' })])
  const info = html.match(/<div class="runtime-info">([\s\S]*?)<div class="runtime-actions"/)[1]
  assert.equal([...info.matchAll(/<p[ >]/g)].length, 1)
  assert.match(info, /<p class="runtime-detail">Upscaling\. Needed for your GPU\.<\/p>/)
})

test('a runtime this PC cannot run is greyed, can be downloaded and is never used', async () => {
  const greyed = await page([item({ unsupported: true })])
  assert.match(greyed, /data-order-runtime-row="dlss" data-unsupported/)
  assert.match(greyed, /data-order-runtime="download" data-id="dlss" data-version="">/)
  const installed = [{ version: '2', bytes: 1, state: 'Verified' }]
  const here = await page([item({ unsupported: true, installed })])
  assert.ok(!offered(here).includes('download') && !offered(here).includes('use'))
  assert.ok(!(await page([item({ installed })])).includes('data-unsupported'))
})

test('putting into use what takes something away is asked first', async () => {
  const rows = [item({ displaces: 'Frame Warp goes off.' })]
  const calls = []
  const asked = []
  let press
  const context = { state: { tab: 'Play' }, views: {},
    window: { confirm: text => (asked.push(text), false), dispatchEvent: () => {},
      addEventListener: (type, handler) => { if (type === 'click') press = handler } },
    invoke: async (command, args) => (calls.push([command, args]), { root: 'r', release: 'R', rows }) }
  await page(rows, context)
  press({ stopImmediatePropagation: () => {}, target: { closest: () =>
    ({ dataset: { orderRuntime: 'download', id: 'dlss', version: '' } }) } })
  await new Promise(setImmediate)
  assert.match(asked[0], /Frame Warp goes off\./)
  assert.ok(!calls.some(([command]) => command === 'order_runtime'))
})

test('an unsigned runtime is downloaded only after the player confirms', async () => {
  const rows = [item({ consent: true, warning: 'Nobody signed it.', provenance: 'community' })]
  const calls = []
  const asked = []
  let answer = false
  let press
  const context = { state: { tab: 'Play' }, views: {}, listen: async () => {},
    window: { confirm: text => (asked.push(text), answer), dispatchEvent: () => {},
      addEventListener: (type, handler) => { if (type === 'click') press = handler } },
    invoke: async (command, args) => (calls.push([command, args]), { root: 'r', release: 'R', rows }) }
  const html = await page(rows, context)
  const download = () => press({ stopImmediatePropagation: () => {}, target: { closest: () =>
    ({ dataset: { orderRuntime: 'download', id: 'dlss', version: '' } }) } })
  const sent = () => calls.filter(([command]) => command === 'order_runtime')
  download()
  await new Promise(setImmediate)
  assert.match(asked[0], /not signed[\s\S]*Nobody signed it\./)
  assert.equal(sent().length, 0)
  answer = true
  download()
  await new Promise(setImmediate)
  assert.equal(sent()[0][1].confirmed, true)
})

test('the DLSS INT8 mode is offered while the package is in use and sent when picked', async () => {
  const rows = [item({ id: 'dlss-int8', selected: '2', mode: 'L-INT8' })]
  const calls = []
  const handlers = {}
  const context = { state: { tab: 'Play' }, views: {},
    window: { dispatchEvent: () => {}, addEventListener: (type, handler) => { handlers[type] = handler } },
    invoke: async (command, args) => (calls.push([command, args]), { root: 'r', release: 'R', rows }) }
  const html = await page(rows, context)
  assert.match(html, /Makes DLSS presets M\/L cheaper/)
  assert.match(html, /<option value="L-INT8" selected>/)
  assert.ok(!(await page([item({ mode: null })])).includes('presets M/L'))
  handlers.change({ stopImmediatePropagation: () => {}, target: { closest: () =>
    ({ dataset: { id: 'dlss-int8' }, value: 'M-FP16' }) } })
  await new Promise(setImmediate)
  const sent = calls.find(([command]) => command === 'order_runtime')[1]
  assert.deepEqual([sent.action, sent.id, sent.version], ['mode', 'dlss-int8', 'M-FP16'])
})

test('a runtime no release takes is installed but never offered for use', async () => {
  const installed = [{ version: '2', bytes: 1, state: 'Verified' }]
  const html = await page([item({ installed, usable: false, group: 'unused' })])
  assert.deepEqual(offered(html), ['verify-all', 'verify', 'remove', 'open'])
  assert.ok(!html.includes('In use'))
})

test('a damaged version is repaired, not used', async () => {
  const html = await page([item({ installed: [{ version: '2', bytes: 1, state: 'Damaged: changed' }] })])
  assert.match(html, /Needs repair/)
  assert.ok(offered(html).includes('download') && !offered(html).includes('use'))
})

test('a library the game does not take is not listed until there is something to remove', async () => {
  assert.deepEqual(offered(await page([item({ usable: false, group: 'optional' })])), ['open'])
})

// Presses "Install all" on a page whose store answers as `answers` says for each download.
async function installAll(rows, { confirm = () => true, download } = {}) {
  const calls = []
  const events = []
  let press
  const context = { state: { tab: 'System' }, listen: async () => {}, CustomEvent: class { constructor(type) { this.type = type } },
    window: { confirm, dispatchEvent: event => events.push(event.type),
      addEventListener: (type, handler) => { if (type === 'click') press = handler } } }
  const view = () => ({ root: 'r', release: 'R', rows })
  context.views = { renderPane: () => {} }
  context.invoke = async (command, args) => {
    calls.push([command, args])
    if (args?.action === 'download') await download?.(args, press)
    return view()
  }
  await page(rows, context)
  const click = (action, id = '') => press({ stopImmediatePropagation: () => {}, target: { closest: selector =>
    selector === '[data-order-runtime]' ? { dataset: { orderRuntime: action, id, version: '' } } : null } })
  click('install-all')
  for (let turn = 0; turn < 10; turn++) await new Promise(setImmediate)
  const downloads = calls.filter(([, args]) => args?.action === 'download').map(([, args]) => args)
  return { html: context.theOrderRuntimes.render(), downloads, events, calls }
}
const use = (rows, id) => {
  const found = rows.find(row => row.id === id)
  found.installed = [{ version: found.version, bytes: 1, state: 'Verified' }]
  found.selected = found.version
}

test('one button names what it will fetch and is off when nothing is left', async () => {
  const html = await page([item({ recommended: true, name: 'DLSS', size: 2 * 1048576 }), item({ id: 'int8' })])
  assert.match(html, /Install all recommended for my hardware/)
  assert.match(html, /Downloads about 2\.0 MB and puts into use: DLSS\./)
  const installed = [{ version: '2', bytes: 1, state: 'Verified' }]
  const done = await page([item({ recommended: true, installed, selected: '2' })])
  assert.match(done, /data-order-runtime="install-all" data-id="" data-version="" disabled>/)
  assert.ok(!(await page([item({})])).includes('install-all'))
})

test('install all fetches only what is recommended and missing, asking before unsigned ones', async () => {
  const installed = [{ version: '2', bytes: 1, state: 'Verified' }]
  const rows = [item({ recommended: true }), item({ id: 'have', recommended: true, installed, selected: '2' }),
    item({ id: 'other' }), item({ id: 'community', recommended: true, consent: true, warning: 'Nobody signed it.' })]
  const asked = []
  const all = await installAll(rows, { confirm: text => (asked.push(text), true), download: args => use(rows, args.id) })
  assert.deepEqual(all.downloads.map(args => [args.id, args.confirmed]), [['dlss', false], ['community', true]])
  assert.equal(asked.length, 1)
  assert.match(all.html, /role="status">Installed and in use from the next start: DLSS, DLSS\./)
  assert.deepEqual(all.events, ['order-profile'])
})

test('a failure is named and does not look like success, and the others still go on', async () => {
  const rows = [item({ recommended: true, name: 'First' }), item({ id: 'two', name: 'Second', recommended: true }),
    item({ id: 'three', name: 'Third', recommended: true, consent: true, warning: 'w' })]
  const all = await installAll(rows, { confirm: () => false, download: args => {
    if (args.id === 'dlss') throw new Error('No connection.')
    use(rows, args.id)
  } })
  assert.deepEqual(all.downloads.map(args => args.id), ['dlss', 'two'])
  assert.match(all.html, /runtime-alarm" role="alert">Not everything was installed\./)
  assert.match(all.html, /Failed: First: Error: No connection\.\./)
  assert.match(all.html, /Not confirmed: Third\./)
  assert.match(all.html, /Installed and in use: Second\./)
})

test('install all shows both bars while it runs and Cancel stops it', async () => {
  const rows = [item({ recommended: true, name: 'First' }), item({ id: 'two', name: 'Second', recommended: true })]
  let during = ''
  let context
  const all = await installAll(rows, { download: async (args, press) => {
    press({ stopImmediatePropagation: () => {}, target: { closest: selector =>
      selector === '[data-order-runtime]' ? { dataset: { orderRuntime: 'cancel', id: '', version: '' } } : null } })
    throw new Error('cancelled')
  } })
  assert.deepEqual(all.downloads.map(args => args.id), ['dlss'])
  assert.ok(all.calls.some(([command]) => command === 'order_runtime_cancel'))
  assert.match(all.html, /role="alert">Cancelled\. 2 not finished; press the button again to go on\./)
  const seen = await installAll([item({ recommended: true, name: 'First' })], { download: () => { during = 'x' } })
  assert.equal(during, 'x')
  assert.match(seen.html, /First: installed, but not put into use/)
})
