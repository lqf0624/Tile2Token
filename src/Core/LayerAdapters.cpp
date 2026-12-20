#include "LayerAdapterInternal.h"
#include "Core/S2CollectiveLowering.h"
#include "Core/S2ResourceLowering.h"
#include "Core/RuntimeBatchLowering.h"
#include "S0_Workload/WorkloadConverter.h"

#include <cstdlib>
#include <stdexcept>
#include <unordered_map>
#include <utility>

namespace TileSim::Core {

SubsystemExecutionRequest layer_detail::with_selected_runtime_input(const SubsystemExecutionRequest& input) {
    SubsystemExecutionRequest selected = input;
    if (input.range.from_subsystem == SubsystemId::S0) {
        selected.s1_trace = TileSim::Workload::WorkloadToRuntimeTraceConverter().convert(input.s0_trace);
    } else if (input.range.from_subsystem != SubsystemId::S1) {
        selected.s1_trace = {};
    }
    return selected;
}

namespace {

struct RuntimeScenarioBuildResult {
    Fabric::ScenarioSpec scenario;
    ResourceConvergenceReport resource_convergence_report;
    S1RuntimeEventTrace runtime_event_trace;
    S3MemoryEventSummary memory_event_summary;
    S4DeviceTaskSummary device_task_summary;
    S5CollectivePhaseSummary collective_phase_summary;
    std::string first_execution_phase;
    uint64_t s2_node_count = 0;
    bool has_memory_event_summary = false;
    bool has_device_task_summary = false;
    bool has_collective_phase_summary = false;
};

struct ResourceScenarioBuildResult {
    Fabric::ScenarioSpec scenario;
    ResourceConvergenceReport resource_convergence_report;
    S3MemoryEventSummary memory_event_summary;
    S4DeviceTaskSummary device_task_summary;
    S5CollectivePhaseSummary collective_phase_summary;
    bool has_memory_event_summary = false;
    bool has_device_task_summary = false;
    bool has_collective_phase_summary = false;
};

void append_fabric_backpressure_feedback(S1RuntimeEventTrace& trace,
                                         const Fabric::SimulationReport& report) {
    if (trace.events.empty() || report.timeline.empty()) {
        return;
    }

    const Fabric::ExecutionRecord* selected_record = nullptr;
    double selected_delay_us = 0.0;
    std::string selected_delay_kind;
    for (const auto& record : report.timeline) {
        const double queue_delay_us = static_cast<double>(record.queue_delay_ps) / 1e6;
        const double congestion_delay_us = static_cast<double>(record.congestion_delay_ps) / 1e6;
        const bool queue_dominates = queue_delay_us >= congestion_delay_us;
        const double dominant_delay_us = queue_dominates ? queue_delay_us : congestion_delay_us;
        if (dominant_delay_us <= 0.0) {
            continue;
        }
        if (selected_record == nullptr || dominant_delay_us >= selected_delay_us) {
            selected_record = &record;
            selected_delay_us = dominant_delay_us;
            selected_delay_kind = queue_dominates ? "queue_delay" : "congestion_delay";
        }
    }
    if (selected_record == nullptr) {
        return;
    }

    const auto& previous = trace.events.back();
    S1RuntimeEvent feedback_event;
    feedback_event.event_id = "runtime-fabric-feedback::" +
                              std::to_string(previous.logical_step + 1);
    feedback_event.kind = RuntimeEventKind::FabricBackpressure;
    feedback_event.request_id = layer_detail::normalize_fabric_request_id(selected_record->request_id);
    feedback_event.batch_id = selected_record->phase_id;
    feedback_event.event_time_ps = std::max(previous.event_time_ps, selected_record->finish_time_ps);
    feedback_event.logical_step = previous.logical_step + 1;
    feedback_event.kv_tokens = previous.kv_tokens;
    feedback_event.active_requests = previous.active_requests;
    feedback_event.detail =
        "fabric_backpressure:domain=" + selected_record->domain_id +
        ":kind=" + selected_delay_kind +
        ":delay_us=" + std::to_string(selected_delay_us) +
        ":recommended_scheduler=fabric_backpressure_aware" +
        ":recommended_action=prefer_decode_throttle_prefill" +
        ":recommended_prefill_batch_limit=1";
    trace.events.push_back(feedback_event);
}

S1RuntimeTrace adapt_trace_for_fabric_backpressure_policy(const S1RuntimeTrace& trace,
                                                          const S1RuntimeEventSummary& summary) {
    S1RuntimeTrace adapted_trace = trace;
    adapted_trace.policy.batch_scheduler = summary.fabric_backpressure_recommended_scheduler;
    adapted_trace.policy.fabric_backpressure_active = true;
    adapted_trace.policy.fabric_backpressure_delay_us =
        summary.fabric_backpressure_recommended_prefill_batch_limit > 0 ? 1.0 : 0.0;
    adapted_trace.policy.fabric_backpressure_throttle_threshold_us =
        adapted_trace.policy.fabric_backpressure_delay_us;
    adapted_trace.policy.fabric_backpressure_prefill_batch_limit =
        summary.fabric_backpressure_recommended_prefill_batch_limit == 0
            ? 1
            : summary.fabric_backpressure_recommended_prefill_batch_limit;
    return adapted_trace;
}

bool can_apply_fabric_backpressure_policy(const S1RuntimeTrace& trace,
                                          const S1RuntimeEventSummary& summary) {
    return summary.has_fabric_backpressure_policy_recommendation &&
           !summary.fabric_backpressure_recommended_scheduler.empty() &&
           !trace.requests.empty();
}

void apply_fabric_backpressure_policy_preview(const S1RuntimeTrace& trace,
                                              S1RuntimeEventSummary& summary) {
    if (!can_apply_fabric_backpressure_policy(trace, summary)) {
        return;
    }

    const S1RuntimeTrace adapted_trace = adapt_trace_for_fabric_backpressure_policy(trace, summary);

    RuntimeBatchLowering lowering;
    const S2ExecutionTrace preview = lowering.lower(adapted_trace);
    if (preview.nodes.empty()) {
        return;
    }

    summary.has_fabric_backpressure_policy_application = true;
    summary.fabric_backpressure_applied_scheduler = adapted_trace.policy.batch_scheduler;
    summary.fabric_backpressure_applied_first_execution_phase = preview.nodes.front().execution_phase;
    summary.fabric_backpressure_applied_s2_node_count = static_cast<uint64_t>(preview.nodes.size());
}

Fabric::ScenarioSpec build_scenario_from_s5(const SubsystemExecutionRequest& request,
                                            const std::unordered_map<std::string, uint64_t>* release_times = nullptr) {
    Fabric::ScenarioSpec scenario;
    scenario.scenario_name = "dev_s5_to_s6";
    scenario.topology = request.topology;
    for (const auto& phase : request.s5_trace.phases) {
        Fabric::RequestSpec req;
        req.request_id = phase.collective_id.empty() ? phase.phase_id : phase.collective_id;
        req.batch_id = phase.phase_id;
        req.phase = phase.execution_phase.empty() ? "collective" : phase.execution_phase;
        req.collective_type = phase.collective_type;
        req.message_size_bytes = static_cast<size_t>(phase.message_size_bytes);
        req.tp_degree = phase.tp_degree > 0 ? phase.tp_degree : static_cast<int>(phase.participants.size());
        req.participants = phase.participants;
        if (release_times != nullptr) {
            auto release_it = release_times->find(phase.dependency_phase_id);
            if (release_it == release_times->end()) {
                release_it = release_times->find(phase.phase_id);
            }
            if (release_it != release_times->end()) {
                req.release_time_ps = release_it->second;
            }
        }
        scenario.requests.push_back(req);
    }
    return scenario;
}

struct S2PhaseDependencyResolution {
    std::string phase_id;
    std::string dependency_kind = "none";
};

S2PhaseDependencyResolution resolve_s2_phase_dependency(
    const std::unordered_map<std::string, std::string>& node_terminal_phase_ids,
    const S2ExecutionNode& node,
    const S2CollectiveAnnotation& collective,
    const std::string& previous_phase_id_within_node) {
    S2PhaseDependencyResolution resolution;
    if (!previous_phase_id_within_node.empty()) {
        resolution.phase_id = previous_phase_id_within_node;
        resolution.dependency_kind = "intra_node_sequence";
        return resolution;
    }

    if (!collective.dependency_node_id.empty()) {
        auto dependency_it = node_terminal_phase_ids.find(collective.dependency_node_id);
        if (dependency_it != node_terminal_phase_ids.end()) {
            resolution.phase_id = dependency_it->second;
            resolution.dependency_kind = "inter_node_dependency";
            return resolution;
        }
    }

    for (auto dependency_it = node.dependencies.rbegin(); dependency_it != node.dependencies.rend(); ++dependency_it) {
        auto phase_it = node_terminal_phase_ids.find(*dependency_it);
        if (phase_it != node_terminal_phase_ids.end()) {
            resolution.phase_id = phase_it->second;
            resolution.dependency_kind = "inter_node_dependency";
            return resolution;
        }
    }

    return resolution;
}

} // namespace

S5CollectiveTrace lower_s2_execution_to_s5_trace(const S2ExecutionTrace& s2_trace) {
    S5CollectiveTrace trace;
    trace.trace_name = s2_trace.trace_name.empty() ? "s2_execution::s5_collective" : s2_trace.trace_name + "::s5_collective";
    trace.trace_provenance = s2_trace.trace_provenance;
    trace.trace_provenance.trace_kind = "s5_collective";

    std::unordered_map<std::string, std::string> node_terminal_phase_ids;
    for (const auto& node : s2_trace.nodes) {
        std::string previous_phase_id_within_node;
        for (size_t collective_index = 0; collective_index < node.collectives.size(); ++collective_index) {
            const auto& collective = node.collectives[collective_index];
            S5CollectiveTracePhase phase;
            phase.phase_id = node.node_id + "::collective_" + std::to_string(collective_index);
            phase.collective_id = collective.collective_id.empty() ? node.node_id : collective.collective_id;
            phase.collective_type = collective.collective_type;
            phase.domain_id = "s2_lowered";
            phase.module_binding = "s2_to_s5_lowering";
            phase.message_size_bytes = collective.message_size_bytes;
            phase.participants = collective.participants;
            const auto dependency = resolve_s2_phase_dependency(
                node_terminal_phase_ids, node, collective, previous_phase_id_within_node);
            phase.dependency_phase_id = dependency.phase_id;
            phase.dependency_kind = dependency.dependency_kind;
            phase.source_node_id = node.node_id;
            const std::string fallback_execution_phase =
                node.execution_phase.empty() ? node.op_type : node.execution_phase;
            phase.execution_phase =
                collective.execution_phase.empty() ? fallback_execution_phase : collective.execution_phase;
            phase.parallelism_kind =
                collective.parallelism_kind.empty() ? node.parallelism_kind : collective.parallelism_kind;
            if (phase.parallelism_kind.empty()) {
                phase.parallelism_kind =
                    collective.tp_degree > 1 || collective.participants.size() > 1 ? "tensor_parallel" : "single_device";
            }
            const std::string fallback_execution_group_id =
                node.execution_group_id.empty() ? node.node_id : node.execution_group_id;
            phase.execution_group_id =
                collective.execution_group_id.empty() ? fallback_execution_group_id : collective.execution_group_id;
            phase.tp_degree = collective.tp_degree > 0
                ? collective.tp_degree
                : static_cast<int>(collective.participants.size());
            trace.phases.push_back(phase);
            previous_phase_id_within_node = phase.phase_id;
            node_terminal_phase_ids[node.node_id] = phase.phase_id;
        }
    }
    return trace;
}

namespace {

ResourceScenarioBuildResult build_scenario_from_s2(
    const SubsystemExecutionRequest& request,
    const std::unordered_map<std::string, uint64_t>* release_times) {
    SubsystemExecutionRequest lowered_request = request;
    lowered_request.s5_trace = lower_s2_execution_to_s5_trace(request.s2_trace);
    std::unordered_map<std::string, uint64_t> lowered_release_times;
    const std::unordered_map<std::string, uint64_t>* effective_release_times = release_times;
    if (release_times != nullptr) {
        lowered_release_times = *release_times;
        for (const auto& phase : lowered_request.s5_trace.phases) {
            const std::string collective_suffix = "::collective_";
            const size_t node_suffix_pos = phase.phase_id.find(collective_suffix);
            if (node_suffix_pos == std::string::npos) {
                continue;
            }
            const std::string node_id = phase.phase_id.substr(0, node_suffix_pos);
            auto release_it = release_times->find(node_id);
            if (release_it != release_times->end()) {
                lowered_release_times[phase.phase_id] = release_it->second;
            }
        }
        effective_release_times = &lowered_release_times;
    }
    ResourceConvergenceInput convergence_input;
    const auto s3_trace = lower_s2_execution_to_s3_trace(request.s2_trace);
    const auto s4_trace = lower_s2_execution_to_s4_trace(request.s2_trace);
    convergence_input.s3_trace = s3_trace;
    convergence_input.s4_trace = s4_trace;
    convergence_input.s5_trace = lowered_request.s5_trace;
    convergence_input.topology = request.topology;
    convergence_input.scenario_name = "dev_s2_to_s6";
    if (effective_release_times != nullptr) {
        convergence_input.release_times = *effective_release_times;
    }
    const auto convergence_result = converge_resource_semantics_to_s6(convergence_input);
    ResourceScenarioBuildResult result;
    result.scenario = convergence_result.scenario;
    result.resource_convergence_report = convergence_result.report;
    result.memory_event_summary = summarize(s3_trace);
    result.device_task_summary = summarize(s4_trace);
    result.collective_phase_summary = summarize(convergence_input.s5_trace);
    result.has_memory_event_summary = true;
    result.has_device_task_summary = true;
    result.has_collective_phase_summary = true;
    return result;
}

RuntimeScenarioBuildResult build_scenario_from_s1(const SubsystemExecutionRequest& request) {
    RuntimeBatchLowering lowering;
    auto lowering_result = lowering.lower_with_events(request.s1_trace);
    SubsystemExecutionRequest lowered_request = request;
    lowered_request.s2_trace = lowering_result.s2_trace;
    std::unordered_map<std::string, uint64_t> release_times;
    for (const auto& event : lowering_result.event_trace.events) {
        if (event.kind != RuntimeEventKind::BatchIssue || event.batch_id.empty()) {
            continue;
        }
        release_times[event.batch_id] = event.event_time_ps;
    }
    RuntimeScenarioBuildResult result;
    if (lowering_result.s2_trace.nodes.empty()) {
        result.scenario.scenario_name = "dev_s1_to_s6_event_only";
        result.runtime_event_trace = std::move(lowering_result.event_trace);
        return result;
    }
    const auto resource_result = build_scenario_from_s2(lowered_request, &release_times);
    result.scenario = resource_result.scenario;
    result.scenario.scenario_name = "dev_s1_to_s6";
    result.resource_convergence_report = resource_result.resource_convergence_report;
    result.memory_event_summary = resource_result.memory_event_summary;
    result.device_task_summary = resource_result.device_task_summary;
    result.collective_phase_summary = resource_result.collective_phase_summary;
    result.has_memory_event_summary = resource_result.has_memory_event_summary;
    result.has_device_task_summary = resource_result.has_device_task_summary;
    result.has_collective_phase_summary = resource_result.has_collective_phase_summary;
    result.s2_node_count = static_cast<uint64_t>(lowering_result.s2_trace.nodes.size());
    result.first_execution_phase = lowering_result.s2_trace.nodes.front().execution_phase;
    result.runtime_event_trace = std::move(lowering_result.event_trace);
    return result;
}

void apply_fabric_backpressure_policy_live_window(const SubsystemExecutionRequest& request,
                                                  S1RuntimeEventSummary& summary) {
    if (!can_apply_fabric_backpressure_policy(request.s1_trace, summary)) {
        return;
    }

    SubsystemExecutionRequest adapted_request = request;
    adapted_request.s1_trace = adapt_trace_for_fabric_backpressure_policy(request.s1_trace, summary);
    const auto scenario_result = build_scenario_from_s1(adapted_request);
    Fabric::AstraStyleEventExecutor executor;
    const auto fabric_report = executor.run(scenario_result.scenario);
    if (scenario_result.s2_node_count == 0 || fabric_report.timeline.empty()) {
        return;
    }

    summary.has_fabric_backpressure_live_window_application = true;
    summary.fabric_backpressure_live_window_scheduler = adapted_request.s1_trace.policy.batch_scheduler;
    summary.fabric_backpressure_live_window_first_execution_phase = scenario_result.first_execution_phase;
    summary.fabric_backpressure_live_window_s2_node_count = scenario_result.s2_node_count;
    summary.fabric_backpressure_live_window_fabric_record_count =
        static_cast<uint64_t>(fabric_report.timeline.size());
}

Fabric::ScenarioSpec build_scenario_from_s2_kernel(const SubsystemExecutionRequest& request) {
    SubsystemExecutionRequest lowered_request = request;
    lowered_request.s5_trace.trace_name =
        request.s2_kernel_trace.trace_name.empty() ? "s2_kernel::s5_collective" : request.s2_kernel_trace.trace_name + "::s5_collective";
    lowered_request.s5_trace.trace_provenance = request.s2_kernel_trace.trace_provenance;
    lowered_request.s5_trace.trace_provenance.trace_kind = "s5_collective";
    S2CollectiveLowering lowering;
    const auto lowered_requests = lowering.lower(request.s2_kernel_trace);
    for (size_t request_index = 0; request_index < lowered_requests.size(); ++request_index) {
        const auto& lowered_request_spec = lowered_requests[request_index];
        S5CollectiveTracePhase phase;
        phase.phase_id = lowered_request_spec.batch_id.empty()
            ? "kernel_collective_" + std::to_string(request_index)
            : lowered_request_spec.batch_id + "::collective_" + std::to_string(request_index);
        phase.collective_id = lowered_request_spec.request_id;
        phase.collective_type = lowered_request_spec.collective_type;
        phase.domain_id = "s2_kernel_lowered";
        phase.module_binding = "s2_kernel_to_s5_lowering";
        phase.message_size_bytes = static_cast<uint64_t>(lowered_request_spec.message_size_bytes);
        phase.participants = lowered_request_spec.participants;
        phase.dependency_phase_id = lowered_request_spec.batch_id;
        phase.dependency_kind = lowered_request_spec.batch_id.empty() ? "none" : "kernel_launch_dependency";
        phase.execution_phase = lowered_request_spec.phase;
        phase.parallelism_kind = lowered_request_spec.tp_degree > 1 ? "tensor_parallel" : "single_device";
        phase.execution_group_id = lowered_request_spec.batch_id;
        phase.tp_degree = lowered_request_spec.tp_degree;
        phase.source_node_id = lowered_request_spec.batch_id.empty()
            ? lowered_request_spec.request_id
            : lowered_request_spec.batch_id;
        lowered_request.s5_trace.phases.push_back(phase);
    }
    Fabric::ScenarioSpec scenario = build_scenario_from_s5(lowered_request);
    scenario.scenario_name = "dev_s2_kernel_to_s6";
    return scenario;
}

SubsystemExecutionResult execute_runtime_scenario(const SubsystemExecutionRequest& request,
                                                  const RuntimeScenarioBuildResult& scenario_result) {
    Fabric::AstraStyleEventExecutor executor;
    SubsystemExecutionResult result;
    if (request.defer_fabric_execution_to_s7) {
        result.fabric_report.scenario_name = scenario_result.scenario.scenario_name;
    } else {
        result.fabric_report = executor.run(scenario_result.scenario);
    }
    result.resource_convergence_report = scenario_result.resource_convergence_report;
    result.has_resource_convergence_report = true;
    result.memory_event_summary = scenario_result.memory_event_summary;
    result.device_task_summary = scenario_result.device_task_summary;
    result.collective_phase_summary = scenario_result.collective_phase_summary;
    result.has_memory_event_summary = scenario_result.has_memory_event_summary;
    result.has_device_task_summary = scenario_result.has_device_task_summary;
    result.has_collective_phase_summary = scenario_result.has_collective_phase_summary;
    result.runtime_event_trace = scenario_result.runtime_event_trace;
    layer_detail::refresh_runtime_feedback(request, result,
        request.defer_fabric_execution_to_s7 ? nullptr : &result.fabric_report);
    result.has_runtime_event_trace = true;
    return result;
}

} // namespace

void layer_detail::refresh_runtime_feedback(const SubsystemExecutionRequest& request,
                              SubsystemExecutionResult& result,
                              const Fabric::SimulationReport* completed_fabric) {
    // The host owns the network timeline if the adapter deferred execution.
    if (completed_fabric != nullptr) {
        append_fabric_backpressure_feedback(result.runtime_event_trace, *completed_fabric);
    }
    result.runtime_event_summary = summarize(result.runtime_event_trace);
    apply_fabric_backpressure_policy_preview(request.s1_trace, result.runtime_event_summary);
    apply_fabric_backpressure_policy_live_window(request, result.runtime_event_summary);
    result.runtime_request_summaries = summarize_by_request(result.runtime_event_trace);
}

bool DevS5ToS6Adapter::supports(const SimulationRange& range) const {
    return range.mode == ExecutionMode::Dev &&
           range.from_subsystem == SubsystemId::S5 &&
           range.to_subsystem == SubsystemId::S6;
}

SubsystemExecutionResult DevS5ToS6Adapter::execute(const SubsystemExecutionRequest& request) {
    Fabric::AstraStyleEventExecutor executor;
    SubsystemExecutionResult result;
    result.fabric_report = executor.run(build_scenario_from_s5(request));
    result.collective_phase_summary = summarize(request.s5_trace);
    result.has_collective_phase_summary = true;
    return result;
}

bool DevS0ToS6Adapter::supports(const SimulationRange& range) const {
    return range.mode == ExecutionMode::Dev &&
           range.from_subsystem == SubsystemId::S0 &&
           range.to_subsystem == SubsystemId::S6;
}

SubsystemExecutionResult DevS0ToS6Adapter::execute(const SubsystemExecutionRequest& input) {
    const auto request = layer_detail::with_selected_runtime_input(input);
    auto scenario = build_scenario_from_s1(request);
    scenario.scenario.scenario_name = "dev_s0_to_s6";
    return execute_runtime_scenario(request, scenario);
}


bool DevS0ToS1Adapter::supports(const SimulationRange& range) const {
    return range.mode == ExecutionMode::Dev &&
           range.from_subsystem == SubsystemId::S0 &&
           (range.to_subsystem == SubsystemId::S1 || range.to_subsystem == SubsystemId::S2 ||
            range.to_subsystem == SubsystemId::S3 || range.to_subsystem == SubsystemId::S4 ||
            range.to_subsystem == SubsystemId::S5);
}

SubsystemExecutionResult DevS0ToS1Adapter::execute(const SubsystemExecutionRequest& request) {
    TileSim::Workload::WorkloadToRuntimeTraceConverter converter;
    const auto runtime_trace = converter.convert(request.s0_trace);
    if (request.range.to_subsystem != SubsystemId::S1) {
        auto downstream = request;
        downstream.range.from_subsystem = SubsystemId::S1;
        downstream.s1_trace = runtime_trace;
        return DevS1ToS2Adapter().execute(downstream);
    }
    SubsystemExecutionResult result;
    result.fabric_report.scenario_name = runtime_trace.trace_name.empty()
        ? "dev_s0_to_s1"
        : runtime_trace.trace_name;
    return result;
}

bool DevS2ToS6Adapter::supports(const SimulationRange& range) const {
    return range.mode == ExecutionMode::Dev &&
           range.from_subsystem == SubsystemId::S2 &&
           range.to_subsystem == SubsystemId::S6;
}

SubsystemExecutionResult DevS2ToS6Adapter::execute(const SubsystemExecutionRequest& request) {
    Fabric::AstraStyleEventExecutor executor;
    SubsystemExecutionResult result;
    if (!request.s2_trace.nodes.empty()) {
        const auto scenario_result = build_scenario_from_s2(request, nullptr);
        if (request.defer_fabric_execution_to_s7) {
            result.fabric_report.scenario_name = scenario_result.scenario.scenario_name;
        } else {
            result.fabric_report = executor.run(scenario_result.scenario);
        }
        result.resource_convergence_report = scenario_result.resource_convergence_report;
        result.has_resource_convergence_report = true;
        result.memory_event_summary = scenario_result.memory_event_summary;
        result.device_task_summary = scenario_result.device_task_summary;
        result.collective_phase_summary = scenario_result.collective_phase_summary;
        result.has_memory_event_summary = scenario_result.has_memory_event_summary;
        result.has_device_task_summary = scenario_result.has_device_task_summary;
        result.has_collective_phase_summary = scenario_result.has_collective_phase_summary;
    } else {
        result.fabric_report = executor.run(build_scenario_from_s2_kernel(request));
    }
    return result;
}


bool DevS2ToS5Adapter::supports(const SimulationRange& range) const {
    return range.mode == ExecutionMode::Dev &&
           range.from_subsystem == SubsystemId::S2 &&
           (range.to_subsystem == SubsystemId::S3 || range.to_subsystem == SubsystemId::S4 ||
            range.to_subsystem == SubsystemId::S5);
}

SubsystemExecutionResult DevS2ToS5Adapter::execute(const SubsystemExecutionRequest& request) {
    SubsystemExecutionResult result;
    // Peer resource boundaries are independent projections, never a fictitious linear chain.
    if (request.range.to_subsystem == SubsystemId::S3) {
        const auto trace = lower_s2_execution_to_s3_trace(request.s2_trace);
        result.fabric_report.scenario_name = trace.trace_name;
        result.memory_event_summary = summarize(trace);
        result.has_memory_event_summary = true;
        return result;
    }
    if (request.range.to_subsystem == SubsystemId::S4) {
        const auto trace = lower_s2_execution_to_s4_trace(request.s2_trace);
        result.fabric_report.scenario_name = trace.trace_name;
        result.device_task_summary = summarize(trace);
        result.has_device_task_summary = true;
        return result;
    }
    const auto collective_trace = lower_s2_execution_to_s5_trace(request.s2_trace);
    result.collective_phase_summary = summarize(collective_trace);
    result.has_collective_phase_summary = true;
    result.fabric_report.scenario_name = collective_trace.trace_name.empty()
        ? "dev_s2_to_s5"
        : collective_trace.trace_name;
    return result;
}

bool DevS1ToS6Adapter::supports(const SimulationRange& range) const {
    return range.mode == ExecutionMode::Dev &&
           range.from_subsystem == SubsystemId::S1 &&
           range.to_subsystem == SubsystemId::S6;
}

SubsystemExecutionResult DevS1ToS6Adapter::execute(const SubsystemExecutionRequest& request) {
    return execute_runtime_scenario(request, build_scenario_from_s1(request));
}



bool DevS1ToS2Adapter::supports(const SimulationRange& range) const {
    return range.mode == ExecutionMode::Dev &&
           range.from_subsystem == SubsystemId::S1 &&
           (range.to_subsystem == SubsystemId::S2 || range.to_subsystem == SubsystemId::S3 ||
            range.to_subsystem == SubsystemId::S4 || range.to_subsystem == SubsystemId::S5);
}

SubsystemExecutionResult DevS1ToS2Adapter::execute(const SubsystemExecutionRequest& request) {
    RuntimeBatchLowering lowering;
    const auto lowering_result = lowering.lower_with_events(request.s1_trace);
    SubsystemExecutionResult result;
    if (request.range.to_subsystem != SubsystemId::S2) {
        auto downstream = request;
        downstream.range.from_subsystem = SubsystemId::S2;
        downstream.s2_trace = lowering_result.s2_trace;
        result = DevS2ToS5Adapter().execute(downstream);
    } else {
        result.fabric_report.scenario_name = lowering_result.s2_trace.trace_name.empty()
            ? "dev_s1_to_s2" : lowering_result.s2_trace.trace_name;
    }
    result.runtime_event_trace = lowering_result.event_trace;
    result.runtime_event_summary = summarize(result.runtime_event_trace);
    result.runtime_request_summaries = summarize_by_request(result.runtime_event_trace);
    result.has_runtime_event_trace = true;
    return result;
}

bool DevResourceToS6Adapter::supports(const SimulationRange& range) const {
    return range.mode == ExecutionMode::Dev &&
           (range.from_subsystem == SubsystemId::S3 || range.from_subsystem == SubsystemId::S4) &&
           range.to_subsystem == SubsystemId::S6;
}

SubsystemExecutionResult DevResourceToS6Adapter::execute(const SubsystemExecutionRequest& request) {
    SubsystemExecutionResult result;
    result.fabric_report.scenario_name = request.range.from_subsystem == SubsystemId::S3
        ? request.s3_trace.trace_name
        : request.s4_trace.trace_name;
    if (request.range.from_subsystem == SubsystemId::S3) {
        result.memory_event_summary = summarize(request.s3_trace);
        result.has_memory_event_summary = true;
    }
    if (request.range.from_subsystem == SubsystemId::S4) {
        result.device_task_summary = summarize(request.s4_trace);
        result.has_device_task_summary = true;
    }
    if (result.fabric_report.scenario_name.empty()) {
        result.fabric_report.scenario_name = to_string(request.range.from_subsystem) + "_resource_boundary";
    }
    return result;
}

bool RealAstraSimAdapter::supports(const SimulationRange& range) const {
    const bool supported_range =
        (range.from_subsystem == SubsystemId::S1 && range.to_subsystem == SubsystemId::S6) ||
        (range.from_subsystem == SubsystemId::S5 && range.to_subsystem == SubsystemId::S6) ||
        (range.from_subsystem == SubsystemId::S2 && range.to_subsystem == SubsystemId::S6);
    return range.mode == ExecutionMode::Real && supported_range;
}

bool RealAstraSimAdapter::is_real_mode_available(std::string& reason) {
    const char* astra_bin = std::getenv("TILESIM_ASTRA_SIM_BIN");
    const char* chakra_root = std::getenv("TILESIM_CHAKRA_ROOT");
    if (astra_bin == nullptr || std::string(astra_bin).empty()) {
        reason = "TILESIM_ASTRA_SIM_BIN is not set";
        return false;
    }
    if (chakra_root == nullptr || std::string(chakra_root).empty()) {
        reason = "TILESIM_CHAKRA_ROOT is not set";
        return false;
    }
    reason.clear();
    return true;
}

SubsystemExecutionResult RealAstraSimAdapter::execute(const SubsystemExecutionRequest& request) {
    std::string reason;
    if (!is_real_mode_available(reason)) {
        throw std::runtime_error("real mode unavailable: " + reason);
    }

    SubsystemExecutionResult result;
    result.fabric_report.scenario_name = "real_mode_not_yet_bound";
    result.fabric_report.fallback_reasons.push_back("upstream_astra_execution_not_configured");
    if (request.range.from_subsystem == SubsystemId::S1) {
        result.fabric_report.fallback_reasons.push_back("expected real S1 runtime trace handoff");
    } else if (request.range.from_subsystem == SubsystemId::S5) {
        result.fabric_report.fallback_reasons.push_back("expected real S5 collective trace handoff");
    } else {
        result.fabric_report.fallback_reasons.push_back("expected real S2 execution trace handoff");
    }
    throw std::runtime_error("real mode wiring is enabled but ASTRA-sim handoff is not configured in this workspace");
}

std::unique_ptr<ISubsystemAdapter> SubsystemAdapterFactory::create(const SimulationRange& range) {
    std::unique_ptr<ISubsystemAdapter> adapter;
    if (range.mode == ExecutionMode::Real) {
        adapter = std::make_unique<RealAstraSimAdapter>();
        if (adapter->supports(range)) return adapter;
    }
    adapter = std::make_unique<DevS5ToS6Adapter>();
    if (adapter->supports(range)) return adapter;
    adapter = std::make_unique<DevS0ToS6Adapter>();
    if (adapter->supports(range)) return adapter;
    adapter = std::make_unique<DevS0ToS1Adapter>();
    if (adapter->supports(range)) return adapter;
    adapter = std::make_unique<DevS1ToS6Adapter>();
    if (adapter->supports(range)) return adapter;
    adapter = std::make_unique<DevS1ToS2Adapter>();
    if (adapter->supports(range)) return adapter;
    adapter = std::make_unique<DevS2ToS5Adapter>();
    if (adapter->supports(range)) return adapter;
    adapter = std::make_unique<DevS2ToS6Adapter>();
    if (adapter->supports(range)) return adapter;
    adapter = std::make_unique<DevResourceToS6Adapter>();
    if (adapter->supports(range)) return adapter;
    throw std::runtime_error("no adapter for range " + to_string(range.from_subsystem) + " -> " + to_string(range.to_subsystem) +
                             " in mode " + to_string(range.mode));
}

SubsystemExecutionResult RangeExecutor::execute(const SubsystemExecutionRequest& input) const {
    const auto request = layer_detail::with_selected_runtime_input(input);
    const auto &runtime = request.s1_trace.policy;
    if (!request.s1_trace.dense_execution.enabled() &&
        (runtime.runtime_prefill_service_ps || runtime.runtime_decode_service_ps ||
         runtime.runtime_prefill_dispatch_ps || runtime.runtime_decode_dispatch_ps ||
         runtime.request_boundary_cost.enabled()))
        throw std::runtime_error("RUNTIME_SERVICE_REQUIRES_DENSE_DES");
    if (!request.iteration_event_program.empty())
        throw std::runtime_error("TRACE_ITERATION_EVENTS_REQUIRE_DENSE_RUNTIME");
    if ((request.range.from_subsystem == SubsystemId::S0 && request.s0_trace.dense_execution.enabled()) ||
        (request.range.from_subsystem == SubsystemId::S1 && request.s1_trace.dense_execution.enabled()))
        throw std::runtime_error("DENSE_HOST_REQUIRED: execute model timing through S7Host");
    std::unique_ptr<ISubsystemAdapter> adapter = SubsystemAdapterFactory::create(request.range);
    auto result = adapter->execute(request);
    result.range_fidelity_resolution = resolve_range_fidelity(request.range, request.requested_fidelity_tier);
    result.has_range_fidelity_resolution = true;
    return result;
}

} // namespace TileSim::Core
