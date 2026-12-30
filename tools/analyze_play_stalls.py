"""Summarize preserved frame gaps and long-frame work counters; never runs a title.

The old Stall logger uses the flip/command thread, while guest_flip CSV events
run on the presentation thread. Magnitude alone cannot join those clocks/frames.
The last-twelve-second 'settled' cutoff matches the tour, not a loading proof.
"""
import argparse
import csv
import hashlib
import json
from pathlib import Path
import re

STALL = re.compile(r'^Stall: ([\d.]+) ms frame; waits: readback ([\d.]+) ms, GPU ticks ([\d.]+) ms, '
                   r'recorder ([\d.]+) ms, host copies ([\d.]+) ms; (\d+) compiles ([\d.]+) ms; GC ([\d.]+) ms')


def fields(line):
    return dict(re.findall(r'(\w+)=([^\s]+)', line))


def join_events(start, end, events):
    joined = []
    for event in events:
        a, b = int(event['start_steady_ns']), int(event['end_steady_ns'])
        if b < a or end < start:
            continue
        overlap = min(end, b) - max(start, a)
        if overlap > 0:
            joined.append({**event, 'overlap_ms': overlap / 1e6,
                           'fully_contained': a >= start and b <= end})
    return joined


def log_stalls(path):
    lines = path.read_text(encoding='utf-8', errors='replace').splitlines()
    events = [{**fields(line), 'line': i + 1} for i, line in enumerate(lines)
              if line.startswith('Compile event:') and 'start_steady_ns=' in line and
              'end_steady_ns=' in line]
    result = []
    for index, line in enumerate(lines):
        match = STALL.match(line)
        if not match or float(match[1]) <= 100:
            continue
        keys = ['frame_ms', 'readback_ms', 'gpu_tick_ms', 'recorder_ms', 'host_copy_wait_ms',
                'compiles', 'compile_ms', 'gc_ms']
        row = dict(zip(keys, map(float, match.groups())))
        row.update(log=str(path), line=index + 1, detail=lines[index:index + 7],
                   loading='unknown in historical log', csv_frame_match='not established')
        timing = fields(line)
        if 'start_steady_ns' in timing and 'end_steady_ns' in timing:
            row['start_ns'], row['end_ns'] = int(timing['start_steady_ns']), int(timing['end_steady_ns'])
            row['compile_events'] = join_events(row['start_ns'], row['end_ns'], events)
        # Aggregate compiler work may overlap and counters are sampled on a
        # different thread. This is evidence of work, not an exact time budget.
        row['dominant_observed_work'] = ('compilation' if row['compile_ms'] >= .7 * row['frame_ms']
            else 'GPU-timeline wait' if row['gpu_tick_ms'] >= .7 * row['frame_ms']
            else 'readback wait' if row['readback_ms'] >= .7 * row['frame_ms'] else 'unattributed')
        result.append(row)
    return result


def frame_gaps(path):
    last_serial = None
    previous = first = None
    rows = []
    with path.open(encoding='utf-8-sig', newline='') as stream:
        for line, record in enumerate(csv.DictReader(stream), start=2):
            if record['event'] != 'guest_flip' or record['loading'] == '1' or record['render_serial'] == last_serial:
                continue
            last_serial = record['render_serial']
            current = int(record['timestamp_ns'])
            if first is None:
                first = current
            if previous is not None:
                delta = (current - previous) / 1e6
                if delta > 100:
                    rows.append({'csv': str(path), 'line': line, 'end_ns': current,
                                 'start_ns': previous, 'frame_ms': delta,
                                 'end_from_first_flip_s': (current - first) / 1e9,
                                 'render_serial': last_serial, 'cause': 'not timestamp-joined to old log'})
            previous = current
    for row in rows:
        row['end_before_last_flip_s'] = (previous - row['end_ns']) / 1e9
        row['settled_by_tour_convention'] = row['end_ns'] > previous - 12_000_000_000
    return rows


def summarize(run):
    logs = sorted((run / 'state-logs').glob('*boot.log'))
    csvs = sorted((run / 'state-logs').glob('performance-*.csv'))
    logged = [row for p in logs for row in log_stalls(p)]
    gaps = [row for p in csvs for row in frame_gaps(p)]
    worst = max(logged, key=lambda row: row['frame_ms'], default=None)
    settled = [g for g in gaps if g['settled_by_tour_convention']]
    return {'run': run.name, 'logged_stalls': logged, 'frame_gaps': gaps,
            'summary': {'log_stalls_over100': len(logged), 'gaps_over100': len(gaps),
                'post3s_gaps_over100': sum(g['end_from_first_flip_s'] > 3 for g in gaps),
                'settled_gaps_over100': len(settled),
                'max_settled_ms': max((g['frame_ms'] for g in settled), default=0),
                'compile_dominant_log_stalls': sum(r['dominant_observed_work'] == 'compilation' for r in logged),
                'worst_log_stall': worst},
            'inputs': [{'path': str(p), 'sha256': hashlib.sha256(p.read_bytes()).hexdigest()}
                       for p in logs + csvs]}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--runs', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    paths = sorted(p for p in args.runs.glob('tour3-*') if p.is_dir())
    if (args.runs / 'sh-bwy040').is_dir():
        paths.append(args.runs / 'sh-bwy040')
    rows = [summarize(p) for p in paths]
    args.output.mkdir(parents=True, exist_ok=False)
    (args.output / 'stalls.json').write_text(json.dumps({
        'schema': 'order-play-stalls-v1', 'runs': rows}, indent=2) + '\n', encoding='utf-8')
    with (args.output / 'stalls.csv').open('w', newline='', encoding='utf-8') as stream:
        keys = ['run', 'log', 'line', 'frame_ms', 'compile_ms', 'compiles', 'gpu_tick_ms',
                'readback_ms', 'host_copy_wait_ms', 'recorder_ms', 'gc_ms', 'dominant_observed_work']
        writer = csv.DictWriter(stream, fieldnames=keys, extrasaction='ignore')
        writer.writeheader()
        for run in rows:
            writer.writerows({'run': run['run'], **stall} for stall in run['logged_stalls'])
    table = ['| Level/run | CSV gaps >100ms after3s | In final12s | Final12s max ms | Logged >100ms | Compile-dominant logged | Worst log evidence |',
             '|---|---:|---:|---:|---:|---:|---|']
    for run in rows:
        s = run['summary']
        worst = s['worst_log_stall']
        evidence = f"{Path(worst['log']).name}:{worst['line']} ({worst['frame_ms']:.1f}ms; compiles {worst['compile_ms']:.1f}ms)" if worst else 'none'
        table.append(f"| {run['run']} | {s['post3s_gaps_over100']} | {s['settled_gaps_over100']} | {s['max_settled_ms']:.2f} | {s['log_stalls_over100']} | {s['compile_dominant_log_stalls']} | {evidence} |")
    (args.output / 'table.md').write_text('\n'.join(table) + '\n', encoding='utf-8')
    print(f"runs={len(rows)} logged_stalls={sum(r['summary']['log_stalls_over100'] for r in rows)} "
          f"compile_dominant={sum(r['summary']['compile_dominant_log_stalls'] for r in rows)}")
    print(args.output)


if __name__ == '__main__':
    main()
