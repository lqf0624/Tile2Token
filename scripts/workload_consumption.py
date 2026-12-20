"""Verify executed identities, not just package sealing or scenario declarations."""
from trace_bridge.exporter import require


def validate_consumption(entry, metrics, runtime):
    requested = {r['request_id']: r for r in entry.get('requests', [])}
    observed = {r['request_id']: r for r in metrics['request_metrics']}
    require(len(requested) == len(entry.get('requests', [])), 'duplicate request input identity')
    require(len(observed) == len(metrics['request_metrics']), 'duplicate executed request identity')
    require(set(requested) == set(observed), 'request identity changed during execution')
    require(metrics['summary']['completed_request_count'] == len(requested), 'incomplete request execution')
    provenance = entry.get('trace_provenance', {})
    require(all(metrics['trace_provenance'].get(k) == v for k, v in provenance.items()), 'execution provenance changed')
    groups = {rid: r['business_group_id'] for rid, r in requested.items() if 'business_group_id' in r}
    require(all(isinstance(g, str) and g.strip() for g in groups.values()), 'invalid request business_group_id')
    events = runtime['events']
    calls, by_request = [], {rid: [] for rid in requested}
    aggregate_batches = []
    seen_calls = set()
    known_requests = set(requested)
    lifecycle = {rid: dict(arrival=0, decode_step=0, complete=[]) for rid in requested}
    for event in events:
        rid = event['request_id']
        members = event.get('batch_request_ids', [])
        require(not rid or rid in requested, 'runtime event has unknown request')
        require(len(members) == len(set(members)) and set(members) <= known_requests, 'invalid actual call members')
        if rid and event['kind'] in lifecycle[rid]:
            if event['kind'] == 'complete':
                lifecycle[rid]['complete'].append(event)
            else:
                lifecycle[rid][event['kind']] += 1
        participants = set(members) | ({rid} if rid else set())
        expected_groups = {key: groups[key] for key in participants if key in groups}
        require(event.get('request_business_groups', {}) == expected_groups, 'runtime business group lost or changed')
        if event['kind'] != 'batch_issue':
            continue
        if 'dense_execution' not in entry:
            aggregate_batches.append(dict(batch_id=event['batch_id'], request_ids=members,
                                          request_business_groups=expected_groups,
                                          issue_time_ps=event['event_time_ps'],
                                          membership_scope='explicit' if members else 'not exposed'))
            continue  # Aggregate batches are not model-execution calls.
        cid = event.get('model_execution_call_id')
        require(cid and cid not in seen_calls and members and event.get('iteration_id'), 'invalid actual model call identity')
        require(event.get('model_phase') in ('prefill', 'decode', 'mixed', 'router'), 'actual model call phase missing')
        seen_calls.add(cid)
        call = dict(call_id=cid, batch_id=event['batch_id'], iteration_id=event['iteration_id'],
                    phase=event['model_phase'], request_ids=members,
                    request_business_groups=expected_groups, issue_time_ps=event['event_time_ps'])
        calls.append(call)
        for member in members:
            require(call['issue_time_ps'] >= requested[member]['arrival_time_ps'], 'call issued before request arrival')
            by_request[member].append(cid)
    call_by_id = {c['call_id']: c for c in calls}
    if 'dense_execution' in entry:
        for event in events:
            cid = event.get('model_execution_call_id')
            if not cid:
                continue
            require(cid in call_by_id, 'runtime event references an unissued model call')
            call = call_by_id[cid]
            phases = ('prefill', 'decode', 'mixed') if call['phase'] == 'mixed' and event['request_id'] else (call['phase'],)
            require(event.get('model_phase') in phases and event.get('iteration_id') == call['iteration_id'] and
                    event['batch_id'] == call['batch_id'], 'runtime call phase or identity changed')
            require(not event['request_id'] or event['request_id'] in call['request_ids'], 'runtime request is not a member of its call')
            require(event['event_time_ps'] >= call['issue_time_ps'], 'runtime event precedes its call')
    replay = entry.get('runtime_replay', {}).get('calls')
    if replay is not None:
        require([(c['call_id'], c['batch_id'], c['iteration_id'], c['phase'], c['request_ids']) for c in calls] ==
                [(c['call_id'], c['batch_id'], c['iteration_id'], c['phase'],
                  [member['request_id'] for member in c['members']]) for c in replay],
                'recorded batch structure not actually consumed')
    requests = []
    for rid, request in requested.items():
        metric = observed[rid]
        require(metric['status'] == 'completed' and metric['arrival_time_ps'] == request['arrival_time_ps'], 'request lifecycle changed')
        require(metric['decode_step_count'] == request['decode_tokens'], 'request output count changed')
        # Absent samples carry sentinel times; validate only declared observations.
        completion_known = metric.get('has_end_to_end_latency_sample', False)
        if completion_known:
            require(metric['arrival_time_ps'] <= metric['completion_time_ps'], 'non-monotonic request completion')
        if metric.get('has_first_token_time', False):
            require(metric['arrival_time_ps'] <= metric['first_token_time_ps'], 'non-monotonic first token time')
            if completion_known:
                require(metric['first_token_time_ps'] <= metric['completion_time_ps'], 'non-monotonic first token time')
        else:
            require(not metric.get('has_ttft_sample', False) and not metric.get('has_tpot_sample', False),
                    'first-token timing sample flags conflict')
        complete = lifecycle[rid]['complete']
        require(len(complete) == 1, 'request completion must occur exactly once')
        if 'dense_execution' in entry:
            require(by_request[rid], 'request never entered a model execution call')
            require(lifecycle[rid]['arrival'] == 1, 'request arrival not actually consumed')
            require(lifecycle[rid]['decode_step'] == request['decode_tokens'], 'actual output events differ from request count')
            require(metric['completion_time_ps'] == complete[0]['event_time_ps'], 'metric completion differs from runtime completion')
        requests.append(dict(request_id=rid, business_group_id=groups.get(rid),
                             prompt_tokens=request['prompt_tokens'], decode_tokens=request['decode_tokens'],
                             priority_class=request.get('priority_class', 0), arrival_time_ps=request['arrival_time_ps'],
                             model_call_ids=by_request[rid], completed_request_id=metric['request_id'],
                             completion_time_ps=complete[0]['event_time_ps']))
    return dict(request_ids=sorted(observed), completed_requests=len(observed),
                network_records=metrics['system_summary']['fabric_record_count'],
                replayed_batch_structure=replay is not None,
                model_calls=calls, aggregate_batches=aggregate_batches, requests=requests,
                model_call_scope='actual issued model calls' if 'dense_execution' in entry else 'legacy aggregate; model calls not exposed',
                trace_provenance=metrics['trace_provenance'])
