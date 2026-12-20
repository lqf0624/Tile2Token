#include "S5_Collective/CollectiveStateMachine.h"

#include <algorithm>
#include <cmath>
#include <set>

namespace TileSim {
namespace Collective {

namespace {

using TileSim::Core::ErrorCategory;
using TileSim::Core::NetworkDemandRecord;
using TileSim::Core::ResourceFeedbackKind;
using TileSim::Core::StateOwner;

uint64_t effective_chunk_bytes(const CollectiveOperation &operation) {
    return operation.chunk_bytes == 0 ? operation.message_bytes
                                      : std::min(operation.chunk_bytes, operation.message_bytes);
}

uint64_t chunk_count(const CollectiveOperation &operation) {
    const uint64_t chunk = effective_chunk_bytes(operation);
    return (operation.message_bytes + chunk - 1) / chunk;
}

uint64_t chunk_size(const CollectiveOperation &operation, const uint64_t chunk_index) {
    const uint64_t chunk = effective_chunk_bytes(operation);
    const uint64_t begin = chunk_index * chunk;
    return std::min(chunk, operation.message_bytes - begin);
}

uint64_t ring_partition_size(const CollectiveOperation &operation, const uint64_t chunk_index,
                             const size_t partition_index) {
    const uint64_t bytes = chunk_size(operation, chunk_index);
    const uint64_t participant_count = operation.participants.size();
    const uint64_t base = bytes / participant_count;
    const uint64_t remainder = bytes % participant_count;
    return base + (partition_index < remainder ? 1 : 0);
}

uint64_t group_partition_size(const CollectiveOperation &operation, const uint64_t chunk_index,
                              const size_t group_count, const size_t partition_index) {
    const uint64_t bytes = chunk_size(operation, chunk_index);
    const uint64_t base = bytes / group_count;
    const uint64_t remainder = bytes % group_count;
    return base + (partition_index < remainder ? 1 : 0);
}

uint64_t participant_range_bytes(const CollectiveOperation &operation, const uint64_t chunk_index,
                                 const size_t begin, const size_t count) {
    uint64_t bytes = 0;
    for (size_t index = begin; index < begin + count; ++index) {
        bytes += ring_partition_size(operation, chunk_index, index);
    }
    return bytes;
}

std::string step_id(const CollectiveOperation &operation, const std::string &phase,
                    const uint64_t chunk, const uint64_t round, const uint64_t edge) {
    return operation.collective_id + "_" + phase + "_c" + std::to_string(chunk) + "_r" +
           std::to_string(round) + "_e" + std::to_string(edge);
}

CollectiveStep make_step(const CollectiveOperation &operation, const std::string &phase,
                         const uint64_t chunk, const uint64_t round, const uint64_t edge,
                         const std::string &source, const std::string &destination,
                         const uint64_t bytes, std::vector<std::string> dependencies) {
    CollectiveStep step;
    step.step_id = step_id(operation, phase, chunk, round, edge);
    step.demand_id = step.step_id + "_network";
    step.phase = phase;
    step.round = round;
    step.chunk = chunk;
    step.source_endpoint = source;
    step.destination_endpoint = destination;
    step.bytes = bytes;
    step.dependency_step_ids = std::move(dependencies);
    return step;
}

} // namespace

std::vector<CollectiveStep>
CollectiveStateMachine::build_ring(const CollectiveOperation &operation) const {
    std::vector<CollectiveStep> steps;
    const size_t participant_count = operation.participants.size();
    if (operation.collective_type == "sendrecv") {
        for (uint64_t chunk = 0; chunk < chunk_count(operation); ++chunk) {
            steps.push_back(make_step(operation, "pipeline_transfer", chunk, 0, 0,
                                      operation.participants[0], operation.participants[1],
                                      chunk_size(operation, chunk), {}));
        }
        return steps;
    }
    const uint64_t round_count = operation.collective_type == "allreduce"
                                     ? 2 * (participant_count - 1)
                                     : participant_count - 1;
    for (uint64_t chunk = 0; chunk < chunk_count(operation); ++chunk) {
        std::vector<std::string> prior_round;
        for (uint64_t round = 0; round < round_count; ++round) {
            std::vector<std::string> next_round;
            std::string phase = operation.collective_type;
            if (operation.collective_type == "allreduce") {
                phase = round < participant_count - 1 ? "reduce_scatter" : "allgather";
            }
            for (size_t edge = 0; edge < participant_count; ++edge) {
                const std::string &source = operation.participants[edge];
                const size_t offset =
                    operation.collective_type == "alltoall" ? static_cast<size_t>(round + 1) : 1;
                const std::string &destination =
                    operation.participants[(edge + offset) % participant_count];
                const bool partitioned_ring = operation.collective_type == "allreduce" ||
                                              operation.collective_type == "allgather" ||
                                              operation.collective_type == "reducescatter" ||
                                              operation.collective_type == "alltoall";
                const size_t partition_index =
                    (edge + participant_count - (round % participant_count)) % participant_count;
                const uint64_t transfer_bytes =
                    partitioned_ring ? ring_partition_size(operation, chunk, partition_index)
                                     : chunk_size(operation, chunk);
                if (transfer_bytes == 0) {
                    continue;
                }
                CollectiveStep step = make_step(operation, phase, chunk, round, edge, source,
                                                destination, transfer_bytes, prior_round);
                next_round.push_back(step.step_id);
                steps.push_back(std::move(step));
            }
            prior_round = std::move(next_round);
        }
    }
    return steps;
}

std::vector<CollectiveStep>
CollectiveStateMachine::build_tree(const CollectiveOperation &operation) const {
    std::vector<CollectiveStep> steps;
    const size_t participant_count = operation.participants.size();
    for (uint64_t chunk = 0; chunk < chunk_count(operation); ++chunk) {
        std::vector<std::string> prior_level;
        uint64_t level = 0;
        for (size_t stride = 1; stride < participant_count; stride *= 2, ++level) {
            std::vector<std::string> next_level;
            uint64_t edge = 0;
            for (size_t base = 0; base < participant_count; base += 2 * stride) {
                if (base + stride >= participant_count) {
                    continue;
                }
                const size_t subtree_size = std::min(stride, participant_count - (base + stride));
                const uint64_t transfer_bytes =
                    operation.collective_type == "allgather"
                        ? participant_range_bytes(operation, chunk, base + stride, subtree_size)
                        : chunk_size(operation, chunk);
                CollectiveStep step = make_step(
                    operation,
                    operation.collective_type == "allgather" ? "tree_gather" : "tree_reduce", chunk,
                    level, edge++, operation.participants[base + stride],
                    operation.participants[base], transfer_bytes, prior_level);
                next_level.push_back(step.step_id);
                steps.push_back(std::move(step));
            }
            prior_level = std::move(next_level);
        }
        std::vector<size_t> broadcast_strides;
        for (size_t stride = 1; stride < participant_count; stride *= 2) {
            broadcast_strides.push_back(stride);
        }
        uint64_t broadcast_level = level;
        for (auto stride_it = broadcast_strides.rbegin(); stride_it != broadcast_strides.rend();
             ++stride_it) {
            const size_t stride = *stride_it;
            std::vector<std::string> next_level;
            uint64_t edge = 0;
            for (size_t base = 0; base < participant_count; base += 2 * stride) {
                if (base + stride >= participant_count) {
                    continue;
                }
                CollectiveStep step =
                    make_step(operation, "tree_broadcast", chunk, broadcast_level, edge++,
                              operation.participants[base], operation.participants[base + stride],
                              chunk_size(operation, chunk), prior_level);
                next_level.push_back(step.step_id);
                steps.push_back(std::move(step));
            }
            prior_level = std::move(next_level);
            ++broadcast_level;
        }
    }
    return steps;
}

std::vector<CollectiveStep>
CollectiveStateMachine::build_hierarchical(const CollectiveOperation &operation) const {
    std::map<std::string, std::vector<std::string>> groups;
    for (const std::string &participant : operation.participants) {
        const auto group_it = operation.participant_groups.find(participant);
        const std::string group =
            group_it == operation.participant_groups.end() ? "default" : group_it->second;
        groups[group].push_back(participant);
    }
    std::vector<CollectiveStep> steps;
    if (operation.collective_type == "alltoall") {
        for (uint64_t chunk = 0; chunk < chunk_count(operation); ++chunk) {
            std::vector<std::string> gather_dependencies;
            std::vector<std::string> leaders;
            uint64_t edge = 0;
            for (const auto &[group, participants] : groups) {
                (void)group;
                leaders.push_back(participants.front());
                for (size_t index = 1; index < participants.size(); ++index) {
                    auto step =
                        make_step(operation, "intra_gather", chunk, 0, edge++, participants[index],
                                  participants.front(), chunk_size(operation, chunk), {});
                    gather_dependencies.push_back(step.step_id);
                    steps.push_back(std::move(step));
                }
            }
            std::vector<std::string> exchange_dependencies;
            edge = 0;
            for (size_t source = 0; source < leaders.size(); ++source) {
                for (size_t destination = 0; destination < leaders.size(); ++destination) {
                    if (source == destination) {
                        continue;
                    }
                    auto step = make_step(operation, "inter_alltoall", chunk, 1, edge++,
                                          leaders[source], leaders[destination],
                                          chunk_size(operation, chunk), gather_dependencies);
                    exchange_dependencies.push_back(step.step_id);
                    steps.push_back(std::move(step));
                }
            }
            edge = 0;
            for (const auto &[group, participants] : groups) {
                (void)group;
                for (size_t index = 1; index < participants.size(); ++index) {
                    const auto &scatter_dependencies =
                        exchange_dependencies.empty() ? gather_dependencies : exchange_dependencies;
                    steps.push_back(make_step(operation, "intra_scatter", chunk, 2, edge++,
                                              participants.front(), participants[index],
                                              chunk_size(operation, chunk), scatter_dependencies));
                }
            }
        }
        return steps;
    }
    if (operation.collective_type == "allgather") {
        for (uint64_t chunk = 0; chunk < chunk_count(operation); ++chunk) {
            std::vector<std::string> gather_dependencies;
            std::vector<std::string> leaders;
            std::vector<uint64_t> group_bytes;
            uint64_t edge = 0;
            size_t participant_offset = 0;
            for (const auto &[group, participants] : groups) {
                (void)group;
                leaders.push_back(participants.front());
                uint64_t aggregate_bytes = 0;
                for (size_t index = 0; index < participants.size(); ++index) {
                    const uint64_t bytes =
                        ring_partition_size(operation, chunk, participant_offset + index);
                    aggregate_bytes += bytes;
                    if (index == 0 || bytes == 0) {
                        continue;
                    }
                    auto step = make_step(operation, "intra_gather", chunk, 0, edge++,
                                          participants[index], participants.front(), bytes, {});
                    gather_dependencies.push_back(step.step_id);
                    steps.push_back(std::move(step));
                }
                participant_offset += participants.size();
                group_bytes.push_back(aggregate_bytes);
            }

            std::vector<std::string> inter_round = gather_dependencies;
            for (uint64_t round = 0; round + 1 < leaders.size(); ++round) {
                std::vector<std::string> next_round;
                for (size_t leader = 0; leader < leaders.size(); ++leader) {
                    const size_t partition_index =
                        (leader + leaders.size() - (round % leaders.size())) % leaders.size();
                    if (group_bytes[partition_index] == 0) {
                        continue;
                    }
                    auto step = make_step(operation, "inter_allgather", chunk, round + 1, leader,
                                          leaders[leader], leaders[(leader + 1) % leaders.size()],
                                          group_bytes[partition_index], inter_round);
                    next_round.push_back(step.step_id);
                    steps.push_back(std::move(step));
                }
                inter_round = std::move(next_round);
            }

            const auto &broadcast_dependencies =
                inter_round.empty() ? gather_dependencies : inter_round;
            edge = 0;
            for (const auto &[group, participants] : groups) {
                (void)group;
                for (size_t index = 1; index < participants.size(); ++index) {
                    steps.push_back(make_step(operation, "intra_broadcast", chunk,
                                              leaders.size() + 1, edge++, participants.front(),
                                              participants[index], chunk_size(operation, chunk),
                                              broadcast_dependencies));
                }
            }
        }
        return steps;
    }
    for (uint64_t chunk = 0; chunk < chunk_count(operation); ++chunk) {
        std::vector<std::string> intra_reduce;
        uint64_t edge = 0;
        std::vector<std::string> leaders;
        for (const auto &[group, participants] : groups) {
            (void)group;
            leaders.push_back(participants.front());
            for (size_t index = 1; index < participants.size(); ++index) {
                CollectiveStep step =
                    make_step(operation, "intra_reduce", chunk, 0, edge++, participants[index],
                              participants.front(), chunk_size(operation, chunk), {});
                intra_reduce.push_back(step.step_id);
                steps.push_back(std::move(step));
            }
        }
        std::vector<std::string> inter_round = intra_reduce;
        if (leaders.size() > 1) {
            for (uint64_t round = 0; round < 2 * (leaders.size() - 1); ++round) {
                std::vector<std::string> next_round;
                for (size_t leader = 0; leader < leaders.size(); ++leader) {
                    const size_t partition_index =
                        (leader + leaders.size() - (round % leaders.size())) % leaders.size();
                    const uint64_t transfer_bytes =
                        group_partition_size(operation, chunk, leaders.size(), partition_index);
                    if (transfer_bytes == 0) {
                        continue;
                    }
                    CollectiveStep step = make_step(
                        operation, "inter_allreduce", chunk, round + 1, leader, leaders[leader],
                        leaders[(leader + 1) % leaders.size()], transfer_bytes, inter_round);
                    next_round.push_back(step.step_id);
                    steps.push_back(std::move(step));
                }
                inter_round = std::move(next_round);
            }
        }
        edge = 0;
        for (const auto &[group, participants] : groups) {
            (void)group;
            for (size_t index = 1; index < participants.size(); ++index) {
                steps.push_back(make_step(operation, "intra_broadcast", chunk,
                                          2 * leaders.size() + 1, edge++, participants.front(),
                                          participants[index], chunk_size(operation, chunk),
                                          inter_round));
            }
        }
    }
    return steps;
}

std::vector<NetworkDemandRecord>
CollectiveStateMachine::collect_ready_demands(const std::string &collective_id) {
    std::vector<NetworkDemandRecord> ready;
    auto plan_it = plans_.find(collective_id);
    if (plan_it == plans_.end()) {
        return ready;
    }
    std::set<std::string> completed;
    for (const auto &step : plan_it->second) {
        if (step.state == CollectiveStepState::Completed) {
            completed.insert(step.step_id);
        }
    }
    const CollectiveOperation &operation = operations_.at(collective_id);
    for (auto &step : plan_it->second) {
        if (step.state != CollectiveStepState::Waiting ||
            !std::all_of(step.dependency_step_ids.begin(), step.dependency_step_ids.end(),
                         [&](const std::string &dependency) {
                             return completed.find(dependency) != completed.end();
                         })) {
            continue;
        }
        step.state = CollectiveStepState::InFlight;
        NetworkDemandRecord demand;
        demand.contract.header.contract_kind = "communication_demand";
        demand.contract.header.object_id = step.demand_id;
        demand.contract.demand_id = step.demand_id;
        demand.contract.resource_operation_id = collective_id;
        demand.contract.source_endpoint = step.source_endpoint;
        demand.contract.destination_endpoint = step.destination_endpoint;
        demand.contract.bytes = step.bytes;
        demand.source_module = "collective";
        if (operation.algorithm == CollectiveAlgorithm::WholeGroup)
            demand.whole_group = operation.participants;
        demand.collective_type = operation.collective_type;
        demand.algorithm_hint = to_string(operation.algorithm);
        demand.concurrent_streams = false;
        demand.concurrent_flow_count = 1;
        demand.kv_handoff = false;
        uint64_t total_rounds = 1;
        for (const auto &candidate : plan_it->second)
            total_rounds = std::max(total_rounds, candidate.round + 1);
        demand.collective_rounds = total_rounds;
        uint64_t earliest_ready_time_ps = operation.ready_time_ps;
        for (const std::string &dependency : step.dependency_step_ids) {
            const auto dependency_it = std::find_if(
                plan_it->second.begin(), plan_it->second.end(),
                [&](const CollectiveStep &candidate) { return candidate.step_id == dependency; });
            if (dependency_it != plan_it->second.end()) {
                earliest_ready_time_ps =
                    std::max(earliest_ready_time_ps, dependency_it->completion_time_ps);
            }
        }
        step.earliest_ready_time_ps = earliest_ready_time_ps;
        demand.earliest_ready_time_ps = earliest_ready_time_ps;
        demand.order_domain = "collective:" + collective_id;
        demand.synchronization_scope = step.phase;
        demand.completion_condition = "step_bytes_arrived";
        for (const std::string &dependency : step.dependency_step_ids) {
            demand.dependency_demand_ids.push_back(dependency + "_network");
        }
        ready.push_back(std::move(demand));
    }
    return ready;
}

CollectiveSubmissionResult
CollectiveStateMachine::submit(const CollectiveOperation &operation) noexcept {
    CollectiveSubmissionResult output;
    output.result = preflight_submit(operation);
    if (!output.result.succeeded()) {
        return output;
    }

    std::vector<CollectiveStep> steps;
    switch (operation.algorithm) {
    case CollectiveAlgorithm::WholeGroup:
        // Endpoints only identify the domain. The complete member list travels with the demand.
        steps.push_back(make_step(operation, "whole_group", 0, 0, 0, operation.participants.front(),
                                  operation.participants.back(), operation.message_bytes, {}));
        break;
    case CollectiveAlgorithm::Ring:
        steps = build_ring(operation);
        break;
    case CollectiveAlgorithm::Tree:
        steps = build_tree(operation);
        break;
    case CollectiveAlgorithm::Hierarchical:
        steps = build_hierarchical(operation);
        break;
    }
    for (size_t index = 0; index < steps.size(); ++index) {
        output.planned_wire_bytes += steps[index].bytes;
        demand_index_.emplace(steps[index].demand_id,
                              std::make_pair(operation.collective_id, index));
    }
    operations_.emplace(operation.collective_id, operation);
    plans_.emplace(operation.collective_id, std::move(steps));

    output.operation.contract.header.contract_kind = "resource_operation";
    output.operation.contract.header.object_id = operation.collective_id;
    output.operation.contract.operation_id = operation.collective_id;
    output.operation.contract.fragment_id = operation.fragment_id;
    output.operation.contract.resource_kind = "collective";
    output.operation.contract.bytes = operation.message_bytes;
    output.operation.owner = StateOwner::CollectiveSemantics;
    output.operation.operation_kind = operation.collective_type;
    output.operation.state = "waiting_network";
    output.operation.start_time_ps = operation.ready_time_ps;
    output.operation.attributes["algorithm"] = to_string(operation.algorithm);
    output.operation.attributes["participant_count"] =
        std::to_string(operation.participants.size());
    output.ready_demands = collect_ready_demands(operation.collective_id);
    output.result = TileSim::Core::contract_success();
    return output;
}

TileSim::Core::ContractResult
CollectiveStateMachine::preflight_submit(const CollectiveOperation &operation) const noexcept {
    if (operation.collective_id.empty() || operation.request_id.empty() ||
        operation.fragment_id.empty() || operation.model_execution_call_id.empty()) {
        return TileSim::Core::contract_fail_closed(
            ErrorCategory::InvalidInput, "COLLECTIVE_IDENTITY_MISSING",
            "collective operations require collective, request, fragment, and call identity",
            "operation");
    }
    const bool supported_type =
        operation.collective_type == "allreduce" || operation.collective_type == "allgather" ||
        operation.collective_type == "alltoall" || operation.collective_type == "reducescatter" ||
        operation.collective_type == "sendrecv";
    if (!supported_type || operation.participants.size() < 2 || operation.message_bytes == 0 ||
        (operation.collective_type == "sendrecv" && operation.participants.size() != 2)) {
        return TileSim::Core::contract_fail_closed(
            ErrorCategory::InvalidInput, "COLLECTIVE_OPERATION_INVALID",
            "collective type, participants, and bytes are inconsistent", operation.collective_id);
    }
    if (operation.algorithm == CollectiveAlgorithm::Tree &&
        operation.collective_type != "allreduce" && operation.collective_type != "allgather") {
        return TileSim::Core::contract_fail_closed(
            ErrorCategory::UnsupportedFeature, "COLLECTIVE_ALGORITHM_INCOMPATIBLE",
            "tree planning supports allreduce and allgather only", operation.collective_id);
    }
    if (operation.algorithm == CollectiveAlgorithm::Hierarchical &&
        operation.collective_type != "allreduce" && operation.collective_type != "allgather" &&
        operation.collective_type != "alltoall") {
        return TileSim::Core::contract_fail_closed(
            ErrorCategory::UnsupportedFeature, "COLLECTIVE_ALGORITHM_INCOMPATIBLE",
            "hierarchical planning supports allreduce, allgather, and alltoall only",
            operation.collective_id);
    }
    std::set<std::string> unique_participants(operation.participants.begin(),
                                              operation.participants.end());
    if (unique_participants.size() != operation.participants.size() ||
        unique_participants.find("") != unique_participants.end()) {
        return TileSim::Core::contract_fail_closed(
            ErrorCategory::InvalidInput, "COLLECTIVE_PARTICIPANTS_INVALID",
            "collective participants must be non-empty and unique", operation.collective_id);
    }
    if (operations_.find(operation.collective_id) != operations_.end()) {
        return TileSim::Core::contract_fail_closed(
            ErrorCategory::ContractViolation, "COLLECTIVE_DUPLICATE_ID",
            "collective identifiers must be unique", operation.collective_id);
    }

    std::vector<CollectiveStep> steps;
    switch (operation.algorithm) {
    case CollectiveAlgorithm::WholeGroup:
        // Endpoints only identify the domain. The complete member list travels with the demand.
        steps.push_back(make_step(operation, "whole_group", 0, 0, 0, operation.participants.front(),
                                  operation.participants.back(), operation.message_bytes, {}));
        break;
    case CollectiveAlgorithm::Ring:
        steps = build_ring(operation);
        break;
    case CollectiveAlgorithm::Tree:
        steps = build_tree(operation);
        break;
    case CollectiveAlgorithm::Hierarchical:
        steps = build_hierarchical(operation);
        break;
    }
    if (steps.empty()) {
        return TileSim::Core::contract_fail_closed(
            ErrorCategory::InternalFailure, "COLLECTIVE_PLAN_EMPTY",
            "collective planning produced no transfer steps", operation.collective_id);
    }
    return TileSim::Core::contract_success();
}

CollectiveProgressResult
CollectiveStateMachine::complete_network_demand(const std::string &demand_id,
                                                const uint64_t completion_time_ps) noexcept {
    CollectiveProgressResult output;
    const auto index_it = demand_index_.find(demand_id);
    if (index_it == demand_index_.end()) {
        output.result = TileSim::Core::contract_fail_closed(
            ErrorCategory::ContractViolation, "COLLECTIVE_DEMAND_UNKNOWN",
            "network completion must reference a planned collective step", demand_id);
        return output;
    }
    auto &steps = plans_.at(index_it->second.first);
    CollectiveStep &completed_step = steps.at(index_it->second.second);
    if (completed_step.state != CollectiveStepState::InFlight) {
        output.result = TileSim::Core::contract_fail_closed(
            ErrorCategory::ContractViolation, "COLLECTIVE_STEP_STATE_INVALID",
            "only an in-flight collective step can complete", demand_id);
        return output;
    }
    if (completion_time_ps < completed_step.earliest_ready_time_ps) {
        output.result = TileSim::Core::contract_fail_closed(
            ErrorCategory::ContractViolation, "COLLECTIVE_COMPLETION_BEFORE_READY",
            "collective completion cannot precede the demand ready time", demand_id);
        return output;
    }
    completed_step.state = CollectiveStepState::Completed;
    completed_step.completion_time_ps = completion_time_ps;
    output.newly_ready_demands = collect_ready_demands(index_it->second.first);

    output.collective_completed =
        std::all_of(steps.begin(), steps.end(), [](const CollectiveStep &step) {
            return step.state == CollectiveStepState::Completed;
        });
    if (output.collective_completed) {
        const CollectiveOperation &operation = operations_.at(index_it->second.first);
        const uint64_t collective_completion_time_ps =
            std::max_element(steps.begin(), steps.end(),
                             [](const CollectiveStep &lhs, const CollectiveStep &rhs) {
                                 return lhs.completion_time_ps < rhs.completion_time_ps;
                             })
                ->completion_time_ps;
        TileSim::Core::ResourceOperationRecord completed_operation;
        completed_operation.contract.header.contract_kind = "resource_operation";
        completed_operation.contract.header.object_id = operation.collective_id;
        completed_operation.contract.operation_id = operation.collective_id;
        completed_operation.contract.fragment_id = operation.fragment_id;
        completed_operation.contract.resource_kind = "collective";
        completed_operation.contract.bytes = operation.message_bytes;
        completed_operation.owner = StateOwner::CollectiveSemantics;
        completed_operation.operation_kind = operation.collective_type;
        completed_operation.state = "completed";
        completed_operation.start_time_ps = operation.ready_time_ps;
        completed_operation.completion_time_ps = collective_completion_time_ps;
        completed_operation.attributes["algorithm"] = to_string(operation.algorithm);
        completed_operation.attributes["participant_count"] =
            std::to_string(operation.participants.size());
        output.operations.push_back(std::move(completed_operation));
        output.feedback.push_back({ResourceFeedbackKind::CollectiveCompleted, operation.request_id,
                                   operation.fragment_id, operation.model_execution_call_id,
                                   operation.collective_id, collective_completion_time_ps, false,
                                   "collective_completed"});
    }
    output.result = TileSim::Core::contract_success();
    return output;
}

TileSim::Core::ResourceInvariantReport CollectiveStateMachine::check_invariants() const noexcept {
    TileSim::Core::ResourceInvariantReport report;
    if (operations_.size() != plans_.size()) {
        report.result = TileSim::Core::contract_fail_closed(
            ErrorCategory::ContractViolation, "COLLECTIVE_OWNERSHIP_INVARIANT_FAILED",
            "each collective operation must own exactly one plan", "plans");
        return report;
    }
    std::set<std::string> all_step_ids;
    uint64_t step_count = 0;
    for (const auto &[collective_id, steps] : plans_) {
        std::set<std::string> local_ids;
        for (const auto &step : steps) {
            if (!local_ids.insert(step.step_id).second ||
                !all_step_ids.insert(step.step_id).second || step.bytes == 0 ||
                step.source_endpoint.empty() || step.destination_endpoint.empty() ||
                step.source_endpoint == step.destination_endpoint) {
                report.result = TileSim::Core::contract_fail_closed(
                    ErrorCategory::ContractViolation, "COLLECTIVE_STEP_INVARIANT_FAILED",
                    "collective steps require unique identity, positive bytes, and distinct "
                    "endpoints",
                    step.step_id);
                return report;
            }
            if (step.state == CollectiveStepState::Completed && step.completion_time_ps == 0) {
                report.result = TileSim::Core::contract_fail_closed(
                    ErrorCategory::ContractViolation, "COLLECTIVE_COMPLETION_TIME_MISSING",
                    "completed collective steps require a completion time", step.step_id);
                return report;
            }
            report.emitted_network_bytes += step.bytes;
            ++step_count;
        }
        for (const auto &step : steps) {
            for (const std::string &dependency : step.dependency_step_ids) {
                if (local_ids.find(dependency) == local_ids.end() || dependency == step.step_id) {
                    report.result = TileSim::Core::contract_fail_closed(
                        ErrorCategory::ContractViolation, "COLLECTIVE_DEPENDENCY_INVARIANT_FAILED",
                        "collective step dependencies must resolve inside the plan", collective_id);
                    return report;
                }
            }
        }
    }
    if (demand_index_.size() != step_count) {
        report.result = TileSim::Core::contract_fail_closed(
            ErrorCategory::ContractViolation, "COLLECTIVE_DEMAND_INDEX_INVARIANT_FAILED",
            "each collective step must own exactly one demand identity", "demand_index");
        return report;
    }
    report.owned_object_count = step_count;
    report.result = TileSim::Core::contract_success();
    return report;
}

const std::map<std::string, std::vector<CollectiveStep>> &
CollectiveStateMachine::plans() const noexcept {
    return plans_;
}

std::string to_string(const CollectiveAlgorithm algorithm) {
    switch (algorithm) {
    case CollectiveAlgorithm::WholeGroup:
        return "whole_group";
    case CollectiveAlgorithm::Ring:
        return "ring";
    case CollectiveAlgorithm::Tree:
        return "tree";
    case CollectiveAlgorithm::Hierarchical:
        return "hierarchical";
    }
    return "unknown";
}

std::string to_string(const CollectiveStepState state) {
    switch (state) {
    case CollectiveStepState::Waiting:
        return "waiting";
    case CollectiveStepState::Ready:
        return "ready";
    case CollectiveStepState::InFlight:
        return "in_flight";
    case CollectiveStepState::Completed:
        return "completed";
    }
    return "unknown";
}

} // namespace Collective
} // namespace TileSim
