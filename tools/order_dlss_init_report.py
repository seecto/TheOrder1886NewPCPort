"""Join DLSS API wall phases to distinct rendered-flip gaps; never infer absent timings."""
import argparse
import csv
import json
from pathlib import Path
import re


def report(boot, rows):
    clock = re.search(r'Upscaler clock: steady_ns=(\d+) qpc_ns=(\d+)', boot)
    offset = int(clock[1]) - int(clock[2]) if clock and int(clock[2]) else None
    phases = []
    for match in re.finditer(r'DLSS init: phase=(\w+) start_qpc_ns=(\d+) end_qpc_ns=(\d+) '
                             r'ms=([\d.]+) result=(\d+)', boot):
        begin, end = int(match[2]), int(match[3])
        if begin <= 0 or end < begin:
            raise ValueError('invalid DLSS phase clock')
        phases.append(dict(phase=match[1], start_qpc_ns=begin, end_qpc_ns=end,
                           api_wall_ms=(end-begin)/1e6, result=int(match[5])))
    gaps, previous = [], None
    for row in rows:
        if row['loading'] == '1':
            previous = None
            continue
        if row['event'] != 'guest_flip' or row['render_serial'] == '0':
            continue
        if previous and row['render_serial'] == previous['render_serial']:
            continue
        if previous and row['render_serial'] != previous['render_serial']:
            begin, end = int(previous['timestamp_ns']), int(row['timestamp_ns'])
            if end < begin:
                raise ValueError('presentation CSV clock went backwards')
            overlap = []
            if offset is not None:
                for phase in phases:
                    ns = max(0, min(end, phase['end_qpc_ns']+offset)-max(begin, phase['start_qpc_ns']+offset))
                    if ns:
                        overlap.append(dict(phase=phase['phase'], api_wall_overlap_ms=ns/1e6))
            gaps.append(dict(start_ns=begin, end_ns=end, gap_ms=(end-begin)/1e6,
                             before_serial=previous['render_serial'], after_serial=row['render_serial'],
                             initialization_overlap=overlap))
        previous = row
    return dict(schema='order-dlss-init-v1', phases=phases,
                clock_offset_ns=offset, largest_gaps=sorted(gaps,key=lambda x:-x['gap_ms'])[:8],
                preparation_logged='Upscaler prepare: DLSS ready before play' in boot,
                attribution_available=bool(phases) and offset is not None,
                limits='API wall overlap is not GPU time or proof of sole causation. '
                       'Old logs without phase timing cannot attribute their gaps to DLSS.')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('run', type=Path)
    args = parser.parse_args()
    logs = list((args.run/'state-logs').glob('*boot.log'))
    traces = list((args.run/'state-logs').glob('performance*.csv'))
    if len(logs) != 1 or len(traces) != 1:
        parser.error('expected exactly one boot log and one presentation CSV')
    with traces[0].open(encoding='utf-8-sig',newline='') as stream:
        result = report(logs[0].read_text(encoding='utf-8',errors='replace'),csv.DictReader(stream))
    print(json.dumps(result,indent=2))


if __name__ == '__main__':
    main()
