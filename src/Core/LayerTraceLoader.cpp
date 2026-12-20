#include "Core/LayerAdapters.h"
#include "Core/DenseModelExecution.h"
#include "Core/JsonValue.h"
#include "Core/TextSupport.h"
#include "S0_Workload/WorkloadLoader.h"

#include <cmath>
#include <limits>
#include <stdexcept>
#include <utility>

namespace TileSim::Core {

namespace {

std::vector<uint64_t> get_uint64_array(const JsonObject &object, const std::string &key) {
    std::vector<uint64_t> values;
    const auto found = object.find(key);
    if (found == object.end()) {
        return values;
    }
    if (!found->second.is_array()) {
        throw std::runtime_error(key + " must be an array");
    }
    for (const auto &value : found->second.as_array()) {
        if (!value.is_number()) {
            throw std::runtime_error(key + " entries must be non-negative integers");
        }
        const double number = value.as_number();
        if (!std::isfinite(number) || number < 0.0 || std::floor(number) != number ||
            number >= static_cast<double>(std::numeric_limits<uint64_t>::max())) {
            throw std::runtime_error(key + " entries must be non-negative integers");
        }
        values.push_back(static_cast<uint64_t>(number));
    }
    return values;
}

TraceProvenance parse_trace_provenance(const JsonObject& obj) {
    TraceProvenance provenance;
    auto provenance_it = obj.find("trace_provenance");
    if (provenance_it == obj.end() || !provenance_it->second.is_object()) {
        return provenance;
    }

    const JsonObject& provenance_obj = provenance_it->second.as_object();
    provenance.source_mode = trace_source_mode_from_string(get_string(provenance_obj, "source_mode"));
    provenance.calibration_level = calibration_level_from_string(get_string(provenance_obj, "calibration_level"));
    provenance.allowed_claim_scope =
        allowed_claim_scope_from_string(get_string(provenance_obj, "allowed_claim_scope"));
    provenance.source_id = get_string(provenance_obj, "source_id");
    provenance.generation_path = get_string(provenance_obj, "generation_path");
    provenance.capture_or_generation_time =
        get_string(provenance_obj, "capture_or_generation_time");
    provenance.upstream_tooling = get_string(provenance_obj, "upstream_tooling");
    provenance.trace_kind = get_string(provenance_obj, "trace_kind");
    provenance.notes = get_string_array(provenance_obj, "notes");
    return provenance;
}

void complete_provenance(TraceProvenance& provenance, const std::string& path, const char* kind) {
    if (provenance.trace_kind.empty()) {
        provenance.trace_kind = kind;
    }
    if (provenance.source_id.empty()) {
        provenance.source_id = path;
    }
}

} // namespace

TileSim::Workload::WorkloadTrace TraceLoader::load_s0_workload_trace(
    const std::string& path,
    TraceProvenance* provenance) const {
    TileSim::Workload::WorkloadLoader loader;
    const auto artifact = loader.load_with_provenance_from_file(path);
    if (provenance != nullptr) {
        *provenance = artifact.provenance;
    }
    return artifact.trace;
}

S1RuntimeTrace TraceLoader::load_s1_runtime_trace(const std::string& path, TraceProvenance* provenance) const {
    JsonValue root = JsonParser(read_text_file_or_throw(path)).parse();
    if (!root.is_object()) throw std::runtime_error("S1 trace root must be object");
    const JsonObject& obj = root.as_object();

    if (provenance != nullptr) {
        *provenance = parse_trace_provenance(obj);
        complete_provenance(*provenance, path, "s1_runtime");
    }

    S1RuntimeTrace trace;
    trace.trace_name = get_string(obj, "trace_name", "s1_runtime_trace");
    trace.engine_type = get_string(obj, "engine_type", "legacy_generic");
    trace.engine_semantic_version =
        get_string(obj, "engine_semantic_version", "legacy_generic.v1");
    trace.requested_features = get_string_array(obj, "requested_features");
    trace.dense_execution = parse_dense_execution_profile(obj, /*permit_runtime_work=*/true);
    trace.runtime_interruptions = parse_runtime_interruptions(obj);
    trace.runtime_replay = parse_runtime_replay(obj);
    if (provenance != nullptr) {
        trace.trace_provenance = *provenance;
    } else {
        trace.trace_provenance = parse_trace_provenance(obj);
        complete_provenance(trace.trace_provenance, path, "s1_runtime");
    }

    auto policy_it = obj.find("policy");
    if (policy_it == obj.end() || !policy_it->second.is_object()) {
        throw std::runtime_error("S1 trace missing policy");
    }
    const JsonObject& policy_obj = policy_it->second.as_object();
    trace.policy.kv_capacity_tokens = static_cast<uint64_t>(get_number(policy_obj, "kv_capacity_tokens", 0));
    trace.policy.initial_kv_tokens = static_cast<uint64_t>(get_number(policy_obj, "initial_kv_tokens", 0));
    trace.policy.max_active_requests = static_cast<uint64_t>(get_number(policy_obj, "max_active_requests", 0));
    trace.policy.max_batch_size = static_cast<uint64_t>(get_number(policy_obj, "max_batch_size", 0));
    trace.policy.batch_scheduler = get_string(policy_obj, "batch_scheduler", "decode_priority");
    trace.policy.runtime_service_profile_id =
        get_string(policy_obj, "runtime_service_profile_id", "");
    trace.policy.request_boundary_cost = parse_request_boundary_cost(policy_obj);
    for (const auto &[key, target] : {std::pair<const char *, uint64_t *>{
             "runtime_prefill_service_ps", &trace.policy.runtime_prefill_service_ps},
             {"runtime_decode_service_ps", &trace.policy.runtime_decode_service_ps},
             {"runtime_prefill_dispatch_ps", &trace.policy.runtime_prefill_dispatch_ps},
             {"runtime_decode_dispatch_ps", &trace.policy.runtime_decode_dispatch_ps}}) {
        const double value = get_number(policy_obj, key, 0);
        if (!std::isfinite(value) || value < 0 || value > 1000000000000.0 ||
            std::floor(value) != value)
            throw std::runtime_error(std::string("RUNTIME_SERVICE_INVALID: ") + key);
        *target = static_cast<uint64_t>(value);
    }
    trace.policy.prefill_starvation_threshold_ps =
        static_cast<uint64_t>(get_number(policy_obj, "prefill_starvation_threshold_ps", 0));
    trace.policy.pd_handoff_delay_ps = static_cast<uint64_t>(get_number(policy_obj, "pd_handoff_delay_ps", 0));
    trace.policy.pd_handoff_queue_service_ps =
        static_cast<uint64_t>(get_number(policy_obj, "pd_handoff_queue_service_ps", 0));
    trace.policy.kv_page_size_tokens = static_cast<uint64_t>(get_number(policy_obj, "kv_page_size_tokens", 16));
    trace.policy.kv_fragmentation_overhead = get_number(policy_obj, "kv_fragmentation_overhead", 0.0);
    trace.policy.kv_admission_watermark = get_number(policy_obj, "kv_admission_watermark", 1.0);
    trace.policy.pressure_policy = get_string(policy_obj, "pressure_policy", "disabled");
    trace.policy.swap_endpoint = get_string(policy_obj, "swap_endpoint", "");
    const double swap_capacity = get_number(policy_obj, "swap_capacity_bytes", 0);
    if (!std::isfinite(swap_capacity) || swap_capacity < 0 || swap_capacity > 9007199254740991.0 ||
        std::floor(swap_capacity) != swap_capacity)
        throw std::runtime_error("RUNTIME_SWAP_CAPACITY_INVALID");
    trace.policy.swap_capacity_bytes = static_cast<uint64_t>(swap_capacity);
    trace.policy.fabric_backpressure_active = get_bool(policy_obj, "fabric_backpressure_active", false);
    trace.policy.fabric_backpressure_delay_us = get_number(policy_obj, "fabric_backpressure_delay_us", 0.0);
    trace.policy.fabric_backpressure_throttle_threshold_us =
        get_number(policy_obj, "fabric_backpressure_throttle_threshold_us", 0.0);
    trace.policy.fabric_backpressure_prefill_batch_limit =
        static_cast<uint64_t>(get_number(policy_obj, "fabric_backpressure_prefill_batch_limit", 1));
    trace.policy.long_context_threshold_tokens =
        static_cast<uint64_t>(get_number(policy_obj, "long_context_threshold_tokens", 2048));
    trace.policy.decode_penalty_per_threshold = get_number(policy_obj, "decode_penalty_per_threshold", 0.10);
    const auto batch_tokens = policy_obj.count("max_batch_tokens")
        ? policy_obj.at("max_batch_tokens").as_number() : 0;
    if (!std::isfinite(batch_tokens) || batch_tokens < 0.0 ||
        batch_tokens > 9007199254740991.0 || std::floor(batch_tokens) != batch_tokens)
        throw std::invalid_argument("max_batch_tokens must be a nonnegative exact integer");
    trace.policy.max_batch_tokens = static_cast<uint64_t>(batch_tokens);
    trace.policy.chunked_prefill_tokens =
        static_cast<uint64_t>(get_number(policy_obj, "chunked_prefill_tokens", 0));
    trace.policy.prefill_decode_separation =
        get_bool(policy_obj, "prefill_decode_separation", false);

    auto requests_it = obj.find("requests");
    if (requests_it == obj.end() || !requests_it->second.is_array()) {
        throw std::runtime_error("S1 trace missing requests");
    }

    for (const auto& request_value : requests_it->second.as_array()) {
        if (!request_value.is_object()) continue;
        const JsonObject& request_obj = request_value.as_object();

        S1RuntimeRequest request;
        request.request_id = get_string(request_obj, "request_id");
        request.model_id = get_string(request_obj, "model_id");
        request.arrival_time_ps = static_cast<uint64_t>(get_number(request_obj, "arrival_time_ps", 0));
        request.phase = get_string(request_obj, "phase", "prefill");
        request.prompt_tokens = static_cast<uint64_t>(get_number(request_obj, "prompt_tokens", 0));
        request.decode_tokens = static_cast<uint64_t>(get_number(request_obj, "decode_tokens", 0));
        request.kv_tokens = static_cast<uint64_t>(get_number(request_obj, "kv_tokens", 0));
        request.priority_class = static_cast<int>(get_number(request_obj, "priority_class", 0));
        request.business_group_id = get_string(request_obj, "business_group_id");
        request.burst_id = get_string(request_obj, "burst_id");
        request.tp_degree = static_cast<int>(get_number(request_obj, "tp_degree", 1));
        request.participants = get_string_array(request_obj, "participants");
        request.collective_type = get_string(request_obj, "collective_type");
        request.message_size_bytes = static_cast<uint64_t>(get_number(request_obj, "message_size_bytes", 0));
        request.placement_group_id = get_string(request_obj, "placement_group_id");
        request.disaggregation_group_id = get_string(request_obj, "disaggregation_group_id");
        request.kv_handoff_id = get_string(request_obj, "kv_handoff_id");
        request.prefix_source_request_id = get_string(request_obj, "prefix_source_request_id");
        request.automatic_prefix_cache = get_bool(request_obj, "automatic_prefix_cache", false);
        request.prompt_token_ids = get_uint64_array(request_obj, "prompt_token_ids");
        request.prefix_reuse_tokens =
            static_cast<uint64_t>(get_number(request_obj, "prefix_reuse_tokens", 0));
        request.moe_routing_mode =
            get_string(request_obj, "moe_routing_mode", "not_applicable");
        request.observed_expert_assignments =
            get_uint64_array(request_obj, "observed_expert_assignments");
        request.prefill_collective_type =
            get_string(request_obj, "prefill_collective_type");
        request.decode_collective_type = get_string(request_obj, "decode_collective_type");
        request.prefill_message_size_bytes = static_cast<uint64_t>(
            get_number(request_obj, "prefill_message_size_bytes", 0));
        request.decode_message_size_bytes = static_cast<uint64_t>(
            get_number(request_obj, "decode_message_size_bytes", 0));
        trace.requests.push_back(request);
    }

    return trace;
}

S2ExecutionTrace TraceLoader::load_s2_execution_trace(const std::string& path, TraceProvenance* provenance) const {
    ChakraImporter importer;
    S2ExecutionTrace trace = importer.import_json(path);
    complete_provenance(trace.trace_provenance, path, "s2_execution");
    if (provenance != nullptr) {
        *provenance = trace.trace_provenance;
    }
    return trace;
}

S3MemoryTrace TraceLoader::load_s3_memory_trace(const std::string& path, TraceProvenance* provenance) const {
    JsonValue root = JsonParser(read_text_file_or_throw(path)).parse();
    if (!root.is_object()) throw std::runtime_error("S3 trace root must be object");
    const JsonObject& obj = root.as_object();

    S3MemoryTrace trace;
    trace.trace_name = get_string(obj, "trace_name", "s3_memory_trace");
    trace.trace_provenance = parse_trace_provenance(obj);
    complete_provenance(trace.trace_provenance, path, "s3_memory");

    auto events_it = obj.find("events");
    if (events_it == obj.end() || !events_it->second.is_array()) {
        throw std::runtime_error("S3 trace missing events");
    }

    for (const auto& event_value : events_it->second.as_array()) {
        if (!event_value.is_object()) continue;
        const JsonObject& event_obj = event_value.as_object();
        S3MemoryTraceEvent event;
        event.event_id = get_string(event_obj, "event_id");
        event.node_id = get_string(event_obj, "node_id");
        event.operation = get_string(event_obj, "operation", "workspace_reservation");
        event.execution_phase = get_string(event_obj, "execution_phase", "execution");
        event.parallelism_kind = get_string(event_obj, "parallelism_kind");
        event.execution_group_id = get_string(event_obj, "execution_group_id");
        event.placement_group_id = get_string(event_obj, "placement_group_id");
        event.source_placement_group_id = get_string(event_obj, "source_placement_group_id");
        event.destination_placement_group_id = get_string(event_obj, "destination_placement_group_id");
        event.disaggregation_group_id = get_string(event_obj, "disaggregation_group_id");
        event.handoff_id = get_string(event_obj, "handoff_id");
        event.dependency_event_id = get_string(event_obj, "dependency_event_id");
        event.kv_tokens = static_cast<uint64_t>(get_number(event_obj, "kv_tokens", 0));
        event.memory_bytes = static_cast<uint64_t>(get_number(event_obj, "memory_bytes", 0));
        event.estimated_latency_us = get_number(event_obj, "estimated_latency_us", 0.0);
        event.kv_page_count = static_cast<uint64_t>(get_number(event_obj, "kv_page_count", 0));
        event.kv_bank_id = static_cast<uint64_t>(get_number(event_obj, "kv_bank_id", 0));
        event.kv_pressure_ratio = get_number(event_obj, "kv_pressure_ratio", 0.0);
        event.page_contention_ratio = get_number(event_obj, "page_contention_ratio", 0.0);
        event.evicted_request_ids = get_string_array(event_obj, "evicted_request_ids");
        trace.events.push_back(event);
    }

    if (provenance != nullptr) {
        *provenance = trace.trace_provenance;
    }
    return trace;
}

S4DeviceTrace TraceLoader::load_s4_device_trace(const std::string& path, TraceProvenance* provenance) const {
    JsonValue root = JsonParser(read_text_file_or_throw(path)).parse();
    if (!root.is_object()) throw std::runtime_error("S4 trace root must be object");
    const JsonObject& obj = root.as_object();

    S4DeviceTrace trace;
    trace.trace_name = get_string(obj, "trace_name", "s4_device_trace");
    trace.trace_provenance = parse_trace_provenance(obj);
    complete_provenance(trace.trace_provenance, path, "s4_device");

    auto tasks_it = obj.find("tasks");
    if (tasks_it == obj.end() || !tasks_it->second.is_array()) {
        throw std::runtime_error("S4 trace missing tasks");
    }

    for (const auto& task_value : tasks_it->second.as_array()) {
        if (!task_value.is_object()) continue;
        const JsonObject& task_obj = task_value.as_object();
        S4DeviceTraceTask task;
        task.task_id = get_string(task_obj, "task_id");
        task.node_id = get_string(task_obj, "node_id");
        task.operation_type = get_string(task_obj, "operation_type", "execution");
        task.execution_phase = get_string(task_obj, "execution_phase", task.operation_type);
        task.parallelism_kind = get_string(task_obj, "parallelism_kind");
        task.execution_group_id = get_string(task_obj, "execution_group_id");
        task.placement_group_id = get_string(task_obj, "placement_group_id");
        task.dependency_task_id = get_string(task_obj, "dependency_task_id");
        task.input_bytes = static_cast<uint64_t>(get_number(task_obj, "input_bytes", 0));
        task.estimated_latency_us = get_number(task_obj, "estimated_latency_us", 0.0);
        task.device_profile = get_string(task_obj, "device_profile", "analytical_default");
        task.stream_id = get_string(task_obj, "stream_id");
        task.occupancy_ratio = get_number(task_obj, "occupancy_ratio", 0.0);
        task.contention_delay_us = get_number(task_obj, "contention_delay_us", 0.0);
        trace.tasks.push_back(task);
    }

    if (provenance != nullptr) {
        *provenance = trace.trace_provenance;
    }
    return trace;
}

S2KernelTrace TraceLoader::load_s2_kernel_trace(const std::string& path, TraceProvenance* provenance) const {
    JsonValue root = JsonParser(read_text_file_or_throw(path)).parse();
    if (!root.is_object()) throw std::runtime_error("S2 kernel trace root must be object");
    const JsonObject& obj = root.as_object();
    S2KernelTrace trace;
    trace.trace_name = get_string(obj, "trace_name", "s2_kernel_trace");
    trace.trace_provenance = parse_trace_provenance(obj);
    complete_provenance(trace.trace_provenance, path, "s2_kernel");
    trace.target_profile = get_string(obj, "target_profile", "generic_gpu");

    auto kernels_it = obj.find("kernels");
    if (kernels_it == obj.end() || !kernels_it->second.is_array()) {
        throw std::runtime_error("S2 kernel trace missing kernels");
    }

    for (const auto& kernel_value : kernels_it->second.as_array()) {
        if (!kernel_value.is_object()) continue;
        const JsonObject& kernel_obj = kernel_value.as_object();
        S2Kernel kernel;
        kernel.kernel_id = get_string(kernel_obj, "kernel_id");
        kernel.op_type = get_string(kernel_obj, "op_type", "collective_fusion");
        kernel.backend = get_string(kernel_obj, "backend", "TileLang");
        kernel.fusion_group_id = get_string(kernel_obj, "fusion_group_id");
        kernel.launch_stream_id = get_string(kernel_obj, "launch_stream_id");
        kernel.input_shapes = get_int64_array(kernel_obj, "input_shapes");
        kernel.tile_shape = get_int64_array(kernel_obj, "tile_shape");
        kernel.pipeline_stages = static_cast<int>(get_number(kernel_obj, "pipeline_stages", 1.0));
        kernel.num_warps = static_cast<int>(get_number(kernel_obj, "num_warps", 1.0));
        kernel.estimated_latency_us = get_number(kernel_obj, "estimated_latency_us", 0.0);

        auto coll_it = kernel_obj.find("collectives");
        if (coll_it != kernel_obj.end() && coll_it->second.is_array()) {
            for (const auto& coll_value : coll_it->second.as_array()) {
                if (!coll_value.is_object()) continue;
                const JsonObject& coll_obj = coll_value.as_object();
                S2KernelCollectivePlan plan;
                plan.collective_id = get_string(coll_obj, "collective_id");
                plan.collective_type = get_string(coll_obj, "collective_type", "AllReduce");
                plan.participants = get_string_array(coll_obj, "participants");
                plan.message_size_bytes = static_cast<uint64_t>(get_number(coll_obj, "message_size_bytes", 0));
                plan.launch_group_id = get_string(coll_obj, "launch_group_id");
                kernel.collectives.push_back(plan);
            }
        }
        trace.kernels.push_back(kernel);
    }
    if (provenance != nullptr) {
        *provenance = trace.trace_provenance;
    }

    return trace;
}

S5CollectiveTrace TraceLoader::load_s5_collective_trace(const std::string& path, TraceProvenance* provenance) const {
    JsonValue root = JsonParser(read_text_file_or_throw(path)).parse();
    if (!root.is_object()) throw std::runtime_error("S5 trace root must be object");
    const JsonObject& obj = root.as_object();
    S5CollectiveTrace trace;
    trace.trace_name = get_string(obj, "trace_name", "s5_trace");
    trace.trace_provenance = parse_trace_provenance(obj);
    complete_provenance(trace.trace_provenance, path, "s5_collective");
    auto phases_it = obj.find("phases");
    if (phases_it == obj.end() || !phases_it->second.is_array()) {
        throw std::runtime_error("S5 trace missing phases");
    }
    for (const auto& phase_value : phases_it->second.as_array()) {
        if (!phase_value.is_object()) continue;
        const JsonObject& phase_obj = phase_value.as_object();
        S5CollectiveTracePhase phase;
        phase.phase_id = get_string(phase_obj, "phase_id");
        phase.collective_id = get_string(phase_obj, "collective_id");
        phase.collective_type = get_string(phase_obj, "collective_type", "AllReduce");
        phase.domain_id = get_string(phase_obj, "domain_id");
        phase.module_binding = get_string(phase_obj, "module_binding");
        phase.message_size_bytes = static_cast<uint64_t>(get_number(phase_obj, "message_size_bytes", 0));
        phase.participants = get_string_array(phase_obj, "participants");
        phase.dependency_phase_id = get_string(phase_obj, "dependency_phase_id");
        phase.execution_phase = get_string(phase_obj, "execution_phase", "collective");
        phase.parallelism_kind = get_string(phase_obj, "parallelism_kind");
        phase.execution_group_id = get_string(phase_obj, "execution_group_id");
        phase.source_node_id = get_string(phase_obj, "source_node_id");
        phase.dependency_kind = get_string(
            phase_obj,
            "dependency_kind",
            phase.dependency_phase_id.empty() ? "none" : "trace_dependency");
        phase.tp_degree = static_cast<int>(get_number(
            phase_obj,
            "tp_degree",
            static_cast<double>(phase.participants.empty() ? 1 : phase.participants.size())));
        trace.phases.push_back(phase);
    }
    if (provenance != nullptr) {
        *provenance = trace.trace_provenance;
    }
    return trace;
}

Fabric::TopologySpec TraceLoader::load_topology_spec(const std::string& path) const {
    Fabric::ScenarioLoader loader;
    Fabric::ScenarioSpec scenario = loader.load_from_file(path);
    return scenario.topology;
}

S2ExecutionTrace ChakraImporter::import_json(const std::string& path) const {
    JsonValue root = JsonParser(read_text_file_or_throw(path)).parse();
    if (!root.is_object()) throw std::runtime_error("S2 trace root must be object");
    const JsonObject& obj = root.as_object();
    S2ExecutionTrace trace;
    trace.trace_name = get_string(obj, "trace_name", "s2_trace");
    trace.runtime_engine_type = get_string(obj, "runtime_engine_type");
    trace.runtime_engine_semantic_version =
        get_string(obj, "runtime_engine_semantic_version");
    trace.trace_provenance = parse_trace_provenance(obj);
    auto nodes_it = obj.find("nodes");
    if (nodes_it == obj.end() || !nodes_it->second.is_array()) {
        throw std::runtime_error("S2 trace missing nodes");
    }
    for (const auto& node_value : nodes_it->second.as_array()) {
        if (!node_value.is_object()) continue;
        const JsonObject& node_obj = node_value.as_object();
        S2ExecutionNode node;
        node.node_id = get_string(node_obj, "node_id");
        node.op_type = get_string(node_obj, "op_type", "collective");
        node.execution_phase = get_string(node_obj, "execution_phase", node.op_type);
        node.parallelism_kind = get_string(node_obj, "parallelism_kind");
        node.execution_group_id = get_string(node_obj, "execution_group_id", node.node_id);
        node.placement_group_id = get_string(node_obj, "placement_group_id");
        node.disaggregation_group_id = get_string(node_obj, "disaggregation_group_id");
        node.kv_handoff_id = get_string(node_obj, "kv_handoff_id");
        node.model_execution_call_id = get_string(node_obj, "model_execution_call_id");
        node.runtime_batch_id = get_string(node_obj, "runtime_batch_id");
        node.runtime_iteration_id = get_string(node_obj, "runtime_iteration_id");
        node.dependencies = get_string_array(node_obj, "dependencies");
        auto coll_it = node_obj.find("collectives");
        if (coll_it != node_obj.end() && coll_it->second.is_array()) {
            for (const auto& coll_value : coll_it->second.as_array()) {
                if (!coll_value.is_object()) continue;
                const JsonObject& coll_obj = coll_value.as_object();
                S2CollectiveAnnotation ann;
                ann.collective_id = get_string(coll_obj, "collective_id");
                ann.collective_type = get_string(coll_obj, "collective_type", "AllReduce");
                ann.participants = get_string_array(coll_obj, "participants");
                ann.message_size_bytes = static_cast<uint64_t>(get_number(coll_obj, "message_size_bytes", 0));
                ann.kv_service_factor = get_number(coll_obj, "kv_service_factor", 1.0);
                if (!std::isfinite(ann.kv_service_factor) || ann.kv_service_factor < 1.0)
                    throw std::invalid_argument("invalid KV service factor");
                ann.dependency_node_id = get_string(coll_obj, "dependency_node_id");
                ann.execution_phase = get_string(coll_obj, "execution_phase", node.execution_phase);
                ann.parallelism_kind = get_string(coll_obj, "parallelism_kind", node.parallelism_kind);
                ann.request_id = get_string(coll_obj, "request_id");
                ann.execution_group_id = get_string(coll_obj, "execution_group_id", node.execution_group_id);
                ann.tp_degree = static_cast<int>(get_number(
                    coll_obj,
                    "tp_degree",
                    static_cast<double>(ann.participants.empty() ? 1 : ann.participants.size())));
                node.collectives.push_back(ann);
            }
        }
        trace.nodes.push_back(node);
    }
    return trace;
}

} // namespace TileSim::Core
