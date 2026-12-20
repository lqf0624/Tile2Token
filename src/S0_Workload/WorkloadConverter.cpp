#include "S0_Workload/WorkloadConverter.h"

#include "S0_Workload/WorkloadLoader.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <stdexcept>

namespace TileSim {
namespace Workload {

namespace {

uint64_t derive_kv_tokens(const RequestRecord& request, const RuntimeConfig& runtime_config,
                          const bool reserve_decode_growth) {
    const double scaled_prompt_tokens =
        std::ceil(static_cast<double>(request.prompt_tokens) * runtime_config.kv_tokens_per_prompt_token);
    const uint64_t derived_from_prompt = static_cast<uint64_t>(scaled_prompt_tokens);
    uint64_t prompt_reservation =
        std::max(runtime_config.min_kv_tokens_per_request, derived_from_prompt);
    if (reserve_decode_growth) {
        prompt_reservation = std::max(prompt_reservation, request.prompt_tokens);
    }
    const uint64_t decode_reservation = reserve_decode_growth ? request.decode_tokens : 0;
    if (prompt_reservation > std::numeric_limits<uint64_t>::max() - decode_reservation) {
        throw std::runtime_error("request logical KV reservation overflows uint64_t");
    }
    return prompt_reservation + decode_reservation;
}

} // namespace

TileSim::Core::S1RuntimeTrace WorkloadToRuntimeTraceConverter::convert(const WorkloadTrace& trace) const {
    WorkloadLoader::validate_trace(trace);

    TileSim::Core::S1RuntimeTrace s1_trace;
    s1_trace.trace_name = trace.trace_name.empty() ? "s0_workload::s1_runtime" : trace.trace_name + "::s1_runtime";
    s1_trace.trace_provenance = trace.trace_provenance;
    s1_trace.engine_type = trace.engine_type;
    s1_trace.engine_semantic_version = trace.engine_semantic_version;
    s1_trace.requested_features = trace.requested_features;
    s1_trace.dense_execution = trace.dense_execution;
    s1_trace.runtime_interruptions = trace.runtime_interruptions;
    s1_trace.runtime_replay = trace.runtime_replay;
    s1_trace.trace_provenance.trace_kind = "s1_runtime";
    if (s1_trace.trace_provenance.generation_path.empty()) {
        s1_trace.trace_provenance.generation_path = "s0_to_s1_converter";
    } else {
        s1_trace.trace_provenance.generation_path += "->s0_to_s1_converter";
    }
    s1_trace.policy.kv_capacity_tokens = trace.runtime_config.kv_capacity_tokens;
    s1_trace.policy.initial_kv_tokens = trace.runtime_config.initial_kv_tokens;
    s1_trace.policy.max_active_requests = trace.runtime_config.max_active_requests;
    s1_trace.policy.max_batch_size = trace.runtime_config.max_batch_size;
    s1_trace.policy.batch_scheduler = trace.runtime_config.batch_scheduler;
    s1_trace.policy.runtime_service_profile_id =
        trace.runtime_config.runtime_service_profile_id;
    s1_trace.policy.runtime_prefill_service_ps =
        trace.runtime_config.runtime_prefill_service_ps;
    s1_trace.policy.runtime_decode_service_ps =
        trace.runtime_config.runtime_decode_service_ps;
    s1_trace.policy.runtime_prefill_dispatch_ps = trace.runtime_config.runtime_prefill_dispatch_ps;
    s1_trace.policy.runtime_decode_dispatch_ps = trace.runtime_config.runtime_decode_dispatch_ps;
    s1_trace.policy.request_boundary_cost = trace.runtime_config.request_boundary_cost;
    s1_trace.policy.pd_handoff_delay_ps = trace.runtime_config.pd_handoff_delay_ps;
    s1_trace.policy.pd_handoff_queue_service_ps = trace.runtime_config.pd_handoff_queue_service_ps;
    s1_trace.policy.kv_page_size_tokens = trace.runtime_config.kv_page_size_tokens;
    s1_trace.policy.kv_fragmentation_overhead = trace.runtime_config.kv_fragmentation_overhead;
    s1_trace.policy.kv_admission_watermark = trace.runtime_config.kv_admission_watermark;
    s1_trace.policy.pressure_policy = trace.runtime_config.pressure_policy;
    s1_trace.policy.swap_endpoint = trace.runtime_config.swap_endpoint;
    s1_trace.policy.swap_capacity_bytes = trace.runtime_config.swap_capacity_bytes;
    s1_trace.policy.long_context_threshold_tokens = trace.runtime_config.long_context_threshold_tokens;
    s1_trace.policy.decode_penalty_per_threshold = trace.runtime_config.decode_penalty_per_threshold;
    s1_trace.policy.chunked_prefill_tokens = trace.runtime_config.chunked_prefill_tokens;
    s1_trace.policy.max_batch_tokens = trace.runtime_config.max_batch_tokens;
    s1_trace.policy.prefill_decode_separation =
        trace.runtime_config.prefill_decode_separation;

    for (const auto& request : trace.requests) {
        TileSim::Core::S1RuntimeRequest s1_request;
        s1_request.request_id = request.request_id;
        s1_request.model_id = request.model_id;
        s1_request.arrival_time_ps = request.arrival_time_ps;
        s1_request.phase = trace.engine_type == "legacy_generic"
                               ? (request.decode_tokens > 0 ? "decode" : "prefill")
                               : "request";
        s1_request.prompt_tokens = request.prompt_tokens;
        s1_request.decode_tokens = request.decode_tokens;
        s1_request.kv_tokens = derive_kv_tokens(
            request, trace.runtime_config, trace.engine_type != "legacy_generic");
        s1_request.priority_class = request.priority_class;
        s1_request.disaggregation_group_id = request.disaggregation_group_id;
        s1_request.kv_handoff_id = request.kv_handoff_id;
        s1_request.business_group_id = request.business_group_id;
        s1_request.burst_id = request.burst_id;
        s1_request.tp_degree = trace.runtime_config.default_tp_degree;
        s1_request.participants = trace.runtime_config.default_participants;
        s1_request.collective_type =
            s1_request.phase == "decode"
                ? trace.runtime_config.decode_collective_type
                : trace.runtime_config.prefill_collective_type;
        s1_request.message_size_bytes =
            s1_request.phase == "decode"
                ? trace.runtime_config.decode_message_size_bytes
                : trace.runtime_config.prefill_message_size_bytes;
        s1_request.prefix_reuse_tokens = request.prefix_reuse_tokens;
        s1_request.prefix_source_request_id = request.prefix_source_request_id;
        s1_request.automatic_prefix_cache = request.automatic_prefix_cache;
        s1_request.prompt_token_ids = request.prompt_token_ids;
        s1_request.moe_routing_mode = request.moe_routing_mode;
        s1_request.observed_expert_assignments = request.observed_expert_assignments;
        s1_request.prefill_collective_type = trace.runtime_config.prefill_collective_type;
        s1_request.decode_collective_type = trace.runtime_config.decode_collective_type;
        s1_request.prefill_message_size_bytes =
            trace.runtime_config.prefill_message_size_bytes;
        s1_request.decode_message_size_bytes = trace.runtime_config.decode_message_size_bytes;
        s1_trace.requests.push_back(s1_request);
    }

    return s1_trace;
}

} // namespace Workload
} // namespace TileSim
