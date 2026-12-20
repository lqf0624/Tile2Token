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

void Plan::prepare_profiles(const S4::DeviceResourceProfile &host_device) {
    if (host_device.profile_selection == "exact" || host_device.profile_selection == "interpolated")
        throw std::runtime_error("DENSE_SCOPED_DEVICE_PROFILE_REQUIRED: provide operator/shape/environment bindings in dense_execution");
    if (!p.device_performance_profile_json.empty()) {
        measured_profile = parse_device_performance_profile(JsonParser(p.device_performance_profile_json).parse().as_object());
        profile_environment = parse_device_profile_condition(JsonParser(p.device_profile_environment_json).parse().as_object());
        if (!profile_environment.execution_signature.empty())
            throw std::runtime_error("DENSE_DEVICE_PROFILE_SIGNATURE_MUST_BE_DERIVED");
        if (profile_environment.model_id != p.model_id || profile_environment.model_version != p.model_revision ||
            (profile_environment.engine_version != trace.engine_semantic_version &&
             // This explicit scheduling intervention keeps the same per-call
             // vLLM 0.6 kernels. Never rewrite the measured asset identity.
             !(fair_prefill && profile_environment.engine_version == "vllm.0.6.semantic.v1")))
            throw std::runtime_error("DENSE_DEVICE_PROFILE_MODEL_MISMATCH");
    }
    if (measured_profile) {
        const auto& dtype = profile_environment.dtype;
        const uint64_t width = dtype == "bf16" || dtype == "fp16" ? 2 : dtype == "fp32" ? 4 : dtype == "fp8" || dtype == "int8" ? 1 : 0;
        if (width == 0 || width != p.element_bytes) throw std::runtime_error("DENSE_DEVICE_PROFILE_DTYPE_MISMATCH");
    }
    if (measured_profile) {
        prepared_device_profile.emplace(*measured_profile);
        for (const auto &point : measured_profile->points)
            measured_operator_families.insert(point.condition.operator_family);
    }
    representative_profile = p.device_profile_scope_policy == "homogeneous_matching_only";
    allow_uncovered_profile = p.device_profile_scope_policy != "strict";
    if (representative_profile) {
        const bool generated_plan = p.parallel_plan.enabled() && !partition_program;
        if (!measured_profile || (!partition_program && !generated_plan) || !p.device_placements.empty())
            throw std::runtime_error("DENSE_REPRESENTATIVE_PROFILE_REQUIRES_HOMOGENEOUS_PARTITIONS");
        const auto check_endpoint = [&](const std::string &id) {
            const auto endpoint = std::find_if(input.topology.devices.begin(), input.topology.devices.end(),
                [&](const auto &device) { return device.device_id == id; });
            if (endpoint == input.topology.devices.end() || endpoint->gpu_model.empty() ||
                endpoint->gpu_model != profile_environment.gpu_model)
                throw std::runtime_error("DENSE_DEVICE_PROFILE_GPU_MISMATCH");
        };
        if (generated_plan) {
            // The measured rank identifies the cost asset, not a target endpoint.
            // Check all planned owners, even those not reached by this workload.
            for (const auto &replica : p.parallel_plan.replicas) {
                for (const auto &stage : replica.stages) {
                    for (const auto &id : stage.tp_devices)
                        check_endpoint(id);
                    for (const auto &id : stage.decode_tp_devices)
                        check_endpoint(id);
                    for (const auto &group : stage.expert_tp_groups)
                        for (const auto &id : group)
                            check_endpoint(id);
                }
            }
        } else {
            check_endpoint(profile_environment.device_id);
        }
    }
}

void Plan::select_scoped_device_profile(S4::DeviceResourceTask &task, const Runtime::ModelExecutionCall &call) {
    if (!measured_profile) return;
    auto condition = profile_environment;
    if (task.matrix_peak_tflops != 0.0 || task.kernel_family == "attention_splitkv_partial" ||
        task.kernel_family == "attention_splitkv_combine")
        condition.dtype = task.kernel_variant_dtype;
    const auto separator = task.operation_kind.rfind("::");
    const auto operation = separator == std::string::npos ? task.operation_kind : task.operation_kind.substr(separator + 2);
    // Only complete, derived fused workload signatures can enter DV-1.
    // Legacy BM/histogram keys and non-grouped fused operations stay uncalibrated.
    if (p.moe_des.execution_strategy == "vllm06_fused_tp1_v1" &&
        operation.find("moe_") == 0 &&
        task.kernel_key.find("/scope-") == std::string::npos) {
        if (!allow_uncovered_profile)
            throw std::runtime_error("FUSED_MOE_DV1_VARIANT_SCOPE_UNSUPPORTED");
        task.performance_profile_fallback_reason = "fused_histogram_variant_not_in_DV1_contract";
        return;
    }
    const bool operation_covered = measured_operator_families.count(operation) != 0;
    condition.operator_family = operation_covered ? operation : task.kernel_family;
    if (allow_uncovered_profile && !operation_covered &&
        !measured_operator_families.count(condition.operator_family)) {
        task.performance_profile_fallback_reason = "uncovered_operator_or_stage:" + measured_profile->profile_id;
        return;
    }
    condition.stage = call.phase == Runtime::ModelCallPhase::Mixed ? "mixed" :
        (call.phase == Runtime::ModelCallPhase::Prefill ? "prefill" : "decode");
    condition.m = task.matrix_m; condition.n = task.matrix_n; condition.k = task.matrix_k;
    condition.batch = call.request_ids.size(); condition.concurrency = call.request_ids.size();
    // Sequence length means the maximum active context in this call.
    // M remains the aggregate query/token count; mixed contexts need
    // profile evidence for their declared regime, not a zero wildcard.
    condition.sequence_length = 0;
    const bool attention =
        task.kernel_family == "attention_prefill" ||
        task.kernel_family == "attention_decode" ||
        task.kernel_family == "attention_mixed" ||
        (p.attention_window_tokens &&
         task.kernel_key.find("::attention_blocked_causal_v1::") != std::string::npos);
    std::vector<std::array<uint64_t, 3>> attention_windows;
    for (const auto &id : call.request_ids) {
        if ((operation == "mla_prefill_attention" && !call.is_prefill(id)) ||
            (operation == "mla_decode_attention" && !call.is_decode(id)))
            continue;
        const auto begin = call.token_begin.at(id);
        if (sources.at(id).prompt_tokens > std::numeric_limits<uint64_t>::max() - begin)
            throw std::runtime_error("DENSE_DEVICE_PROFILE_CONTEXT_OVERFLOW");
        const uint64_t context = call.is_prefill(id)
                                     ? call.token_end.at(id)
                                     : sources.at(id).prompt_tokens + begin;
        const auto end = call.token_end.at(id);
        if (end <= begin ||
            (call.is_decode(id) && context < end - begin))
            throw std::runtime_error("DENSE_DEVICE_PROFILE_QUERY_WINDOW_INVALID");
        const auto query_begin = call.is_prefill(id)
                                     ? begin
                                     : context - (end - begin);
        const auto key_begin =
            attention ? attention_window_begin(query_begin, p.attention_window_tokens)
                      : 0;
        const auto active_context = context - key_begin;
        condition.sequence_length = std::max(condition.sequence_length, active_context);
        if (attention)
            attention_windows.push_back(
                {query_begin - key_begin, active_context, active_context});
    }
    if (p.moe_des.execution_strategy == "vllm06_fused_tp1_v1" &&
        task.kernel_family == "moe_grouped_matmul") {
        const auto marker = task.kernel_key.rfind("/scope-");
        if (marker == std::string::npos || task.kernel_key.size()-marker != 71)
            throw std::runtime_error("FUSED_MOE_EXECUTION_SIGNATURE_MISSING");
        condition.execution_signature = "tilesim.fused_moe_workload.v1|" + task.kernel_key.substr(marker+7);
        if (task.kernel_variant_dtype.empty())
            throw std::runtime_error("FUSED_MOE_CURRENT_VARIANT_DTYPE_MISSING");
        if (task.kernel_variant_dtype != condition.dtype) {
            if (allow_uncovered_profile) {
                task.performance_profile_fallback_reason = "fused_kernel_dtype_outside_profile_scope:" + measured_profile->profile_id;
                return;
            }
            throw std::runtime_error("FUSED_MOE_PROFILE_DTYPE_MISMATCH");
        }
    }
    if (attention)
        condition.execution_signature =
            attention_profile_execution_signature(task.kernel_key, attention_windows);
    condition.hidden_size = p.hidden_size;
    condition.heads = p.attention_heads;
    condition.tp = task.tensor_parallel_degree ? task.tensor_parallel_degree : tp;
    condition.ep = task.expert_parallel_degree ? task.expert_parallel_degree : 1;
    const auto &placement = task.placement_id.empty() ? participants.front() : task.placement_id;
    const auto endpoint = std::find_if(input.topology.devices.begin(), input.topology.devices.end(),
        [&](const auto& d) { return d.device_id == placement; });
    if (endpoint == input.topology.devices.end() || endpoint->gpu_model.empty() || endpoint->gpu_model != condition.gpu_model)
        throw std::runtime_error("DENSE_DEVICE_PROFILE_GPU_MISMATCH");
    condition.device_id = representative_profile ? profile_environment.device_id : placement;
    if (selection_call_id != call.call_id) {
        per_call_selections.clear();
        selection_call_id = call.call_id;
    }
    const SelectionKey key{condition.device_id, condition.operator_family, condition.dtype,
        condition.execution_signature, condition.m, condition.n, condition.k,
        condition.sequence_length, condition.tp, condition.ep};
    auto point = per_call_selections.find(key);
    if (point == per_call_selections.end())
        point = per_call_selections.emplace(key, std::make_shared<DeviceProfileSelection>(
            prepared_device_profile->select(condition))).first;
    const auto &selected = *point->second;
    if (!selected.result.succeeded()) {
        if (allow_uncovered_profile && selected.reason == "operator_or_stage_mismatch_fail_closed") {
            task.performance_profile_fallback_reason = "uncovered_operator_or_stage:" + measured_profile->profile_id;
            return;
        }
        throw std::runtime_error("DENSE_DEVICE_PROFILE_SELECTION_FAILED: " + selected.reason);
    }
    if (selected.kind == ProfileSelectionKind::PortableFallback) {
        if (!allow_uncovered_profile)
            throw std::runtime_error("DENSE_DEVICE_PROFILE_OUTSIDE_SCOPE: " + selected.reason);
        task.performance_profile_fallback_reason = selected.reason + ":" + measured_profile->profile_id;
    }
    if (selected.kind != ProfileSelectionKind::PortableFallback && task.kind == S4::DeviceTaskKind::Copy) {
        if (!allow_uncovered_profile)
            throw std::runtime_error("DENSE_DEVICE_PROFILE_COPY_POINT_UNSUPPORTED");
        task.performance_profile_fallback_reason = "copy_service_not_in_DV1_contract:" + measured_profile->profile_id;
        return;
    }
    if (selected.kind != ProfileSelectionKind::PortableFallback)
        task.performance_selection = point->second;
}

void Plan::prepare_pools() {
    device.profile_id = p.device_profile_id;
    device.peak_tflops = p.peak_tflops;
    device.memory_bandwidth_gbps = p.memory_bandwidth_GBps;
    device.launch_overhead_ps = p.launch_overhead_ps;
    device.kernel_efficiency = p.kernel_efficiency;
    device.kernel_hardware = p.kernel_execution.hardware;
    if (p.parallel_plan.kv_page_tokens &&
        p.parallel_plan.kv_page_tokens != trace.policy.kv_page_size_tokens)
        throw std::runtime_error("PARALLEL_KV_PAGE_MUST_MATCH_ENGINE_BLOCK_TOKENS");
    kv_page_bytes_per_rank = p.parallel_plan.enabled()
        ? parallel_kv_page_bytes(p, p.parallel_plan.replicas.front().stages.front())
        : uint64_t{16} * 1024;
    if (tp > std::numeric_limits<uint64_t>::max() / kv_page_bytes_per_rank)
        throw std::runtime_error("DENSE_KV_PAGE_SIZE_OVERFLOW");
    aggregate_kv_page_bytes = kv_page_bytes_per_rank * tp;
    if (p.kv_capacity_bytes_per_rank > std::numeric_limits<uint64_t>::max() / tp)
        throw std::runtime_error("DENSE_KV_CAPACITY_OVERFLOW");
    kv.capacity_bytes = p.kv_capacity_bytes_per_rank * tp;
    // A page represents aligned per-rank allocations in the homogeneous TP group.
    kv.page_size_bytes = aggregate_kv_page_bytes;
    kv.enable_eviction = prefix_cache;
    admission_capacity = kv.capacity_bytes;
    if (p.parallel_plan.enabled()) {
        kv.schema_version = Memory::kKvCacheStateSchemaVersionV2;
        kv.page_size_bytes = kv_page_bytes_per_rank;
        kv.pool_capacity_bytes = parallel_pool_capacities(p);
        for(const auto& replica:p.parallel_plan.replicas) for(const auto& stage:replica.stages)
            for(size_t rank=0;rank<stage.tp_devices.size();++rank) for(bool decode:{false,true}) {
                if(decode && !parallel_pd)continue;
                const auto ref=parallel_kv_placement(p,replica,stage,rank,decode);
                Memory::KVPoolBinding binding;
                binding.rank_id=ref.rank_id;binding.device_id=ref.device_id;
                binding.device_profile_id=ref.device_profile_id;
                binding.device_profile_schema_version="tilesim.device-performance.profile.v1";
                binding.calibration_asset_id=p.model_revision+"::declared-stage-kv";
                binding.claim_scope="awaiting_calibration";binding.lineage_id=p.model_revision;
                binding.source_mode="synthetic_trace";binding.generation_method="declared_stage_capacity";
                binding.calibration_level="uncalibrated";binding.inferred_fields={"capacity_bytes"};
                binding.capacity_bytes=p.kv_capacity_bytes_per_rank;
                kv.pool_bindings.emplace(ref.pool_id,std::move(binding));
            }
        kv.capacity_bytes = 0;
        for (const auto& [_,bytes] : kv.pool_capacity_bytes) {
            if (bytes > UINT64_MAX-kv.capacity_bytes) throw std::runtime_error("PARALLEL_CAPACITY_OVERFLOW");
            kv.capacity_bytes += bytes;
        }
    }
    if (multirank_pd) {
        kv.schema_version = Memory::kKvCacheStateSchemaVersionV2;
        kv.page_size_bytes = kv_page_bytes_per_rank;
        kv.capacity_bytes = 0;
        uint64_t smallest = std::numeric_limits<uint64_t>::max();
        const auto add_pool = [&](const std::string &id) {
            const auto it = p.device_placements.find(id);
            if (it == p.device_placements.end() || it->second.kv_capacity_bytes == 0 ||
                it->second.schema_version != "tilesim.device-performance.profile.v1" ||
                it->second.calibration_asset_id.empty() || it->second.claim_scope.empty() ||
                it->second.lineage_id.empty() || it->second.source_mode.empty() ||
                it->second.generation_method.empty() || it->second.calibration_level.empty() ||
                (it->second.inferred_fields.empty() && it->second.observed_fields.empty()))
                throw std::runtime_error("DENSE_PD_KV_PROFILE_REQUIRED");
            const auto &profile = it->second;
            if (profile.kv_capacity_bytes > std::numeric_limits<uint64_t>::max() - kv.capacity_bytes)
                throw std::runtime_error("DENSE_PD_KV_CAPACITY_OVERFLOW");
            kv.capacity_bytes += profile.kv_capacity_bytes;
            smallest = std::min(smallest, profile.kv_capacity_bytes);
            kv.pool_capacity_bytes.emplace(id, profile.kv_capacity_bytes);
            kv.pool_bindings.emplace(id, Memory::KVPoolBinding{
                id, id, profile.profile_id, profile.schema_version,
                profile.calibration_asset_id, profile.claim_scope,
                profile.lineage_id, profile.source_mode, profile.generation_method,
                profile.calibration_level, profile.observed_fields, profile.inferred_fields,
                profile.kv_capacity_bytes});
        };
        for (const auto &id : participants) add_pool(id);
        for (const auto &id : p.pd_decode_devices) add_pool(id);
        if (smallest > std::numeric_limits<uint64_t>::max() / tp)
            throw std::runtime_error("DENSE_PD_KV_CAPACITY_OVERFLOW");
        const uint64_t usable_pages_per_rank = smallest / kv_page_bytes_per_rank;
        if (usable_pages_per_rank == 0 ||
            usable_pages_per_rank > std::numeric_limits<uint64_t>::max() / tp)
            throw std::runtime_error("DENSE_PD_KV_CAPACITY_BELOW_PAGE");
        // Runtime admission is an aggregate reservation, while the KV state
        // machine charges one page independently in every rank-local pool.
        // Discard unusable tails before converting that budget to logical KV
        // tokens so page rounding cannot admit a request that the physical
        // pools cannot satisfy.
        admission_capacity = usable_pages_per_rank * kv_page_bytes_per_rank * tp;
    }
    if (pd && !multirank_pd && !parallel_pd) {
        kv.pool_capacity_bytes = {{p.pd_prefill_device, p.kv_capacity_bytes_per_rank},
                                  {p.pd_decode_device, p.kv_capacity_bytes_per_rank}};
        kv.capacity_bytes *=
            2; // Each physical endpoint includes its own in-flight destination copies.
    }
    if (swap_pressure) {
        if (trace.policy.swap_capacity_bytes >
            std::numeric_limits<uint64_t>::max() - kv.capacity_bytes)
            throw std::runtime_error("RUNTIME_SWAP_CAPACITY_OVERFLOW");
        kv.pool_capacity_bytes = {{participants.front(), admission_capacity},
                                  {trace.policy.swap_endpoint, trace.policy.swap_capacity_bytes}};
        kv.capacity_bytes += trace.policy.swap_capacity_bytes;
    }
    if (multirank_pd) {
        if (admission_capacity < aggregate_kv_page_bytes)
            throw std::runtime_error("DENSE_KV_CAPACITY_BELOW_PAGE");
        admission_capacity = (admission_capacity / aggregate_kv_page_bytes) *
                             aggregate_kv_page_bytes;
    }
    for (const auto &[id, profile] : p.device_placements) {
        auto actual = device;
        actual.profile_id = profile.profile_id;
        actual.peak_tflops = profile.peak_tflops;
        actual.memory_bandwidth_gbps = profile.memory_bandwidth_GBps;
        actual.copy_bandwidth_gbps = profile.copy_bandwidth_GBps;
        actual.launch_overhead_ps = profile.launch_overhead_ps;
        actual.kernel_efficiency = profile.kernel_efficiency;
        placement_profiles.emplace(id, std::move(actual));
    }
    if (partition_program) {
        for (const auto &[placement, lanes] : partition_program->device_compute_lanes) {
            auto profile = placement_profiles.try_emplace(placement, device).first;
            profile->second.compute_engines = lanes;
        }
    }
}

} // namespace TileSim::Core::DenseRuntime
