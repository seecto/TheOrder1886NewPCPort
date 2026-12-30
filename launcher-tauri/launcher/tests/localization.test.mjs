import assert from 'node:assert/strict'
import { readFileSync } from 'node:fs'
import { registerHooks } from 'node:module'
import test from 'node:test'
import { runInNewContext } from 'node:vm'
import ts from 'typescript'
import { launcherScript, modules, statements } from './launcher-source.mjs'
import {
  gameSwitchOff, launchFields, friendlyDescriptions, renderDimensions, segmentedGameControls,
  DEFAULT_UPSCALER_MODE,
} from '../src/controls.ts'
import { getLanguage, LAUNCHER_LANGUAGES, setLanguage, systemLocale, t } from '../src/i18n.ts'
import { settingCopy } from '../src/pages/settings/copy.ts'

// Resolve the extensionless imports that Vite normally handles.
registerHooks({
  resolve(specifier, context, next) {
    return next(specifier.startsWith('.') && !specifier.endsWith('.ts') ? specifier + '.ts' : specifier, context)
  },
})
const { groups } = await import('../src/pages/settings/sections.ts')
const { backendText } = await import('../src/backend-text.ts')
const { esc, renderChoices, renderSwitch } = await import('../src/ui.ts')
const read = file => readFileSync(new URL(file, import.meta.url), 'utf8')
const languages = LAUNCHER_LANGUAGES.map(([code]) => code).filter(code => !['en', 'auto'].includes(code))
globalThis.document = { documentElement: {} }

function handlers(state, ...names) {
  const parts = statements.filter(node =>
    (ts.isFunctionDeclaration(node) && names.includes(node.name?.text)) ||
    (ts.isVariableStatement(node) && names.includes(node.declarationList.declarations[0].name.getText())))
  assert.equal(parts.length, names.length)
  runInNewContext(launcherScript(parts.map(node => node.getText().replace(/^export /, '')).join('\n')), state)
  return state
}

test('display hints are translated in every locale', async () => {
  const keys = ['Black bars: {0} picture on a {1} display', 'Larger than display (downsampled)']
  for (const lang of languages) {
    const catalog = (await import('../src/locales/' + lang + '.ts')).default
    for (const key of keys) {
      assert.ok(catalog[key] && catalog[key] !== key, lang + ' ' + key)
      assert.deepEqual(catalog[key].match(/\{\d\}/g)?.sort(), key.match(/\{\d\}/g)?.sort())
    }
  }
})

test('Windows display language, regional aliases and manual overrides', async () => {
  for (const [tag, expected] of [
    ['ar-SA', 'ar'], ['es_MX', 'es'], ['pt-PT', 'pt-BR'], ['zh-SG', 'zh-CN'],
    ['zh-HK', 'zh-TW'], ['zh-Hans-HK', 'zh-CN'], ['zh-Hant', 'zh-TW'], ['xx', 'en'],
  ]) assert.equal(systemLocale([tag]), expected)
  assert.equal(systemLocale(['?', 'ko-KR']), 'ko')
  assert.equal(systemLocale(['ja-JP']), 'ja')
  assert.equal(await setLanguage('auto', 'vi-VN'), 'auto')
  assert.deepEqual(document.documentElement, { lang: 'vi', dir: 'ltr' })
  assert.equal(t('Play'), 'Chơi')
  assert.equal(await setLanguage('vi', 'en-US'), 'vi')
  assert.equal(t('Profile {0}', '3'), 'Hồ sơ 3')
  assert.equal(await setLanguage('auto', 'ar-EG'), 'auto')
  assert.deepEqual(document.documentElement, { lang: 'ar', dir: 'rtl' })
  assert.match(t('Play'), /\p{Script=Arabic}/u)
  assert.match(t('Missing: {0}', 'abc.ini'), /\u2068abc.ini\u2069/)
  assert.ok(t('{0}/{1} Verified', 2, 4).includes('\u2066\u20682\u2069/\u20684\u2069\u2069'))
  assert.equal(t('{0} / {1}', '٢٤٠', '٤٨٠'), '\u2066\u2068٢٤٠\u2069 / \u2068٤٨٠\u2069\u2069')
  assert.match(t('{0} MiB', 5.7) + ' / ' + t('{0} MiB', 9.5), /5\.7.*MiB\u2069\u200e \/ \u200e\u2066.*9\.5.*MiB/)
  await setLanguage('en', 'ar-EG')
  assert.deepEqual(document.documentElement, { lang: 'en', dir: 'ltr' })
  assert.equal(t('Play'), 'Play')
  await Promise.all([setLanguage('fr', null), setLanguage('de', null)])
  assert.equal(getLanguage(), 'de')
  assert.equal(t('toString'), 'toString')
})

test('Vietnamese covers the native descriptions used when the launcher has no shorter copy', async () => {
  const vi = (await import('../src/locales/vi.ts')).default
  const definitions = JSON.parse(read('../src-tauri/src/setting-definitions.json'))
  const descriptions = definitions.map(def => def.description).filter(Boolean)
  assert.ok(descriptions.length > 10)
  assert.deepEqual(descriptions.filter(key => !vi[key]?.trim()), [])
})

test('DLSS sharpener keeps RCAS as default and selects NIS in every language', async () => {
  const key = 'upscaler_sharpener'
  const options = segmentedGameControls[key]
  assert.deepEqual(options.map(o => [o.value, o.label]), [['default', 'RCAS'], ['cas', 'CAS'], ['nis', 'NIS']])
  for (const code of languages) {
    await setLanguage(code, null)
    const hint = t(friendlyDescriptions[key])
    assert.notEqual(hint, friendlyDescriptions[key], code)
    for (const { label } of options) assert.ok(hint.includes(label), code)
    for (const current of ['default', 'rcas', 'cas', 'nis']) {
      const html = renderChoices('setting', key, 'Sharpener', current, options)
      const checked = [...html.matchAll(/data-seg-value="([^"]+)"\s+aria-checked="true"/g)]
      assert.deepEqual(checked.map(m => m[1]), [current === 'rcas' ? 'default' : current], code)
    }
  }
})

test('FSR offers NIS on Radeon and RTX without changing the saved DLSS filter', () => {
  const key = 'upscaler_sharpener'
  const values = { upscaler: 'fsr' }
  const context = handlers({
    config: { launch: {} }, definitions: new Map(), settingValue: key => values[key], renderChoices, t,
  }, 'renderSegmentedHtml')
  const render = value => context.renderSegmentedHtml('setting', key, value, segmentedGameControls[key])
  for (const nvidia of [false, true]) {
    context.isNvidiaGpu = () => nvidia
    for (const up of ['fsr', 'default', 'off']) {
      values.upscaler = up
      assert.match(render('nis'), /data-seg-value="nis"\s+aria-checked="true"/)
      if (up === 'fsr' || !nvidia) {
        assert.doesNotMatch(render('cas'), /data-seg-value="cas"/)
        assert.match(render('cas'), /data-seg-value="default"\s+aria-checked="true"/)
      }
    }
  }
  values.upscaler = 'dlss'
  assert.match(render('cas'), /data-seg-value="cas"\s+aria-checked="true"/)
})

test('the render size preview follows the output resolution and the display', () => {
  for (const [mode, size] of Object.entries({
    native: '1920×1080', 'ultra quality': '1472×832', quality: '1280×720',
    balanced: '1120×624', performance: '960×544', 'ultra performance': '640×368',
  })) assert.equal(renderDimensions('1920x1080', mode, 'dlss', true), size)
  assert.equal(renderDimensions('default', 'native', 'dlss', true), '3840×2160')
  assert.equal(renderDimensions('default', 'native', 'dlss', true, { displayWidth: 2560, displayHeight: 1440 }), '2560×1440')
  for (const mode of ['default', 'auto']) {
    assert.equal(renderDimensions('1920x1080', mode, 'fsr', false), '960×544')
    assert.equal(renderDimensions('1920x1080', mode, 'off', true), '')
  }
  assert.equal(DEFAULT_UPSCALER_MODE, 'performance')
})

test('the localized Auto upscaler mode shows its size without overwriting the saved choice', async () => {
  const values = { upscaler: 'dlss' }
  const state = handlers({
    config: { launch: { resolution: '1920x1080' } }, values, definitions: new Map(), pendingSettingWrites: {},
    settingValue: key => values[key] ?? 'default', displayChoice: key => values[key] ?? 'default',
    t, esc, tx: (...args) => esc(t(...args)), icons: {}, isNvidiaGpu: () => true,
    DEFAULT_UPSCALER_MODE, renderDimensions,
  }, 'renderUpscalerModeSelectHtml', 'formatChoiceLabel', 'CHOICE_LABELS')
  assert.equal(languages.length, 14)
  for (const code of ['en', ...languages]) {
    await setLanguage(code, null)
    const hint = t(friendlyDescriptions.upscaler_mode)
    if (code !== 'en') assert.notEqual(hint, friendlyDescriptions.upscaler_mode, code)
    assert.ok(hint.trim(), code)
    const html = state.renderUpscalerModeSelectHtml('setting-upscaler_mode')
    const label = t('Auto ({0})', t('Performance'))
    assert.ok(html.includes(`value="default" selected>${esc(label)} · \u2066960×544\u2069</option>`), code)
    assert.equal(values.upscaler_mode, undefined)
    values.upscaler = 'off'
    const disabled = state.renderUpscalerModeSelectHtml('setting-upscaler_mode', true)
    assert.ok(disabled.includes('disabled') && !disabled.includes('×'), code)
    values.upscaler = 'dlss'
  }
  await setLanguage('en', null)
})

test('Frame Warp and reach are described in every locale and preserve degree choices', async () => {
  const warp = { key: 'frame_warp', label: 'Reflex Frame Warp' }
  const reach = { key: 'frame_warp_reach', label: 'Frame Warp reach', defaultDetail: '1.9', choices: ['1.0', '1.5', '1.9', '2.5', '3.0', '4.0'] }
  const values = { frame_warp: 'on' }
  const value = key => values[key] ?? 'default'
  const state = handlers({
    config: { launch: {} }, settingValue: value, displayChoice: value, isGameSettingModified: () => false,
    getFieldDimState: () => ({ disabled: false }), isBinarySwitchDef: () => false,
    gameSwitchOff, segmentedGameControls, friendlyDescriptions, icons: {},
    t, esc, tx: (...args) => esc(t(...args)), renderSwitch,
  }, 'renderGameSettingRow', 'formatChoiceLabel', 'defaultChoiceLabel', 'CHOICE_LABELS')
  for (const code of languages) {
    await setLanguage(code, null)
    const enabled = state.renderGameSettingRow(warp)
    assert.match(enabled, /data-game-switch="frame_warp"[^>]* checked>/, code)
    const description = t(friendlyDescriptions.frame_warp)
    assert.notEqual(description, friendlyDescriptions.frame_warp, code)
    assert.ok(enabled.includes(esc(description)), code)
    assert.ok(description.includes('RTX') && !description.includes('.dll'), code)

    const row = state.renderGameSettingRow(reach)
    assert.ok(row.includes(esc(t(reach.label))), code)
    const help = t(friendlyDescriptions.frame_warp_reach)
    assert.notEqual(help, friendlyDescriptions.frame_warp_reach, code)
    assert.ok(row.includes(esc(help)) && /1[.,]9/.test(help), code)
    assert.ok(row.includes(esc(t('Auto ({0})', '1.9'))), code)
    for (const choice of reach.choices) assert.ok(row.includes('<option value="' + choice + '">'), code)
  }
  await setLanguage('en', null)
})

test('segmented controls translate visible labels without changing stored values', async () => {
  const groups = [
    ...Object.entries(segmentedGameControls).map(([key, options]) => ['setting', key, options]),
    ...launchFields.filter(f => f.control === 'segmented').map(f =>
      ['option', f.key, f.choices.map(([value, label]) => ({ value, label }))]),
  ]
  for (const code of languages) {
    await setLanguage(code, null)
    const catalog = (await import('../src/locales/' + code + '.ts')).default
    for (const [kind, key, options] of groups) {
      const html = renderChoices(kind, key, key, options[0].value, options)
        for (const { value, label } of options) {
        assert.ok(html.includes('data-seg-value="' + esc(value) + '"'), code + ' ' + key + ' ' + value)
        assert.ok(html.includes('>' + esc(catalog[label] ?? label) + '</button>'), code + ' ' + key + ' ' + label)
      }
    }
  }
})

test('DLSS choices preserve model letters, precision and sparsity in every language', async () => {
  const technical = label => (label.match(/(?<!\p{L})(?:[A-Z]|FP16|INT8|2:4)(?!\p{L})/gu) ?? []).sort()
  for (const code of languages) {
    await setLanguage(code, null)
    for (const key of ['dlssPreset']) {
      const { choices } = launchFields.find(field => field.key === key)
      for (const [, label] of choices) assert.deepEqual(technical(t(label)), technical(label), code + ' ' + label)
    }
  }
})

// Run just the formatter with an identity translator. This gives the exact catalog keys
// used in save notices, without booting the launcher.
// Run just the launcher's formatter with an identity translator. This gives us
// the exact catalog keys used in save notices and search, including numeric
// prefixes such as "1 level down", without booting the launcher.
function gameChoiceLabels(values) {
  const declarations = statements.filter(node =>
    (ts.isVariableStatement(node) && node.declarationList.declarations.some(d => d.name.getText() === 'CHOICE_LABELS')) ||
    (ts.isFunctionDeclaration(node) && node.name?.text === 'formatChoiceLabel'))
  const source = declarations.map(node => node.getText()).join('\n') + '\nformatChoiceLabel'
  const format = runInNewContext(launcherScript(source), { t: text => text })
  return values.map(value => format(value))
}

function requiredMessages() {
  const required = new Set()
  for (const section of Object.values(groups)) for (const [label] of section) required.add(label)
  for (const { choices } of launchFields) {
    for (const [, label] of choices ?? []) required.add(label)
  }
  const definitions = JSON.parse(read('../src-tauri/src/setting-definitions.json'))
  for (const def of definitions) {
    required.add(def.label)
    for (const label of gameChoiceLabels(def.choices ?? [])) required.add(label)
  }
  for (const root of modules) {
    function scan(node) {
      if (ts.isStringLiteralLike(node)) {
        const p = node.parent
        const call = ts.isCallExpression(p) && (
          (['t', 'tx', 'backendText'].includes(p.expression.getText()) && p.arguments[0] === node) ||
          (['renderSwitch', 'renderChoices'].includes(p.expression.getText()) && p.arguments[2] === node)
        )
        // Status fields reach backendText later, including conditional path details.
        const expr = ts.isConditionalExpression(p) && p.condition !== node ? p : node
        const prop = expr.parent
        const field = ts.isPropertyAssignment(prop) && prop.initializer === expr &&
          (/^(label|shortLabel|help|hint|description|placeholder|title|offHint|tagline|message|detail)$/.test(prop.name.getText()) ||
            ['CHOICE_LABELS', 'friendlyDescriptions'].includes(prop.parent.parent.name?.getText()))
        const pathError = ts.isBinaryExpression(p) && p.operatorToken.kind === ts.SyntaxKind.QuestionQuestionToken &&
          p.right === node && ts.isPropertyAccessExpression(p.left) && p.left.name.text === 'reason'
        if (call || field || pathError || (root.fileName === 'backend-text.ts' && ts.isArrayLiteralExpression(p))) required.add(node.text)
      }
      ts.forEachChild(node, scan)
    }
    scan(root)
  }
  for (const match of read('../src-tauri/src/runtimes.rs').matchAll(/detail: "([^"]+)"/g)) required.add(match[1])
  const brands = /^(?:Xbox|PlayStation|DLSS|XeSS|FSR|RCAS|CAS|NIS|NVIDIA Reflex|The Order|USB|LS\+RS|[LR][SBT]|[A-Z]|MB|GB|MiB|GiB|order\.exe)$/
  return [...required].filter(key => /[a-z]/i.test(key) && !brands.test(key))
}

test('catalogs cover launcher controls, messages and runtime descriptions', async () => {
  const required = requiredMessages()
  const tokens = text => (text.match(/\{\d+\}|<\/?[a-z]+>/gi) ?? []).sort()
  for (const code of languages) {
    const catalog = (await import('../src/locales/' + code + '.ts')).default
    assert.deepEqual(required.filter(key => !Object.hasOwn(catalog, key) || !catalog[key].trim()), [], code)
    assert.equal(catalog['The Order'], 'The Order', code)
    for (const [source, text] of Object.entries(catalog)) {
      assert.deepEqual(tokens(text), tokens(source), code + ' ' + source)
    }
    await setLanguage(code, null)
    assert.equal(t('Play'), catalog.Play)
    assert.doesNotMatch(catalog['Neural Rendering'], /[(（]/, code + ' duplicates a row tag')
    assert.notEqual(backendText('Verifying SDL3'), 'Verifying SDL3')
    assert.equal(backendText('untouched diagnostic 0x1234'), 'untouched diagnostic 0x1234')
    for (const reason of ['Certificate verification failed.', 'DNS lookup failed.', 'Connection timed out.',
      'Network request failed.', 'Connection failed.', 'HTTP error 503.']) {
      const message = backendText('Could not download SDL3 3.4.20. ' + reason)
      assert.ok(message.includes('SDL3 3.4.20') && !message.includes(reason), code + ' ' + message)
      if (reason.startsWith('HTTP')) assert.ok(message.includes('503'))
    }
  }
})

// The updater's progress lines reach the update banner as English text over IPC.
// Read them from the native source so a pattern here cannot drift from what is sent.
test('profile labels, dialogs and errors use all 14 catalogs and keep stable option values', async () => {
  const names = ['renderProfileSelect', 'renderProfileControls', 'profileLabel', 'profileError']
  const handlers = statements.filter(node => ts.isFunctionDeclaration(node) && names.includes(node.name.text))
  const state = {
    config: { activeProfile: 'Default', profiles: { 'Profile 1': {}, 'A <B> & "C"': {} } },
    esc, t, tx: (...args) => esc(t(...args)), icons: {},
  }
  runInNewContext(launcherScript(handlers.map(node => node.getText()).join('\n')), state)
  const source = read('../src/profiles.ts')
  const keys = [...source.matchAll(/\btx?\('([^']+)'/g)].map(match => match[1])
  assert.equal(languages.length, 14)
  for (const code of ['en', ...languages]) {
    await setLanguage(code, null)
    if (code !== 'en') {
      for (const key of keys) assert.notEqual(t(key), key, code + ' ' + key)
    }
    const settings = state.renderProfileControls()
    assert.ok(settings.includes('value="Default" selected>' + esc(t('Default')) + '</option>'))
    assert.ok(settings.includes('value="Profile 1">' + esc(t('Profile {0}', 1)) + '</option>'))
    assert.ok(settings.includes('value="">' + esc(t('New profile')) + '</option>'))
    assert.ok(settings.includes(esc('A <B> & "C"')))
    assert.doesNotMatch(settings, /<B>/)
    for (const action of ['Import', 'Export', 'Rename', 'Delete', 'Save']) {
      assert.ok(settings.includes('aria-label="' + esc(t(action + ' profile')) + '"'))
    }
    assert.match(settings, /data-action="profile-delete"[^>]* disabled>/)
    assert.match(settings, /data-action="profile-rename"[^>]* disabled>/)
    assert.equal(state.profileError('invalid-profile'), t('Choose a valid profile JSON file up to 256 KiB.'))
    assert.equal(state.profileError('profile-root'), t('The profile must be a JSON object.'))
    assert.equal(state.profileError('profile-name'), t('Use a profile name of 1 to 40 characters.'))
    const message = 'The The Order executable needs a parent directory'
    if (code !== 'en') assert.notEqual(t(message), message, code)
    assert.match(t(message), /The Order/)
    const error = state.profileError('profile-field:' + JSON.stringify([
      'invalid', 'settings.frame_rate', '"55"', '"30", "60"',
    ]))
    for (const token of ['settings.frame_rate', '"55"', '"30", "60"']) {
      assert.ok(error.includes(token), code + ' ' + error)
    }
    assert.doesNotMatch(error, /\{\d+\}|256 KiB/)
    assert.equal(state.profileError('profile-field:bad'), state.profileError('invalid-profile'))
  }
  await setLanguage('en', null)
})
