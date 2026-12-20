"""Exercise both installed CMake target names from a separate Linux project."""
import argparse
import json
from pathlib import Path
import shutil
import subprocess
import sys
from tempfile import TemporaryDirectory

ROOT = Path(__file__).resolve().parents[2]


def run(*args):
    subprocess.run(args, check=True)


def check(build, cmake, config, expected_summary=None):
    with TemporaryDirectory() as tmp:
        work = Path(tmp)
        stage = work / 'install prefix'
        run(cmake, '--install', build.resolve(), '--prefix', stage,
            *(['--config', config] if config else []))
        prefix = stage.rename(work / 'relocated prefix')
        config_file, = prefix.rglob('TileSimConfig.cmake')
        consumer = work / 'consumer'
        shutil.copytree(ROOT / 'tests/package_consumer', consumer)
        out = work / 'build'
        run(cmake, '-S', consumer, '-B', out, f'-DTileSim_DIR={config_file.parent}',
            '-DCMAKE_EXPORT_COMPILE_COMMANDS=ON', '-DCMAKE_CXX_STANDARD=14')
        run(cmake, '--build', out, '--parallel', '1')
        for row in json.loads((out / 'compile_commands.json').read_text()):
            if any(flag in row['command'].split() for flag in ('-Werror', '-Wno-missing-field-initializers')):
                raise ValueError('project warning policy leaked into consumer')
        run(out / 'TileSimPackageConsumer')
        samples = work / 'examples'
        run(sys.executable, '-B', '-S', ROOT / 'scripts/run_cpu_examples.py',
            '--cli', prefix / 'bin/TileSimCLI', '--out', samples)
        if expected_summary is not None:
            reference = json.loads(expected_summary.read_bytes())
            observed = json.loads((samples / 'summary.json').read_bytes())
            if observed != reference:
                changed = sorted(k for k in set(reference) | set(observed)
                                 if reference.get(k) != observed.get(k))
                raise ValueError(f'CPU regression in {changed}: expected {reference}, got {observed}')
            print('All four CPU summaries matched the frozen synthetic reference.')
        for case in ('dense', 'moe', 'pd', 'tile'):
            scenario = samples / case
            expected = (scenario / 'metrics.json').read_bytes()
            actual = work / (case + '.json')
            run(out / 'simulate', json.loads(expected)['run_id'],
                scenario / 'package/entry_trace.json', scenario / 'topology.json', actual)
            if actual.read_bytes() != expected:
                raise ValueError(case + ': installed C++ API and CLI differ')
        print('Installed package: both targets linked and all four metrics reports matched.')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--build', type=Path, required=True)
    parser.add_argument('--cmake', default='cmake')
    parser.add_argument('--config', nargs='?')
    parser.add_argument('--expected', type=Path, help='Frozen CPU example summary')
    args = parser.parse_args()
    check(args.build, args.cmake, args.config, args.expected)
