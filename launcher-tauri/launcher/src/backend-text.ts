import { getLanguage, t } from './i18n'

// The native launcher sends these formatted status strings over IPC. Localize
// known messages for display only; the diagnostic log still receives the original.
const formattedMessages: readonly [RegExp, string][] = [
  // A file name only. `Downloading x: cause` is an error chain, not a progress line.
  [/^Downloading ([^:]+)$/, "Downloading {0}"],
  [/^Verifying (.+)$/, 'Verifying {0}'],
  [/^SHA-256 mismatch: (.+) does not match a file for (.+)$/, "SHA-256 mismatch: {0} does not match a file for {1}"],
  [/^SHA-256 mismatch for (.+)\. Expected (.+), received (.+)$/, "SHA-256 mismatch for {0}. Expected {1}, received {2}"],
]

export function backendText(source: string): string {
  if (getLanguage() === 'en') return source
  const download = /^Could not download (.+)\. (HTTP error (\d{3})\.|Certificate verification failed\.|Connection timed out\.|DNS lookup failed\.|Connection failed\.|Network request failed\.)$/.exec(source)
  if (download) {
    const reason = download[3] ? t('HTTP error {0}.', download[3]) : t(download[2])
    return t('Could not download {0}. {1}', download[1], reason)
  }
  let text = t(source)
  for (const [pattern, template] of formattedMessages) {
    text = text.replace(pattern, (_full, ...args: unknown[]) => t(template, ...args.slice(0, -2).map(String)))
  }
  return text
}
