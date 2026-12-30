"""Offline correlation of exported Windows GPU events and preserved Order runs.

Never starts the runtime or queries the GPU. Stop-file timestamps indicate a
request, not proof of process termination or the GPU instruction that faulted.
"""
import argparse
from datetime import datetime, timezone, timedelta
import json
from pathlib import Path


def timestamp(value):
    return datetime.fromisoformat(value.replace('Z', '+00:00')).astimezone(timezone.utc)


def modified(path):
    return datetime.fromtimestamp(path.stat().st_mtime, timezone.utc) if path.exists() else None


def groups(events):
    result = []
    for event in sorted(events, key=lambda e: timestamp(e['time_utc'])):
        at = timestamp(event['time_utc'])
        if not result or at - result[-1]['last'] > timedelta(seconds=2):
            result.append({'first': at, 'last': at, 'records': [], 'messages': set()})
        item = result[-1]
        item['last'] = at
        item['records'].append(event['record_id'])
        item['messages'].update(v for v in event.get('values', []) if isinstance(v, str))
    return result


def runs(root):
    result = []
    for launch in root.glob('*/launch.json'):
        try:
            data = json.loads(launch.read_text(encoding='utf-8-sig'))
            if not data.get('utc'):
                continue
            start = timestamp(data['utc'])
            receipt_path = launch.parent / 'result.json'
            end = modified(receipt_path)
            if end is None:
                continue  # an unfinished run has no bounded historical interval
            item = {'run': launch.parent.name, 'start': start, 'end': end,
                    'stop': modified(launch.parent / 'stop'), 'source': data.get('source_revision'),
                    'experiments': data.get('experiments', {}), 'boot': []}
            receipt = json.loads(receipt_path.read_text(encoding='utf-8-sig'))
            item['result'] = {k: receipt.get(k) for k in ('reason', 'exit_code', 'duration_s')}
            for boot in (launch.parent / 'state-logs').glob('*boot.json'):
                b = json.loads(boot.read_text(encoding='utf-8-sig'))
                begin = datetime.strptime(b['started_utc'], '%Y%m%dT%H%M%S.%fZ').replace(tzinfo=timezone.utc)
                item['boot'].append({'file': str(boot), 'start': begin,
                                     'end': begin + timedelta(seconds=b.get('elapsed_seconds', 0)),
                                     'runtime_exit_code': b.get('runtime_exit_code'),
                                     'forced_stop': b.get('forced_stop'),
                                     'stop_requested': b.get('stop_requested')})
            result.append(item)
        except (OSError, ValueError, KeyError, TypeError):
            continue
    return result


def correlate(event, run):
    if event['last'] < run['start'] or event['first'] > run['end']:
        return None
    first = event['first']
    return {'run': run['run'], 'seconds_from_launch': (first - run['start']).total_seconds(),
            'seconds_from_stop_request': (first - run['stop']).total_seconds() if run['stop'] else None,
            'seconds_before_result': (run['end'] - first).total_seconds(),
            'source': run['source'], 'experiments': run['experiments'], 'result': run['result'],
            'boot': [{**b, 'seconds_from_boot_end': (first - b['end']).total_seconds()}
                     for b in run['boot']]}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--events', type=Path, required=True)
    parser.add_argument('--runs', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    events = groups(json.loads(args.events.read_text(encoding='utf-8-sig')))
    library = runs(args.runs)
    rows = []
    for event in events:
        matches = [m for run in library if (m := correlate(event, run))]
        rows.append({**event, 'messages': sorted(event['messages']), 'matches': matches})
        names = ', '.join(f"{m['run']} stop_delta={m['seconds_from_stop_request']}s" for m in matches)
        print(f"{event['first'].isoformat()} records={len(event['records'])}: {names or 'no bounded Order run'}")
    args.output.write_text(json.dumps({'schema': 'order-gpu-event-correlation-v1',
                                     'runs_indexed': len(library), 'groups': rows}, indent=2,
                                    default=lambda d: d.isoformat()) + '\n', encoding='utf-8')


if __name__ == '__main__':
    main()
