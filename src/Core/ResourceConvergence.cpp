#include "Core/ResourceConvergence.h"

#include <cmath>
#include <stdexcept>
#include <set>
#include <unordered_map>

namespace TileSim {
namespace Core {

namespace {

TileSim::Fabric::SimTime us_to_ps(const double latency_us) {
    if (latency_us <= 0.0) {
        return 0;
    }
    return static_cast<TileSim::Fabric::SimTime>(std::ceil(latency_us * 1e6));
}

std::string node_id_from_phase_id(const std::string& phase_id) {
    const std::string suffix = "::collective_";
    const size_t suffix_pos = phase_id.find(suffix);
    if (suffix_pos == std::string::npos) {
        return "";
    }
    return phase_id.substr(0, suffix_pos);
}

std::unordered_map<std::string, const S3MemoryTraceEvent*> index_s3_events_by_node(
    const S3MemoryTrace& trace) {
    std::unordered_map<std::string, const S3MemoryTraceEvent*> index;
    for (const auto& event : trace.events) {
        if (event.node_id.empty() || event.operation == "kv_handoff") {
            continue;
        }
        index[event.node_id] = &event;
    }
    return index;
}

std::unordered_map<std::string, const S4DeviceTraceTask*> index_s4_tasks_by_node(
    const S4DeviceTrace& trace) {
    std::unordered_map<std::string, const S4DeviceTraceTask*> index;
    for (const auto& task : trace.tasks) {
        if (!task.node_id.empty()) {
            index[task.node_id] = &task;
        }
    }
    return index;
}


std::vector<const S3MemoryTraceEvent*> collect_pd_handoff_events(const S3MemoryTrace& trace) {
    std::vector<const S3MemoryTraceEvent*> events;
    for (const auto& event : trace.events) {
        if (event.operation == "kv_handoff") {
            events.push_back(&event);
        }
    }
    return events;
}

std::vector<std::string> devices_for_group(const TileSim::Fabric::TopologySpec& topology,
                                           const std::string& group_id) {
    std::vector<std::string> devices;
    if (group_id.empty()) {
        return devices;
    }
    for (const auto& device : topology.devices) {
        if (device.group_id == group_id) {
            devices.push_back(device.device_id);
        }
    }
    return devices;
}

std::vector<std::string> merged_handoff_participants(const TileSim::Fabric::TopologySpec& topology,
                                                     const S3MemoryTraceEvent& event) {
    std::vector<std::string> participants;
    std::set<std::string> seen;
    auto add_group = [&](const std::string& group_id) {
        for (const auto& device_id : devices_for_group(topology, group_id)) {
            if (seen.insert(device_id).second) {
                participants.push_back(device_id);
            }
        }
    };
    add_group(event.source_placement_group_id);
    add_group(event.destination_placement_group_id);
    if (participants.empty()) {
        for (const auto& device : topology.devices) {
            if (seen.insert(device.device_id).second) {
                participants.push_back(device.device_id);
            }
        }
    }
    return participants;
}

TileSim::Fabric::RequestSpec build_pd_handoff_request(
    const S3MemoryTraceEvent& event,
    const TileSim::Fabric::TopologySpec& topology,
    const std::unordered_map<std::string, uint64_t>& release_times) {
    TileSim::Fabric::RequestSpec req;
    req.request_id = event.handoff_id.empty() ? event.event_id : event.handoff_id;
    req.batch_id = event.event_id;
    req.phase = "kv_handoff";
    req.collective_type = "KVHandoff";
    req.message_size_bytes = static_cast<size_t>(event.memory_bytes);
    req.participants = merged_handoff_participants(topology, event);
    req.tp_degree = req.participants.empty() ? 1 : static_cast<int>(req.participants.size());
    auto release_it = release_times.find(event.event_id);
    if (release_it == release_times.end()) {
        release_it = release_times.find(event.node_id);
    }
    req.release_time_ps = release_it == release_times.end() ? 0 : release_it->second;
    req.memory_latency_ps = us_to_ps(event.estimated_latency_us);

    req.resource_annotations["transfer_kind"] = "pd_kv_handoff";
    req.resource_annotations["not_s5_collective"] = "true";
    req.resource_annotations["s2_node_id"] = event.node_id;
    req.resource_annotations["s3_event_id"] = event.event_id;
    req.resource_annotations["s3_operation"] = event.operation;
    req.resource_annotations["s3_kv_tokens"] = std::to_string(event.kv_tokens);
    req.resource_annotations["s3_memory_bytes"] = std::to_string(event.memory_bytes);
    req.resource_annotations["s3_estimated_latency_us"] = std::to_string(event.estimated_latency_us);
    req.resource_annotations["s3_match_status"] = "matched";
    req.resource_annotations["s4_task_id"] = "not_applicable";
    req.resource_annotations["s4_device_profile"] = "not_applicable";
    req.resource_annotations["s4_match_status"] = "not_applicable";
    req.resource_annotations["s5_phase_id"] = "not_applicable";
    req.resource_annotations["s5_collective_id"] = "not_applicable";
    req.resource_annotations["s5_match_status"] = "not_applicable";
    req.resource_annotations["resource_convergence_status"] = "complete";
    req.resource_annotations["pd_handoff_id"] = event.handoff_id;
    req.resource_annotations["pd_disaggregation_group_id"] = event.disaggregation_group_id;
    req.resource_annotations["pd_source_placement_group_id"] = event.source_placement_group_id;
    req.resource_annotations["pd_destination_placement_group_id"] = event.destination_placement_group_id;
    req.resource_annotations["pd_handoff_dependency_event_id"] = event.dependency_event_id;
    return req;
}

uint64_t resolve_release_time_ps(const S5CollectiveTracePhase& phase,
                                 const std::unordered_map<std::string, uint64_t>& release_times) {
    auto release_it = release_times.find(phase.dependency_phase_id);
    if (release_it == release_times.end()) {
        release_it = release_times.find(phase.phase_id);
    }
    if (release_it == release_times.end()) {
        const std::string node_id = node_id_from_phase_id(phase.phase_id);
        if (!node_id.empty()) {
            release_it = release_times.find(node_id);
        }
    }
    return release_it == release_times.end() ? 0 : release_it->second;
}

} // namespace

TileSim::Fabric::ScenarioSpec converge_resource_semantics_to_s6_scenario(
    const ResourceConvergenceInput& input) {
    return converge_resource_semantics_to_s6(input).scenario;
}

ResourceConvergenceResult converge_resource_semantics_to_s6(
    const ResourceConvergenceInput& input) {
    if (input.s5_trace.phases.empty()) {
        throw std::runtime_error("resource convergence requires at least one S5 collective phase");
    }

    const auto s3_by_node = index_s3_events_by_node(input.s3_trace);
    const auto s4_by_node = index_s4_tasks_by_node(input.s4_trace);
    const auto pd_handoff_events = collect_pd_handoff_events(input.s3_trace);
    std::set<std::string> emitted_pd_handoff_event_ids;

    ResourceConvergenceResult result;
    result.report.collective_phase_count = input.s5_trace.phases.size();
    result.report.pd_handoff_event_count = pd_handoff_events.size();
    result.scenario.scenario_name = input.scenario_name.empty() ? "resource_converged_s6" : input.scenario_name;
    result.scenario.topology = input.topology;

    for (const auto& phase : input.s5_trace.phases) {
        TileSim::Fabric::RequestSpec req;
        req.request_id = phase.collective_id.empty() ? phase.phase_id : phase.collective_id;
        req.batch_id = phase.phase_id;
        req.phase = phase.execution_phase.empty() ? "collective" : phase.execution_phase;
        req.collective_type = phase.collective_type;
        req.message_size_bytes = static_cast<size_t>(phase.message_size_bytes);
        req.tp_degree = phase.tp_degree > 0 ? phase.tp_degree : static_cast<int>(phase.participants.size());
        req.participants = phase.participants;
        req.release_time_ps = resolve_release_time_ps(phase, input.release_times);

        req.resource_annotations["s5_phase_id"] = phase.phase_id;
        req.resource_annotations["s5_collective_id"] = phase.collective_id;
        req.resource_annotations["s5_dependency_phase_id"] = phase.dependency_phase_id;
        req.resource_annotations["s5_dependency_kind"] = phase.dependency_kind;
        req.resource_annotations["s5_source_node_id"] = phase.source_node_id;
        req.resource_annotations["execution_group_id"] = phase.execution_group_id;

        const std::string node_id = phase.source_node_id.empty()
            ? node_id_from_phase_id(phase.phase_id)
            : phase.source_node_id;
        if (!node_id.empty()) {
            for (const auto* handoff_event : pd_handoff_events) {
                if (handoff_event == nullptr || handoff_event->node_id != node_id) {
                    continue;
                }
                if (!emitted_pd_handoff_event_ids.insert(handoff_event->event_id).second) {
                    continue;
                }
                result.scenario.requests.push_back(
                    build_pd_handoff_request(*handoff_event, input.topology, input.release_times));
                ++result.report.converged_pd_handoff_count;
                ++result.report.converged_request_count;
            }

            req.resource_annotations["s2_node_id"] = node_id;

            auto s3_it = s3_by_node.find(node_id);
            if (s3_it != s3_by_node.end()) {
                const S3MemoryTraceEvent& event = *s3_it->second;
                req.resource_annotations["s3_event_id"] = event.event_id;
                req.resource_annotations["s3_operation"] = event.operation;
                req.resource_annotations["s3_kv_tokens"] = std::to_string(event.kv_tokens);
                req.resource_annotations["s3_memory_bytes"] = std::to_string(event.memory_bytes);
                req.resource_annotations["s3_estimated_latency_us"] =
                    std::to_string(event.estimated_latency_us);
                req.resource_annotations["s3_placement_group_id"] = event.placement_group_id;
                req.resource_annotations["pd_handoff_id"] = event.handoff_id;
                req.resource_annotations["pd_disaggregation_group_id"] = event.disaggregation_group_id;
                req.resource_annotations["pd_handoff_dependency_event_id"] = event.dependency_event_id;
                req.memory_latency_ps = us_to_ps(event.estimated_latency_us);
                req.resource_annotations["s3_match_status"] = "matched";
            } else {
                ++result.report.missing_memory_event_count;
                req.resource_annotations["s3_match_status"] = "missing";
                result.report.issues.push_back({
                    "missing_s3_memory_event",
                    phase.phase_id,
                    node_id,
                    "No S3 memory event matched the S5 phase node identity."
                });
            }

            auto s4_it = s4_by_node.find(node_id);
            if (s4_it != s4_by_node.end()) {
                const S4DeviceTraceTask& task = *s4_it->second;
                req.resource_annotations["s4_task_id"] = task.task_id;
                req.resource_annotations["s4_device_profile"] = task.device_profile;
                req.resource_annotations["s4_placement_group_id"] = task.placement_group_id;
                req.resource_annotations["s4_estimated_latency_us"] =
                    std::to_string(task.estimated_latency_us);
                req.resource_annotations["s4_stream_id"] = task.stream_id;
                req.resource_annotations["s4_occupancy_ratio"] =
                    std::to_string(task.occupancy_ratio);
                req.resource_annotations["s4_contention_delay_us"] =
                    std::to_string(task.contention_delay_us);
                req.device_latency_ps = us_to_ps(task.estimated_latency_us);
                req.resource_annotations["s4_match_status"] = "matched";
            } else {
                ++result.report.missing_device_task_count;
                req.resource_annotations["s4_match_status"] = "missing";
                result.report.issues.push_back({
                    "missing_s4_device_task",
                    phase.phase_id,
                    node_id,
                    "No S4 device task matched the S5 phase node identity."
                });
            }
        } else {
            req.resource_annotations["resource_convergence_status"] = "missing_node_identity";
            ++result.report.missing_memory_event_count;
            ++result.report.missing_device_task_count;
            result.report.issues.push_back({
                "missing_s2_node_identity",
                phase.phase_id,
                "",
                "S5 phase_id does not preserve the S2 node identity required for resource convergence."
            });
        }

        const bool matched_memory =
            req.resource_annotations.find("s3_match_status") != req.resource_annotations.end() &&
            req.resource_annotations.at("s3_match_status") == "matched";
        const bool matched_device =
            req.resource_annotations.find("s4_match_status") != req.resource_annotations.end() &&
            req.resource_annotations.at("s4_match_status") == "matched";
        if (matched_memory && matched_device) {
            ++result.report.converged_request_count;
            req.resource_annotations["resource_convergence_status"] = "complete";
        } else if (req.resource_annotations.find("resource_convergence_status") ==
                   req.resource_annotations.end()) {
            req.resource_annotations["resource_convergence_status"] = "partial";
        }

        result.scenario.requests.push_back(req);
    }

    return result;
}

} // namespace Core
} // namespace TileSim
