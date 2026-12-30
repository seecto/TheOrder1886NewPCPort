import assert from 'node:assert/strict'
import { posix } from 'node:path'
import test from 'node:test'
import { runInNewContext } from 'node:vm'
import ts from 'typescript'
import { launcherScript, modules, statements } from './launcher-source.mjs'

test('launcher modules have no import cycles and pages never import the shell', () => {
  const graph = new Map()
  for (const file of modules) {
    const imports = file.statements.filter(ts.isImportDeclaration)
      .map(node => node.moduleSpecifier.text)
      .filter(path => path.startsWith('.') && !path.endsWith('.css'))
      .map(path => posix.join(posix.dirname(file.fileName), path.replace(/\.ts$/, '') + '.ts'))
    graph.set(file.fileName, imports)
    if (file.fileName.startsWith('pages/')) {
      assert.ok(!imports.includes('shell.ts') && !imports.includes('main.ts'), file.fileName)
    }
  }
  const visited = new Set()
  function visit(name, stack) {
    if (visited.has(name)) return
    assert.ok(!stack.includes(name), [...stack, name].join(' -> '))
    for (const dependency of graph.get(name) ?? []) visit(dependency, [...stack, name])
    visited.add(name)
  }
  for (const name of graph.keys()) visit(name, [])
})

const names = ['getTopbarSubtitle', 'primaryTab', 'sectionTabs', 'selectSub', 'selectTab', 'normalizeTab', 'runAction', 'renderPane', 'selectSettingsSection']
const handlers = statements.filter(node => ts.isFunctionDeclaration(node) && names.includes(node.name.text))
assert.equal(handlers.length, names.length)
const registry = statements.find(node => ts.isVariableStatement(node) &&
  node.declarationList.declarations[0].name.getText() === 'pages')
const tabs = statements.filter(node => ts.isVariableStatement(node) &&
  ['primary', 'subTabs'].includes(node.declarationList.declarations[0].name.getText()))
const script = launcherScript([registry, ...tabs, ...handlers].map(node => node.getText().replace(/^export /, '')).join('\n') + '\nObject.keys(pages)')

function fixture() {
  const calls = []
  const canvas = { dataset: {}, scrollTop: 120, classList: { toggle: (_, active) => { canvas.logs = active } } }
  const pane = { setAttribute: (key, value) => { pane[key] = value } }
  const page = label => ({ render: () => label })
  const state = {
    closeDropdown() {}, syncDropdowns() {}, dropdownTarget: field => field,
    esc: String, tx: String, document: { querySelector: () => ({ focus: () => calls.push('focus row') }) },
    tab: 'Settings', icons: {}, canvas, pane, calls,
    settingsPage: page('settings'), systemPage: page('system'), logsPage: page('logs'),
    el(id) {
      if (id === 'canvas') return canvas
      if (id === 'pane') return pane
      return { dataset: {}, querySelector() {}, scrollTo() {}, focus: () => calls.push('focus ' + id), scrollIntoView: () => calls.push('scroll ' + id) }
    },
    updateChrome() {},
    renderProfileControls: () => 'PROFILE BAR',
    t: (text, ...args) => text.replace(/\{(\d+)\}/g, (_, i) => args[i]),
    refreshSettings() {},
    theOrderRuntimes: { load: () => calls.push('runtimes') },
  }
  const ids = runInNewContext(script, state)
  assert.deepEqual([...runInNewContext('primary()', state)], ['Settings', 'System'])
  assert.deepEqual([...ids], ['Settings', 'System', 'Logs'])
  for (const id of ids) assert.equal(state.normalizeTab(id), id)
  return state
}

test('old links focus the new tab and reveal the right System section', () => {
  const s = fixture()
  s.selectTab('Runtimes', true)
  assert.equal(s.pane.innerHTML, 'system')
  assert.equal(s.pane['aria-labelledby'], 'tab-System')
  assert.deepEqual(s.calls.splice(0), ['runtimes', 'focus tab-System', 'scroll runtime-section'])
  s.canvas.scrollTop = 600
  s.selectTab('Setup', true)
  assert.equal(s.canvas.scrollTop, 0)
  assert.equal(s.canvas.dataset.sub, 'Health')
  assert.deepEqual(s.calls.splice(0), ['runtimes', 'focus tab-System'])
  s.selectTab('Console', true)
  assert.equal(s.pane.innerHTML, 'logs')
  assert.equal(s.canvas.logs, true)
  assert.deepEqual(s.calls, ['focus tab-System'])
})

test('same-page and cross-page section selection focus the panel', () => {
  for (const tab of ['System', 'Settings']) {
    const s = fixture()
    s.tab = tab
    s.settingsTab = 'graphics'
    s.drawSettingsTabContent = s.settingsPage.mounted = () => { s.panel = s.settingsTab }
    s.selectSettingsSection('display', s.selectTab)
    assert.equal(s.canvas.scrollTop, 0)
    assert.equal(s.panel, 'display')
    assert.equal(s.calls.at(-1), 'focus row')
  }
})
