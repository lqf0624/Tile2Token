"""Six-package consumption ledger; loading and actual execution are distinct."""
ROLES=('request','batch','iteration','tile_execution','kv_cache','network_flow')


def consumption_ledger(manifest, inspection, actual, evidence):
    artifacts={row['semantic_role']:row for row in manifest.get('artifacts',[])}
    operations=evidence.get('resource_operations',[])
    calls=actual.get('model_calls',[])
    result={}
    for role in ROLES:
        usage=artifacts.get(role,{}).get('usage','evidence_only')
        hits=0
        input_source = None
        if role == 'request':
            # validate_consumption has matched every input request to its actual completion.
            hits = len(actual['requests'])
            input_source = 'entry_trace.requests'
        elif role == 'batch' and actual['replayed_batch_structure']:
            # The v2 adapter carries this constraint in the entry, independent of
            # the legacy Canonical bridge's request/batch binding flags.
            hits = len(calls)
            input_source = 'entry_trace.runtime_replay'
        elif role=='iteration' and inspection.get('iteration_events_loaded'):
            hits=sum('iteration_event_source_id' in op.get('attributes',{}) for op in operations)
        elif role == 'iteration' and actual['replayed_batch_structure']:
            hits = len(calls)
            input_source = 'entry_trace.runtime_replay'
        elif role=='tile_execution' and inspection.get('tile_execution_events_loaded'):
            hits=sum('partition_program_id' in op.get('attributes',{}) for op in operations)
        elif role in ('kv_cache','network_flow'):
            loaded=inspection.get('kv_events_loaded' if role=='kv_cache' else 'network_events_loaded')
            if loaded:
                hits=sum(op.get('attributes',{}).get('resource_event_role')==role for op in operations)
        declared=(role in ('request','batch') and inspection.get(role+'_semantics_bound')) or usage in ('iteration_events','execution_events','kv_events','network_events')
        if declared and not hits:
            raise ValueError('MULTILEVEL_DECLARED_INPUT_NOT_EXECUTED:'+role)
        result[role]=dict(package_present=role in artifacts,declared_usage=usage,
            actual_hits=hits,input_source=input_source or ('semantic_artifact' if hits else None),status='executed_constraint' if hits else 'evidence_only_or_generated',
            durations_used_as_prediction=False,
            authority=('external_structure_or_demand' if hits else 'target_model_generates_missing_structure'))
    return dict(schema_version='tilesim.multilevel_consumption.v1',roles=result,
        identity_policy='one cross-layer identity graph; no duplicate expansion of supplied structure',
        network_boundary='source demand bytes/endpoints only; paths, queues and completion belong to selected simulator',
        claim_scope='semantic consumption and conditional prediction; no new hardware fidelity claim')
