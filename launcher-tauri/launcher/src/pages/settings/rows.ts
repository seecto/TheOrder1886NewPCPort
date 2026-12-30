import { renderFieldByKey, tx } from '../../render'
import { groups, type Section } from './sections'

function fields(keys: string[]): string {
  return `<div class="flat-rows">${keys.map(renderFieldByKey).join('')}</div>`
}

function group(label: string, contents: string): string {
  return `<div class="adv-section"><h3 class="adv-section-title">${tx(label)}</h3>${contents}</div>`
}

export function renderSection(section: Section): string {
  return groups[section.id].map(([label, keys]) => group(label, fields(keys))).join('')
}
