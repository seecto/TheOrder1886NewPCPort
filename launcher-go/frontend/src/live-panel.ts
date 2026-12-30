/** What the running game and the GPU report, and how a setting reaches the game. */
export type GPUReading = {
  load: number | null; memory_used: number | null; memory_total: number | null;
  clock: number | null; power: number | null; temperature: number | null;
};
export type LiveStatus = {
  running: boolean; frames: { fps: number; worst_ms: number } | null; reason: string;
};
export type Applies = 'now' | 'restart' | 'launcher';

type Translate = (value: string) => string;
type Escape = (value: unknown) => string;

export function applyBadge(applies: Applies | undefined, t: Translate, escape: Escape) {
  if (applies === 'now') return `<span class="apply-badge now">${escape(t('Applies now'))}</span>`;
  if (applies === 'restart') return `<span class="apply-badge">${escape(t('Needs restart'))}</span>`;
  return '';
}

/** A value the driver does not report is shown as a dash, never as zero. */
export function gpuRows(reading: GPUReading | null): [string, string][] {
  const show = (value: number | null | undefined, unit: string, digits = 0) =>
    value === null || value === undefined ? '—' : `${value.toFixed(digits)} ${unit}`;
  const memory = reading && reading.memory_used !== null && reading.memory_total !== null
    ? `${(reading.memory_used / 1024).toFixed(1)} / ${(reading.memory_total / 1024).toFixed(1)} GiB` : '—';
  return [
    ['GPU load', show(reading?.load, '%')], ['Video memory', memory],
    ['GPU clock', show(reading?.clock, 'MHz')], ['Power', show(reading?.power, 'W', 0)],
    ['Temperature', show(reading?.temperature, '°C')],
  ];
}

export function frameText(status: LiveStatus | null) {
  return status?.frames ? `${status.frames.fps.toFixed(1)} FPS (worst frame ${status.frames.worst_ms.toFixed(0)} ms)` : '—';
}

export function statusLine(reading: GPUReading | null, status: LiveStatus | null) {
  const parts = gpuRows(reading).map(([name, value]) => `${name} ${value}`);
  if (status?.frames) parts.unshift(frameText(status));
  return parts.join(' · ');
}

export function liveSection(reading: GPUReading | null, status: LiveStatus | null, failure: string,
                            t: Translate, escape: Escape) {
  const rows = [['Frame rate', frameText(status)] as [string, string], ...gpuRows(reading)];
  return `<h2>${escape(t('Live readings'))}</h2><dl class="readings">${rows.map(([name, value]) =>
    `<div><dt>${escape(t(name))}</dt><dd>${escape(value)}</dd></div>`).join('')}</dl>` +
    (failure ? `<p role="alert" class="error">${escape(failure)}</p>` : '') +
    (status?.reason ? `<p class="quiet-copy">${escape(t(status.reason))}</p>` : '');
}
