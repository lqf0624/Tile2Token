"""Versioned manufacturer specifications, separate from measured cost profiles.

No hardware probing, imports of GPU libraries, downloads or default runtime costs.
The formal workload intake records the complete resolved selection and digest.
"""
import copy
import math
from pathlib import Path
from trace_bridge.exporter import require, decode, digest, encode

CATALOG = Path(__file__).resolve().parents[1] / 'profiles/gpu_specs.v1.json'
FIELDS = {'profile_id', 'peak_tflops', 'memory_bandwidth_GBps',
          'copy_bandwidth_GBps', 'launch_overhead_ps', 'device_memory_bytes'}


def positive(value, name, maximum):
    require(type(value) in (int, float) and math.isfinite(value) and 0 < value <= maximum,
            f'{name}: finite positive number <= {maximum} required')
    return value


def resolve_device(selection, dtype):
    require(isinstance(selection, dict), 'GPU selection must be an object')
    mode = selection.get('mode')
    if mode == 'custom':
        require(set(selection) == {'mode', 'parameters', 'basis'}, 'custom GPU fields invalid')
        p = copy.deepcopy(selection['parameters'])
        require(isinstance(p, dict) and set(p) == FIELDS, 'custom GPU parameters incomplete')
        basis = selection['basis']
        require(isinstance(basis, str) and basis.strip(), 'custom GPU basis required')
        evidence = dict(mode=mode, basis=basis, calibration_status='user_declared_unverified')
    elif mode == 'catalog':
        require(set(selection) <= {'mode', 'id', 'runtime', 'reserved_memory_bytes'} and
                {'mode', 'id', 'runtime'} <= set(selection), 'catalog GPU fields invalid')
        raw = CATALOG.read_bytes()
        cat = decode(raw)
        require(cat.get('schema_version') == 'tilesim.gpu_specs.v1', 'GPU catalog version invalid')
        matches = [v for v in cat['entries'] if v['id'] == selection['id']]
        require(len(matches) == 1, 'unknown or duplicate GPU catalog identity')
        spec = matches[0]
        require(dtype in spec['dense_tensor_tflops'], 'GPU specification does not support selected dtype')
        rt = selection['runtime']
        require(isinstance(rt, dict) and set(rt) == {'copy_bandwidth_GBps', 'launch_overhead_ps', 'basis'},
                'runtime copy bandwidth, launch overhead and basis must be explicit')
        require(isinstance(rt['basis'], str) and rt['basis'].strip(), 'GPU runtime basis required')
        reserve = selection.get('reserved_memory_bytes', 0)
        require(type(reserve) is int and 0 <= reserve < spec['memory_budget_bytes'], 'invalid GPU memory reserve')
        binding = digest(encode(selection))[:16]
        p = dict(profile_id=f"{spec['id']}::{dtype}::spec::{binding}",
                 peak_tflops=spec['dense_tensor_tflops'][dtype],
                 memory_bandwidth_GBps=spec['memory_bandwidth_GBps'],
                 copy_bandwidth_GBps=rt['copy_bandwidth_GBps'], launch_overhead_ps=rt['launch_overhead_ps'],
                 device_memory_bytes=spec['memory_budget_bytes']-reserve)
        evidence = dict(mode=mode, catalog_sha256=digest(raw), spec=spec, runtime=rt,
                        reserved_memory_bytes=reserve, calibration_status='spec_only')
    else:
        raise ValueError('GPU mode must be custom or catalog')
    require(isinstance(p['profile_id'], str) and p['profile_id'].strip(), 'GPU profile identity required')
    for name, limit in [('peak_tflops', 1e6), ('memory_bandwidth_GBps', 1e7), ('copy_bandwidth_GBps', 1e7)]:
        positive(p[name], name, limit)
    require(type(p['device_memory_bytes']) is int and 0 < p['device_memory_bytes'] <= 2**53-1,
            'GPU capacity must be a positive exact byte count')
    require(type(p['launch_overhead_ps']) is int and 0 < p['launch_overhead_ps'] <= 10**12,
            'GPU launch overhead must be a positive exact ps count')
    return p, dict(evidence, parameters=p)


def apply_hardware(workload, hardware, topology):
    """Resolve before conversion/sealing; never rewrite an already sealed package."""
    require(isinstance(hardware, dict) and set(hardware) == {'dtype', 'default', 'placements'},
            'hardware must declare dtype, default and placements')
    dense = workload.get('dense_execution')
    require(isinstance(dense, dict), 'hardware selection requires a Dense execution profile')
    # Reusing old calibrated curves or source costs against a new device is unsafe.
    require(not any(k in dense for k in ('kernel_efficiency', 'kernel_execution', 'device_performance_profile')) and not dense.get('tilelang_kernels'),
            'explicit hardware selection requires fresh device/source cost bindings')
    require(not dense.get('device_placements'), 'hardware conflicts with existing device placements')
    dtype = hardware['dtype']
    require(dtype in {'float16', 'bfloat16'} and dense.get('element_bytes') == 2,
            'hardware dtype requires supported two-byte model precision')
    require(dense.get('tilelang_model_dtype', dtype) == dtype, 'hardware and model dtype conflict')
    runtime = workload.get('runtime_config', {})
    require(runtime.get('default_tp_degree', 1) == 1 or dense.get('explicit_rank_execution') is True,
            'explicit hardware profiles for TP require explicit rank execution')
    p, default = resolve_device(hardware['default'], dtype)
    dense.update(device_profile_id=p['profile_id'],
                 **{k:v for k,v in p.items() if k not in {'profile_id', 'copy_bandwidth_GBps'}})
    placements = hardware['placements']
    require(isinstance(placements, dict), 'hardware placements must be an object')
    ids = {d['device_id'] for d in topology['topology']['devices'] if d.get('device_type') == 'GPU'}
    require(set(placements) <= ids, 'GPU placement not in topology')
    evidence = dict(default=default, placements={})
    require(ids, 'hardware selection requires GPU endpoints')
    dense['device_placements'] = {id:copy.deepcopy(p) for id in sorted(ids)}
    for id, selection in placements.items():
        profile, record = resolve_device(selection, dtype)
        dense['device_placements'][id] = profile
        evidence['placements'][id] = record
    evidence['effective_placements'] = copy.deepcopy(dense['device_placements'])
    return evidence
