#ifndef TILESIM_CORE_EXECUTION_RESOURCE_INTENT_BUILDER_H
#define TILESIM_CORE_EXECUTION_RESOURCE_INTENT_BUILDER_H

#include "Core/ResourceSemanticContracts.h"

#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace TileSim {
namespace Core {

enum class ParallelResourceKind {
    Local,
    TensorParallel,
    PipelineParallel,
    ExpertParallel,
    MoeExpert
};

struct ExecutionResourceDescriptor {
    ParallelResourceKind parallel_kind = ParallelResourceKind::Local;
    uint64_t expected_fragment_count_for_call = 1;
    uint64_t event_time_ps = 0;
    double device_flop_count = 0.0;
    uint64_t device_memory_bytes = 0;
    std::vector<uint64_t> device_shape;
    std::string device_stream_id = "default";
    uint64_t kv_bytes = 0;
    TileSim::Memory::KVOperationKind kv_operation_kind = TileSim::Memory::KVOperationKind::Allocate;
    std::string kv_content_key;
    std::string source_pool = "shared_pool";
    std::string destination_pool = "shared_pool";
    std::vector<std::string> participants;
    std::map<std::string, std::string> participant_groups;
    uint64_t communication_bytes = 0;
    uint64_t communication_chunk_bytes = 0;
    enum class TensorCollective { AllReduce, ReduceScatter, AllGather };
    TensorCollective tensor_collective = TensorCollective::AllReduce;
};

struct ExecutionResourceIntentBuildResult {
    ContractResult result;
    FragmentResourceIntent intent;

    bool succeeded() const noexcept {
        return result.succeeded();
    }
};

class ExecutionResourceIntentBuilder {
  public:
    ExecutionResourceIntentBuildResult
    build(const TileSim::Execution::ExecutionFragment &fragment,
          const ExecutionResourceDescriptor &descriptor) const noexcept;
};

std::string to_string(ParallelResourceKind kind);

} // namespace Core
} // namespace TileSim

#endif // TILESIM_CORE_EXECUTION_RESOURCE_INTENT_BUILDER_H
