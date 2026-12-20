"""Bounded intake of existing source partitions and fused-MoE execution profiles.

No source import, kernel execution or measured timing inference. The C++ loader
and executor remain authoritative for ring transitions and actual shape dispatch.
"""
import json
import re
from collections import deque


def source_partitions(dense, runtime, require, integer):
    selections = dense.get('tilelang_kernels', [])
    require(isinstance(selections, list) and len(selections) <= 64, 'source partitions: selection budget')
    if not selections:
        require('tilelang_model_dtype' not in dense, 'source partitions: dtype without selection')
        return []
    dtype = dense.get('tilelang_model_dtype')
    require(dtype in ('float16', 'bfloat16'), 'source partitions: explicit two-byte dtype required')
    require('gemm_des' not in dense and not dense.get('kernel_execution', {}).get('operations'),
            'source partitions: conflicting execution expansion')
    ranks = runtime['default_participants']
    explicit = dense.get('explicit_rank_execution', False)
    pd = runtime.get('prefill_decode_separation', False)
    require(not dense.get('device_placements') or explicit, 'source partitions: explicit placement ranks required')
    require(not pd or (not explicit and not dense.get('device_placements')), 'source partitions: PD rank scope unsupported')
    identities, bindings, result = set(), set(), []
    for s in selections:
        required = {'selection_id', 'phase', 'operation', 'program'}
        optional = {'instances', 'rank_programs', 'cost_profile', 'rank_cost_profiles',
                    'output_policy', 'output_buffer_slots', 'output_admission_policy'}
        require(isinstance(s, dict) and required <= set(s) and set(s) <= required | optional,
                'source partitions: complete selection fields required')
        identity = s['selection_id']
        require(isinstance(identity, str) and re.fullmatch(r'[A-Za-z0-9_-]+', identity) and identity not in identities,
                'source partitions: duplicate/invalid selection identity')
        identities.add(identity)
        require(s['phase'] in ('prefill', 'decode'), 'source partitions: phase')
        operation = s['operation']
        require(operation in ('norm_qkv', 'attention_output', 'norm_gate_up', 'activation_down', 'final_norm_lm_head'),
                'source partitions: unsupported operation')
        allowed = ({operation} if operation == 'final_norm_lm_head' else
                   {f'layer_{i}::{operation}' for i in range(dense['layers'])})
        instances = s.get('instances', [])
        require(isinstance(instances, list) and all(isinstance(x, str) for x in instances), 'source partitions: instances')
        chosen = set(instances) if instances else allowed
        require(chosen <= allowed and (not instances or len(chosen) == len(instances)), 'source partitions: instance coverage')
        policy = s.get('output_policy', 'operator_barrier')
        require(policy in ('operator_barrier', 'tile_ready_allreduce'), 'source partitions: output policy')
        require(policy == 'operator_barrier' or operation in ('attention_output', 'activation_down'), 'source partitions: output operator')
        if 'moe_des' in dense:
            require(dense['moe_des'].get('execution_strategy') == 'vllm06_fused_tp1_v1' and
                    operation == 'attention_output' and policy == 'operator_barrier', 'source partitions: MoE scope')
        rank_programs = s.get('rank_programs', {})
        rank_costs = s.get('rank_cost_profiles', {})
        require(isinstance(rank_programs, dict) and isinstance(rank_costs, dict), 'source partitions: rank maps')
        require(not pd or (not rank_programs and not rank_costs and policy == 'operator_barrier'), 'source partitions: PD output/rank scope')
        require(not rank_programs or (explicit and len(ranks) == 2 and set(rank_programs) == set(ranks)), 'source partitions: rank program coverage')
        require(not rank_costs or (explicit and set(rank_costs) == set(ranks)), 'source partitions: rank cost coverage')
        require(not rank_programs or 'cost_profile' not in s, 'source partitions: rank program cost scope')
        programs = {key: program_summary(value, dtype, require, integer)
                    for key, value in ({'representative': s['program'], **rank_programs}).items()}
        base = programs['representative']
        require(all(tuple(g[k] for k in ('M','N','K')) == tuple(base[k] for k in ('M','N','K')) for g in programs.values()),
                'source partitions: rank logical shape mismatch')
        for instance in chosen:
            key = (s['phase'], instance, base['M'], base['N'], base['K'], dtype)
            require(key not in bindings, 'source partitions: overlapping exact shape')
            bindings.add(key)
        slots = integer(s.get('output_buffer_slots', 0), 'source output slots')
        require(slots <= 4096 and (slots == 0 or (policy == 'tile_ready_allreduce' and explicit and len(rank_programs) == 2)), 'source partitions: output buffer scope')
        admission = s.get('output_admission_policy', 'direct_v1')
        require(admission in ('direct_v1', 'safe_window_v1'), 'source partitions: output admission')
        require(admission == 'direct_v1' or slots > 0, 'source partitions: output slots required')
        scratch = {rank: g['scratch'] + slots*g['workers']*g['BM']*g['BN']*2 for rank,g in programs.items()}
        result.append(dict(phase=s['phase'], operation=operation, instances=sorted(chosen),
                           operations=max(g['operations'] for g in programs.values()),
                           shape=(base['M'], base['N'], base['K']), scratch=scratch))
    return result


def program_summary(program, dtype, require, integer):
    require(isinstance(program, dict) and len(json.dumps(program, separators=(',', ':')).encode()) <= 8*1024**2,
            'source program: byte budget')
    fields = {'schema_version', 'source', 'parameters', 'tasks', 'operations', 'input_values', 'lowering', 'cost_scope', 'claim_scope'}
    require(set(program) == fields and program['schema_version'] == 'tilesim.tilelang_kernel_program.v1' and
            program['lowering'] == 'declared_async_ring_v1' and
            program['input_values'] in ('bounded_integer_A3K5mod7_B2N3mod5_v1', 'not_materialized_execution_structure_v1') and
            program['cost_scope'] == 'declared_uncalibrated_not_compiled_gpu_timing' and
            program['claim_scope'] == 'cpu_source_semantics_and_synthetic_consistency', 'source program: schema/scope')
    source = program['source']
    require(isinstance(source, dict) and isinstance(source.get('sha256'), str) and
            re.fullmatch(r'[0-9a-f]{64}', source['sha256']) and source.get('selected') in ('main', 'main_persistent_primitive'),
            'source program: identity')
    p = program['parameters']
    fields = {'M','N','K','block_M','block_N','block_K','num_stages','sm_num','threads','dtype','accum_dtype','use_persistent_primitive','costs'}
    require(isinstance(p, dict) and set(p) == fields and p['dtype'] == dtype and p['accum_dtype'] == 'float' and
            type(p['use_persistent_primitive']) is bool, 'source program: parameters/dtype')
    for name in fields-{'dtype','accum_dtype','use_persistent_primitive','costs'}:
        require(integer(p[name], 'source '+name, 1) <= (65536 if name in ('M','N','K') else 4096), 'source program: dimension bound')
    require(p['threads'] in (128,256) and 2 <= p['num_stages'] <= 4 and
            all(p[a] % p[b] == 0 for a,b in (('M','block_M'),('N','block_N'),('K','block_K'))), 'source program: shape/variant')
    costs = p['costs']
    require(isinstance(costs, dict) and set(costs) == {'copy_bytes_per_ps','compute_flops_per_ps','control_ps','epilogue_ps'} and
            all(integer(v, 'source cost', 1) <= 1000000 for v in costs.values()), 'source program: declared cost bounds')
    tiles = p['M']//p['block_M'] * (p['N']//p['block_N'])
    require(tiles*(4+6*(p['K']//p['block_K'])) <= 10000, 'source program: operation budget')
    tasks, ops = program['tasks'], program['operations']
    require(isinstance(tasks,list) and len(tasks) == tiles and isinstance(ops,list) and 0 < len(ops) <= 10000,
            'source program: task/operation count')
    for i,t in enumerate(tasks):
        require(isinstance(t,dict) and set(t)=={'id','worker','iteration','tile_id','row','column'} and t['id']==i,
                'source program: task identity')
        for value in t.values(): integer(value,'source task')
        require(t['worker'] < p['sm_num'], 'source program: worker')
    known, graph, indegree = set(), {}, {}
    for op in ops:
        require(isinstance(op,dict) and set(op)=={'id','kind','task','k','slot','dependencies'}, 'source program: operation fields')
        require(isinstance(op['id'],str) and op['id'] and op['id'] not in known, 'source program: operation identity')
        known.add(op['id'])
        require(integer(op['task'],'source task') < len(tasks) and integer(op['slot'],'source slot') < p['num_stages'], 'source program: operation owner')
        integer(op['k'],'source K iteration')
        require(op['kind'] in ('clear','acquire','copy_a','copy_b','ready','gemm','release','epilogue','store','task_done'), 'source program: operation kind')
        deps=op['dependencies']
        require(isinstance(deps,list) and all(isinstance(x,str) for x in deps) and len(set(deps))==len(deps), 'source program: dependencies')
        graph[op['id']]=deps;indegree[op['id']]=len(deps)
    require(sum(indegree.values()) <= 100000, 'source program: dependency budget')
    successors={key:[] for key in known}
    for key,deps in graph.items():
        require(set(deps) <= known, 'source program: missing dependency')
        for dep in deps: successors[dep].append(key)
    ready=deque(k for k in known if not indegree[k]);seen=0
    while ready:
        key=ready.popleft();seen+=1
        for child in successors[key]:
            indegree[child]-=1
            if not indegree[child]:ready.append(child)
    require(seen==len(ops),'source program: cyclic dependency')
    return dict(M=p['M'],N=p['N'],K=p['K'],BM=p['block_M'],BN=p['block_N'],workers=p['sm_num'],
                operations=len(ops),scratch=p['sm_num']*(p['block_M']*p['block_N']*4+
                p['num_stages']*2*(p['block_M']*p['block_K']+p['block_K']*p['block_N'])))


def source_scratch(summaries, endpoint, runtime, dense):
    """Capacity pools exist for all declared variants, including unused shapes."""
    pd=runtime.get('prefill_decode_separation',False)
    phase=('prefill' if endpoint==dense.get('pd_prefill_device') else 'decode') if pd else None
    return sum(s['scratch'].get(endpoint,s['scratch']['representative']) for s in summaries
               if phase is None or s['phase']==phase)


def parallel_plan(dense, runtime, require, integer):
    """Intake structure only; C++ owns topology, per-stage capacity and execution."""
    plan=dense.get('parallel_plan')
    if plan is None:
        return False
    required={'schema_version','routing_policy','max_inflight_microbatches','replicas'}
    require(isinstance(plan,dict) and required <= set(plan) <= required | {'kv_page_tokens'}
            and plan['schema_version']=='tilesim.parallel-execution.v1' and plan['routing_policy']=='round_robin',
            'parallel plan: explicit version and routing required')
    require(dense.get('explicit_rank_execution') is True
            and not any(key in dense for key in ('tilelang_kernels','attention_des','pd_prefill_device'))
            and runtime.get('pressure_policy','disabled')=='disabled', 'parallel plan: incompatible ownership')
    # Match validate_parallel_plan: one release frontier per TP replica.
    # Device capacity, topology membership and actual barriers belong to the host.
    grouped = 'gemm_des' in dense
    if grouped:
        require(not dense.get('device_placements') and not runtime.get('prefill_decode_separation'),
                'parallel grouped GEMM requires homogeneous co-located ranks')
    require(integer(plan['max_inflight_microbatches'],'parallel window',1)<=64,'parallel window budget')
    if 'kv_page_tokens' in plan:
        block=integer(plan['kv_page_tokens'],'parallel KV page tokens',1)
        require(block <= 1048576 and block == runtime.get('kv_page_size_tokens',16),
                'parallel KV page must match engine block tokens')
    replicas=plan['replicas']
    require(isinstance(replicas,list) and 1<=len(replicas)<=32,'parallel replicas budget')
    ids=set()
    block_layers=set()
    for replica in replicas:
        require(isinstance(replica,dict) and set(replica)=={'replica_id','stages'},'parallel replica fields')
        identity=replica['replica_id']
        require(isinstance(identity,str) and re.fullmatch(r'[A-Za-z0-9_.-]{1,128}',identity) and identity not in ids,'parallel replica identity')
        ids.add(identity);stages=replica['stages'];next_layer=0;names=set()
        require(isinstance(stages,list) and 1<=len(stages)<=32,'parallel stages budget')
        require(not grouped or len(stages) == 1, 'parallel grouped GEMM requires a single stage')
        for stage in stages:
            require(isinstance(stage,dict) and {'stage_id','layer_begin','layer_end','tp_devices'}<=set(stage)
                    and set(stage)<={'stage_id','layer_begin','layer_end','tp_devices','expert_tp_groups','decode_tp_devices'},'parallel stage fields')
            require(not grouped or not stage.get('decode_tp_devices'),
                    'parallel grouped GEMM requires co-located decode ranks')
            name=stage['stage_id']
            require(isinstance(name,str) and re.fullmatch(r'[A-Za-z0-9_.-]{1,128}',name) and name not in names,'parallel stage identity')
            names.add(name)
            begin=integer(stage['layer_begin'],'parallel layer begin');end=integer(stage['layer_end'],'parallel layer end',1)
            require(begin==next_layer and begin<end<=dense['layers'],'parallel layer coverage');next_layer=end
            block_layers.add(end-begin)
            ranks=stage['tp_devices']
            require(isinstance(ranks,list) and len(ranks)==runtime['default_tp_degree']
                    and all(isinstance(v,str) and v for v in ranks) and len(set(ranks))==len(ranks),'parallel TP ranks')
            groups=stage.get('expert_tp_groups',[])
            require(isinstance(groups,list) and len(groups)==len(dense.get('moe_des',{}).get('expert_devices',[])),'parallel expert coverage')
            for group in groups:
                require(isinstance(group,list) and 1<=len(group)<=8 and all(isinstance(v,str) and v for v in group)
                        and len(set(group))==len(group),'parallel expert TP ranks')
        require(next_layer==dense['layers'],'parallel incomplete layers')
    require('kv_page_tokens' not in plan or len(block_layers)==1,
            'shared KV page size requires equal per-stage token geometry')
    require(replicas[0]['stages'][0]['tp_devices']==runtime['default_participants'],'parallel template group')
    return True
