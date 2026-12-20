"""Sample paired token lengths from a sealed, source-described local dataset.

Sampling is a synthetic workload, never a replay of the recorded system timing.
No dataset downloads, tokenization service, API or model inference is performed.
"""
import copy
import random
from trace_bridge.exporter import require, encode, digest


def materialize(document):
    require(isinstance(document, dict) and set(document) ==
            {'schema_version', 'dataset', 'records', 'records_sha256', 'scenario', 'seed', 'workload_template'},
            'empirical workload fields invalid')
    require(document['schema_version'] == 'tilesim.empirical_workload.v1', 'empirical schema invalid')
    dataset = document['dataset']
    require(isinstance(dataset, dict) and set(dataset) ==
            {'id', 'revision', 'source_uri', 'license', 'tokenizer_id', 'tokenizer_revision', 'count_method', 'evidence_kind'},
            'dataset provenance and tokenizer identity required')
    for key in dataset:
        require(isinstance(dataset[key], str) and dataset[key].strip(), f'dataset.{key} required')
    require(dataset['count_method'] in {'tokenized_corpus', 'request_trace_counts'}, 'unsupported dataset count method')
    require(dataset['evidence_kind'] in {'public_dataset', 'private_trace', 'synthetic_fixture'}, 'dataset evidence kind invalid')
    rows = document['records']
    require(isinstance(rows, list) and 0 < len(rows) <= 10000, 'empirical records budget exceeded or empty')
    require(digest(encode(rows)) == document['records_sha256'], 'empirical record digest mismatch')
    ids=set()
    for row in rows:
        require(isinstance(row, dict) and set(row) == {'record_id', 'scenario', 'prompt_tokens', 'decode_tokens'},
                'empirical record fields invalid')
        for field in ('record_id', 'scenario'):
            require(isinstance(row[field], str) and row[field].strip(), f'{field} required')
        require(row['record_id'] not in ids, 'duplicate empirical record identity')
        ids.add(row['record_id'])
        require(type(row['prompt_tokens']) is int and 0 < row['prompt_tokens'] <= 1048576 and
                type(row['decode_tokens']) is int and 0 < row['decode_tokens'] <= 1048576,
                'empirical length out of supported bounds')
    require(type(document['seed']) is int and 0 <= document['seed'] < 2**64, 'empirical seed invalid')
    scenario=document['scenario']
    require(isinstance(scenario, str) and scenario.strip(), 'empirical scenario required')
    pool=[r for r in rows if r['scenario'] == scenario]
    require(pool, 'scenario has no source records; no guessed fallback distribution')
    w=copy.deepcopy(document['workload_template'])
    require(isinstance(w, dict) and isinstance(w.get('requests'), list) and 0 < len(w['requests']) <= 10000,
            'bounded explicit request template required')
    require(w.get('mode') == 'replay' and not w.get('runtime_replay') and not w.get('runtime_interruptions'),
            'resampled lengths require dynamic requests, not recorded batches or interruptions')
    require(all(r.get('phase', 'request') == 'request' for r in w['requests']), 'empirical requests cannot be observed phases')
    require('tilelang_kernels' not in w.get('dense_execution', {}),
            'resampling needs independently prepared exact source-kernel shape coverage')
    rng=random.Random(document['seed'])
    sampled=[]
    for request in w['requests']:
        require(not request.get('prefix_reuse_tokens') and not request.get('observed_expert_assignments'),
                'resampling cannot reuse fixed prefix or observed routing facts')
        row=pool[rng.randrange(len(pool))]
        request.update(prompt_tokens=row['prompt_tokens'], decode_tokens=row['decode_tokens'],
                       kv_tokens=row['prompt_tokens']+row['decode_tokens'])
        sampled.append(dict(request_id=request['request_id'], source_record_id=row['record_id'],
                            prompt_tokens=row['prompt_tokens'], decode_tokens=row['decode_tokens']))
    seal=digest(encode(document))
    w['trace_provenance']=dict(source_mode='synthetic_trace', calibration_level='uncalibrated',
        allowed_claim_scope='exploratory', source_id='empirical:'+seal,
        generation_path='paired empirical length sampling -> dynamic request DES',
        trace_kind='s0_workload', notes=['Sampled with replacement; no source timing reused.'])
    report=dict(schema_version='tilesim.empirical_sampling.v1', dataset=dataset,
        input_sha256=seal, records_sha256=document['records_sha256'], scenario=scenario,
        seed=document['seed'], method='joint-pair empirical bootstrap with replacement',
        eligible_records=len(pool), generated_requests=len(sampled), selected_records=sampled,
        arrival_policy='retained from explicit request template; not inferred from length records',
        output_policy='sampled requested output length; no content-based EOS prediction',
        claim_scope='synthetic workload sampled from declared source lengths; not real-trace replay')
    return w, report
