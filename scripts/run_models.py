"""Run portable model presets through the standard CPU intake."""
import argparse
from bisect import bisect_right
from hashlib import sha256
from itertools import accumulate
import json
from pathlib import Path
from statistics import mean

from run_workload import ROOT, run_workload

PROFILES = ROOT / 'profiles/models'
# Synthetic functional probes, not the requests used to calibrate the profiles.
DEFAULTS = {'qwen25-math-7b': (160, 4), 'tinyllama-1.1b': (160, 4),
            'mistral-7b': (128, 32), 'qwen3-32b': (256, 4), 'qwen3-30b-a3b': (128, 16)}


def population(layers, k, experts, seed):
    """Build synthetic top-k rows from per-layer inclusion counts without raw routes."""
    out = bytearray()
    for counts in layers:
        n, remainder = divmod(sum(counts), k)
        if (len(counts) != experts or remainder or not n or min(counts) < 0 or max(counts) > n):
            raise ValueError('invalid expert inclusion counts')
    for sample in range(128):
        for layer, counts in enumerate(layers):
            # Shuffle intervals independently. One systematic draw yields k distinct experts.
            key = f'{seed}/{sample}/{layer}/'.encode()
            order = sorted(range(experts), key=lambda j: sha256(key + bytes([j])).digest())
            ends = list(accumulate(counts[j] for j in order))
            stride = ends[-1] // k
            offset = int.from_bytes(sha256(key).digest(), 'big') % stride
            out.extend(order[bisect_right(ends, offset + i * stride)] for i in range(k))
    return out.hex()


def write(path, value):
    path.write_text(json.dumps(value, indent=2, allow_nan=False) + '\n')


def run(name, args):
    raw = (PROFILES / (name + '.json')).read_bytes()
    data = json.loads(raw)
    if data['schema'] != 'tile2token.model-profile.v1':
        raise ValueError('unknown profile format')
    item = data['target']
    de = item['dense_execution']
    moe = de.get('moe_des')
    if moe:
        layers = data['expert_marginals']
        if len(layers) != de['layers']:
            raise ValueError('routing layer count mismatch')
        moe['decode_route_population_hex'] = population(
            layers, moe['top_k'], len(moe['expert_devices']), moe['seed'])
    prompt, output = DEFAULTS[name]
    prompt = args.prompt_tokens or prompt
    output = args.output_tokens or output
    digest = sha256(raw).hexdigest()
    requests = [dict(request_id=f'req{i}', model_id=de['model_id'], arrival_time_ps=0,
                     prompt_tokens=prompt, decode_tokens=output, priority_class=0)
                for i in range(args.requests)]
    if moe:
        for req in requests:
            req['moe_routing_mode'] = 'online_deferred'
    item.update(trace_name=name, mode='replay', requests=requests, trace_provenance=dict(
        source_mode='synthetic_trace', calibration_level='uncalibrated',
        allowed_claim_scope='exploratory', source_id='synthetic://' + name,
        generation_path='run_models.py', notes=['Synthetic requests, profile SHA-256 ' + digest]))
    folder = args.out / 'inputs' / name
    folder.mkdir(parents=True)
    write(folder / 'workload.json', item)
    write(folder / 'topology.json', data['topology'])
    cfg = dict(schema_version='tilesim.workload_input.v1', run_id=name, topology='topology.json',
               source=dict(kind='workload', path='workload.json', expected_source_mode='synthetic_trace'),
               request_metrics_only=True, compact_device_coverage=True,
               process_limits=dict(cpu_seconds=args.seconds, address_space_mib=args.memory_mib))
    write(folder / 'config.json', cfg)
    dest = args.out / name
    report = run_workload(folder / 'config.json', args.cli, dest)
    rows = json.loads((dest / 'metrics.json').read_bytes())['request_metrics']
    execution = report['execution']
    if (report['status'] != 'completed' or report['target_model_id'] != de['model_id']
            or report['original_timing_used_as_prediction'] is not False
            or not execution['cost_coverage']['device_completions'] or len(rows) != args.requests
            or any(r['status'] != 'completed' or r['has_tpot_sample'] != (output > 1) for r in rows)):
        raise ValueError(name + ': incomplete model simulation')
    coverage = execution['cost_coverage']
    counts = {}
    for record in coverage['selections']:
        selector = record['selection']
        counts[selector] = counts.get(selector, 0) + record['count']

    def ms(key):
        return mean(r[key + '_ps'] for r in rows) / 1e9

    return dict(model=de['model_id'], profile_sha256=digest, requests=len(rows),
                prompt_tokens=prompt, output_tokens=output, source='synthetic_trace',
                ttft_ms=ms('ttft'), tpot_ms=ms('tpot') if output > 1 else None,
                e2e_ms=ms('end_to_end_latency'), device_tasks=execution['cost_coverage']['device_completions'],
                cost_selection=counts, fallback_counts=coverage['fallback_counts'],
                zero_tpot=sum(r['has_tpot_sample'] and r['tpot_ps'] == 0 for r in rows))


def positive(value):
    if int(value) < 1:
        raise argparse.ArgumentTypeError('expected a positive integer')
    return int(value)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--model', choices=['all', *DEFAULTS], default='all')
    parser.add_argument('--cli', required=True, type=Path)
    parser.add_argument('--out', required=True, type=Path)
    parser.add_argument('--requests', type=positive, default=1)
    parser.add_argument('--prompt-tokens', type=positive)
    parser.add_argument('--output-tokens', type=positive)
    parser.add_argument('--seconds', type=positive, default=300)
    parser.add_argument('--memory-mib', type=positive, default=4096)
    args = parser.parse_args()
    args.out = args.out.resolve()
    args.cli = args.cli.resolve(strict=True)
    args.out.mkdir(parents=True)
    results = {}
    for name in (DEFAULTS if args.model == 'all' else [args.model]):
        results[name] = run(name, args)
        print(name, json.dumps(results[name]), flush=True)
    write(args.out / 'summary.json', results)
