#!/usr/bin/env python3
"""Replay sealed packages unchanged and score only after the simulator exits."""
import argparse
import json
from pathlib import Path
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[2]


def replay(root, output, cli, cases, seconds, memory_mib):
    catalogue = json.loads((root / 'CASES.json').read_text())
    if not cases:
        cases = sorted(catalogue)
    if len(set(cases)) != len(cases) or not set(cases) <= set(catalogue):
        raise ValueError("unknown or duplicate scene")
    output.mkdir(parents=True, exist_ok=False)
    configs = output / 'configs'
    configs.mkdir()
    for case in cases:
        if Path(case).name != case or case in ('.', '..'):
            raise ValueError("invalid scene name")
        source = root / case
        config = json.loads((source / 'config.json').read_text())
        if config['source']['kind'] != 'package':
            raise ValueError('sealed packages only')
        config['source']['path'] = str((source / config['source']['path']).resolve())
        config['topology'] = str((source / config['topology']).resolve())
        config['request_metrics_only'] = True
        config['process_limits'] = dict(cpu_seconds=seconds, address_space_mib=memory_mib)
        spec = configs / (case + '.json')
        spec.write_text(json.dumps(config, sort_keys=True))
        with (output / (case + '.log')).open('x') as log:
            result = subprocess.run([sys.executable, str(ROOT / 'scripts/run_workload.py'),
                                     '--config', str(spec), '--out', str(output / case),
                                     '--cli', str(cli)], stdout=log, stderr=subprocess.STDOUT)
        print(case, result.returncode, flush=True)
    return all((output / c / 'intake_report.json').is_file() for c in cases)


if __name__ == '__main__':
    parser = argparse.ArgumentParser()
    parser.add_argument('--root', type=Path, required=True)
    parser.add_argument('--cli', type=Path, required=True)
    parser.add_argument('--out', type=Path, required=True)
    parser.add_argument('--case', nargs='+')
    parser.add_argument('--seconds', type=int, default=120)
    parser.add_argument('--memory-mib', type=int, default=2048)
    a = parser.parse_args()
    sys.exit(0 if replay(a.root, a.out, a.cli, a.case, a.seconds, a.memory_mib) else 1)
