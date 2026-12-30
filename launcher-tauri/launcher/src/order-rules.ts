// The Order: 1886. How settings that depend on each other stand. The rules are in one place,
// crates/order-settings/src/rules.rs; this only reads what they say for the screens.
import list from '../../order-supported.json'
import { state } from './state'

export type OrderRule = { value: string | null; locked: boolean; note: string; blocked: Record<string, string> }

let parsed: { text: string; rules: Record<string, OrderRule> } = { text: '', rules: {} }

/** A supported row's standing; undefined outside The Order, so the launcher's own rules apply. */
function orderRule(key: string): OrderRule | undefined {
  const text = state.values?.['order.rules']
  if (!text || !Object.hasOwn(list.settings, key)) return undefined
  if (parsed.text !== text) parsed = { text, rules: JSON.parse(text) }
  return parsed.rules[key] ?? { value: null, locked: false, note: '', blocked: {} }
}

/** What a control shows where that is not what is stored. */
function orderShown(key: string): string | undefined {
  const rule = orderRule(key)
  if (!rule) return undefined
  // The DLSS 5 selector follows the neural rendering row, whatever was last picked here.
  return rule.value ?? (key === 'dlss5' ? state.values.dlss5 : undefined)
}

/** For a select: a choice the rules rule out, with its reason as the tooltip. */
function orderBlocked(key: string, value: string): string {
  const reason = orderRule(key)?.blocked[value]
  return reason ? ` disabled title="${reason.replace(/[&<>"]/g, c => `&#${c.charCodeAt(0)};`)}"` : ''
}

/** What a setting does, for rows the launcher has no words for. */
function orderDescription(key: string): string {
  const row = key === 'dlss5' ? 'neural_rendering' : key
  return [...list.menu, ...list.own].find(spec => spec.key === row)?.desc ?? ''
}

const theOrder = { rule: orderRule, shown: orderShown, blocked: orderBlocked, description: orderDescription }

// The screens reach this the way they reach the order-mode mark: it is only there in The Order.
declare global {
  var theOrderRules: typeof theOrder | undefined
}
globalThis.theOrderRules = theOrder
