#ifndef TILESIM_CORE_RESOURCE_SEMANTIC_CONTRACTS_H
#define TILESIM_CORE_RESOURCE_SEMANTIC_CONTRACTS_H

#include "Core/ResourceSemanticOperationContracts.h"
#include "Core/ResourceSemanticTypes.h"
#include "S2_Execution/ExecutionFragmentBuilder.h"
#include "S2_Execution/FragmentBufferState.h"

#include <optional>
#include <vector>

namespace TileSim {
namespace Core {

struct FragmentResourceIntent {
    TileSim::Execution::ExecutionFragment fragment;
    std::vector<Execution::FragmentBufferOutput> buffer_outputs;
    uint64_t event_time_ps = 0;
    uint64_t expected_fragment_count_for_call = 1;
    std::optional<TileSim::Memory::KVCacheOperation> kv_operation;
    std::optional<TileSim::S4::DeviceResourceTask> device_task;
    std::optional<TileSim::Collective::CollectiveOperation> collective_operation;
    // DES host ordering across batch members; never a cross-request resource dependency.
    std::vector<std::string> scheduling_dependency_fragment_ids;
};

struct ResourceSemanticStepResult {
    ContractResult result;
    std::vector<ResourceOperationRecord> operations;
    std::vector<NetworkDemandRecord> network_demands;
    std::vector<ResourceFeedback> feedback;

    bool succeeded() const noexcept {
        return result.succeeded();
    }
};

} // namespace Core
} // namespace TileSim

#endif // TILESIM_CORE_RESOURCE_SEMANTIC_CONTRACTS_H
