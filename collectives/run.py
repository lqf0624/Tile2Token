"""Generate 16-rank ring partitions and compare whole-call completion times."""
import argparse
from collections import Counter, defaultdict
from copy import deepcopy
from hashlib import sha256
import json
import os
from pathlib import Path
from statistics import fmean, geometric_mean
import subprocess
from tempfile import TemporaryDirectory


PROFILE = Path(__file__).with_name('profiles.json')
CFG = json.loads(PROFILE.read_bytes())
N = 16
AR = '114688-1'


def require(ok, reason):
    if not ok:
        raise ValueError(reason)


def dump(path, value):
    path.write_text(json.dumps(value, indent=2, allow_nan=False) + '\n')


def driver(op):
    doc = deepcopy(CFG['driver_parameters'])
    dense = doc['dense_execution']
    dense['device_performance_profile'] = CFG['device_profiles'][op]
    dense['device_profile_environment']['calibration_basis'] = dense['device_performance_profile']['calibration_basis']
    doc['requests'] = [dict(request_id='collective-driver', model_id=dense['model_id'],
                            priority_class=0, arrival_time_ps=0, prompt_tokens=1, decode_tokens=1)]
    doc['trace_name'] = 'collective-boundary-' + op
    return doc


def program(shape, entries, service):
    """Build the GPU and send/receive dependency graph, without completion labels."""
    cfg = CFG['shapes'][shape]
    reduce = cfg['operation'] == 'allreduce'
    size, lanes = map(int, shape.split('-'))
    dense = CFG['driver_parameters']['dense_execution']
    tasks, slices, devices, channels = {}, [], [], {}

    def add(key, kind, deps, resource, width, offset=0, extent=None):
        is_gpu = resource['kind'] == 'device'
        cond = 'device_task_completed' if is_gpu else 'collective_completed'
        (devices if is_gpu else slices).append(dict(
            local_partition_id=key, operation_kind=kind, completion_condition=cond,
            dependency_partition_ids=deps, tensor_shape=[1, width], tensor_offset=[0, offset],
            tensor_extent=[1, extent or width], token_offsets=[0, 1]))
        tasks[key] = resource

    def gpu(rank, stream, flops=1):
        return dict(kind='device', placement=f'gpu{rank}', flops=flops, memory_bytes=0, stream=stream)

    def transfer(rank, dst, count):
        return dict(kind='sendrecv', participants=[f'gpu{rank}', f'gpu{dst}'], bytes=count, chunk_bytes=count)

    marker = gpu(0, 'marker')
    marker['memory_bytes'] = int(not reduce)
    add('boundary_marker', 'boundary_marker', [], marker, 1)
    slices.append(devices.pop())
    for rank, offset in enumerate(entries):
        cost = max(1, (offset + lanes - 1) // lanes)
        add(f'rank_entry_{rank}', 'observed_rank_entry', ['boundary_marker'], gpu(rank, 'rank-entry', cost), 128)
        devices[-1]['tensor_shape'] = devices[-1]['tensor_extent'] = [8192, 128]

    if reduce:
        # One LL channel. Complete the reduction on step 15 and forward the result.
        nxt = cfg['successors'][0]
        ring = [0]
        for _ in range(N - 1):
            ring.append(nxt[ring[-1]])
        require(sorted(ring) == list(range(N)) and nxt[ring[-1]] == 0, 'invalid ring')
        slices.extend(devices)
        devices.clear()
        chunk = size // N
        for step in range(31):
            primitive = {0: 'send', 15: 'direct_recv_reduce_copy_send', 30: 'direct_recv'}.get(
                step, 'recv_reduce_send' if step < 15 else 'direct_recv_copy_send')
            for i, rank in enumerate(ring):
                deps = ([f'ring-{step-1}-{r}-send' for r in (rank, ring[i-1])]
                        if step else [f'rank_entry_{rank}'])
                key = f'ring-{step}-{rank}'
                offset = (i - step - 1) % N * chunk
                add(key + '-compute', f'npkit_ring_ll_{primitive}_{chunk}B', deps,
                    gpu(rank, 'nccl-channel-0'), size, offset, chunk)
                slices.append(devices.pop())
                if step < 30:
                    kind = 'ring_reduce_scatter_tile' if step < 15 else 'ring_allgather_tile'
                    deps = [key + '-compute']
                    if not step:
                        deps.append(f'rank_entry_{nxt[rank]}')
                    add(key + '-send', kind, deps, transfer(rank, nxt[rank], chunk * 2), size, offset, chunk)
    else:
        proto = cfg['protocol'].lower()
        stride = 16384 if proto == 'simple' else 12288
        for channel, nxt in enumerate(cfg['successors']):
            offset = stride * channel
            chunk = min(stride, size - offset)
            stream = f'nccl-channel-{channel}'
            prefix = f'npkit_allgather_{proto}_'
            for step in range(N - 1):
                for rank, dst in enumerate(nxt):
                    key = f'channel{channel}-step{step}-rank{rank}-send'
                    prev = f'channel{channel}-step{step-1}-rank'
                    deps = (sorted(prev + str(r) + '-send' for r in (rank, nxt.index(rank)))
                            if step else [f'rank_entry_{rank}'])
                    kind = 'forward' if step else 'send'
                    add(key + '-gpu-processing', f'{prefix}{kind}_{chunk}B', deps,
                        gpu(rank, stream), size, offset, chunk)
                    deps = (sorted(prev + str(r) + '-send' for r in (rank, dst)) if step else [])
                    deps.append(key + '-gpu-processing')
                    if not step:
                        deps.append(f'rank_entry_{dst}')
                    add(key, 'allgather_ring_tile', sorted(deps), transfer(rank, dst, chunk), size, offset, chunk)
                    if rank // 4 != dst // 4:
                        channels[key] = channel
                    if step == N - 2:
                        add(key + '-gpu-receive', f'{prefix}receive_{chunk}B', [key], gpu(dst, stream),
                            size, offset, chunk)

    evidence = dict(source_id='ring-schedule-' + shape, source_mode='synthetic_trace',
                    generation_method='generated ring schedule and supplied relative rank offsets',
                    inferred_fields=['round_dependencies', 'fabric_links', 'device_costs'],
                    observed_fields=[], calibration_level='uncalibrated', allowed_claim_scope='exploratory')
    partition = dict(source_kind='generated', schema_version='tilesim.execution_partition.v1', partition_reference='ring-' + shape,
                     evidence=evidence, slices=slices + devices)
    window = dict(request_id='collective-driver', phase='prefill', token_begin=0, token_end=1,
                  resources=tasks, partition=partition)
    result = dict(schema_version='tilesim.execution_partition_program.v1', program_id='ring-' + shape,
                  model_id=dense['model_id'], model_revision=dense['model_revision'], windows=[window],
                  device_compute_lanes={f'gpu{i}': lanes for i in range(N)})
    if not reduce:
        result['network_proxy_progress'] = dict(
            profile_id='gh200-transport-cadence-v1-' + proto, domain_id='scale_out',
            communicator_id='fixed-ring', post_service_ps=service, completion_service_ps=service,
            channel_credits=8, channels=channels, unavailable={})
    return result



def assignments(windows):
    """Stratify within each signature using input IDs only, before loading labels."""
    by_shape = defaultdict(list)
    seen = set()
    for row in windows:
        require(set(row) == {'id', 'shape', 'entries_ps'}, 'unexpected window fields')
        idx, shape, entries = row['id'], row['shape'], row['entries_ps']
        require(type(idx) is int and idx >= 0 and idx not in seen, 'invalid or duplicate id')
        require(shape in CFG['shapes'], 'unsupported ring signature')
        require(isinstance(entries, list) and len(entries) == N and
                all(type(x) is int and 0 <= x < 2**63 for x in entries) and min(entries) == 0,
                'expected 16 relative rank arrivals in ps starting at zero')
        seen.add(idx)
        by_shape[shape].append(idx)
    require(seen, 'empty input')
    result = {}
    for shape, ids in by_shape.items():
        if shape == AR:
            result.update(dict.fromkeys(ids))
            continue
        rates = CFG['cadence_ps'][CFG['shapes'][shape]['protocol']]
        seed = CFG['assignment_seed']
        ids.sort(key=lambda i: sha256(f'{seed}|{shape}|{i}'.encode()).digest())
        for n, idx in enumerate(ids):
            result[idx] = rates[(2*n + 1) * len(rates) // (2*len(ids))]
    return result


def audit(report, shape):
    ev = report['evidence']
    demands = ev['network_demands']
    size, lanes = map(int, shape.split('-'))
    count = 480 if shape == AR else N * 15 * lanes
    expected_bytes = 2 * size * 30 if shape == AR else size * N * 15
    completed = Counter(e['subject_id'] for e in ev['des_events'] if e['event_kind'] == 'network_complete')
    require(len(completed) == count == len(demands) and
            all(completed[d['demand_id']] == 1 for d in demands) and
            set(completed) == {d['demand_id'] for d in demands}, 'missing or duplicate completion')
    require(sum(d['bytes'] for d in demands) == expected_bytes, 'payload mismatch')
    hits = [op['attributes'] for op in ev['resource_operations']
            if op['attributes'].get('profile_point_id', '').startswith('npkit_')]
    require(len(hits) == count + N * lanes and all(x['profile_selection'] == 'exact' for x in hits),
            'missing exact device profile selections')
    return dict(transfers=count, modeled_bytes=expected_bytes, exact_npkit_hits=len(hits))


def execute(cli, out, row, service, detailed):
    shape, idx = row['shape'], row['id']
    spec = program(shape, row['entries_ps'], service)
    with TemporaryDirectory(dir=out) as tmp:
        work = Path(tmp)
        if detailed:
            work = out / f'probe-{idx}'
            work.mkdir()
        dump(work / 'partition.json', spec)
        dump(work / 'driver.json', driver(CFG['shapes'][shape]['operation']))
        args = [cli, 'run', '--mode', 'dev', '--from', 'S0', '--to', 'S6',
                '--fidelity-policy', 'des', '--trace', work / 'driver.json',
                '--topology', out / 'topology.json', '--execution-partitions', work / 'partition.json',
                '--metrics-report-out', work / 'metrics.json']
        if detailed:
            args.extend(['--request-attribution-out', work / 'evidence.json'])
        subprocess.run(args, check=True, stdout=subprocess.DEVNULL,
                       env=dict(os.environ, CUDA_VISIBLE_DEVICES=''))
        metric, = json.loads((work / 'metrics.json').read_bytes())['request_metrics']
        duration = metric['end_to_end_latency_ps']
        require(metric['status'] == 'completed' and duration > 0, 'unfinished ring')
        result = dict(id=idx, shape=shape, predicted_ps=duration, proxy_service_ps=service)
        if detailed:
            result['audit'] = audit(json.loads((work / 'evidence.json').read_bytes()), shape)
        return result


def score(rows, observations):
    require(set(observations) == {str(r['id']) for r in rows} and
            all(type(t) is int and t > 0 for t in observations.values()), 'invalid observation set')
    grouped = defaultdict(list)
    for row in rows:
        grouped[row['shape']].append((row['predicted_ps'], observations[str(row['id'])]))
    summary = {}
    for shape, samples in grouped.items():
        predicted, actual = map(fmean, zip(*samples))
        fidelity = 100 * max(0, 1 - abs(predicted / actual - 1))
        result = dict(windows=len(samples), predicted_mean_ps=predicted, measured_mean_ps=actual,
                      mean_ape_pct=100 * fmean(abs(p/t - 1) for p, t in samples), fidelity_pct=fidelity)
        op = CFG['shapes'][shape]['operation']
        summary.setdefault(op, {'shapes': {}})['shapes'][shape] = result
    for group in summary.values():
        values = [v['fidelity_pct'] for v in group['shapes'].values()]
        overall = geometric_mean(values) if min(values) > 0 else 0
        group.update(fidelity_pct=overall, meets_85_pct=overall >= 85)
    return summary


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--cli', required=True, type=Path)
    parser.add_argument('--out', required=True, type=Path)
    parser.add_argument('--inputs', type=Path)
    parser.add_argument('--observed', type=Path)
    args = parser.parse_args()
    if args.observed and not args.inputs:
        parser.error('--observed requires --inputs')
    windows = (json.loads(args.inputs.read_bytes()) if args.inputs else
               [dict(id=i, shape=s, entries_ps=[0]*N) for i, s in enumerate(['129280-8', AR])])
    services = assignments(windows)
    cli = args.cli.resolve(strict=True)
    args.out.mkdir(parents=True)
    dump(args.out / 'topology.json', {'topology': CFG['topology']})
    seen, rows = set(), []
    for row in windows:
        rows.append(execute(cli, args.out, row, services[row['id']], row['shape'] not in seen))
        seen.add(row['shape'])
    dump(args.out / 'predictions.json', rows)
    result = dict(mode='external' if args.inputs else 'synthetic', windows=len(rows),
                  cli_sha256=sha256(cli.read_bytes()).hexdigest(),
                  profile_sha256=sha256(PROFILE.read_bytes()).hexdigest(),
                  probes=[r for r in rows if 'audit' in r])
    if args.inputs:
        result['inputs_sha256'] = sha256(args.inputs.read_bytes()).hexdigest()
    if args.observed:
        result['scores'] = score(rows, json.loads(args.observed.read_bytes()))
    dump(args.out / 'summary.json', result)
    print(json.dumps(result, indent=2))


if __name__ == '__main__':
    main()
