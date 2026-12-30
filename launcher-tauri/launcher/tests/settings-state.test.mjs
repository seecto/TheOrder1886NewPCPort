import assert from 'node:assert/strict'
import test from 'node:test'
import { runInNewContext } from 'node:vm'
import ts from 'typescript'
import { launcherScript, statements } from './launcher-source.mjs'
import { segmentedGameControls } from '../src/controls.ts'

const names = ['settingValue', 'isGameSettingModified']
const functions = statements.filter(n => ts.isFunctionDeclaration(n) && names.includes(n.name.text))
assert.equal(functions.length, names.length)
const script = launcherScript(functions.map(n => n.getText().replace(/^export /, '')).join('\n'))

function fixture() {
  const state = { segmentedGameControls, values: {}, pendingSettingWrites: {}, config: { launch: {} } }
  runInNewContext(script, state)
  return state
}

test('a default saved under its own name does not count as changed', () => {
  const s = fixture()
  for (const [key, same, other] of [['upscaler_sharpener', 'rcas', 'nis'], ['anisotropic_filtering', 'on', 'off']]) {
    for (const [value, modified] of [['default', false], [same, false], [other, true]]) {
      s.values[key] = value
      assert.equal(s.isGameSettingModified(key), modified, key + ' ' + value)
    }
  }
})
