#!/usr/bin/env python3
"""Unified CPU workload intake: existing generation, Canonical bridge, or package loader.

No model execution framework or GPU import. All target-system work uses TileSimCLI.
"""
import argparse
import json
import os
from pathlib import Path
import subprocess

import client_stream
from cpu_process import run

from trace_bridge.exporter import BridgeError, decode, digest, encode, export_package, require, verify_bridge_package_snapshot

from trace_bridge.intake import DATASET_PRODUCER, WORKLOAD_PRODUCER, pack_workload, snapshot_package

from workload_consumption import validate_consumption
from execution_evidence import execution_evidence
from multilevel_consumption import consumption_ledger
from gpu_inventory import apply_hardware
from empirical_workload import materialize

ROOT = Path(__file__).resolve().parents[1]

SCHEMA = 'tilesim.workload_input.v1'


def implementation_digests():
    scripts = Path(__file__).resolve().parent
    sources = {name: name + '.py' for name in (
        'run_workload', 'empirical_workload', 'gpu_inventory', 'workload_consumption',
        'multilevel_consumption', 'execution_evidence', 'runtime_audit', 'cpu_process')}
    sources.update(trace_package_intake='trace_bridge/intake.py',
                   canonical_exporter='trace_bridge/exporter.py',
                   source_profile_validation='trace_bridge/profile_extensions.py')
    return {key: digest((scripts / path).read_bytes()) for key, path in sources.items()}


def checkout_head(root):
    """An unpacked source tree may be inside an unrelated Git checkout."""
    if not (root / '.git').exists():
        return None
    env = {k: v for k, v in os.environ.items() if not k.startswith('GIT_')}
    try:
        return subprocess.check_output(
            ['git', 'rev-parse', '--verify', 'HEAD'], cwd=root,
            env=env, stderr=subprocess.DEVNULL, text=True).strip()
    except (OSError, subprocess.CalledProcessError):
        return None


def run_workload(config_path, cli, output):
    config_path, cli, output = Path(config_path).resolve(), Path(cli).resolve(), Path(output).resolve()
    require(not output.exists(), 'output already exists; preserve previous run')
    raw = config_path.read_bytes()
    config = decode(raw)
    require(isinstance(config, dict) and set(config) <= {'schema_version', 'source', 'profile', 'topology', 'run_id', 'hardware', 'required_consumed_roles', 'request_metrics_only', 'process_limits', 'client_delivery_profile', 'compact_device_coverage', 'host_cost_policy'}
            and config.get('schema_version') == SCHEMA, 'unsupported workload input configuration')
    request_metrics_only = config.get('request_metrics_only', False)
    require(type(request_metrics_only) is bool, 'request_metrics_only must be boolean')
    limits = config.get('process_limits', {})
    require(isinstance(limits, dict) and set(limits) <= {'cpu_seconds', 'address_space_mib'} and
            all(type(v) is int and 0 < v < 2**31 for v in limits.values()),
            'process_limits requires positive integer CPU seconds and address-space MiB')
    source = config.get('source')
    require(isinstance(source, dict) and set(source) <= {'kind', 'path', 'expected_source_mode', 'expected_physical_run_id'},
            'source must declare kind/path and optional identity expectations')
    required_roles = config.get('required_consumed_roles',[])
    require(isinstance(required_roles,list) and all(isinstance(role,str) and role in
        ('request','batch','iteration','tile_execution','kv_cache','network_flow') for role in required_roles)
        and len(required_roles)==len(set(required_roles)), 'required_consumed_roles: unique semantic names required')
    kind = source.get('kind')
    layer_floor = 'host_cost_policy' in config
    require(not layer_floor or (kind == 'workload' and config['host_cost_policy'] == 'layer_floor.v1'),
            'host cost conversion requires workload input and layer_floor.v1')
    require(kind in {'synthetic', 'workload', 'canonical', 'package', 'empirical'}, 'unsupported workload source')
    def resolve(value):
        require(isinstance(value, str) and value.strip(), 'nonempty input path required')
        p = Path(value)
        return (config_path.parent / p).resolve() if not p.is_absolute() else p.resolve()
    path = resolve(source.get('path'))
    bundled_topology = kind == 'package' and 'topology' not in config
    topology = path.parent / 'topology.json' if bundled_topology else resolve(config.get('topology'))
    require(cli.is_file() and topology.is_file(), 'CLI and topology must exist')
    source_root = path if path.is_dir() else path.parent
    require(not output.is_relative_to(source_root), 'output must be outside source tree')
    require(kind == 'canonical' or 'profile' not in config, 'profile belongs to Canonical conversion only')
    require('hardware' not in config or kind in {'workload', 'canonical', 'empirical'},
            'hardware selection must precede package sealing; use workload or Canonical input')
    run_id = config.get('run_id', 'unified-workload')
    require(isinstance(run_id, str) and run_id, 'run_id must be a nonempty string')
    output.mkdir(parents=True)
    (output / 'input_config.json').write_bytes(raw)
    topology_copy = output / 'topology.json'
    if not bundled_topology:
        topology_copy.write_bytes(topology.read_bytes())
    commands = []
    def execute(label, args):
        receipt = run([str(cli), *args], output / label,
                      seconds=limits.get('cpu_seconds', 120), memory_mb=limits.get('address_space_mib', 2048))
        commands.append(dict(label=label, receipt=str(output / label), returncode=receipt['returncode']))
        require(receipt['returncode'] == 0, f'{label} failed; retained {output / label}.stderr')
        return decode((output / (label + '.stdout')).read_bytes())
    try:
        hardware = None
        sampling = None
        if kind == 'canonical':
            profile = resolve(config.get('profile'))
            resolved = decode(profile.read_bytes())
            if 'hardware' in config:
                hardware = apply_hardware(resolved['target'], config['hardware'], decode(topology.read_bytes()))
                (output / 'resolved_profile.json').write_bytes(encode(resolved))
            package = export_package(path, resolved, output / 'package')
            bridge = decode((package.parent / 'bridge_report.json').read_bytes())
            entry_path = package.parent / 'entry_trace.json'
        elif kind == 'package':
            require(path.is_file(), 'package path must name its manifest')
            package = snapshot_package(path, output / 'package')
            if bundled_topology:
                topology_copy.write_bytes((package.parent / 'topology.json').read_bytes())
            manifest = decode(package.read_bytes())
            name = manifest.get('entry_trace', {}).get('path')
            require(isinstance(name, str), 'package entry trace required')
            entry_path = (package.parent / name).resolve()
            require(entry_path.is_relative_to(package.parent), 'entry path escapes package')
            bridge_path = package.parent / 'bridge_report.json'
            producer = manifest.get('producer')
            bridge_producer = isinstance(producer, dict) and producer.get('name') == 'tilesim-canonical-request-bridge'
            bridge = decode(bridge_path.read_bytes()) if bridge_producer and bridge_path.is_file() else {}
        else:
            require(path.is_file(), 'workload source file required')
            (output / 'source_workload.json').write_bytes(path.read_bytes())
            entry_path = output / 'entry_trace.json'
            if kind == 'synthetic':
                input_workload = decode(path.read_bytes())
                require(input_workload.get('mode') == 'synthetic', 'synthetic source must declare synthetic mode')
                execute('generate', ['generate', '--boundary', 'S0', '--trace', str(output / 'source_workload.json'), '--out', str(entry_path)])
            else:
                input_bytes = (output / 'source_workload.json').read_bytes()
                if kind == 'empirical':
                    require(len(input_bytes) <= 8 * 1024**2, 'empirical manifest byte budget exceeded')
                original = decode(input_bytes)
                if kind == 'empirical':
                    original, sampling = materialize(original)
                    (output / 'empirical_sampling.json').write_bytes(encode(sampling))
                if layer_floor:
                    from host_floor import resolve_host_floor
                    original = resolve_host_floor(original)
                if 'hardware' in config:
                    hardware = apply_hardware(original, config['hardware'], decode(topology.read_bytes()))
                    entry_path.write_bytes(encode(original))
                elif sampling is not None or layer_floor:
                    entry_path.write_bytes(encode(original))
                else:
                    entry_path.write_bytes(input_bytes)
            bridge = {}
            package = pack_workload(entry_path, output / 'source_workload.json', output / 'package')
        verify_bridge_package_snapshot(package)
        inspection = execute('inspect', ['inspect-trace-package', '--trace-package', str(package)])
        if request_metrics_only:
            require(not any(inspection.get(f'{role}_events_loaded') for role in ('iteration', 'kv', 'network')) and
                    not inspection.get('tile_execution_events_loaded') and
                    not (set(required_roles) & {'tile_execution', 'kv_cache', 'network_flow'}),
                    'request metrics output cannot audit explicit resource Trace inputs')
        if hardware is not None:
            (output / 'hardware_resolution.json').write_bytes(encode(hardware))
        entry = decode(entry_path.read_bytes())
        if 'client_delivery_profile' in config:
            profile = config['client_delivery_profile']
            if isinstance(profile, dict) and profile.get('schema_version') == client_stream.STREAM_DELIVERY:
                projection = client_stream
            else:
                import async_client_delivery as projection
            projection.validate(profile, entry)
        provenance = entry.get('trace_provenance', {})
        if kind == 'synthetic':
            require(provenance.get('source_mode') == 'synthetic_trace', 'generator source mode mismatch')
        if source.get('expected_source_mode') is not None:
            require(provenance.get('source_mode') == source['expected_source_mode'], 'source mode expectation mismatch')
        manifest = decode(package.read_bytes())
        identity = manifest['identity']['physical_run_id']
        if source.get('expected_physical_run_id') is not None:
            require(identity == source['expected_physical_run_id'], 'physical run expectation mismatch')
        args = ['run', '--run-id', run_id, '--topology', str(topology_copy), '--to', 'S6', '--fidelity-policy', 'des',
                '--metrics-report-out', str(output / 'metrics.json'), '--runtime-events-out', str(output / 'runtime.json'),
                '--validation-report-out', str(output / 'validation.json')]
        # Legacy aggregate/observed-phase paths have request metrics but do not
        # expose Dense DES resource evidence. Do not require an unavailable
        # artifact or fabricate an empty attribution report for those paths.
        resource_evidence = 'dense_execution' in entry and not request_metrics_only
        coverage = config.get('compact_device_coverage', False)
        require(type(coverage) is bool and (not coverage or (request_metrics_only and 'dense_execution' in entry)),
                'compact_device_coverage requires request_metrics_only and model execution')
        if coverage:
            args += ['--runtime-summary-out', str(output / 'device_summary.json')]
        if request_metrics_only:
            args += ['--request-metrics-only', 'on']
        if resource_evidence:
            args += ['--request-attribution-out', str(output / 'evidence.json')]
        args += ['--trace-package', str(package)]
        execute('run', args)
        metrics = decode((output / 'metrics.json').read_bytes())
        runtime = decode((output / 'runtime.json').read_bytes())
        records = entry.get('requests', [])
        versions = {'vllm': 'vllm.0.6.semantic.v1', 'sglang': 'sglang.0.4.semantic.v1',
                    'tensorrt_llm': 'tensorrt_llm.0.12.semantic.v1'}
        phase_replay = (provenance.get('source_mode') == 'real_trace'
                        and entry.get('engine_type') in versions
                        and entry.get('engine_semantic_version') == versions[entry['engine_type']]
                        and bool(records) and all(r.get('phase') in {'prefill', 'decode'} for r in records))
        requested = {}
        for request in records:
            rid = request['request_id']
            if rid in requested:
                require(phase_replay, 'duplicate request input identity')
                require(request.get('model_id') == requested[rid].get('model_id') and
                        request.get('priority_class', 0) == requested[rid].get('priority_class', 0),
                        'replay request identity changed')
                requested[rid]['decode_tokens'] += request['decode_tokens'] if request['phase'] == 'decode' else 0
            else:
                requested[rid] = dict(request)
                if phase_replay and request['phase'] == 'prefill':
                    requested[rid]['decode_tokens'] = 0
        # Observed phase records retain the main replay interpretation above.
        # The shared validator consumes one logical request per identity.
        validation_entry = dict(entry, requests=list(requested.values()))
        actual = validate_consumption(validation_entry, metrics, runtime)
        if bridge.get('schema_version') == 'tilesim.canonical_request_bridge.v1':
            facts = decode((package.parent / 'semantic/request.json').read_bytes())['records']
            by_id = {r['request_id']: r for r in facts}
            for request in actual['requests']:
                fact = by_id[request['request_id']]
                request['input_evidence'] = {k: fact[k] for k in
                    ('native_request_id', 'physical_run_id', 'source_record_ids', 'priority_source', 'business_group_source') if k in fact}
        evidence = decode((output / 'evidence.json').read_bytes())['evidence'] if resource_evidence else {}
        ledger = consumption_ledger(manifest, inspection, actual, evidence)
        require(all(ledger['roles'][role]['actual_hits'] > 0 for role in required_roles),
                'required Trace role was not executed')
        (output / 'multilevel_consumption.json').write_bytes(encode(ledger))
        plan = bridge.get('consumption_plan', {})
        known_timing_contract = manifest['producer']['name'] in (
            'tilesim-canonical-request-bridge', DATASET_PRODUCER, WORKLOAD_PRODUCER)
        report = dict(schema_version=SCHEMA, status='completed', source_kind=kind,
            hardware_resolution=hardware, empirical_sampling=sampling, multilevel_consumption=ledger,
            resource_evidence=('evidence.json' if resource_evidence else
                               'request_metrics_only' if request_metrics_only else 'not_available_for_legacy_aggregate_or_phase_replay'),
            source_mode=metrics['trace_provenance']['source_mode'], physical_run_id=identity,
            config_sha256=digest(raw), cli_sha256=digest(cli.read_bytes()), topology_sha256=digest(topology_copy.read_bytes()),
            entry_sha256=digest(entry_path.read_bytes()), source_manifest_sha256=digest(package.read_bytes()),
            implementation_digests=implementation_digests(),
            source_head=checkout_head(ROOT), commands=commands,
            target_model_id=entry.get('dense_execution', {}).get('model_id'), request_count=len(requested),
            replay_record_count=len(records) if phase_replay else 0,
            requests=actual['requests'], consumption_plan=plan, actual_consumption=actual,
            claim_scope='input consumption and conditional target-model prediction; not source-model/hardware fidelity',
            evidence_tier=metrics['evidence_tier'], original_timing_used_as_prediction=(False if known_timing_contract else None),
            mechanism_scope=bridge.get('mechanism_scope', {'trace_synthesis': 'existing generator' if kind == 'synthetic' else 'not used',
                'trace_completion': 'existing target execution chain', 'cross_model_device_reuse': 'not generalized'}))
        if coverage:
            rows = decode((output / 'device_summary.json').read_bytes()).get('device_service_counts')
            require(isinstance(rows, list) and rows, 'missing compact device evidence')
            evidence = dict(device_service_counts=rows)
        report['execution'] = execution_evidence(entry, metrics, runtime, actual, evidence)
        if layer_floor:
            report['execution']['host_cost_policy'] = config['host_cost_policy']
            report['implementation_digests']['host_floor'] = digest(Path(__file__).with_name('host_floor.py').read_bytes())
        if 'client_delivery_profile' in config:
            delivery = projection.client_delivery(entry, runtime, metrics, profile)
            payload = encode(delivery)
            (output / 'client_delivery.json').write_bytes(payload)
            report['execution']['client_delivery'] = dict(profile=delivery['profile_id'],
                scope=delivery['scope'], path='client_delivery.json', sha256=digest(payload))
            report['implementation_digests']['client_delivery'] = digest(
                Path(projection.__file__).read_bytes())
        (output / 'intake_report.json').write_bytes(encode(report))
        return report
    except (BridgeError, ValueError, OSError, KeyError, TypeError) as error:
        (output / 'failure.json').write_bytes(encode(dict(status='failed', source_kind=kind, error=str(error), commands=commands)))
        raise


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--config', type=Path, required=True)
    p.add_argument('--cli', type=Path, required=True)
    p.add_argument('--out', type=Path, required=True)
    a = p.parse_args()
    try:
        report = run_workload(a.config, a.cli, a.out)
        print(json.dumps({k: report[k] for k in ('status', 'source_kind', 'request_count', 'actual_consumption', 'claim_scope')}))
    except (BridgeError, ValueError, OSError, KeyError, TypeError) as error:
        p.exit(1, f'WORKLOAD_INTAKE_REJECTED: {error}\n')


if __name__ == '__main__':
    main()
