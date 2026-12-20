"""Project simulated response writes onto an optional, one-way client stream.

All times are integer picoseconds. Input chunks describe an externally specified
framing policy, never measured delivery times or generated text. No profile
changes when a request is ready at the engine.
"""

STREAM_DELIVERY = 'tilesim.stream_delivery.v1'


def _count(value, minimum=0):
    return type(value) is int and value >= minimum


def validate(profile, entry):
    if (not isinstance(profile, dict) or profile.get('schema_version') != STREAM_DELIVERY
            or not isinstance(profile.get('profile_id'), str) or not profile['profile_id'].strip()
            or set(profile) - {'schema_version', 'profile_id', 'chunks', 'max_tokens',
                               'max_wait_ps', 'transport_ps', 'client_service_ps'}
            or not _count(profile.get('transport_ps', 0))
            or not _count(profile.get('client_service_ps', 0))):
        raise ValueError('invalid stream profile or unsupported timing field')
    requests = entry['requests']
    expected = {r['request_id']: r['decode_tokens'] for r in requests}
    if (not requests or len(expected) != len(requests)
            or any(not _count(n, 1) for n in expected.values())
            or any(not _count(r['arrival_time_ps']) for r in requests)):
        raise ValueError('invalid stream population')
    if 'chunks' not in profile:
        if (not _count(profile.get('max_tokens', 1), 1)
                or not _count(profile.get('max_wait_ps', 0))
                or (profile.get('max_tokens', 1) > 1 and not profile.get('max_wait_ps'))):
            raise ValueError('buffering requires a positive count and deadline')
        return
    chunks = profile['chunks']
    if (not isinstance(chunks, dict) or chunks.keys() != expected.keys()
            or 'max_tokens' in profile or 'max_wait_ps' in profile):
        raise ValueError('explicit framing must independently cover every request')
    for rid, parts in chunks.items():
        if (not isinstance(parts, list)
                or any(not isinstance(p, dict) or set(p) != {'tokens', 'visible'}
                       or not _count(p['tokens'], 1) or type(p['visible']) is not bool for p in parts)
                or sum(p['tokens'] for p in parts) != expected[rid]):
            raise ValueError('invalid chunk structure or token count for ' + rid)


def _frames(rid, writes, profile):
    # Yield flush, order at write, count and visibility. A timer also fires
    # during an idle gap. End-of-stream always flushes any unfinished chunk.
    start = 0
    if 'chunks' in profile:
        for part in profile['chunks'][rid]:
            start += part['tokens']
            yield (*writes[start - 1], part['tokens'], part['visible'])
        return
    limit = profile.get('max_tokens', 1)
    while start < len(writes):
        deadline = writes[start][0] + profile.get('max_wait_ps', 0)
        end = start + 1
        while end < len(writes) and end - start < limit and writes[end][0] <= deadline:
            end += 1
        flush, order = writes[end - 1]
        if end < len(writes) and end - start < limit:
            flush = deadline
        yield flush, order, end - start, True
        start = end


def client_delivery(entry, runtime, metrics, profile):
    """Use the post-writer decode_step timeline. Metrics only check consistency."""
    validate(profile, entry)
    arrivals = {q['request_id']: q['arrival_time_ps'] for q in entry['requests']}
    records = {m['request_id']: m for m in metrics['request_metrics']}
    if records.keys() != arrivals.keys() or len(records) != len(metrics['request_metrics']):
        raise ValueError('mismatched stream population')
    writes = {rid: [] for rid in arrivals}
    active, done = set(), set()
    now = 0
    for ordinal, event in enumerate(runtime['events']):
        kind = event['kind']
        if kind not in ('arrival', 'decode_step', 'complete'):
            continue
        rid, t = event['request_id'], event['event_time_ps']
        if rid not in arrivals or not _count(t, now):
            raise ValueError('unknown stream or reversed time')
        now = t
        if kind == 'arrival':
            if rid in active or rid in done or t != arrivals[rid]:
                raise ValueError('invalid stream arrival')
            active.add(rid)
        elif rid not in active:
            raise ValueError('event outside active stream')
        elif kind == 'decode_step':
            writes[rid].append((t, ordinal))
        else:
            if not writes[rid] or t != writes[rid][-1][0]:
                raise ValueError('unsupported completion boundary')
            active.remove(rid)
            done.add(rid)
    if done != arrivals.keys():
        raise ValueError('missing stream completion')

    pending = []
    for q in entry['requests']:
        rid = q['request_id']
        m, stream = records[rid], writes[rid]
        if (m['status'] != 'completed' or len(stream) != q['decode_tokens']
                or m['arrival_time_ps'] != arrivals[rid] or m['first_token_time_ps'] != stream[0][0]
                or m['completion_time_ps'] != stream[-1][0]):
            raise ValueError('inconsistent simulated stream for ' + rid)
        pending.extend((t, order, rid, n, visible)
                       for t, order, n, visible in _frames(rid, stream, profile))

    # One FIFO reader across all streams, with deterministic ties in DES order.
    chunks = {rid: [] for rid in arrivals}
    free = 0
    for flush, _, rid, count, visible in sorted(pending):
        ready = flush + profile.get('transport_ps', 0)
        start = max(ready, free)
        free = start + profile.get('client_service_ps', 0)
        chunks[rid].append(dict(tokens=count, visible=visible, flush_ps=flush, queue_ps=start-ready,
                                delivery_ps=free))

    out = []
    for rid, parts in chunks.items():
        tokens = [p['delivery_ps'] for p in parts for _ in range(p['tokens'])]
        first = next((p['delivery_ps'] for p in parts if p['visible']), None)
        # One frame containing many tokens can have zero visible span. This is
        # an observable zero, not a device-token measurement or a missing sample.
        has_tpot = first is not None and len(tokens) > 1
        out.append(dict(request_id=rid, chunks=parts, token_delivery_ps=tokens,
                        first_chunk_ps=tokens[0], first_visible_ps=first,
                        ttft_ps=None if first is None else first - arrivals[rid],
                        end_to_end_latency_ps=tokens[-1] - arrivals[rid],
                        has_tpot_sample=has_tpot,
                        tpot_ps=(tokens[-1] - first) // (len(tokens) - 1) if has_tpot else None))
    return dict(schema_version='tilesim.stream_delivery_result.v1', profile_id=profile['profile_id'],
                scope='post-write FIFO client; TTFT at first visible text, E2E at last chunk, '
                      'TPOT over output tokens minus one; no engine feedback', requests=out)
