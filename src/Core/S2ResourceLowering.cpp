#include "Core/S2ResourceLowering.h"

#include <algorithm>
#include <cmath>
#include <stdexcept>
#include <unordered_map>

namespace TileSim {
namespace Core {

namespace {

constexpr uint64_t kAnalyticalBytesPerToken = 2048;
constexpr double kBytesPerMiB = 1024.0 * 1024.0;
constexpr double kPrefillUsPerMiB = 12.0;
constexpr double kDecodeUsPerMiB = 4.0;
constexpr double kDefaultUsPerMiB = 8.0;
constexpr uint64_t kDefaultKvCapacityTokens = 4096;
constexpr uint64_t kDefaultKvPageSizeTokens = 64;
constexpr uint64_t kDefaultKvBankCount = 4;

std::string fallback_phase(const S2ExecutionNode& node) {
    if (!node.execution_phase.empty()) {
        return node.execution_phase;
    }
    if (!node.op_type.empty()) {
        return node.op_type;
    }
    return "execution";
}

std::string fallback_parallelism_kind(const S2ExecutionNode& node) {
    if (!node.parallelism_kind.empty()) {
        return node.parallelism_kind;
    }
    for (const auto& collective : node.collectives) {
        if (!collective.parallelism_kind.empty()) {
            return collective.parallelism_kind;
        }
        if (collective.tp_degree > 1 || collective.participants.size() > 1) {
            return "tensor_parallel";
        }
    }
    return "single_device";
}

std::string fallback_execution_group_id(const S2ExecutionNode& node) {
    return node.execution_group_id.empty() ? node.node_id : node.execution_group_id;
}

uint64_t total_collective_bytes(const S2ExecutionNode& node) {
    uint64_t total = 0;
    for (const auto& collective : node.collectives) {
        total += collective.message_size_bytes;
    }
    return total;
}

uint64_t estimate_tokens_from_bytes(uint64_t bytes) {
    if (bytes == 0) {
        return 1;
    }
    return static_cast<uint64_t>(
        std::ceil(static_cast<double>(bytes) / static_cast<double>(kAnalyticalBytesPerToken)));
}

std::string resolve_dependency_id(const std::unordered_map<std::string, std::string>& lowered_ids,
                                  const std::vector<std::string>& dependencies) {
    for (auto it = dependencies.rbegin(); it != dependencies.rend(); ++it) {
        auto lowered_it = lowered_ids.find(*it);
        if (lowered_it != lowered_ids.end()) {
            return lowered_it->second;
        }
    }
    return "";
}

std::string memory_operation_for_phase(const std::string& phase) {
    if (phase == "decode") {
        return "kv_growth";
    }
    if (phase == "prefill") {
        return "kv_allocation";
    }
    return "workspace_reservation";
}

double latency_rate_for_phase(const std::string& phase) {
    if (phase == "prefill") {
        return kPrefillUsPerMiB;
    }
    if (phase == "decode") {
        return kDecodeUsPerMiB;
    }
    return kDefaultUsPerMiB;
}

double estimate_device_latency_us(const std::string& phase, uint64_t bytes) {
    const double mib = std::max(1.0, static_cast<double>(bytes) / kBytesPerMiB);
    return mib * latency_rate_for_phase(phase);
}

std::string estimate_device_stream_id(const S2ExecutionNode& node, const std::string& phase) {
    const std::string placement = node.placement_group_id.empty() ? "default_pool" : node.placement_group_id;
    return placement + "::" + phase;
}

uint64_t estimate_parallel_participant_count(const S2ExecutionNode& node) {
    uint64_t participants = 1;
    for (const auto& collective : node.collectives) {
        participants = std::max<uint64_t>(participants, static_cast<uint64_t>(collective.participants.size()));
        participants = std::max<uint64_t>(participants, static_cast<uint64_t>(std::max(1, collective.tp_degree)));
    }
    return participants;
}

double estimate_device_occupancy_ratio(const S2ExecutionNode& node, const uint64_t bytes) {
    const double mib = std::max(1.0, static_cast<double>(bytes) / kBytesPerMiB);
    const double participant_weight = 0.12 * static_cast<double>(estimate_parallel_participant_count(node));
    const double byte_weight = 0.03 * std::min(8.0, mib);
    return std::min(1.0, 0.20 + participant_weight + byte_weight);
}

double estimate_device_contention_delay_us(const S2ExecutionNode& node, const uint64_t bytes) {
    const double mib = std::max(1.0, static_cast<double>(bytes) / kBytesPerMiB);
    const double collective_weight = static_cast<double>(std::max<std::size_t>(1, node.collectives.size()));
    const double participant_weight = static_cast<double>(estimate_parallel_participant_count(node));
    return std::max(0.01, 0.05 * mib * collective_weight * participant_weight);
}

uint64_t estimate_page_count(uint64_t kv_tokens) {
    const uint64_t tokens = std::max<uint64_t>(1, kv_tokens);
    return (tokens + kDefaultKvPageSizeTokens - 1) / kDefaultKvPageSizeTokens;
}

double estimate_pressure_ratio(uint64_t active_tokens) {
    return std::min(1.0, static_cast<double>(active_tokens) / static_cast<double>(kDefaultKvCapacityTokens));
}

double estimate_page_contention_ratio(uint64_t page_count) {
    if (page_count == 0) {
        return 0.0;
    }
    const double pages_per_bank = static_cast<double>(page_count) / static_cast<double>(kDefaultKvBankCount);
    return std::min(1.0, pages_per_bank / 8.0);
}

uint64_t estimate_bank_id(uint64_t event_index) {
    return event_index % kDefaultKvBankCount;
}

void attach_kv_pressure_and_page_evidence(S3MemoryTraceEvent& event,
                                          uint64_t& active_tokens,
                                          uint64_t event_index) {
    event.kv_page_count = estimate_page_count(event.kv_tokens);
    event.kv_bank_id = estimate_bank_id(event_index);
    if (event.operation == "kv_allocation" || event.operation == "kv_growth") {
        active_tokens += event.kv_tokens;
    }
    event.kv_pressure_ratio = estimate_pressure_ratio(active_tokens);
    event.page_contention_ratio = estimate_page_contention_ratio(event.kv_page_count);
}

double estimate_memory_latency_us(const std::string& operation, uint64_t bytes) {
    const double mib = std::max(1.0, static_cast<double>(bytes) / kBytesPerMiB);
    if (operation == "kv_allocation") {
        return 0.25 + (0.50 * mib);
    }
    if (operation == "kv_growth") {
        return 0.10 + (0.10 * mib);
    }
    if (operation == "kv_handoff") {
        return 0.50 + (0.35 * mib);
    }
    return 0.20 + (0.25 * mib);
}

void validate_s2_trace_has_nodes(const S2ExecutionTrace& trace) {
    if (trace.nodes.empty()) {
        throw std::runtime_error("S2 execution trace has no nodes to lower into resource semantics");
    }
    for (const auto& node : trace.nodes) {
        if (node.node_id.empty()) {
            throw std::runtime_error("S2 execution node is missing node_id");
        }
    }
}

} // namespace

S3MemoryTrace lower_s2_execution_to_s3_trace(const S2ExecutionTrace& s2_trace) {
    validate_s2_trace_has_nodes(s2_trace);

    S3MemoryTrace trace;
    trace.trace_name = s2_trace.trace_name.empty()
        ? "s2_execution::s3_memory"
        : s2_trace.trace_name + "::s3_memory";
    trace.trace_provenance = s2_trace.trace_provenance;
    trace.trace_provenance.trace_kind = "s3_memory";

    std::unordered_map<std::string, std::string> node_to_event_id;
    std::unordered_map<std::string, const S2ExecutionNode*> node_by_id;
    std::unordered_map<std::string, std::string> prefill_placement_by_disaggregation_group;
    for (const auto& node : s2_trace.nodes) {
        node_by_id[node.node_id] = &node;
        if (fallback_phase(node) == "prefill" &&
            !node.disaggregation_group_id.empty() &&
            !node.placement_group_id.empty()) {
            prefill_placement_by_disaggregation_group[node.disaggregation_group_id] = node.placement_group_id;
        }
    }

    uint64_t active_tokens = 0;
    for (const auto& node : s2_trace.nodes) {
        const std::string phase = fallback_phase(node);
        const uint64_t bytes = total_collective_bytes(node);
        std::string dependency_event_id = resolve_dependency_id(node_to_event_id, node.dependencies);

        if (phase == "decode" && !node.kv_handoff_id.empty()) {
            S3MemoryTraceEvent handoff;
            handoff.event_id = node.node_id + "::kv_handoff";
            handoff.node_id = node.node_id;
            handoff.operation = "kv_handoff";
            handoff.execution_phase = phase;
            handoff.parallelism_kind = fallback_parallelism_kind(node);
            handoff.execution_group_id = fallback_execution_group_id(node);
            handoff.placement_group_id = node.placement_group_id;
            handoff.destination_placement_group_id = node.placement_group_id;
            handoff.disaggregation_group_id = node.disaggregation_group_id;
            handoff.handoff_id = node.kv_handoff_id;
            handoff.dependency_event_id = dependency_event_id;
            const auto prefill_placement_it =
                prefill_placement_by_disaggregation_group.find(node.disaggregation_group_id);
            if (prefill_placement_it != prefill_placement_by_disaggregation_group.end()) {
                handoff.source_placement_group_id = prefill_placement_it->second;
            } else {
                for (auto dep_it = node.dependencies.rbegin(); dep_it != node.dependencies.rend(); ++dep_it) {
                    const auto source_node_it = node_by_id.find(*dep_it);
                    if (source_node_it != node_by_id.end()) {
                        handoff.source_placement_group_id = source_node_it->second->placement_group_id;
                        break;
                    }
                }
            }
            handoff.memory_bytes = bytes;
            handoff.kv_tokens = estimate_tokens_from_bytes(bytes);
            handoff.estimated_latency_us = estimate_memory_latency_us(handoff.operation, bytes);
            attach_kv_pressure_and_page_evidence(handoff, active_tokens, trace.events.size());
            trace.events.push_back(handoff);
            dependency_event_id = handoff.event_id;
        }

        S3MemoryTraceEvent event;
        event.event_id = node.node_id + "::memory";
        event.node_id = node.node_id;
        event.operation = memory_operation_for_phase(phase);
        event.execution_phase = phase;
        event.parallelism_kind = fallback_parallelism_kind(node);
        event.execution_group_id = fallback_execution_group_id(node);
        event.placement_group_id = node.placement_group_id;
        event.destination_placement_group_id = node.placement_group_id;
        event.disaggregation_group_id = node.disaggregation_group_id;
        event.handoff_id = node.kv_handoff_id;
        event.dependency_event_id = dependency_event_id;
        event.memory_bytes = bytes;
        event.kv_tokens = phase == "decode"
            ? std::max<uint64_t>(1, static_cast<uint64_t>(node.collectives.size()))
            : estimate_tokens_from_bytes(bytes);
        event.estimated_latency_us = estimate_memory_latency_us(event.operation, bytes);
        // Charge only the local Decode memory operation, weighted by each
        // member's work. Neither a handoff nor a collective sends extra bytes.
        if (phase == "decode" && bytes > 0) {
            double extra = 0.0;
            for (const auto &member : node.collectives)
                extra += static_cast<double>(member.message_size_bytes) * (member.kv_service_factor - 1.0);
            event.estimated_latency_us *= 1.0 + extra / static_cast<double>(bytes);
            if (!std::isfinite(event.estimated_latency_us))
                throw std::overflow_error("non-finite KV service time");
        }
        attach_kv_pressure_and_page_evidence(event, active_tokens, trace.events.size());

        trace.events.push_back(event);
        node_to_event_id[node.node_id] = event.event_id;
    }

    return trace;
}

S4DeviceTrace lower_s2_execution_to_s4_trace(const S2ExecutionTrace& s2_trace) {
    validate_s2_trace_has_nodes(s2_trace);

    S4DeviceTrace trace;
    trace.trace_name = s2_trace.trace_name.empty()
        ? "s2_execution::s4_device"
        : s2_trace.trace_name + "::s4_device";
    trace.trace_provenance = s2_trace.trace_provenance;
    trace.trace_provenance.trace_kind = "s4_device";

    std::unordered_map<std::string, std::string> node_to_task_id;
    for (const auto& node : s2_trace.nodes) {
        const std::string phase = fallback_phase(node);
        const uint64_t bytes = total_collective_bytes(node);

        S4DeviceTraceTask task;
        task.task_id = node.node_id + "::device";
        task.node_id = node.node_id;
        task.operation_type = node.op_type.empty() ? phase : node.op_type;
        task.execution_phase = phase;
        task.parallelism_kind = fallback_parallelism_kind(node);
        task.execution_group_id = fallback_execution_group_id(node);
        task.placement_group_id = node.placement_group_id;
        task.dependency_task_id = resolve_dependency_id(node_to_task_id, node.dependencies);
        task.input_bytes = bytes;
        task.device_profile = node.placement_group_id.empty()
            ? "analytical_default"
            : "analytical_default::" + node.placement_group_id;
        task.stream_id = estimate_device_stream_id(node, phase);
        task.occupancy_ratio = estimate_device_occupancy_ratio(node, bytes);
        task.contention_delay_us = estimate_device_contention_delay_us(node, bytes);
        task.estimated_latency_us = estimate_device_latency_us(phase, bytes) + task.contention_delay_us;

        trace.tasks.push_back(task);
        node_to_task_id[node.node_id] = task.task_id;
    }

    return trace;
}

} // namespace Core
} // namespace TileSim
