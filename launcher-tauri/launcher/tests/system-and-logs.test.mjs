import assert from 'node:assert/strict'
import test from 'node:test'
import { runInNewContext } from 'node:vm'
import ts from 'typescript'
import { launcherScript, statements } from './launcher-source.mjs'

function fixture(names, app) {
  const handlers = statements.filter(node => ts.isFunctionDeclaration(node) && names.includes(node.name?.text))
  assert.equal(handlers.length, names.length)
  runInNewContext(launcherScript(handlers.map(node => node.getText().replace(/^export /, '')).join('\n')), app)
  return app
}

test('Updates opens above its trigger in the bottom bar, starts at its edge and stays within the resized viewport in either direction', () => {
  const anchor = { left: 660, right: 930, top: 375, bottom: 415 }
  const menu = { style: {}, matches: () => true, getBoundingClientRect: () => ({ width: 300, height: 150 }) }
  const app = fixture(['positionUpdateMenu'], {
    document: { documentElement: { dir: 'ltr' } }, window: { innerWidth: 1040, innerHeight: 700 },
    el: id => id === 'update-menu' ? menu : { getBoundingClientRect: () => anchor },
  })
  app.positionUpdateMenu()
  assert.deepEqual(menu.style, { left: '660px', top: '219px' })
  app.window.innerWidth = 547
  app.window.innerHeight = 373
  Object.assign(anchor, { left: 30, right: 280, top: 90, bottom: 130 })
  app.positionUpdateMenu()
  assert.deepEqual(menu.style, { left: '30px', top: '136px' })
  app.document.documentElement.dir = 'rtl'
  app.positionUpdateMenu()
  assert.equal(menu.style.left, '12px')
  anchor.right = 540
  app.positionUpdateMenu()
  assert.equal(menu.style.left, '235px')
})
