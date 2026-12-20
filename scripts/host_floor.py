"""Resolve archived per-layer host costs into the shared execution envelope."""
from copy import deepcopy


def resolve_host_floor(entry):
    item = deepcopy(entry)
    cfg = item['runtime_config']
    d = item['dense_execution']
    if (item.get('engine_semantic_version') != 'vllm.0.6.semantic.v1' or
            cfg.get('default_tp_degree') != 1 or 'runner_envelope' in d or
            d.get('moe_des') or d.get('parallel_plan') or not cfg.get('runtime_service_profile_id')):
        raise ValueError('host layer costs require TP1 dense vLLM 0.6 and an unambiguous service profile')
    layers = d['layers']
    members = cfg['max_batch_size']
    extra = cfg.pop('runtime_cpu_batch_member_ps')
    phases = {}
    for phase in ('prefill', 'decode'):
        per_layer = cfg.pop(f'runtime_{phase}_cpu_layer_ps')
        if (type(per_layer) is not int or type(extra) is not int or
                not 0 < per_layer * layers <= 10**12 or not 0 <= extra <= 10**12):
            raise ValueError('invalid per-layer or per-member cost')
        phases[phase] = dict(dispatch_ps=0, return_ps=0, runner_ps=per_layer*layers,
                             additional_member_ps=extra)
    # One call floor overlaps device execution. Preserve the original joint
    # residual. Never add the old CPU floor to a second calibrated envelope.
    d['runner_envelope'] = dict(schema_version='tilesim.runner_envelope.v1',
        profile_id='layer-floor:'+cfg['runtime_service_profile_id'],
        reference_layers=layers, max_members=members, phases=phases)
    return item
