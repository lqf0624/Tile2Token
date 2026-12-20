#!/usr/bin/env python3
"""Exercise the standard intake and check completed CPU simulation work."""
import argparse
import json
from pathlib import Path
from statistics import mean
from tempfile import TemporaryDirectory

from run_workload import ROOT, run_workload

EXAMPLES = ROOT / 'docs/examples'


def check(ok, message):
    if not ok:
        raise ValueError(message)


def read(path):
    return json.loads(path.read_bytes())


def inputs(folder):
    spec = EXAMPLES / 'platform_prototype/dense_input.json'
    dense = read(spec)
    yield 'dense', spec
    for name in ('moe', 'pd', 'tile'):
        config = dict(dense, run_id='example-' + name)
        config['source'] = dict(dense['source'])
        topology = spec.parent / dense['topology']
        if name == 'moe':
            source = EXAMPLES / 'moe_capacity/balanced.json'
        else:
            work = read(spec.parent / dense['source']['path'])
            work['trace_name'] = 'example-' + name
            work['trace_provenance']['source_id'] = 'synthetic://example-' + name
            model = work['dense_execution']
            if name == 'pd':
                work['engine_semantic_version'] = 'vllm.0.6.tilesim_pd.v1'
                work['requested_features'].append('disaggregated_serving')
                work['runtime_config'].update(default_tp_degree=1, default_participants=['gpu0'],
                                              max_batch_size=1, prefill_decode_separation=True)
                model.update(pd_prefill_device='gpu0', pd_decode_device='gpu1')
            else:
                model['gemm_des'] = dict(
                    schema_version='tilesim.gemm_des.v1', memory_policy='reload_operands',
                    tile_rows=8, tile_columns=16, output_buffer_slots=4, output_buffer_bytes=32768,
                    communication_group_tiles=1,
                    operation_selectors=[phase + '/' + op for phase in ('prefill', 'decode')
                                         for op in ('attention_output', 'activation_down')])
            source = folder / (name + '-workload.json')
            source.write_text(json.dumps(work, indent=2) + '\n')
        config['source']['path'] = str(source)
        config['topology'] = str(topology)
        path = folder / (name + '.json')
        path.write_text(json.dumps(config, indent=2) + '\n')
        yield name, path


def verify(name, folder, report):
    rows = read(folder / 'metrics.json')['request_metrics']
    ops = read(folder / 'evidence.json')['evidence']['resource_operations']
    check(report['status'] == 'completed' and report['source_mode'] == 'synthetic_trace'
          and len(rows) == report['request_count'] and rows and ops, name + ': incomplete output')
    check(all(r['status'] == 'completed' and r['has_tpot_sample'] for r in rows)
          and all(op['state'] == 'completed' for op in ops), name + ': unfinished execution')
    values = {label: round(mean(r[field] for r in rows) / 1e6, 6)
              for label, field in [('e2e_us', 'end_to_end_latency_ps'), ('ttft_us', 'ttft_ps'),
                                   ('tpot_us', 'tpot_ps')]}
    check(min(values.values()) > 0, name + ': missing latency')
    reductions = [op for op in ops if op['operation_kind'] == 'allreduce']
    if name == 'moe':
        kinds = [op['attributes'].get('operation_kind', '').split('::')[-1] for op in ops]
        check({'moe_router', 'moe_gate_up', 'moe_activation_down', 'moe_combine'} <= set(kinds)
              and any(op['operation_kind'] == 'sendrecv' for op in ops), 'MoE path not exercised')
        values['expert_gate_up'] = kinds.count('moe_gate_up')
    elif name == 'pd':
        moves = [o for o in ops if o['attributes'].get('execution_phase') == 'kv_handoff']
        check(len(moves) == 1 and moves[0]['bytes'] > 0, 'missing KV handoff')
        move = moves[0]
        for phase, device in [('prefill', 'gpu0'), ('decode', 'gpu1')]:
            calls = [o for o in ops if o['operation_kind'] == 'compute_and_memory'
                     and o['attributes'].get('execution_phase') == phase]
            check(calls and all(o['attributes']['placement_id'] == device for o in calls),
                  phase + ': incorrect placement')
            if phase == 'decode':
                check(min(o['start_time_ps'] for o in calls) >= move['completion_time_ps'],
                      'Decode started before KV arrival')
        values['kv_bytes'] = move['bytes']
    else:
        check(reductions, 'missing AllReduce')
        values['allreduce_bytes'] = sum(op['bytes'] for op in reductions)
        if name == 'tile':
            producers = {o['fragment_id']: o for o in ops if o['operation_kind'] == 'compute_and_memory'
                         and o['attributes'].get('modeling_granularity') == 'tile'}
            groups = [o for o in reductions if o['attributes'].get('modeling_granularity') == 'tile']
            check(groups, 'missing Tile communication')
            # Some launches also wait for a previous collective on this channel.
            predecessors = {o['fragment_id']: o for o in groups}
            predecessors.update(producers)
            for op in groups:
                deps = json.loads(op['attributes']['dependency_fragment_ids'])
                check(any(d in producers for d in deps)
                      and all(d in predecessors and predecessors[d]['completion_time_ps'] <= op['start_time_ps']
                              for d in deps), 'invalid Tile release')
            values['tile_allreduces'] = len(groups)
    return dict(requests=len(rows), **values)


def examples(cli, output):
    folder = output / 'inputs'
    folder.mkdir(parents=True)
    summary = {}
    for name, path in inputs(folder):
        report = run_workload(path, cli, output / name)
        summary[name] = verify(name, output / name, report)
        print(name, json.dumps(summary[name]))
    check(summary['tile']['allreduce_bytes'] == summary['dense']['allreduce_bytes'],
          'AllReduce payload changed under tiling')
    (output / 'summary.json').write_text(json.dumps(summary, indent=2) + '\n')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--cli', required=True, type=Path)
    parser.add_argument('--out', type=Path, help='New directory. Without this, run a temporary check.')
    args = parser.parse_args()
    if args.out:
        args.out.mkdir(parents=True)
        examples(args.cli, args.out.resolve())
    else:
        with TemporaryDirectory() as temp:
            examples(args.cli, Path(temp))
