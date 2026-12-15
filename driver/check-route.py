"""Test a single installed virtual cable without opening a physical microphone."""
import argparse
import json
from datetime import datetime
from pathlib import Path
import subprocess
import sys

root = Path(__file__).resolve().parents[1]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--route', choices=['onlyme', 'vbcable', 'vac1'], default='onlyme')
    parser.add_argument('--exe', type=Path, default=root/'build'/'onlyme.exe')
    parser.add_argument('--local-only', action='store_true',
                        help='I closed voice chat, games, OnlyMe and other apps using this cable')
    args = parser.parse_args()
    exe = str(args.exe.resolve())
    result = subprocess.run([exe, 'devices', '--json'], stdout=subprocess.PIPE, check=True)
    all_devices = json.loads(result.stdout)['endpoints']
    pair = {}
    for flow in ['render', 'capture']:
        choices = [d for d in all_devices if d['flow'] == flow and d.get('virtual_route') == args.route]
        if len(choices) != 1:
            sys.exit(f'{args.route}: expected 1 {flow} endpoint, found {len(choices)}. No sound sent.')
        d = choices[0]
        print(flow, d['friendly_name'], d['mix_sample_rate'], 'Hz', flush=True)
        if d['mix_sample_rate'] != 48000:
            sys.exit('Both shared endpoints need 48 kHz for this test.')
        pair[flow] = d['id']
    if not args.local_only:
        print('Enumeration passed. No sound sent. Use --local-only for a 45 s synthetic probe.')
        return
    out = 'runs_route_' + args.route + '_' + datetime.now().strftime('%Y%m%d_%H%M%S_%f')
    directory = root/out
    directory.mkdir()
    subprocess.run([exe, 'diagnose', '--mode', 'B', '--local-only', '--synthetic-probe',
                    '--cable-render-id', pair['render'], '--cable-capture-id', pair['capture'],
                    '--seconds', '45', '--period-ms', '3', '--out', out], cwd=root, check=True)
    meta = json.loads((directory/'diagnose_meta.json').read_text(encoding='utf8'))
    if meta['source'] != 'synthetic_probe' or any(
            meta[k]['dropped_log_frames'] for k in ('raw', 'cable_capture')):
        sys.exit('Unexpected source or log loss. No latency claim.')
    subprocess.run([sys.executable, str(root/'output/OnlyMe/bench/latency.py'),
                    '--raw', 'raw.wav', 'raw.csv', '--virtual', 'wet.wav', 'wet.csv',
                    '--out', 'audit'], cwd=directory, check=True)
    report = json.loads((directory/'audit/latency.json').read_text(encoding='utf8'))
    if report['status'] != 'WITHIN_DELAY_BUDGET':
        sys.exit('Route did not pass the latency and continuity checks.')
    print('PASS: reader-to-reader cable delay only. No voice model, game or network.')


if __name__ == '__main__':
    main()
