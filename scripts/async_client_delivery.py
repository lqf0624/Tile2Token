"""Optional asynchronous client projection over an immutable simulated token stream."""


def cost(profile, active):
    return profile[0] + profile[1] * active


HTTP_BURST = 'tilesim.http_burst.v1'


def validate_burst(profile, entry):
    cfg = entry['runtime_config']
    device = entry['dense_execution']
    qs = entry['requests']
    if (not isinstance(profile.get('profile_id'), str) or not profile['profile_id'].strip()
            or type(profile.get('joint_start_ps')) is not int or not 0 <= profile['joint_start_ps'] <= 10**12
            or type(profile.get('training_members')) is not int or profile['training_members'] < 2
            or type(profile.get('training_budget')) is not int or profile['training_budget'] <= 0):
        raise ValueError('invalid joint HTTP timing profile')
    if (not qs or len({q['arrival_time_ps'] for q in qs}) != 1
            or cfg.get('request_boundary_cost') or entry.get('runtime_replay')
            or entry['engine_semantic_version'] != profile['engine']
            or device['device_profile_id'] != profile['device']
            or device.get('moe_des') or cfg['default_tp_degree'] != 1):
        raise ValueError('requires a simultaneous dense TP1 HTTP burst without other client pricing')


def burst_delivery(entry, runtime, metrics, profile):
    # The one-off client/engine startup is shared. Preserve the simulator's
    # issue order and every stream interval. No measured order is available.
    offset = profile['joint_start_ps']
    expected = {r['request_id']: r for r in entry['requests']}
    records = {m['request_id']: m for m in metrics['request_metrics']}
    arrivals = {r['id'] for r in arrival_state(runtime)}
    if (expected.keys() != records.keys() or arrivals != expected.keys()
            or len(records) != len(metrics['request_metrics']) or len(expected) != len(entry['requests'])):
        raise ValueError('mismatched HTTP burst population')
    streams = {rid: [] for rid in records}
    for e in runtime['events']:
        rid, t = e['request_id'], e['event_time_ps']
        if e['kind'] == 'arrival' and t != expected[rid]['arrival_time_ps']:
            raise ValueError('unexpected arrival')
        if e['kind'] == 'complete' and t != records[rid]['completion_time_ps']:
            raise ValueError('unexpected engine completion')
        if e['kind'] == 'decode_step':
            streams[rid].append(t + offset)
    out = []
    for rid, m in records.items():
        stream = streams[rid]
        if (m['status'] != 'completed' or not stream or len(stream) != expected[rid]['decode_tokens']
                or m['arrival_time_ps'] != expected[rid]['arrival_time_ps']
                or stream[0] != m['first_token_time_ps'] + offset
                or stream[-1] != m['completion_time_ps'] + offset):
            raise ValueError('unmatched engine stream')
        out.append(dict(request_id=rid, token_delivery_ps=stream,
                        ttft_ps=stream[0] - m['arrival_time_ps'],
                        end_to_end_latency_ps=stream[-1] - m['arrival_time_ps'],
                        tpot_ps=m['tpot_ps'] if len(stream) > 1 else None))
    return dict(schema_version='tilesim.http_burst_result.v1', profile_id=profile['profile_id'],
                scope='joint client startup, fixed burst membership and order; no engine feedback',
                timing_identifiable='joint residual only', order_observed=False,
                extrapolated=(len(records) != profile['training_members']
                              or entry['runtime_config']['max_batch_tokens'] != profile['training_budget']),
                joint_start_ps=offset, requests=out)


def validate(profile, entry):
    if isinstance(profile, dict) and profile.get('schema_version') == HTTP_BURST:
        return validate_burst(profile, entry)
    if not isinstance(profile, dict) or profile.get('schema_version') != 'tilesim.async_client.v1':
        raise ValueError('unknown asynchronous client profile')
    if not isinstance(profile.get('profile_id'), str) or not profile['profile_id'].strip():
        raise ValueError('missing client profile ID')
    device = entry['dense_execution']
    moe = device['moe_des']
    cfg = entry['runtime_config']
    geometry = dict(engine=entry['engine_semantic_version'], device=device['device_profile_id'],
                    layers=device['layers'], hidden=device['hidden_size'], ffn=device['intermediate_size'],
                    dtype=moe['expert_dtype'], top_k=moe['top_k'], experts=len(moe['expert_devices']),
                    tp=cfg['default_tp_degree'], budget=cfg['max_batch_tokens'])
    if (geometry != profile['geometry'] or entry.get('runtime_replay') or
            cfg['prefill_decode_separation'] or cfg['chunked_prefill_tokens'] or
            not cfg.get('request_boundary_cost') or not entry['requests'] or
            any((q['prompt_tokens'], q['decode_tokens']) != (profile['prompt'], profile['output'])
                for q in entry['requests'])):
        raise ValueError('outside asynchronous delivery profile')
    if not (type(profile['prompt']) is int and profile['prompt'] > 0 and
            type(profile['output']) is int and profile['output'] > 1 and
            geometry['budget'] >= profile['prompt']):
        raise ValueError('invalid asynchronous client geometry')
    scalars = ['front_floor', 'dispatch_switch', 'add_worker', 'add_drain', 'finalize',
               'next_decode_gap', 'next_prompt_gap']
    params = [profile[k] for k in scalars]
    for group in (profile['ingress'], profile['dispatch'], profile['delivery'],
                  profile['worker']['warm'], profile['worker']['cold']):
        if not isinstance(group, (tuple, list)) or len(group) != 2:
            raise ValueError('expected a two-component delivery price')
        params.extend(group)
    if any(type(v) not in (int, float) or not 0 <= v <= 1e6 for v in params):
        raise ValueError('invalid delivery price')
    if profile['front_floor'] > profile['ingress'][0] + profile['dispatch'][0]:
        raise ValueError('ingress floor exceeds standalone cost')


def project(arrivals, profile, gated=True):
    """A single pending result may be held by the next submit.

    Only the first prompt can be submitted at the start of an idle cycle.
    Subsequent arrivals can join the pending queue through the previous
    worker's submission end. Terminal departures are a frozen background.
    """
    ready = sorted(arrivals, key=lambda q: (q['at'], q['id']))
    index, batches, forecast = 0, [], {}
    while index < len(ready):
        current = ready[index]
        active = current['active']
        warm = bool(batches and current['at'] + profile['front_floor'] <= batches[-1]['end'])
        if warm:
            start = batches[-1]['end'] + profile['dispatch_switch']
            group = []
            while (index < len(ready) and len(group) < profile['geometry']['budget'] // profile['prompt']
                   and ready[index]['at'] + profile['front_floor'] <= batches[-1]['end']):
                group.append(ready[index])
                index += 1
        else:
            start = current['at'] + cost(profile['ingress'], active) + cost(profile['dispatch'], active)
            group = [current]
            index += 1
        work = cost(profile['worker']['warm' if warm else 'cold'], active)
        end = start + work + (len(group) - 1) * profile['add_worker']
        release = end + profile['next_decode_gap'] + (len(group) - 1) * profile['add_drain']
        if warm and gated:
            prior = batches[-1]
            prior['release'] = max(prior['release'], end + profile['next_prompt_gap'])
            prior['gate'] = True
        batches.append(dict(start=start, end=end, release=release, warm=warm, gate=False, members=group))
    for b in batches:
        for q in b['members']:
            response = b['release'] + profile['finalize'] + cost(profile['delivery'], q['active'])
            if response < q['at']:
                raise ValueError('response before submission')
            forecast[q['id']] = dict(ttft=response - q['at'], gate=b['gate'], warm=b['warm'],
                                     submit=b['end'] - b['start'], wait=b['release'] - b['end'],
                                     members=len(b['members']))
    return forecast



def arrival_state(runtime):
    """Use only the prefix ending at each arrival, never a future completion."""
    active, seen, arrivals = set(), set(), []
    now = 0
    for e in runtime['events']:
        rid, t = e['request_id'], e['event_time_ps']
        if type(t) is not int or t < now:
            raise ValueError('noncausal event order')
        now = t
        if e['kind'] == 'arrival':
            if rid in seen:
                raise ValueError('duplicate arrival')
            arrivals.append(dict(id=rid, at=t / 1e9, active=len(active)))
            active.add(rid)
            seen.add(rid)
        elif e['kind'] == 'complete':
            if rid not in active:
                raise ValueError('invalid completion')
            active.remove(rid)
    if active:
        raise ValueError('missing completion')
    return arrivals


def client_delivery(entry, runtime, metrics, profile):
    validate(profile, entry)
    if profile['schema_version'] == HTTP_BURST:
        return burst_delivery(entry, runtime, metrics, profile)
    arrivals = arrival_state(runtime)
    expected = {q['request_id']: q['arrival_time_ps'] for q in entry['requests']}
    for q in arrivals:
        if expected[q['id']] / 1e9 != q['at']:
            raise ValueError('arrival changed')
    projected = project(arrivals, profile)
    references = {m['request_id']: m for m in metrics['request_metrics']}
    if (set(projected) != set(references) or len(projected) != len(metrics['request_metrics'])
            or len(projected) != len(entry['requests']) or set(projected) != {q['request_id'] for q in entry['requests']}):
        raise ValueError('mismatched delivery population')
    stream = {k: [] for k in projected}
    for event in runtime['events']:
        if event['kind'] == 'complete' and event['event_time_ps'] != references[event['request_id']]['completion_time_ps']:
            raise ValueError('completion mismatch')
        if event['kind'] == 'decode_step':
            rid = event['request_id']
            parts = dict(field.split('=', 1) for field in event['detail'].split(';') if '=' in field)
            ready, service = int(parts['engine_ready_ps']), int(parts['delivery_service_ps'])
            if (service < 0 or ready < references[rid]['arrival_time_ps']
                    or ready + service > event['event_time_ps']
                    or (stream[rid] and ready < stream[rid][-1][0])):
                raise ValueError('inconsistent engine token timing')
            stream[rid].append((ready, service, event['event_time_ps']))
    out = []
    for rid, forecast in projected.items():
        original = references[rid]
        start = original['arrival_time_ps']
        if start != expected[rid]:
            raise ValueError('metric arrival mismatch')
        n = len(stream[rid])
        if (original['status'] != 'completed' or n != profile['output']
                or stream[rid][0][2] != original['first_token_time_ps']
                or stream[rid][-1][2] != original['completion_time_ps']):
            raise ValueError('missing token or unsupported completion boundary')
        unconstrained = start + round(forecast['ttft'] * 1e9)
        tokens = []
        for ready, service, _ in stream[rid]:
            tokens.append(max(ready + service, tokens[-1] if tokens else unconstrained))
        # Updated departures must not silently change the background occupancy
        # already used by the fixed engine. Fail closed outside this scope.
        if tokens[-1] != original['completion_time_ps']:
            raise ValueError('delivery changes terminal time; needs online rescheduling')
        out.append(dict(request_id=rid, gate=forecast['gate'], consecutive=forecast['warm'],
                        client_cohort=forecast['members'], unconstrained_ttft_ps=unconstrained - start,
                        engine_clamp_ps=tokens[0] - unconstrained, token_delivery_ps=tokens,
                        ttft_ps=tokens[0] - start, end_to_end_latency_ps=tokens[-1] - start,
                        tpot_ps=(tokens[-1] - tokens[0]) // (n - 1)))
    return dict(schema_version='tilesim.async_delivery_result.v1', profile_id=profile['profile_id'],
                scope='client boundary only; immutable engine calls and terminal timestamps',
                requests=out)
