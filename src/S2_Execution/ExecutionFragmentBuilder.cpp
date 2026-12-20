#include "S2_Execution/ExecutionFragmentBuilder.h"

#include <deque>
#include <set>

namespace TileSim {
namespace Execution {

namespace {

bool is_expert_slice(const TilePartitionSlice &slice) {
    return slice.operation_kind == "moe_expert";
}

std::string fragment_id(const TileSim::Runtime::ModelExecutionCall &call,
                        const std::string &request_id, const std::string &partition_id) {
    return call.call_id + "::" + request_id + "::" + partition_id;
}

TileSim::Core::ContractResult validate_partition(const TilePartitionDescription &partition) {
    if (partition.partition_reference.empty() || partition.slices.empty()) {
        return TileSim::Core::contract_fail_closed(
            TileSim::Core::ErrorCategory::InvalidInput, "EXECUTION_PARTITION_INVALID",
            "Tile-granularity partition description requires a reference and slices");
    }
    std::set<std::string> ids;
    for (const TilePartitionSlice &slice : partition.slices) {
        if (slice.local_partition_id.empty() || slice.operation_kind.empty() ||
            slice.completion_condition.empty()) {
            return TileSim::Core::contract_fail_closed(
                TileSim::Core::ErrorCategory::InvalidInput, "EXECUTION_PARTITION_SLICE_INCOMPLETE",
                "partition slice requires id, operation kind, and completion condition",
                slice.local_partition_id);
        }
        if (!ids.insert(slice.local_partition_id).second) {
            return TileSim::Core::contract_fail_closed(
                TileSim::Core::ErrorCategory::ContractViolation,
                "EXECUTION_PARTITION_SLICE_DUPLICATED", "partition slice ids must be unique",
                slice.local_partition_id);
        }
    }
    for (const TilePartitionSlice &slice : partition.slices) {
        for (const std::string &dependency : slice.dependency_partition_ids) {
            if (ids.find(dependency) == ids.end()) {
                return TileSim::Core::contract_fail_closed(
                    TileSim::Core::ErrorCategory::ContractViolation,
                    "EXECUTION_PARTITION_DEPENDENCY_MISSING",
                    "partition dependency must reference a declared slice", dependency);
            }
        }
    }
    std::map<std::string, size_t> indegree;
    std::map<std::string, std::vector<std::string>> children;
    std::deque<std::string> ready;
    for (const auto &slice : partition.slices) {
        std::set<std::string> unique(slice.dependency_partition_ids.begin(),
                                     slice.dependency_partition_ids.end());
        if (unique.size() != slice.dependency_partition_ids.size())
            return TileSim::Core::contract_fail_closed(TileSim::Core::ErrorCategory::InvalidInput,
                                                       "EXECUTION_PARTITION_DEPENDENCY_DUPLICATED",
                                                       "dependency ids must be unique");
        indegree[slice.local_partition_id] = unique.size();
        if (unique.empty())
            ready.push_back(slice.local_partition_id);
        for (const auto &dep : unique)
            children[dep].push_back(slice.local_partition_id);
        if (slice.token_offsets && slice.token_offsets->first >= slice.token_offsets->second)
            return TileSim::Core::contract_fail_closed(TileSim::Core::ErrorCategory::InvalidInput,
                                                       "EXECUTION_PARTITION_RANGE_INVALID",
                                                       "slice requires a nonempty token interval");
        if (slice.tensor_shape.size() != slice.tensor_offset.size() ||
            slice.tensor_shape.size() != slice.tensor_extent.size())
            return TileSim::Core::contract_fail_closed(
                TileSim::Core::ErrorCategory::InvalidInput, "EXECUTION_PARTITION_SHAPE_INVALID",
                "tensor coordinates require equal dimensionality");
        for (size_t d = 0; d < slice.tensor_shape.size(); ++d)
            if (!slice.tensor_shape[d] || !slice.tensor_extent[d] ||
                slice.tensor_offset[d] >= slice.tensor_shape[d] ||
                slice.tensor_extent[d] > slice.tensor_shape[d] - slice.tensor_offset[d])
                return TileSim::Core::contract_fail_closed(
                    TileSim::Core::ErrorCategory::InvalidInput, "EXECUTION_PARTITION_SHAPE_INVALID",
                    "tensor region is outside its shape");
    }
    size_t visited = 0;
    while (!ready.empty()) {
        const auto id = ready.front();
        ready.pop_front();
        ++visited;
        for (const auto &child : children[id])
            if (--indegree[child] == 0)
                ready.push_back(child);
    }
    if (visited != partition.slices.size())
        return TileSim::Core::contract_fail_closed(
            TileSim::Core::ErrorCategory::InvalidInput, "EXECUTION_PARTITION_CYCLE",
            "partition dependencies must form an acyclic graph");
    return TileSim::Core::contract_success();
}

} // namespace

bool ExecutionFragmentBuildResult::succeeded() const noexcept {
    return result.succeeded();
}

ExecutionFragmentBuildResult ExecutionFragmentBuilder::build(
    const TileSim::Runtime::ModelExecutionCall &call, const TilePartitionDescription &partition,
    const std::optional<OnlineRoutingResolution> &routing_resolution) const noexcept {
    ExecutionFragmentBuildResult built;
    built.result = validate_partition(partition);
    if (!built.result.succeeded()) {
        return built;
    }
    if (call.call_id.empty() || call.request_ids.empty()) {
        built.result = TileSim::Core::contract_fail_closed(
            TileSim::Core::ErrorCategory::InvalidInput, "EXECUTION_MODEL_CALL_INVALID",
            "model-execution call requires an id and request membership");
        return built;
    }
    for (const std::string &request_id : call.request_ids) {
        const auto begin = call.token_begin.find(request_id);
        const auto end = call.token_end.find(request_id);
        if (begin == call.token_begin.end() || end == call.token_end.end() ||
            begin->second >= end->second) {
            built.result = TileSim::Core::contract_fail_closed(
                TileSim::Core::ErrorCategory::ContractViolation,
                "EXECUTION_MODEL_CALL_RANGE_INVALID",
                "every request in a model-execution call requires a non-empty token range",
                request_id);
            return built;
        }
    }

    std::set<std::string> members(call.request_ids.begin(), call.request_ids.end());
    if (members.size() != call.request_ids.size()) {
        built.result = TileSim::Core::contract_fail_closed(
            TileSim::Core::ErrorCategory::InvalidInput, "EXECUTION_MODEL_CALL_DUPLICATE_REQUEST",
            "request membership must be unique");
        return built;
    }
    for (const auto &id : call.request_ids)
        for (const auto &slice : partition.slices)
            if (slice.token_offsets &&
                slice.token_offsets->second > call.token_end.at(id) - call.token_begin.at(id)) {
                built.result = TileSim::Core::contract_fail_closed(
                    TileSim::Core::ErrorCategory::InvalidInput, "EXECUTION_PARTITION_RANGE_INVALID",
                    "slice is outside model-call token interval");
                return built;
            }
    const bool online_moe =
        call.moe_routing_mode == TileSim::Runtime::MoeRoutingMode::OnlineDeferred;
    std::set<std::string> post_router_partitions;
    for (const TilePartitionSlice &slice : partition.slices) {
        if (is_expert_slice(slice)) {
            post_router_partitions.insert(slice.local_partition_id);
        }
    }
    bool changed = true;
    while (changed) {
        changed = false;
        for (const TilePartitionSlice &slice : partition.slices) {
            if (post_router_partitions.find(slice.local_partition_id) !=
                post_router_partitions.end()) {
                continue;
            }
            for (const std::string &dependency : slice.dependency_partition_ids) {
                if (post_router_partitions.find(dependency) != post_router_partitions.end()) {
                    post_router_partitions.insert(slice.local_partition_id);
                    changed = true;
                    break;
                }
            }
        }
    }
    if (routing_resolution.has_value()) {
        if (!online_moe || routing_resolution->model_execution_call_id != call.call_id ||
            !routing_resolution->router_completed) {
            built.result = TileSim::Core::contract_fail_closed(
                TileSim::Core::ErrorCategory::ContractViolation,
                "EXECUTION_ROUTING_RESOLUTION_INVALID",
                "online routing resolution must match the call and follow router completion",
                call.call_id);
            return built;
        }
        for (const std::string &request_id : call.request_ids) {
            const auto assignments = routing_resolution->expert_assignments.find(request_id);
            if (assignments == routing_resolution->expert_assignments.end() ||
                assignments->second.empty()) {
                built.result = TileSim::Core::contract_fail_closed(
                    TileSim::Core::ErrorCategory::ContractViolation,
                    "EXECUTION_ROUTING_ASSIGNMENT_MISSING",
                    "router completion must provide expert assignments for every request",
                    request_id);
                return built;
            }
        }
        built.post_router_expansion = true;
    }

    // Stable topological order also accepts normalized traces serialized out of order.
    std::map<std::string, size_t> unresolved;
    std::map<std::string, std::vector<const TilePartitionSlice *>> successors;
    std::deque<const TilePartitionSlice *> ready_slices;
    std::vector<const TilePartitionSlice *> ordered;
    for (const auto &slice : partition.slices) {
        unresolved[slice.local_partition_id] = slice.dependency_partition_ids.size();
        if (slice.dependency_partition_ids.empty())
            ready_slices.push_back(&slice);
        for (const auto &dep : slice.dependency_partition_ids)
            successors[dep].push_back(&slice);
    }
    while (!ready_slices.empty()) {
        const auto *slice = ready_slices.front();
        ready_slices.pop_front();
        ordered.push_back(slice);
        for (const auto *child : successors[slice->local_partition_id])
            if (--unresolved[child->local_partition_id] == 0)
                ready_slices.push_back(child);
    }
    for (const std::string &request_id : call.request_ids) {
        for (const auto *slice_ptr : ordered) {
            const auto &slice = *slice_ptr;
            const bool post_router_slice = post_router_partitions.find(slice.local_partition_id) !=
                                           post_router_partitions.end();
            if (online_moe && !routing_resolution.has_value() && post_router_slice) {
                built.online_routing_pending = true;
                continue;
            }
            if (online_moe && routing_resolution.has_value() && !post_router_slice) {
                continue;
            }

            ExecutionFragment fragment;
            fragment.fragment_id = fragment_id(call, request_id, slice.local_partition_id);
            fragment.model_execution_call_id = call.call_id;
            fragment.batch_id = call.batch_id;
            fragment.iteration_id = call.iteration_id;
            fragment.request_id = request_id;
            fragment.partition_reference = partition.partition_reference;
            fragment.partition_source_kind = partition.source_kind;
            fragment.local_partition_id = slice.local_partition_id;
            fragment.operation_kind = slice.operation_kind;
            fragment.data_begin_token = call.token_begin.at(request_id);
            fragment.data_end_token = call.token_end.at(request_id);
            fragment.data_request_id = request_id;
            fragment.partition_evidence = partition.evidence;
            fragment.tensor_shape = slice.tensor_shape;
            fragment.tensor_offset = slice.tensor_offset;
            fragment.tensor_extent = slice.tensor_extent;
            if (slice.token_offsets) {
                fragment.data_begin_token =
                    call.token_begin.at(request_id) + slice.token_offsets->first;
                fragment.data_end_token =
                    call.token_begin.at(request_id) + slice.token_offsets->second;
            }
            fragment.completion_condition = slice.completion_condition;
            for (const std::string &dependency : slice.dependency_partition_ids) {
                fragment.dependency_fragment_ids.push_back(
                    fragment_id(call, request_id, dependency));
            }
            if (is_expert_slice(slice)) {
                if (call.moe_routing_mode == TileSim::Runtime::MoeRoutingMode::OfflineObserved) {
                    const auto shared = call.observed_routing_tables.find(request_id);
                    const auto legacy = call.observed_expert_assignments.find(request_id);
                    const auto *assignments = shared != call.observed_routing_tables.end() && shared->second
                                                  ? shared->second.get()
                                                  : legacy == call.observed_expert_assignments.end() ? nullptr : &legacy->second;
                    if (assignments == nullptr || assignments->empty()) {
                        built.result = TileSim::Core::contract_fail_closed(
                            TileSim::Core::ErrorCategory::ContractViolation,
                            "EXECUTION_OFFLINE_ROUTING_ASSIGNMENT_MISSING",
                            "offline-routed model call must carry observed expert assignments",
                            request_id);
                        built.fragments.clear();
                        return built;
                    }
                    fragment.expert_assignments = *assignments;
                } else if (routing_resolution.has_value()) {
                    fragment.expert_assignments =
                        routing_resolution->expert_assignments.at(request_id);
                }
            }
            built.fragments.push_back(std::move(fragment));
        }
    }

    built.result = TileSim::Core::contract_success();
    return built;
}

std::string to_string(const PartitionSourceKind kind) {
    switch (kind) {
    case PartitionSourceKind::CompilerDerived:
        return "compiler_derived";
    case PartitionSourceKind::Generated:
        return "generated";
    case PartitionSourceKind::ObservedTrace:
        return "observed_trace";
    }
    return "unknown";
}

} // namespace Execution
} // namespace TileSim
