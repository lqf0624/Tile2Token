#ifndef TILESIM_S2_EXECUTION_EXECUTION_FRAGMENT_BUILDER_H
#define TILESIM_S2_EXECUTION_EXECUTION_FRAGMENT_BUILDER_H

#include "Core/PlatformContracts.h"
#include "S1_Runtime/RuntimeStateMachine.h"

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace TileSim {
namespace Execution {

enum class PartitionSourceKind { CompilerDerived, Generated, ObservedTrace };
struct PartitionEvidence {
    std::string source_mode, source_id, generation_method, calibration_level, allowed_claim_scope;
    std::vector<std::string> observed_fields, inferred_fields;
};

struct TilePartitionSlice {
    std::string local_partition_id;
    std::string operation_kind;
    std::vector<std::string> dependency_partition_ids;
    std::string completion_condition;
    // Half-open offsets relative to each request's model-call token window.
    std::optional<std::pair<uint64_t, uint64_t>> token_offsets = std::nullopt;
    std::vector<uint64_t> tensor_shape = {}, tensor_offset = {}, tensor_extent = {};
};

struct TilePartitionDescription {
    std::string partition_reference;
    PartitionSourceKind source_kind = PartitionSourceKind::Generated;
    std::vector<TilePartitionSlice> slices;
    PartitionEvidence evidence;
};

struct OnlineRoutingResolution {
    std::string model_execution_call_id;
    bool router_completed = false;
    std::map<std::string, std::vector<uint64_t>> expert_assignments;
};

struct ExecutionFragment {
    std::string fragment_id;
    std::string model_execution_call_id;
    // Runtime lineage copied from the owning model call.  These are optional
    // for legacy traces but become mandatory when a caller supplies them.
    std::string batch_id;
    std::string iteration_id;
    std::string request_id;
    std::string partition_reference;
    PartitionSourceKind partition_source_kind = PartitionSourceKind::Generated;
    std::string local_partition_id;
    std::string operation_kind;
    std::string modeling_granularity = "tile";
    uint64_t data_begin_token = 0;
    uint64_t data_end_token = 0;
    std::vector<std::string> dependency_fragment_ids;
    std::vector<uint64_t> expert_assignments;
    std::vector<uint64_t> data_token_indices;
    std::string completion_condition;
    // Data coordinates may belong to a batch member other than the resource owner.
    std::string data_request_id;
    std::vector<uint64_t> tensor_shape, tensor_offset, tensor_extent;
    PartitionEvidence partition_evidence;
};

struct ExecutionFragmentBuildResult {
    TileSim::Core::ContractResult result;
    std::vector<ExecutionFragment> fragments;
    bool online_routing_pending = false;
    bool post_router_expansion = false;

    bool succeeded() const noexcept;
};

class ExecutionFragmentBuilder {
  public:
    ExecutionFragmentBuildResult build(const TileSim::Runtime::ModelExecutionCall &call,
                                       const TilePartitionDescription &partition,
                                       const std::optional<OnlineRoutingResolution>
                                           &routing_resolution = std::nullopt) const noexcept;
};

std::string to_string(PartitionSourceKind kind);

} // namespace Execution
} // namespace TileSim

#endif // TILESIM_S2_EXECUTION_EXECUTION_FRAGMENT_BUILDER_H
