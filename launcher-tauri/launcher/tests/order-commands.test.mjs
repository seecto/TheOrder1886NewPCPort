import assert from 'node:assert/strict'
import { readFileSync } from 'node:fs'
import test from 'node:test'

const read = path => readFileSync(new URL(path, import.meta.url), 'utf8')

// A command missing from the list is refused before it runs: the control does nothing.
test('every command of The Order is allowed', () => {
  const allowed = JSON.parse(read('../../order-supported.json')).commands
  const commands = [...read('../src-tauri/src/main.rs').matchAll(/^\s*order::(order_\w+),/gm)].map(m => m[1])
  assert.ok(commands.length >= 10)
  assert.deepEqual(commands.filter(name => !allowed.includes(name)), [])
})
