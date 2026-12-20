#include "Core/DenseModelExecution.h"
#include "Core/CanonicalTraceGeneration.h"
#include "Core/RuntimeBatchLowering.h"
#include "Core/S2ResourceLowering.h"
#include "Core/LayerAdapters.h"
#include "Core/TextSupport.h"

#include "S0_Workload/WorkloadConverter.h"
#include "S0_Workload/WorkloadLoader.h"

#include <fstream>
#include <sstream>
#include <stdexcept>

namespace TileSim {
namespace Core {

TraceProvenance derive_s1_generation_provenance(const TraceProvenance& s0_provenance,
                                                const std::string& source_id) {
    TraceProvenance provenance = s0_provenance;
    if (provenance.source_mode == TraceSourceMode::Unknown) {
        provenance.source_mode = TraceSourceMode::SyntheticTrace;
    }
    if (provenance.calibration_level == CalibrationLevel::Unknown) {
        provenance.calibration_level = CalibrationLevel::Uncalibrated;
    }
    if (provenance.allowed_claim_scope == AllowedClaimScope::Unknown) {
        provenance.allowed_claim_scope = AllowedClaimScope::Exploratory;
    }
    if (provenance.source_id.empty()) {
        provenance.source_id = source_id;
    }
    provenance.generation_path =
        provenance.generation_path.empty()
            ? "s0.synthetic_profile->s1_runtime"
            : provenance.generation_path + "->s1_runtime";
    if (provenance.capture_or_generation_time.empty()) {
        provenance.capture_or_generation_time = "deterministic_generation";
    }
    provenance.upstream_tooling =
        provenance.upstream_tooling.empty()
            ? "TileSim canonical trace generator"
            : provenance.upstream_tooling + "->TileSim canonical trace generator";
    provenance.trace_kind = "s1_runtime";
    provenance.notes.push_back("Derived runtime trace from workload contract; provenance source mode is preserved.");
    return provenance;
}

TraceProvenance derive_s2_generation_provenance(const TraceProvenance& s1_provenance) {
    TraceProvenance provenance = s1_provenance;
    provenance.generation_path =
        provenance.generation_path.empty()
            ? "s1_runtime->s2_execution"
            : provenance.generation_path + "->s2_execution";
    provenance.trace_kind = "s2_execution";
    provenance.notes.push_back("Derived execution abstraction trace through runtime lowering; provenance source mode is preserved.");
    return provenance;
}

TraceProvenance derive_s5_generation_provenance(const TraceProvenance& s2_provenance) {
    TraceProvenance provenance = s2_provenance;
    provenance.generation_path =
        provenance.generation_path.empty()
            ? "s2_execution->s5_collective"
            : provenance.generation_path + "->s5_collective";
    provenance.trace_kind = "s5_collective";
    provenance.notes.push_back("Derived collective semantics trace from execution abstraction; provenance source mode is preserved.");
    return provenance;
}

TraceProvenance derive_resource_generation_provenance(const TraceProvenance& s2_provenance,
                                                      const std::string& trace_kind,
                                                      const std::string& path_suffix,
                                                      const std::string& note) {
    TraceProvenance provenance = s2_provenance;
    provenance.generation_path =
        provenance.generation_path.empty()
            ? "s2_execution->" + path_suffix
            : provenance.generation_path + "->" + path_suffix;
    provenance.trace_kind = trace_kind;
    provenance.notes.push_back(note);
    return provenance;
}

GeneratedTraceArtifact generate_canonical_trace_from_synthetic_s0(const std::string& boundary,
                                                                  const std::string& trace_path) {
    Workload::WorkloadLoader workload_loader;
    const auto workload_artifact = workload_loader.load_with_provenance_from_file(trace_path);
    if (workload_artifact.provenance.source_mode != TraceSourceMode::SyntheticTrace ||
        workload_artifact.trace.input_mode != Workload::InputMode::Synthetic) {
        throw std::runtime_error("generate mode currently expects a synthetic S0 workload/profile input");
    }

    GeneratedTraceArtifact artifact;
    artifact.boundary = boundary;
    if (boundary == "S0") {
        artifact.trace_name = workload_artifact.trace.trace_name;
        artifact.provenance = workload_artifact.provenance;
        artifact.s0_trace = workload_artifact.trace;
        return artifact;
    }
    if (boundary == "S1") {
        Workload::WorkloadToRuntimeTraceConverter converter;
        artifact.s1_trace = converter.convert(workload_artifact.trace);
        artifact.provenance = derive_s1_generation_provenance(workload_artifact.provenance, trace_path);
        artifact.trace_name = artifact.s1_trace.trace_name;
        return artifact;
    }
    if (boundary == "S2") {
        Workload::WorkloadToRuntimeTraceConverter converter;
        RuntimeBatchLowering lowering;
        artifact.s1_trace = converter.convert(workload_artifact.trace);
        artifact.s1_trace.trace_provenance =
            derive_s1_generation_provenance(workload_artifact.provenance, trace_path);
        artifact.s2_trace = lowering.lower(artifact.s1_trace);
        artifact.provenance = derive_s2_generation_provenance(artifact.s1_trace.trace_provenance);
        artifact.s2_trace.trace_provenance = artifact.provenance;
        artifact.trace_name = artifact.s2_trace.trace_name;
        return artifact;
    }
    if (boundary == "S3") {
        Workload::WorkloadToRuntimeTraceConverter converter;
        RuntimeBatchLowering lowering;
        artifact.s1_trace = converter.convert(workload_artifact.trace);
        artifact.s1_trace.trace_provenance =
            derive_s1_generation_provenance(workload_artifact.provenance, trace_path);
        artifact.s2_trace = lowering.lower(artifact.s1_trace);
        artifact.s2_trace.trace_provenance =
            derive_s2_generation_provenance(artifact.s1_trace.trace_provenance);
        artifact.s3_trace = lower_s2_execution_to_s3_trace(artifact.s2_trace);
        artifact.provenance = derive_resource_generation_provenance(
            artifact.s2_trace.trace_provenance,
            "s3_memory",
            "s3_memory",
            "Derived memory and KV trace from execution abstraction; provenance source mode is preserved.");
        artifact.s3_trace.trace_provenance = artifact.provenance;
        artifact.trace_name = artifact.s3_trace.trace_name;
        return artifact;
    }
    if (boundary == "S4") {
        Workload::WorkloadToRuntimeTraceConverter converter;
        RuntimeBatchLowering lowering;
        artifact.s1_trace = converter.convert(workload_artifact.trace);
        artifact.s1_trace.trace_provenance =
            derive_s1_generation_provenance(workload_artifact.provenance, trace_path);
        artifact.s2_trace = lowering.lower(artifact.s1_trace);
        artifact.s2_trace.trace_provenance =
            derive_s2_generation_provenance(artifact.s1_trace.trace_provenance);
        artifact.s4_trace = lower_s2_execution_to_s4_trace(artifact.s2_trace);
        artifact.provenance = derive_resource_generation_provenance(
            artifact.s2_trace.trace_provenance,
            "s4_device",
            "s4_device",
            "Derived analytical device trace from execution abstraction; provenance source mode is preserved.");
        artifact.s4_trace.trace_provenance = artifact.provenance;
        artifact.trace_name = artifact.s4_trace.trace_name;
        return artifact;
    }
    if (boundary == "S5") {
        Workload::WorkloadToRuntimeTraceConverter converter;
        RuntimeBatchLowering lowering;
        artifact.s1_trace = converter.convert(workload_artifact.trace);
        artifact.s1_trace.trace_provenance =
            derive_s1_generation_provenance(workload_artifact.provenance, trace_path);
        artifact.s2_trace = lowering.lower(artifact.s1_trace);
        artifact.s2_trace.trace_provenance =
            derive_s2_generation_provenance(artifact.s1_trace.trace_provenance);
        artifact.s5_trace = lower_s2_execution_to_s5_trace(artifact.s2_trace);
        artifact.provenance = derive_s5_generation_provenance(artifact.s2_trace.trace_provenance);
        artifact.s5_trace.trace_provenance = artifact.provenance;
        artifact.trace_name = artifact.s5_trace.trace_name;
        return artifact;
    }

    throw std::runtime_error("generate mode currently supports boundary S0, S1, S2, S3, S4, or S5 only");
}

GeneratedTraceWriteResult write_generated_trace_artifact(const GeneratedTraceArtifact& artifact,
                                                         const std::string& output_path,
                                                         std::string* error_message) {
    const auto fail = [&](const std::string& message) {
        if (error_message != nullptr) {
            *error_message = message;
        }
        return GeneratedTraceWriteResult{};
    };

    bool write_ok = false;
    if (artifact.boundary == "S0") {
        write_ok = write_s0_workload_trace(output_path, artifact.s0_trace, artifact.provenance);
    } else if (artifact.boundary == "S1") {
        write_ok = write_s1_runtime_trace(output_path, artifact.s1_trace, artifact.provenance);
    } else if (artifact.boundary == "S2") {
        write_ok = write_s2_execution_trace(output_path, artifact.s2_trace, artifact.provenance);
    } else if (artifact.boundary == "S3") {
        write_ok = write_s3_memory_trace(output_path, artifact.s3_trace, artifact.provenance);
    } else if (artifact.boundary == "S4") {
        write_ok = write_s4_device_trace(output_path, artifact.s4_trace, artifact.provenance);
    } else if (artifact.boundary == "S5") {
        write_ok = write_s5_collective_trace(output_path, artifact.s5_trace, artifact.provenance);
    } else {
        return fail("unsupported generated trace boundary: " + artifact.boundary);
    }

    if (!write_ok) {
        return fail("failed to write generated trace to " + output_path);
    }

    GeneratedTraceWriteResult result;
    std::ostringstream out;
    out << "{"
        << "\"status\":\"success\","
        << "\"command\":\"generate\","
        << "\"boundary\":\"" << escape_json_string(artifact.boundary) << "\","
        << "\"trace_name\":\"" << escape_json_string(artifact.trace_name) << "\","
        << "\"source_mode\":\"" << escape_json_string(TileSim::Core::to_string(artifact.provenance.source_mode)) << "\""
        << "}";
    result.summary_json = out.str();
    return result;
}

bool write_s0_workload_trace(const std::string& path,
                             const Workload::WorkloadTrace& trace,
                             const TraceProvenance& provenance) {
    std::ofstream out(path, std::ios::trunc);
    if (!out.is_open()) {
        return false;
    }

    out << "{" << (!trace.runtime_interruptions.empty() ? "\"runtime_interruptions\":" + runtime_interruptions_json(trace.runtime_interruptions) + "," : "") << (trace.runtime_replay.enabled() ? "\"runtime_replay\":" + runtime_replay_json(trace.runtime_replay) + "," : "") << (trace.dense_execution.enabled() ? "\"dense_execution\":" + dense_execution_profile_json(trace.dense_execution) + "," : "")
        << "\"trace_name\":\"" << escape_json_string(trace.trace_name) << "\","
        << "\"mode\":\"" << escape_json_string(Workload::to_string(trace.input_mode)) << "\","
        << "\"engine_type\":\"" << escape_json_string(trace.engine_type) << "\","
        << "\"engine_semantic_version\":\""
        << escape_json_string(trace.engine_semantic_version) << "\","
        << "\"requested_features\":[";
    for (size_t i = 0; i < trace.requested_features.size(); ++i) {
        if (i > 0) {
            out << ",";
        }
        out << "\"" << escape_json_string(trace.requested_features[i]) << "\"";
    }
    out << "],"
        << "\"trace_provenance\":" << to_json(provenance) << ","
        << "\"runtime_config\":{"
        << "\"kv_capacity_tokens\":" << trace.runtime_config.kv_capacity_tokens << ","
        << "\"initial_kv_tokens\":" << trace.runtime_config.initial_kv_tokens << ","
        << "\"max_active_requests\":" << trace.runtime_config.max_active_requests << ","
        << "\"max_batch_size\":" << trace.runtime_config.max_batch_size << ","
        << "\"batch_scheduler\":\"" << escape_json_string(trace.runtime_config.batch_scheduler)
        << "\","
        << "\"runtime_service_profile_id\":\""
        << escape_json_string(trace.runtime_config.runtime_service_profile_id) << "\","
        << "\"runtime_prefill_service_ps\":"
        << trace.runtime_config.runtime_prefill_service_ps << ","
        << "\"runtime_decode_service_ps\":"
        << trace.runtime_config.runtime_decode_service_ps << ","
        << (trace.runtime_config.request_boundary_cost.enabled() ?
            "\"request_boundary_cost\":" + request_boundary_cost_json(trace.runtime_config.request_boundary_cost) + "," : "")
        << (trace.runtime_config.runtime_prefill_dispatch_ps || trace.runtime_config.runtime_decode_dispatch_ps ?
            "\"runtime_prefill_dispatch_ps\":" + std::to_string(trace.runtime_config.runtime_prefill_dispatch_ps) +
            ",\"runtime_decode_dispatch_ps\":" + std::to_string(trace.runtime_config.runtime_decode_dispatch_ps) + "," : "")
        << "\"pd_handoff_delay_ps\":" << trace.runtime_config.pd_handoff_delay_ps << ","
        << "\"pd_handoff_queue_service_ps\":" << trace.runtime_config.pd_handoff_queue_service_ps
        << ","
        << "\"kv_page_size_tokens\":" << trace.runtime_config.kv_page_size_tokens << ","
        << "\"kv_fragmentation_overhead\":" << trace.runtime_config.kv_fragmentation_overhead << ","
        << "\"kv_admission_watermark\":" << trace.runtime_config.kv_admission_watermark << ","
        << "\"swap_endpoint\":\"" << escape_json_string(trace.runtime_config.swap_endpoint) << "\","
        << "\"swap_capacity_bytes\":" << trace.runtime_config.swap_capacity_bytes << ","
        << "\"pressure_policy\":\"" << escape_json_string(trace.runtime_config.pressure_policy)
        << "\","
        << "\"long_context_threshold_tokens\":"
        << trace.runtime_config.long_context_threshold_tokens << ","
        << "\"decode_penalty_per_threshold\":" << trace.runtime_config.decode_penalty_per_threshold
        << ","
        << "\"default_tp_degree\":" << trace.runtime_config.default_tp_degree << ","
        << "\"default_participants\":[";
    for (size_t i = 0; i < trace.runtime_config.default_participants.size(); ++i) {
        if (i > 0) {
            out << ",";
        }
        out << "\"" << escape_json_string(trace.runtime_config.default_participants[i]) << "\"";
    }
    out << "],"
        << "\"prefill_collective_type\":\"" << escape_json_string(trace.runtime_config.prefill_collective_type) << "\","
        << "\"decode_collective_type\":\"" << escape_json_string(trace.runtime_config.decode_collective_type) << "\","
        << "\"prefill_message_size_bytes\":" << trace.runtime_config.prefill_message_size_bytes << ","
        << "\"decode_message_size_bytes\":" << trace.runtime_config.decode_message_size_bytes << ","
        << "\"kv_tokens_per_prompt_token\":" << trace.runtime_config.kv_tokens_per_prompt_token << ","
        << "\"min_kv_tokens_per_request\":" << trace.runtime_config.min_kv_tokens_per_request
        << ",\"chunked_prefill_tokens\":" << trace.runtime_config.chunked_prefill_tokens;
    if (trace.runtime_config.max_batch_tokens)
        out << ",\"max_batch_tokens\":" << trace.runtime_config.max_batch_tokens;
    out << ",\"prefill_decode_separation\":"
        << (trace.runtime_config.prefill_decode_separation ? "true" : "false")
        << "},"
        << "\"requests\":[";
    for (size_t i = 0; i < trace.requests.size(); ++i) {
        const auto& request = trace.requests[i];
        if (i > 0) {
            out << ",";
        }
        out << "{"
            << "\"request_id\":\"" << escape_json_string(request.request_id) << "\","
            << "\"model_id\":\"" << escape_json_string(request.model_id) << "\","
            << "\"arrival_time_ps\":" << request.arrival_time_ps << ","
            << "\"prompt_tokens\":" << request.prompt_tokens << ","
            << "\"decode_tokens\":" << request.decode_tokens << ","
            << "\"priority_class\":" << request.priority_class << ","
            << "\"burst_id\":\"" << escape_json_string(request.burst_id) << "\","
            << "\"disaggregation_group_id\":\""
            << escape_json_string(request.disaggregation_group_id) << "\","
            << "\"kv_handoff_id\":\"" << escape_json_string(request.kv_handoff_id)
            << "\","
            << "\"prefix_reuse_tokens\":" << request.prefix_reuse_tokens << ","
            << "\"prefix_source_request_id\":\""
            << escape_json_string(request.prefix_source_request_id) << "\","
            << "\"automatic_prefix_cache\":" << (request.automatic_prefix_cache ? "true" : "false")
            << ",\"prompt_token_ids\":[";
        for (size_t token = 0; token < request.prompt_token_ids.size(); ++token) {
            if (token)
                out << ',';
            out << request.prompt_token_ids[token];
        }
        out << "],"
            << "\"moe_routing_mode\":\"" << escape_json_string(request.moe_routing_mode)
            << "\",\"observed_expert_assignments\":[";
        for (size_t assignment_index = 0;
             assignment_index < request.observed_expert_assignments.size(); ++assignment_index) {
            if (assignment_index > 0) {
                out << ",";
            }
            out << request.observed_expert_assignments[assignment_index];
        }
        out << "]";
        if (!request.business_group_id.empty())
            out << ",\"business_group_id\":\"" << escape_json_string(request.business_group_id) << "\"";
        out << "}";
    }
    out << "]";
    if (!trace.source_name.empty()) {
        out << ",\"source_name\":\"" << escape_json_string(trace.source_name) << "\"";
    }
    if (!trace.generator_name.empty()) {
        out << ",\"generator_name\":\"" << escape_json_string(trace.generator_name) << "\"";
    }
    out << "}";
    return true;
}

bool write_s1_runtime_trace(const std::string& path,
                            const S1RuntimeTrace& trace,
                            const TraceProvenance& provenance) {
    std::ofstream out(path, std::ios::trunc);
    if (!out.is_open()) {
        return false;
    }

    out << "{" << (!trace.runtime_interruptions.empty() ? "\"runtime_interruptions\":" + runtime_interruptions_json(trace.runtime_interruptions) + "," : "") << (trace.runtime_replay.enabled() ? "\"runtime_replay\":" + runtime_replay_json(trace.runtime_replay) + "," : "") << (trace.dense_execution.enabled() ? "\"dense_execution\":" + dense_execution_profile_json(trace.dense_execution) + "," : "")
        << "\"trace_name\":\"" << escape_json_string(trace.trace_name) << "\","
        << "\"engine_type\":\"" << escape_json_string(trace.engine_type) << "\","
        << "\"engine_semantic_version\":\""
        << escape_json_string(trace.engine_semantic_version) << "\","
        << "\"requested_features\":[";
    for (size_t i = 0; i < trace.requested_features.size(); ++i) {
        if (i > 0) {
            out << ",";
        }
        out << "\"" << escape_json_string(trace.requested_features[i]) << "\"";
    }
    out << "],"
        << "\"trace_provenance\":" << to_json(provenance) << ","
        << "\"policy\":{"
        << "\"kv_capacity_tokens\":" << trace.policy.kv_capacity_tokens << ","
        << "\"initial_kv_tokens\":" << trace.policy.initial_kv_tokens << ","
        << "\"max_active_requests\":" << trace.policy.max_active_requests << ","
        << "\"max_batch_size\":" << trace.policy.max_batch_size << ","
        << "\"batch_scheduler\":\"" << escape_json_string(trace.policy.batch_scheduler) << "\","
        << "\"runtime_service_profile_id\":\""
        << escape_json_string(trace.policy.runtime_service_profile_id) << "\","
        << "\"runtime_prefill_service_ps\":" << trace.policy.runtime_prefill_service_ps << ","
        << "\"runtime_decode_service_ps\":" << trace.policy.runtime_decode_service_ps << ","
        << (trace.policy.request_boundary_cost.enabled() ?
            "\"request_boundary_cost\":" + request_boundary_cost_json(trace.policy.request_boundary_cost) + "," : "")
        << (trace.policy.runtime_prefill_dispatch_ps || trace.policy.runtime_decode_dispatch_ps ?
            "\"runtime_prefill_dispatch_ps\":" + std::to_string(trace.policy.runtime_prefill_dispatch_ps) +
            ",\"runtime_decode_dispatch_ps\":" + std::to_string(trace.policy.runtime_decode_dispatch_ps) + "," : "")
        << "\"prefill_starvation_threshold_ps\":" << trace.policy.prefill_starvation_threshold_ps
        << ","
        << "\"pd_handoff_delay_ps\":" << trace.policy.pd_handoff_delay_ps << ","
        << "\"pd_handoff_queue_service_ps\":" << trace.policy.pd_handoff_queue_service_ps << ","
        << "\"kv_page_size_tokens\":" << trace.policy.kv_page_size_tokens << ","
        << "\"kv_fragmentation_overhead\":" << trace.policy.kv_fragmentation_overhead << ","
        << "\"kv_admission_watermark\":" << trace.policy.kv_admission_watermark << ","
        << "\"swap_endpoint\":\"" << escape_json_string(trace.policy.swap_endpoint) << "\","
        << "\"swap_capacity_bytes\":" << trace.policy.swap_capacity_bytes << ","
        << "\"pressure_policy\":\"" << escape_json_string(trace.policy.pressure_policy) << "\","
        << "\"fabric_backpressure_active\":"
        << (trace.policy.fabric_backpressure_active ? "true" : "false") << ","
        << "\"fabric_backpressure_delay_us\":" << trace.policy.fabric_backpressure_delay_us << ","
        << "\"fabric_backpressure_throttle_threshold_us\":"
        << trace.policy.fabric_backpressure_throttle_threshold_us << ","
        << "\"fabric_backpressure_prefill_batch_limit\":"
        << trace.policy.fabric_backpressure_prefill_batch_limit << ","
        << "\"long_context_threshold_tokens\":" << trace.policy.long_context_threshold_tokens << ","
        << "\"decode_penalty_per_threshold\":" << trace.policy.decode_penalty_per_threshold << ","
        << "\"chunked_prefill_tokens\":" << trace.policy.chunked_prefill_tokens << ",";
    if (trace.policy.max_batch_tokens)
        out << "\"max_batch_tokens\":" << trace.policy.max_batch_tokens << ",";
    out << "\"prefill_decode_separation\":"
        << (trace.policy.prefill_decode_separation ? "true" : "false") << "},"
        << "\"requests\":[";
    for (size_t i = 0; i < trace.requests.size(); ++i) {
        const auto& request = trace.requests[i];
        if (i > 0) {
            out << ",";
        }
        out << "{"
            << "\"request_id\":\"" << escape_json_string(request.request_id) << "\","
            << "\"model_id\":\"" << escape_json_string(request.model_id) << "\","
            << "\"arrival_time_ps\":" << request.arrival_time_ps << ","
            << "\"phase\":\"" << escape_json_string(request.phase) << "\","
            << "\"prompt_tokens\":" << request.prompt_tokens << ","
            << "\"decode_tokens\":" << request.decode_tokens << ","
            << "\"kv_tokens\":" << request.kv_tokens << ","
            << "\"priority_class\":" << request.priority_class << ","
            << "\"tp_degree\":" << request.tp_degree << ","
            << "\"participants\":[";
        for (size_t participant_index = 0; participant_index < request.participants.size(); ++participant_index) {
            if (participant_index > 0) {
                out << ",";
            }
            out << "\"" << escape_json_string(request.participants[participant_index]) << "\"";
        }
        out << "],"
            << "\"collective_type\":\"" << escape_json_string(request.collective_type) << "\","
            << "\"message_size_bytes\":" << request.message_size_bytes << ","
            << "\"placement_group_id\":\"" << escape_json_string(request.placement_group_id)
            << "\","
            << "\"disaggregation_group_id\":\""
            << escape_json_string(request.disaggregation_group_id) << "\","
            << "\"kv_handoff_id\":\"" << escape_json_string(request.kv_handoff_id) << "\","
            << "\"prefix_reuse_tokens\":" << request.prefix_reuse_tokens << ","
            << "\"prefix_source_request_id\":\""
            << escape_json_string(request.prefix_source_request_id) << "\","
            << "\"automatic_prefix_cache\":" << (request.automatic_prefix_cache ? "true" : "false")
            << ",\"prompt_token_ids\":[";
        for (size_t token = 0; token < request.prompt_token_ids.size(); ++token) {
            if (token)
                out << ',';
            out << request.prompt_token_ids[token];
        }
        out << "],"
            << "\"moe_routing_mode\":\"" << escape_json_string(request.moe_routing_mode)
            << "\",\"observed_expert_assignments\":[";
        for (size_t assignment_index = 0;
             assignment_index < request.observed_expert_assignments.size(); ++assignment_index) {
            if (assignment_index > 0) {
                out << ",";
            }
            out << request.observed_expert_assignments[assignment_index];
        }
        out << "]"
            << ",\"prefill_collective_type\":\""
            << escape_json_string(request.prefill_collective_type) << "\""
            << ",\"decode_collective_type\":\""
            << escape_json_string(request.decode_collective_type) << "\""
            << ",\"prefill_message_size_bytes\":" << request.prefill_message_size_bytes
            << ",\"decode_message_size_bytes\":" << request.decode_message_size_bytes;
        if (!request.business_group_id.empty())
            out << ",\"business_group_id\":\"" << escape_json_string(request.business_group_id) << "\"";
        if (!request.burst_id.empty())
            out << ",\"burst_id\":\"" << escape_json_string(request.burst_id) << "\"";
        out << "}";
    }
    out << "]"
        << "}";
    return true;
}

bool write_s2_execution_trace(const std::string& path,
                              const S2ExecutionTrace& trace,
                              const TraceProvenance& provenance) {
    std::ofstream out(path, std::ios::trunc);
    if (!out.is_open()) {
        return false;
    }

    out << "{"
        << "\"trace_name\":\"" << escape_json_string(trace.trace_name) << "\","
        << "\"runtime_engine_type\":\""
        << escape_json_string(trace.runtime_engine_type) << "\","
        << "\"runtime_engine_semantic_version\":\""
        << escape_json_string(trace.runtime_engine_semantic_version) << "\","
        << "\"trace_provenance\":" << to_json(provenance) << ","
        << "\"nodes\":[";
    for (size_t node_index = 0; node_index < trace.nodes.size(); ++node_index) {
        const auto& node = trace.nodes[node_index];
        if (node_index > 0) {
            out << ",";
        }
        out << "{"
            << "\"node_id\":\"" << escape_json_string(node.node_id) << "\","
            << "\"model_execution_call_id\":\""
            << escape_json_string(node.model_execution_call_id) << "\","
            << "\"runtime_batch_id\":\"" << escape_json_string(node.runtime_batch_id)
            << "\","
            << "\"runtime_iteration_id\":\""
            << escape_json_string(node.runtime_iteration_id) << "\","
            << "\"op_type\":\"" << escape_json_string(node.op_type) << "\","
            << "\"execution_phase\":\"" << escape_json_string(node.execution_phase) << "\","
            << "\"parallelism_kind\":\"" << escape_json_string(node.parallelism_kind) << "\","
            << "\"execution_group_id\":\"" << escape_json_string(node.execution_group_id) << "\","
            << "\"placement_group_id\":\"" << escape_json_string(node.placement_group_id) << "\","
            << "\"disaggregation_group_id\":\"" << escape_json_string(node.disaggregation_group_id) << "\","
            << "\"kv_handoff_id\":\"" << escape_json_string(node.kv_handoff_id) << "\","
            << "\"dependencies\":[";
        for (size_t dependency_index = 0; dependency_index < node.dependencies.size(); ++dependency_index) {
            if (dependency_index > 0) {
                out << ",";
            }
            out << "\"" << escape_json_string(node.dependencies[dependency_index]) << "\"";
        }
        out << "],\"collectives\":[";
        for (size_t collective_index = 0; collective_index < node.collectives.size(); ++collective_index) {
            const auto& collective = node.collectives[collective_index];
            if (collective_index > 0) {
                out << ",";
            }
            out << "{"
                << "\"collective_id\":\"" << escape_json_string(collective.collective_id) << "\","
                << "\"collective_type\":\"" << escape_json_string(collective.collective_type) << "\","
                << "\"participants\":[";
            for (size_t participant_index = 0; participant_index < collective.participants.size(); ++participant_index) {
                if (participant_index > 0) {
                    out << ",";
                }
                out << "\"" << escape_json_string(collective.participants[participant_index]) << "\"";
            }
            out << "],"
                << "\"message_size_bytes\":" << collective.message_size_bytes << ","
                << "\"kv_service_factor\":" << collective.kv_service_factor << ","
                << "\"dependency_node_id\":\"" << escape_json_string(collective.dependency_node_id) << "\","
                << "\"request_id\":\"" << escape_json_string(collective.request_id) << "\","
                << "\"execution_phase\":\"" << escape_json_string(collective.execution_phase) << "\","
                << "\"parallelism_kind\":\"" << escape_json_string(collective.parallelism_kind) << "\","
                << "\"execution_group_id\":\"" << escape_json_string(collective.execution_group_id) << "\","
                << "\"tp_degree\":" << collective.tp_degree
                << "}";
        }
        out << "]}";
    }
    out << "]}";
    return true;
}

bool write_s3_memory_trace(const std::string& path,
                           const S3MemoryTrace& trace,
                           const TraceProvenance& provenance) {
    std::ofstream out(path, std::ios::trunc);
    if (!out.is_open()) {
        return false;
    }

    out << "{"
        << "\"trace_name\":\"" << escape_json_string(trace.trace_name) << "\","
        << "\"trace_provenance\":" << to_json(provenance) << ","
        << "\"events\":[";
    for (size_t event_index = 0; event_index < trace.events.size(); ++event_index) {
        const auto& event = trace.events[event_index];
        if (event_index > 0) {
            out << ",";
        }
        out << "{"
            << "\"event_id\":\"" << escape_json_string(event.event_id) << "\","
            << "\"node_id\":\"" << escape_json_string(event.node_id) << "\","
            << "\"operation\":\"" << escape_json_string(event.operation) << "\","
            << "\"execution_phase\":\"" << escape_json_string(event.execution_phase) << "\","
            << "\"parallelism_kind\":\"" << escape_json_string(event.parallelism_kind) << "\","
            << "\"execution_group_id\":\"" << escape_json_string(event.execution_group_id) << "\","
            << "\"placement_group_id\":\"" << escape_json_string(event.placement_group_id) << "\","
            << "\"source_placement_group_id\":\"" << escape_json_string(event.source_placement_group_id) << "\","
            << "\"destination_placement_group_id\":\"" << escape_json_string(event.destination_placement_group_id) << "\","
            << "\"disaggregation_group_id\":\"" << escape_json_string(event.disaggregation_group_id) << "\","
            << "\"handoff_id\":\"" << escape_json_string(event.handoff_id) << "\","
            << "\"dependency_event_id\":\"" << escape_json_string(event.dependency_event_id) << "\","
            << "\"kv_tokens\":" << event.kv_tokens << ","
            << "\"memory_bytes\":" << event.memory_bytes << ","
            << "\"estimated_latency_us\":" << event.estimated_latency_us
            << "}";
    }
    out << "]}";
    return true;
}

bool write_s4_device_trace(const std::string& path,
                           const S4DeviceTrace& trace,
                           const TraceProvenance& provenance) {
    std::ofstream out(path, std::ios::trunc);
    if (!out.is_open()) {
        return false;
    }

    out << "{"
        << "\"trace_name\":\"" << escape_json_string(trace.trace_name) << "\","
        << "\"trace_provenance\":" << to_json(provenance) << ","
        << "\"tasks\":[";
    for (size_t task_index = 0; task_index < trace.tasks.size(); ++task_index) {
        const auto& task = trace.tasks[task_index];
        if (task_index > 0) {
            out << ",";
        }
        out << "{"
            << "\"task_id\":\"" << escape_json_string(task.task_id) << "\","
            << "\"node_id\":\"" << escape_json_string(task.node_id) << "\","
            << "\"operation_type\":\"" << escape_json_string(task.operation_type) << "\","
            << "\"execution_phase\":\"" << escape_json_string(task.execution_phase) << "\","
            << "\"parallelism_kind\":\"" << escape_json_string(task.parallelism_kind) << "\","
            << "\"execution_group_id\":\"" << escape_json_string(task.execution_group_id) << "\","
            << "\"placement_group_id\":\"" << escape_json_string(task.placement_group_id) << "\","
            << "\"dependency_task_id\":\"" << escape_json_string(task.dependency_task_id) << "\","
            << "\"input_bytes\":" << task.input_bytes << ","
            << "\"estimated_latency_us\":" << task.estimated_latency_us << ","
            << "\"device_profile\":\"" << escape_json_string(task.device_profile) << "\","
            << "\"stream_id\":\"" << escape_json_string(task.stream_id) << "\","
            << "\"occupancy_ratio\":" << task.occupancy_ratio << ","
            << "\"contention_delay_us\":" << task.contention_delay_us
            << "}";
    }
    out << "]}";
    return true;
}

bool write_s5_collective_trace(const std::string& path,
                               const S5CollectiveTrace& trace,
                               const TraceProvenance& provenance) {
    std::ofstream out(path, std::ios::trunc);
    if (!out.is_open()) {
        return false;
    }

    out << "{"
        << "\"trace_name\":\"" << escape_json_string(trace.trace_name) << "\","
        << "\"trace_provenance\":" << to_json(provenance) << ","
        << "\"phases\":[";
    for (size_t phase_index = 0; phase_index < trace.phases.size(); ++phase_index) {
        const auto& phase = trace.phases[phase_index];
        if (phase_index > 0) {
            out << ",";
        }
        out << "{"
            << "\"phase_id\":\"" << escape_json_string(phase.phase_id) << "\","
            << "\"collective_id\":\"" << escape_json_string(phase.collective_id) << "\","
            << "\"collective_type\":\"" << escape_json_string(phase.collective_type) << "\","
            << "\"domain_id\":\"" << escape_json_string(phase.domain_id) << "\","
            << "\"module_binding\":\"" << escape_json_string(phase.module_binding) << "\","
            << "\"message_size_bytes\":" << phase.message_size_bytes << ","
            << "\"participants\":[";
        for (size_t participant_index = 0; participant_index < phase.participants.size(); ++participant_index) {
            if (participant_index > 0) {
                out << ",";
            }
            out << "\"" << escape_json_string(phase.participants[participant_index]) << "\"";
        }
        out << "],"
            << "\"dependency_phase_id\":\"" << escape_json_string(phase.dependency_phase_id) << "\","
            << "\"source_node_id\":\"" << escape_json_string(phase.source_node_id) << "\","
            << "\"dependency_kind\":\"" << escape_json_string(phase.dependency_kind) << "\","
            << "\"execution_phase\":\"" << escape_json_string(phase.execution_phase) << "\","
            << "\"parallelism_kind\":\"" << escape_json_string(phase.parallelism_kind) << "\","
            << "\"execution_group_id\":\"" << escape_json_string(phase.execution_group_id) << "\","
            << "\"tp_degree\":" << phase.tp_degree
            << "}";
    }
    out << "]}";
    return true;
}

} // namespace Core
} // namespace TileSim
