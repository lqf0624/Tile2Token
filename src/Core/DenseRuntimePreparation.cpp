#include "DenseRuntimePlan.h"
#include "Core/AttentionWindow.h"
#include "Core/DenseModelExecution.h"
#include "Core/RuntimeBatchLowering.h"
#include "Core/TileLangModelExecution.h"
#include <algorithm>
#include <cmath>
#include <limits>
#include <numeric>

namespace TileSim::Core::DenseRuntime {

Plan::Plan(const S7HostRequest &request, const S1RuntimeTrace &trace,
           const S4::DeviceResourceProfile &host_device)
    : input(request.execution_request), trace(trace), p(trace.dense_execution),
      boundary_cost(trace.policy.request_boundary_cost) {
    validate_dense_execution_profile(p);
    fair_prefill = trace.engine_type == "vllm" &&
                              trace.engine_semantic_version == "vllm.0.6.tilesim_fair.v1";
    if (!fair_prefill && (p.uses_legacy_split_prefill() ||
         p.model_execution_layout == "vllm06_explicit_kernel_boundaries_v1") &&
        (trace.engine_type != "vllm" ||
         (trace.engine_semantic_version != "vllm.0.6.semantic.v1" &&
          trace.engine_semantic_version != "vllm.0.6.tilesim_parallel.v1")))
        throw std::runtime_error("DENSE_PREFILL_LAYOUT_ENGINE_MISMATCH");
    dispatch_cost = trace.policy.runtime_prefill_dispatch_ps || trace.policy.runtime_decode_dispatch_ps;
    if ((trace.policy.runtime_prefill_service_ps || dispatch_cost ||
         trace.policy.runtime_decode_service_ps) &&
        trace.policy.runtime_service_profile_id.empty())
        throw std::runtime_error("DENSE_RUNTIME_SERVICE_PROFILE_ID_REQUIRED");
    if (trace.policy.runtime_prefill_service_ps > 1000000000000ULL ||
        trace.policy.runtime_decode_service_ps > 1000000000000ULL ||
        trace.policy.runtime_prefill_dispatch_ps > 1000000000000ULL ||
        trace.policy.runtime_decode_dispatch_ps > 1000000000000ULL)
        throw std::runtime_error("DENSE_RUNTIME_SERVICE_OUT_OF_RANGE");
    partial_boundary = input.range.to_subsystem == SubsystemId::S1 || input.range.to_subsystem == SubsystemId::S2;
    if (dispatch_cost && (partial_boundary || !p.logical_host_work_json.empty() ||
                         p.parallel_plan.enabled() || trace.policy.prefill_decode_separation))
        throw std::runtime_error("DENSE_RUNTIME_DISPATCH_COMBINATION_UNSUPPORTED");
    if (p.decode_dispatch.enabled() && (!input.execution_partition_program.empty() ||
                                       !input.iteration_event_program.empty()))
        throw std::runtime_error("FLASH_DECODE_DISPATCH_REQUIRES_GENERATED_OPERATORS");
    if (input.range.mode != ExecutionMode::Dev ||
        (!partial_boundary && input.range.to_subsystem != SubsystemId::S6) ||
        (input.range.from_subsystem != SubsystemId::S0 &&
         input.range.from_subsystem != SubsystemId::S1) ||
        input.requested_fidelity_tier != FidelityTier::DES)
        throw std::runtime_error(
            "DENSE_HOST_RANGE_UNSUPPORTED: requires workload/runtime -> network DES host");
    if (p.attention_window_tokens &&
        std::find(trace.requested_features.begin(), trace.requested_features.end(),
                  "chunked_prefill") == trace.requested_features.end())
        throw std::runtime_error("DENSE_WINDOW_CHUNKED_PREFILL_FEATURE_REQUIRED");
    RuntimeBatchLowering().validate(trace, true);
    parallel_pd = parallel_pd_enabled(p);
    if ((trace.engine_semantic_version == "vllm.0.6.tilesim_pd.v1" || parallel_pd) !=
        trace.policy.prefill_decode_separation)
        throw std::runtime_error("DENSE_PD_SEMANTIC_PROFILE_MISMATCH");
    joint_checkpoint = request.dense_snapshot || !request.dense_snapshot_input_file.empty() || request.dense_stop_time_ps != UINT64_MAX ||
                                  request.dense_max_new_events != UINT64_MAX;
    if (boundary_cost.enabled() && (joint_checkpoint || partial_boundary || trace.runtime_replay.enabled()))
        throw std::runtime_error("REQUEST_BOUNDARY_COST_REQUIRES_COMPLETE_ONLINE_EXECUTION");
    if (joint_checkpoint &&
        (partial_boundary || dispatch_cost ||
         (trace.policy.prefill_decode_separation && p.pd_decode_devices.empty() && !parallel_pd) ||
         trace.policy.pressure_policy != "disabled" ||
         (p.moe_des.enabled && !p.parallel_plan.enabled()) ||
         !trace.runtime_interruptions.empty() ||
         (!p.parallel_plan.enabled() &&
          (!input.execution_partition_program.empty() || !input.iteration_event_program.empty() ||
           !input.kv_event_program.empty() || !input.network_event_program.empty()))))
        throw std::runtime_error("DENSE_JOINT_CHECKPOINT_COMBINATION_UNSUPPORTED");
    if (p.attention_window_tokens &&
        (joint_checkpoint || partial_boundary || trace.runtime_replay.enabled() ||
         trace.policy.prefill_decode_separation || trace.policy.pressure_policy != "disabled" ||
         !trace.runtime_interruptions.empty() || p.parallel_plan.enabled() ||
         p.explicit_rank_execution || !p.tilelang_kernels.empty() ||
         !input.execution_partition_program.empty() || !input.iteration_event_program.empty() ||
         !input.kv_event_program.empty() || !input.network_event_program.empty()))
        throw std::runtime_error("DENSE_WINDOW_COMBINATION_UNSUPPORTED");
    pd = trace.policy.prefill_decode_separation;
    multirank_pd = pd && !p.pd_decode_devices.empty();
    if (!parallel_pd && pd != !p.pd_prefill_device.empty())
        throw std::runtime_error("DENSE_PD_PLACEMENT_REQUIRED");
    if (pd && (trace.policy.pd_handoff_delay_ps || trace.policy.pd_handoff_queue_service_ps))
        throw std::runtime_error("DENSE_PD_FIXED_DELAY_REJECTED");
    if (trace.requests.empty() || trace.policy.initial_kv_tokens)
        throw std::runtime_error(
            "DENSE_RUNTIME_UNSUPPORTED: empty workload, initial cache or disaggregated serving");
    for (const auto &feature : trace.requested_features)
        if (feature != "continuous_batching" && feature != "chunked_prefill" &&
            feature != "prefix_aware_scheduling" && feature != "inflight_batching" &&
            feature != "paged_kv_cache" && feature != "capacity_aware_scheduling" &&
            feature != "mixed_batching" && feature != "iteration_token_budget" &&
            !(p.parallel_plan.enabled() && feature == "composed_parallel") &&
            !(trace.policy.pressure_policy == "tilesim.priority_swap.v1" &&
              feature == "preemption_swap") &&
            !(pd && feature == "disaggregated_serving") &&
            !((!pd || parallel_pd) && (feature == "prefix_cache" || feature == "radix_prefix_cache")))
            throw std::runtime_error("DENSE_FEATURE_UNSUPPORTED: " + feature);
    loaded = Runtime::EngineSemanticProfileRegistry::load(trace.engine_type,
                                                                     trace.engine_semantic_version);
    checked(loaded.result);
    checked(Runtime::EngineSemanticProfileRegistry::validate_requested_features(
        loaded.profile, trace.requested_features));
    incremental = trace.policy.pressure_policy == "tilesim.incremental_recompute.v1";
    token_budget = Runtime::uses_iteration_token_budget(loaded.profile.scheduler_kind);
    running_first_fcfs = loaded.profile.scheduler_kind == Runtime::EngineSchedulerKind::RunningFirstFcfs;
    if (token_budget != (trace.policy.max_batch_tokens != 0))
        throw std::invalid_argument("iteration token budget requires a positive max_batch_tokens and a budget profile");
    if (token_budget &&
        ((fair_prefill && (p.moe_des.enabled || p.parallel_plan.enabled())) ||
         pd || (p.explicit_rank_execution && !p.parallel_plan.enabled()) ||
         p.gemm_des.enabled || p.attention_des.enabled || !p.kernel_execution.operations.empty() ||
         !p.tilelang_kernels.empty() || !p.device_placements.empty() ||
         !input.execution_partition_program.empty() || !trace.runtime_interruptions.empty() ||
         (!incremental && trace.policy.pressure_policy != "disabled") || joint_checkpoint || partial_boundary ||
         trace.runtime_replay.enabled() || !input.iteration_event_program.empty() ||
         !input.kv_event_program.empty() || !input.network_event_program.empty() ||
         (!fair_prefill && (p.uses_legacy_split_prefill() ||
                            trace.policy.runtime_prefill_service_ps || trace.policy.runtime_decode_service_ps))))
        throw std::invalid_argument("iteration token budget requires joined dynamic DES without incompatible execution overrides");
    participants = trace.requests.front().participants;
    if (participants.empty() ||
        std::set<std::string>(participants.begin(), participants.end()).size() !=
            participants.size())
        throw std::runtime_error("DENSE_TP_INVALID: nonempty unique participants required");
    tp = participants.size();
    if (!p.logical_host_work_json.empty())
        host_work = parse_logical_host_work(p.logical_host_work_json);
    // This is a per-issued-batch residual. No recorded membership, command
    // releases or completion labels are consumed by the online scheduler.
    online_return = host_work && host_work->scope == "online_batch_return.v1";
    if (online_return) {
        if (trace.runtime_replay.enabled() || !p.device_command_program_json.empty() ||
            (trace.engine_semantic_version != "vllm.0.5.prefill_budget.v1" &&
             trace.engine_semantic_version != "vllm.0.6.tilesim_fair.v1" &&
             trace.engine_semantic_version != "vllm.v1.mixed_batch.v1" &&
             trace.engine_semantic_version != "vllm.0.6.semantic.v1"))
            throw std::runtime_error("ONLINE_RETURN_REQUIRES_ONLINE_ENGINE");
        for (const auto &[phase, work] : host_work->phases) {
            (void)phase;
            if (work.logical_dispatch_ps || work.command_submit_ps || work.prepare_base_ps ||
                work.prepare_per_member_ps || (!work.return_base_ps && !work.return_per_member_ps &&
                                               !work.return_per_prefill_token_ps))
                throw std::runtime_error("ONLINE_RETURN_ONLY");
        }
    }
    if (!p.device_command_program_json.empty() || host_work) {
        if (trace.engine_type != "vllm" || (!online_return && !trace.runtime_replay.enabled()) || tp != 1 ||
            p.moe_des.enabled || p.parallel_plan.enabled() || p.explicit_rank_execution ||
            p.gemm_des.enabled || p.attention_des.enabled || !p.kernel_execution.operations.empty() ||
            !p.tilelang_kernels.empty() || !p.device_placements.empty() || pd ||
            !input.execution_partition_program.empty() || !trace.runtime_interruptions.empty() ||
            (!incremental && trace.policy.pressure_policy != "disabled") || joint_checkpoint || partial_boundary)
            throw std::runtime_error("DEVICE_COMMAND_HOST_WORK_REQUIRES_LOCAL_DENSE_REPLAY");
        if (!p.device_command_program_json.empty()) {
            if (!p.device_performance_profile_json.empty())
                throw std::runtime_error("DEVICE_COMMAND_PROGRAM_UNSCOPED_SERVICE_PROFILE");
            device_commands = parse_device_command_program(p.device_command_program_json);
        }
        if (host_work) {
            if ((host_work->phases.count("prefill") && trace.policy.runtime_prefill_service_ps) ||
                (host_work->phases.count("decode") && trace.policy.runtime_decode_service_ps))
                throw std::runtime_error("LOGICAL_HOST_WORK_EXCLUSIVE_COST_OWNER_REQUIRED");
        }
    }
    // The phase residual already includes some host work. Model submission
    // before the device and charge only the uncovered span on return.
    if (!p.runner_envelope_json.empty()) {
        if (trace.engine_semantic_version != "vllm.0.6.semantic.v1" || tp != 1 ||
            pd || p.moe_des.enabled || p.parallel_plan.enabled() || dispatch_cost ||
            device_commands || host_work || partial_boundary || joint_checkpoint ||
            !trace.runtime_interruptions.empty() || !input.execution_partition_program.empty())
            throw std::runtime_error("RUNNER_ENVELOPE_REQUIRES_LOCAL_DENSE_VLLM06");
        envelope = parse_runner_envelope(p.runner_envelope_json);
    }

    prepare_sources();
    prepare_trace_programs();
    prepare_budget(request);
    prepare_profiles(host_device);
    prepare_pools();
}

void Plan::prepare_sources() {
    if (p.attention_qk_norm == "rmsnorm_full_width_v1" && tp != 1)
        throw std::runtime_error("FULL_WIDTH_QK_NORM_REQUIRES_TP1");
    if (p.decode_dispatch.enabled() && tp != 1)
        throw std::runtime_error("FLASH_DECODE_DISPATCH_REQUIRES_TP1");
    if (p.moe_des.enabled && tp != 1 && !p.parallel_plan.enabled())
        throw std::runtime_error("MOE_REQUIRES_SINGLE_TP_RANK");
    if (pd && !parallel_pd && (participants.front() != p.pd_prefill_device ||
               (multirank_pd ? p.pd_decode_devices.size() != tp : tp != 1)))
        throw std::runtime_error("DENSE_PD_RANK_GROUP_MISMATCH");
    if (multirank_pd) {
        std::set<std::string> owners(participants.begin(), participants.end());
        for (const auto &id : p.pd_decode_devices)
            if (!owners.insert(id).second)
                throw std::runtime_error("DENSE_PD_OWNER_GROUP_OVERLAP");
    }
    for (const auto &r : trace.requests) {
        if (r.phase != "request" || r.model_id != p.model_id || r.participants != participants ||
            r.tp_degree != static_cast<int>(tp) || r.prompt_tokens == 0 ||
            r.prompt_tokens > 1048576 || r.decode_tokens == 0 || r.decode_tokens > 1048576 ||
            (pd && !parallel_pd && r.prefix_reuse_tokens) ||
            (p.moe_des.enabled
                 ? (p.moe_des.routing_rule == "observed_tokens_v1"
                        ? r.moe_routing_mode != "offline_observed"
                        : (r.moe_routing_mode != "online_deferred" ||
                           !r.observed_expert_assignments.empty()))
                 : (!r.moe_routing_mode.empty() && r.moe_routing_mode != "not_applicable")) ||
            (!multirank_pd && (!r.kv_handoff_id.empty() || !r.disaggregation_group_id.empty())) ||
            (multirank_pd && (r.kv_handoff_id.empty() || r.disaggregation_group_id.empty())))
            throw std::runtime_error("DENSE_REQUEST_UNSUPPORTED: homogeneous dense TP, positive "
                                     "bounded lengths, no prefix/MoE/PD");
        if (r.message_size_bytes || r.prefill_message_size_bytes || r.decode_message_size_bytes)
            throw std::runtime_error(
                "DENSE_FIXED_BYTES_REJECTED: communication is derived from model shape");
        if (p.moe_des.enabled && p.moe_des.routing_rule == "observed_tokens_v1") {
            const auto &m = p.moe_des;
            const auto routed_positions = m.routed_layers_before(p.layers) * (r.prompt_tokens + r.decode_tokens - 1);
            if (!routed_positions || m.top_k > 4000000 / routed_positions ||
                r.observed_expert_assignments.size() != routed_positions * m.top_k)
                throw std::runtime_error("MOE_OBSERVED_COVERAGE_INVALID");
            for (size_t i = 0; i < r.observed_expert_assignments.size(); i += m.top_k) {
                std::set<uint64_t> experts;
                for (size_t k = 0; k < m.top_k; ++k)
                    if (r.observed_expert_assignments[i + k] >= m.expert_devices.size() ||
                        !experts.insert(r.observed_expert_assignments[i + k]).second)
                        throw std::runtime_error("MOE_OBSERVED_EXPERT_INVALID");
            }
        }
        sources.emplace(r.request_id, r);
    }
    const bool parallel_semantics=trace.engine_semantic_version.find(".tilesim_parallel.v1")!=std::string::npos;
    if (parallel_semantics!=p.parallel_plan.enabled())throw std::runtime_error("PARALLEL_SEMANTIC_PROFILE_REQUIRED");
    if (p.parallel_plan.enabled()) {
        if (std::find(trace.requested_features.begin(),trace.requested_features.end(),"composed_parallel")==trace.requested_features.end())
            throw std::runtime_error("PARALLEL_FEATURE_DECLARATION_REQUIRED");
        if (trace.policy.pressure_policy != "disabled" || !trace.runtime_interruptions.empty())
            throw std::runtime_error("PARALLEL_COMBINATION_UNSUPPORTED");
        if (participants != p.parallel_plan.replicas.front().stages.front().tp_devices)
            throw std::runtime_error("PARALLEL_TEMPLATE_RANK_GROUP_MISMATCH");
        std::vector<std::string> ordered;
        ordered.reserve(sources.size());
        for (const auto &[id, source] : sources) {
            ordered.push_back(id);
        }
        std::stable_sort(ordered.begin(), ordered.end(), [&](const auto& a,const auto& b){
            return sources.at(a).arrival_time_ps < sources.at(b).arrival_time_ps;
        });
        // Requests sharing an observed batch must share one execution replica.
        // Connected components preserve membership across all recorded iterations;
        // placement is chosen from identities, never observed timing labels.
        std::map<std::string,std::string> roots;
        for (const auto& id:ordered) roots[id]=id;
        const auto root=[&](std::string id) {
            while(roots.at(id)!=id) id=roots.at(id);
            return id;
        };
        for(const auto& call:trace.runtime_replay.calls) {
            if(call.request_ids.empty())throw std::runtime_error("RUNTIME_REPLAY_EMPTY_BATCH");
            for(const auto& id:call.request_ids) {
                if(!roots.count(id))throw std::runtime_error("RUNTIME_REPLAY_UNKNOWN_REQUEST");
                roots[root(id)]=root(call.request_ids.front());
            }
        }
        for(const auto& [id,source]:sources) if(!source.prefix_source_request_id.empty()) {
            if(!roots.count(source.prefix_source_request_id))throw std::runtime_error("DENSE_PREFIX_SOURCE_INVALID");
            roots[root(id)]=root(source.prefix_source_request_id);
        }
        std::map<std::string,std::string> assigned;
        for(const auto& id:ordered) {
            const auto component=root(id);
            if(!assigned.count(component))
                assigned[component]=parallel_group(p.parallel_plan.replicas[assigned.size()%p.parallel_plan.replicas.size()]);
            sources.at(id).placement_group_id=assigned.at(component);
        }
        validate_parallel_memory(p,input.topology);
    }
    automatic_prefix =
        std::any_of(sources.begin(), sources.end(),
                    [](const auto &entry) { return entry.second.automatic_prefix_cache; });
    prefix_cache =
        automatic_prefix || std::any_of(sources.begin(), sources.end(), [](const auto &entry) {
            return entry.second.prefix_reuse_tokens != 0;
        });
    if (p.attention_window_tokens && (prefix_cache || tp != 1))
        throw std::runtime_error("DENSE_WINDOW_REQUIRES_LOCAL_EXCLUSIVE_CACHE");
    uint64_t indexed_tokens = 0;
    for (const auto &[id, r] : sources) {
        (void)id;
        if (std::any_of(r.prompt_token_ids.begin(), r.prompt_token_ids.end(), [&](uint64_t token) {
                return token >= p.vocab_size || token > 9007199254740991ULL;
            }))
            throw std::runtime_error("DENSE_AUTOMATIC_PREFIX_TOKEN_ID_INVALID");
        indexed_tokens += r.prompt_token_ids.size();
        if (indexed_tokens > 1000000)
            throw std::runtime_error("DENSE_AUTOMATIC_PREFIX_TOKEN_BUDGET");
    }
    if (automatic_prefix && ((pd && !parallel_pd) || p.moe_des.enabled))
        throw std::runtime_error("DENSE_AUTOMATIC_PREFIX_PD_MOE_UNSUPPORTED");
    for (const auto &[id, r] : sources) {
        if ((r.prefix_reuse_tokens != 0) != !r.prefix_source_request_id.empty())
            throw std::runtime_error("DENSE_PREFIX_IDENTITY_REQUIRED");
        if (!r.prefix_reuse_tokens)
            continue;
        const auto source = sources.find(r.prefix_source_request_id);
        if (source == sources.end() || source->first == id ||
            r.prefix_reuse_tokens >= r.prompt_tokens ||
            r.prefix_reuse_tokens > source->second.prompt_tokens)
            throw std::runtime_error("DENSE_PREFIX_SOURCE_INVALID");
    }
    // Validate the content-dependency graph before any arrivals or physical mutations.
    std::map<std::string, size_t> prefix_indegree;
    std::map<std::string, std::vector<std::string>> prefix_children;
    std::vector<std::string> prefix_roots;
    for (const auto &[id, r] : sources) {
        prefix_indegree[id] = r.prefix_reuse_tokens ? 1 : 0;
        if (r.prefix_reuse_tokens)
            prefix_children[r.prefix_source_request_id].push_back(id);
        else
            prefix_roots.push_back(id);
    }
    size_t prefix_visited = 0;
    while (!prefix_roots.empty()) {
        const auto id = prefix_roots.back();
        prefix_roots.pop_back();
        ++prefix_visited;
        for (const auto &child : prefix_children[id])
            if (--prefix_indegree[child] == 0)
                prefix_roots.push_back(child);
    }
    if (prefix_visited != sources.size())
        throw std::runtime_error("DENSE_PREFIX_DEPENDENCY_CYCLE");
    if (!p.tilelang_kernels.empty() && p.explicit_rank_execution &&
        (tp != 2 || participants.size() != 2 || p.attention_des.enabled))
        throw std::runtime_error("TILELANG_MODEL_EXPLICIT_RANK_SCOPE_UNSUPPORTED");
    if (!p.tilelang_kernels.empty() && !p.device_placements.empty()) {
        if (p.device_placements.size()!=participants.size() ||
            std::any_of(participants.begin(),participants.end(),[&](const auto &id){return !p.device_placements.count(id);}))
            throw std::runtime_error("SOURCE_RANK_COST_PLACEMENT_COVERAGE");
    }
    const bool progressive_tp2_checkpoint = trace.requests.size() == 1 &&
        trace.requests.front().participants.size() == 2 &&
        std::any_of(p.tilelang_kernels.begin(), p.tilelang_kernels.end(), [](const auto &s) {
            return s.output_policy == "tile_ready_allreduce";
        });
    if (joint_checkpoint && !p.tilelang_kernels.empty() &&
        (trace.requests.size()!=1 ||
         (trace.requests.front().participants.size()!=1 && !progressive_tp2_checkpoint &&
          !(p.explicit_rank_execution && trace.requests.front().participants.size()==2)) || p.attention_des.enabled ||
         trace.engine_type!="vllm" || trace.engine_semantic_version!="vllm.0.6.semantic.v1" || trace.runtime_replay.enabled()))
        throw std::runtime_error("DENSE_JOINT_TILELANG_DOMAIN_UNSUPPORTED");
    if (!input.execution_partition_program.empty() && p.uses_separate_rotary_paged_kv())
        throw std::runtime_error("DENSE_ROTARY_KV_EXPLICIT_PARTITION_CONFLICT");
    if (!input.execution_partition_program.empty() && !p.tilelang_kernels.empty())throw std::runtime_error("TILELANG_MODEL_EXPLICIT_PARTITION_CONFLICT");
    if (joint_checkpoint && !p.kernel_execution.operations.empty())
        throw std::runtime_error("DENSE_JOINT_KERNEL_RESERVATIONS_UNSUPPORTED");
    if (joint_checkpoint && prefix_cache && !p.parallel_plan.enabled())
        throw std::runtime_error("DENSE_JOINT_PREFIX_CALLBACK_UNSUPPORTED");
    if (prefix_cache && trace.runtime_replay.enabled() && (!p.parallel_plan.enabled() || automatic_prefix))
        throw std::runtime_error("DENSE_PREFIX_RECORDED_WINDOWS_UNSUPPORTED: replay needs explicit prefix window facts");
    swap_pressure = trace.policy.pressure_policy == "tilesim.priority_swap.v1";
    automatic_pressure =
        swap_pressure || trace.policy.pressure_policy == "tilesim.priority_recompute.v1";
    if (swap_pressure) {
        checked(Runtime::EngineSemanticProfileRegistry::validate_requested_features(
            loaded.profile, {"preemption_swap"}));
        if (tp != 1 || trace.policy.swap_endpoint.empty() ||
            trace.policy.swap_endpoint == participants.front() ||
            trace.policy.swap_capacity_bytes < 16384 ||
            trace.policy.swap_capacity_bytes > 9007199254740991ULL ||
            std::none_of(input.topology.devices.begin(), input.topology.devices.end(),
                         [&](const auto &d) { return d.device_id == trace.policy.swap_endpoint; }))
            throw std::runtime_error("RUNTIME_SWAP_PLACEMENT_INVALID");
    } else if (!trace.policy.swap_endpoint.empty() || trace.policy.swap_capacity_bytes)
        throw std::runtime_error("RUNTIME_SWAP_POLICY_REQUIRED");
    if (incremental && (!token_budget || prefix_cache || p.attention_window_tokens ||
                        p.parallel_plan.enabled() || p.moe_des.enabled || !trace.policy.kv_page_size_tokens))
        throw std::runtime_error("INCREMENTAL_KV_REQUIRES_DYNAMIC_DENSE_BUDGET");
    if (automatic_pressure &&
        (pd || prefix_cache || p.moe_des.enabled || trace.runtime_replay.enabled() ||
         !trace.runtime_interruptions.empty() || !input.execution_partition_program.empty()))
        throw std::runtime_error("RUNTIME_PRESSURE_COMBINATION_UNSUPPORTED");
    validate_runtime_interruptions(trace.runtime_interruptions);
    // Failover is atomic only at a joint output boundary. No other ready or
    // in-flight call may retain the failed placement.
    failover = nullptr;
    if (!trace.runtime_interruptions.empty() && trace.runtime_interruptions.front().rank_failover) {
        failover = &*trace.runtime_interruptions.front().rank_failover;
        if (tp < 2 || !p.explicit_rank_execution ||
            pd || prefix_cache || p.parallel_plan.enabled() || p.moe_des.enabled ||
            !p.device_placements.empty() || !p.device_performance_profile_json.empty() ||
            !p.tilelang_kernels.empty() || !p.device_command_program_json.empty() ||
            !input.execution_partition_program.empty() || trace.runtime_replay.enabled() ||
            input.range.to_subsystem != SubsystemId::S6)
            throw std::runtime_error("RANK_FAILOVER_SCOPE_UNSUPPORTED");
        const auto checkpoint = trace.runtime_interruptions.front().after_output_tokens;
        if (trace.requests.size() > trace.policy.max_batch_size ||
            trace.requests.size() > trace.policy.max_active_requests ||
            std::any_of(trace.requests.begin(), trace.requests.end(), [&](const auto &r) {
                return r.decode_tokens <= checkpoint || r.prompt_tokens + checkpoint - 1 > 1048576;
            }))
            throw std::runtime_error("RANK_FAILOVER_JOINT_BOUNDARY_REQUIRED");
        const auto &f = *failover;
        const auto active = [&](const std::string &id) {
            return std::find(participants.begin(), participants.end(), id) != participants.end();
        };
        if (!active(f.failed_device) || active(f.standby_device))
            throw std::runtime_error("RANK_FAILOVER_PLACEMENT_INVALID");
        const auto gpu = [&](const std::string &id) {
            const auto device = std::find_if(input.topology.devices.begin(), input.topology.devices.end(),
                [&](const auto &d) { return d.device_id == id; });
            if (device == input.topology.devices.end() || device->device_type != "GPU" ||
                device->gpu_model.empty())
                throw std::runtime_error("RANK_FAILOVER_GPU_REQUIRED");
            return device->gpu_model;
        };
        const auto model = gpu(f.standby_device);
        for (const auto &id : participants)
            if (gpu(id) != model)
                throw std::runtime_error("RANK_FAILOVER_GPU_MISMATCH");
    }
    if (!trace.runtime_interruptions.empty() && (pd || prefix_cache))
        throw std::runtime_error("RUNTIME_INTERRUPTION_PD_PREFIX_COMBINATION_UNSUPPORTED");
    for (const auto &item : trace.runtime_interruptions) {
        const auto found = sources.find(item.request_id);
        if (found == sources.end() || item.after_output_tokens >= found->second.decode_tokens ||
            found->second.prompt_tokens + item.after_output_tokens - 1 > 1048576)
            throw std::runtime_error("RUNTIME_INTERRUPTION_SCOPE_INVALID");
    }
    validate_runtime_replay(trace.runtime_replay);
    if (trace.runtime_replay.enabled()) {
        std::map<std::string, uint64_t> prefilled, generated;
        for(const auto& [id,source]:sources)prefilled[id]=source.prefix_reuse_tokens;
        for (const auto &call : trace.runtime_replay.calls) {
            if (call.request_ids.size() > trace.policy.max_batch_size ||
                call.request_ids.size() > trace.policy.max_active_requests)
                throw std::runtime_error("RUNTIME_REPLAY_BATCH_LIMIT");
            for (const auto &id : call.request_ids) {
                const auto found = sources.find(id);
                if (found == sources.end())
                    throw std::runtime_error("RUNTIME_REPLAY_UNKNOWN_REQUEST");
                const auto &r = found->second;
                if (generated[id] == r.decode_tokens)
                    throw std::runtime_error("RUNTIME_REPLAY_AFTER_COMPLETION");
                const auto begin = call.token_begin.at(id), end = call.token_end.at(id);
                if (call.prefill) {
                    if (begin != prefilled[id] || end > r.prompt_tokens || generated[id])
                        throw std::runtime_error("RUNTIME_REPLAY_TOKEN_WINDOW");
                    if ((begin != r.prefix_reuse_tokens || end < r.prompt_tokens) &&
                        std::find(trace.requested_features.begin(), trace.requested_features.end(),
                                  "chunked_prefill") == trace.requested_features.end())
                        throw std::runtime_error("RUNTIME_REPLAY_CHUNKED_PREFILL_REQUIRED");
                    prefilled[id] = end;
                    if (end == r.prompt_tokens)
                        generated[id] = 1;
                } else {
                    if (prefilled[id] != r.prompt_tokens || begin != generated[id] ||
                        end > r.decode_tokens)
                        throw std::runtime_error("RUNTIME_REPLAY_TOKEN_WINDOW");
                    generated[id] = end;
                }
            }
        }
        for (const auto &[id, r] : sources)
            if (prefilled[id] != r.prompt_tokens || generated[id] != r.decode_tokens)
                throw std::runtime_error("RUNTIME_REPLAY_INCOMPLETE_REQUEST");
    }
}

void Plan::prepare_trace_programs() {
    if (!input.iteration_event_program.empty()) {
        trace_iteration = parse_trace_iteration_events(input.iteration_event_program);
        const auto &evidence = trace_iteration->evidence;
        if (evidence.source_mode != to_string(input.trace_provenance.source_mode) ||
            evidence.source_id != input.trace_provenance.source_id ||
            evidence.calibration_level !=
                to_string(input.trace_provenance.calibration_level) ||
            evidence.allowed_claim_scope !=
                to_string(input.trace_provenance.allowed_claim_scope))
            throw std::runtime_error("TRACE_ITERATION_PROVENANCE_CONFLICT");
        if (runtime_replay_json(trace_iteration->replay) !=
            runtime_replay_json(trace.runtime_replay))
            throw std::runtime_error("TRACE_ITERATION_REPLAY_CONFLICT");
    }
    if (!input.execution_partition_program.empty()) {
        if (p.explicit_rank_execution && !p.parallel_plan.enabled())
            throw std::runtime_error("EXPLICIT_RANKS_WITH_IMPORTED_PARTITIONS_UNSUPPORTED");
        partition_program = parse_execution_partition_program(input.execution_partition_program);
        validate_partition_program(*partition_program, trace, input.topology);
        if (partition_program->network_proxy_progress && (joint_checkpoint || partial_boundary))
            throw std::runtime_error("DENSE_NETWORK_PROXY_PROGRESS_REQUIRES_COMPLETE_RUN");
        if(p.parallel_plan.enabled()) {
            std::map<std::string,uint64_t> scratch;
            for(const auto& [id,pool]:partition_program->buffers) {
                (void)id;const auto owner=std::find(participants.begin(),participants.end(),pool.placement);
                if(owner==participants.end())throw std::runtime_error("PARALLEL_BUFFER_TEMPLATE_PLACEMENT_REQUIRED");
                const auto rank=std::distance(participants.begin(),owner);
                for(const auto& replica:p.parallel_plan.replicas)for(const auto& stage:replica.stages) {
                    auto& amount=scratch[stage.tp_devices.at(rank)];
                    if(pool.capacity_bytes>UINT64_MAX-amount)throw std::runtime_error("PARALLEL_BUFFER_CAPACITY_OVERFLOW");
                    amount+=pool.capacity_bytes;
                    if(parallel_pd) {
                        auto& decode=scratch[stage.decode_tp_devices.at(rank)];
                        if(pool.capacity_bytes>UINT64_MAX-decode)throw std::runtime_error("PARALLEL_BUFFER_CAPACITY_OVERFLOW");
                        decode+=pool.capacity_bytes;
                    }
                }
            }
            validate_parallel_memory(p,input.topology,scratch);
        }
    }
    if (!input.kv_event_program.empty() || !input.network_event_program.empty()) {
        if (!partition_program)
            throw std::runtime_error("TRACE_RESOURCE_EVENTS_REQUIRE_EXECUTION_PARTITIONS");
        if (!input.kv_event_program.empty())
            trace_kv = parse_trace_kv_events(input.kv_event_program);
        if (!input.network_event_program.empty())
            trace_network = parse_trace_network_events(input.network_event_program);
        validate_trace_resource_events(*partition_program,
                                       trace_kv ? &*trace_kv : nullptr,
                                       trace_network ? &*trace_network : nullptr);
    }
    if (!p.device_placements.empty()) {
        if ((!partition_program && tp > 1 && !p.explicit_rank_execution) ||
            (prefix_cache && !p.parallel_plan.enabled() && (tp != 1 || pd || p.moe_des.enabled)))
            throw std::runtime_error(
                "DEVICE_PLACEMENT_UNSUPPORTED: generated multi-rank "
                "aggregation or distributed prefix copy lacks per-device execution");
        for (const auto &[id, profile] : p.device_placements) {
            (void)profile;
            if (std::none_of(input.topology.devices.begin(), input.topology.devices.end(),
                             [endpoint = id](const auto &d) { return d.device_id == endpoint; }))
                throw std::runtime_error("DEVICE_PLACEMENT_UNKNOWN_ENDPOINT");
        }
        if (!p.moe_des.enabled && !p.parallel_plan.enabled()) {
            const long double h = p.hidden_size, f = p.intermediate_size;
            const long double weights =
                ((static_cast<long double>(p.attention_weight_elements(tp)) + 3 * h * f) * p.layers +
                 2 * h * p.vocab_size) *
                p.element_bytes / tp;
            std::set<std::string> endpoints(participants.begin(), participants.end());
            if (pd) {
                if (multirank_pd)
                    endpoints.insert(p.pd_decode_devices.begin(), p.pd_decode_devices.end());
                else endpoints.insert(p.pd_decode_device);
            }
            const long double scratch =
                (p.attention_des.enabled ? p.attention_des.buffer_capacity_bytes : 0) +
                (p.decode_dispatch.enabled() ? p.decode_dispatch.buffer_capacity_bytes : 0);
            const long double gemm =
                p.gemm_des.enabled ? static_cast<long double>(p.gemm_des.output_buffer_bytes) +
                                         p.gemm_des.input_buffer_bytes
                                   : 0;
            const auto source_buffers=tilelang_buffer_capacities(
                p,p.explicit_rank_execution?participants.size():1,participants);
            for (const auto &id : endpoints) {
                long double source_scratch=0;
                const auto rank=std::find(participants.begin(),participants.end(),id);
                const auto prefix="rank"+std::to_string(std::distance(participants.begin(),rank))+"/";
                for(const auto &[pool,capacity]:source_buffers)
                    if(!p.explicit_rank_execution || pool.rfind(prefix,0)==0)source_scratch+=capacity;
                if (weights + (multirank_pd ? p.device_placements.at(id).kv_capacity_bytes
                                             : p.kv_capacity_bytes_per_rank) + scratch + gemm + source_scratch >
                    placement_memory_bytes(p, id))
                    throw std::runtime_error("DEVICE_PLACEMENT_MEMORY_EXCEEDED");
            }
        }
    }
}

} // namespace TileSim::Core::DenseRuntime
