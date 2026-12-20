"""Use one CPU executable for model predictions, collective replay and optional scoring."""
import argparse
import hashlib
import json
from pathlib import Path
import subprocess
import sys

from replay_model_suite import replay
from score_model_suite import evaluate

ROOT = Path(__file__).resolve().parents[2]


def load(path):
    return json.loads(path.read_bytes())


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def execute(script, cli, out, *args):
    subprocess.run([sys.executable, '-B', '-S', ROOT / script, '--cli', cli, '--out', out, *args],
                   check=True)
    return load(out / 'summary.json')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--cli', type=Path, required=True)
    parser.add_argument('--out', type=Path, required=True)
    parser.add_argument('--only', choices=('models', 'collectives'))
    parser.add_argument('--model-suite', type=Path, help='Trusted local directory containing CASES.json')
    parser.add_argument('--seconds', type=int, default=300, help='CPU seconds per sealed model scenario')
    parser.add_argument('--memory-mib', type=int, default=4096, help='Address space per sealed model scenario')
    parser.add_argument('--comm-inputs', type=Path)
    parser.add_argument('--comm-observed', type=Path)
    args = parser.parse_args()
    if args.only == 'collectives' and args.model_suite:
        parser.error('model suite specified but models disabled')
    if args.only == 'models' and (args.comm_inputs or args.comm_observed):
        parser.error('communication data specified but collectives disabled')
    if args.comm_observed and not args.comm_inputs:
        parser.error('observations require matching communication inputs')
    if min(args.seconds, args.memory_mib) <= 0:
        parser.error('positive limits required')
    cli = args.cli.resolve(strict=True)
    out = args.out.resolve()
    out.mkdir(parents=True)
    report = {'cli_sha256': digest(cli)}
    if args.only != 'collectives':
        folder = out / 'models'
        if args.model_suite:
            root = args.model_suite.resolve(strict=True)
            if not load(root / 'CASES.json'):
                raise ValueError('empty suite')
            ok = replay(root, folder, cli, [], args.seconds, args.memory_mib)
            result = evaluate(root, folder)
            (out / 'model-scores.json').write_text(json.dumps(result, indent=2, allow_nan=False) + '\n')
            if not ok or result['missing'] or not result['models']:
                raise ValueError('incomplete replay, see model-scores.json')
            if {c['cli'] for c in result['cases'].values()} != {report['cli_sha256']}:
                raise ValueError('model executable changed')
            report['models'] = dict(mode='sealed', cases=result['completed'],
                                    fidelity_pct=result['models'],
                                    meets_85_pct={k: v >= 85 for k, v in result['models'].items()})
        else:
            records = execute('scripts/run_models.py', cli, folder,
                              '--seconds', str(args.seconds), '--memory-mib', str(args.memory_mib))
            if any(load(folder / name / 'intake_report.json')['cli_sha256'] != report['cli_sha256']
                   for name in records):
                raise ValueError('model executable changed')
            report['models'] = dict(mode='synthetic', predictions=records)
    if args.only != 'models':
        extra = []
        if args.comm_inputs:
            extra += ['--inputs', args.comm_inputs]
        if args.comm_observed:
            extra += ['--observed', args.comm_observed]
        script = 'collectives/run.py'
        if not (ROOT / script).is_file():
            script = 'tools/release/preview/collectives/run.py'
        section = execute(script, cli, out / 'collectives', *extra)
        if section['cli_sha256'] != report['cli_sha256']:
            raise ValueError('collective executable changed')
        report['collectives'] = section
    if digest(cli) != report['cli_sha256']:
        raise ValueError('executable changed during verification')
    (out / 'summary.json').write_text(json.dumps(report, indent=2, allow_nan=False) + '\n')
    print('Report:', out / 'summary.json')


if __name__ == '__main__':
    main()
