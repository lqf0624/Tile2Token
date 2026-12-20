#pragma once
#include "Core/JsonValue.h"
#include "Core/ResourceSemanticContracts.h"
#include "Core/SimulationTypes.h"
#include "S1_Runtime/RuntimeStateMachine.h"
#include "S6_Fabric/ModularFabric.h"
#include <stdexcept>
namespace TileSim::Core {
struct S7HostResult;
struct TraceKvEvents;
ParallelExecutionPlan parse_parallel_plan(const JsonObject &);
std::string parallel_plan_json(const ParallelExecutionPlan &);
void validate_parallel_plan(const DenseExecutionProfile &);
std::string parallel_group(const ParallelReplica &);
const ParallelReplica &parallel_replica(const DenseExecutionProfile &, const S1RuntimeRequest &);
const ParallelStage &parallel_stage(const DenseExecutionProfile &, const S1RuntimeRequest &,
                                    const std::string &);
std::map<std::string, uint64_t> parallel_pool_capacities(const DenseExecutionProfile &);
std::map<std::string, uint64_t> parallel_group_token_capacities(const DenseExecutionProfile &);
uint64_t parallel_reservation_tokens(const DenseExecutionProfile &, const S1RuntimeRequest &);
void validate_parallel_memory(const DenseExecutionProfile &, const Fabric::TopologySpec &,
                              const std::map<std::string, uint64_t> &scratch = {});
// Bounds only fragments introduced by parallel expansion, not the imported work.
struct ParallelExpansionBound {
    uint64_t kv_fragments = 0;
    uint64_t transfer_fragments = 0;
    uint64_t added_fragments = 0;
};
ParallelExpansionBound parallel_expansion_bound(const DenseExecutionProfile &,
                                                const S1RuntimeRequest &, size_t request_count,
                                                size_t combine_count);
std::vector<FragmentResourceIntent> expand_parallel_execution(
    const DenseExecutionProfile &, const Runtime::ModelExecutionCall &,
    const std::map<std::string, S1RuntimeRequest> &, std::map<std::string, uint64_t> &,
    const std::vector<FragmentResourceIntent> &, const TraceKvEvents * = nullptr);
std::string parallel_kv_pool(const ParallelReplica &, const ParallelStage &, size_t rank,
                             bool decode = false);
Memory::KVPlacementRef parallel_kv_placement(const DenseExecutionProfile &, const ParallelReplica &,
                                             const ParallelStage &, size_t rank,
                                             bool decode = false);
uint64_t parallel_stage_token_bytes(const DenseExecutionProfile &, const ParallelStage &);
uint64_t parallel_kv_page_bytes(const DenseExecutionProfile &, const ParallelStage &);
bool parallel_pd_enabled(const DenseExecutionProfile &);
DenseExecutionProfile parallel_moe_profile(const DenseExecutionProfile &, const ParallelStage &);

MoeFusedCallVariant resolve_moe_fused_variant(const MoeDesProfile &, const std::string &call_id,
                                              uint64_t launch_rows = 0);
uint64_t observed_moe_expert(const DenseExecutionProfile &, const Runtime::ModelExecutionCall &,
                             const S1RuntimeRequest &, uint64_t layer, uint64_t token,
                             uint64_t choice);
std::vector<FragmentResourceIntent>
build_moe_expert_des(const DenseExecutionProfile &profile, const Runtime::ModelExecutionCall &call,
                     const std::map<std::string, S1RuntimeRequest> &requests,
                     const Execution::ExecutionFragment &router);
TailCauseChainReport build_dense_tail_attribution(const S7HostResult &host,
                                                  const TraceProvenance &provenance);
std::vector<TailCauseChainReport>
build_dense_request_attributions(const S7HostResult &host, const TraceProvenance &provenance);
DenseExecutionProfile parse_dense_execution_profile(const JsonObject &root,
                                                     bool permit_runtime_work = false);
std::string dense_execution_profile_json(const DenseExecutionProfile &profile);
std::map<std::string, DevicePlacementProfile> parse_device_placements(const JsonObject &);
std::string device_placements_json(const std::map<std::string, DevicePlacementProfile> &);
void validate_device_placements(const std::map<std::string, DevicePlacementProfile> &);
uint64_t placement_memory_bytes(const DenseExecutionProfile &, const std::string &);
void validate_dense_execution_profile(const DenseExecutionProfile &profile);
inline constexpr uint64_t kDenseExecutionEventLimit = 10000000;
class DenseEventEstimateExceeded : public std::runtime_error {
  public:
    using std::runtime_error::runtime_error;
};
uint64_t dense_execution_event_budget(const S1RuntimeTrace &trace);
std::vector<FragmentResourceIntent>
expand_rank_execution(const DenseExecutionProfile &, const Runtime::ModelExecutionCall &,
                      const std::vector<std::string> &,
                      const std::vector<FragmentResourceIntent> &);
std::vector<FragmentResourceIntent>
build_attention_des(const DenseExecutionProfile &profile, const Runtime::ModelExecutionCall &call,
                    const std::map<std::string, S1RuntimeRequest> &requests,
                    const std::string &prefix, const std::string &predecessor);
std::vector<FragmentResourceIntent>
build_flash_decode_dispatch(const DenseExecutionProfile &, const Runtime::ModelExecutionCall &,
                            const std::map<std::string, S1RuntimeRequest> &,
                            const std::string &prefix, const std::string &predecessor);
std::vector<FragmentResourceIntent>
expand_unified_kernels(const DenseExecutionProfile &, const Runtime::ModelExecutionCall &,
                       const std::map<std::string, S1RuntimeRequest> &,
                       const std::vector<FragmentResourceIntent> &);
std::vector<FragmentResourceIntent>
expand_dense_gemm_des(const DenseExecutionProfile &profile, const Runtime::ModelExecutionCall &call,
                      const std::map<std::string, S1RuntimeRequest> &requests,
                      const std::vector<FragmentResourceIntent> &operators);
std::vector<FragmentResourceIntent>
build_dense_execution(const DenseExecutionProfile &profile, const Runtime::ModelExecutionCall &call,
                      const std::map<std::string, S1RuntimeRequest> &requests,
                      std::map<std::string, uint64_t> &allocated_bytes, uint64_t page_bytes,
                      bool cache_only = false,
                      const KernelEfficiencyConfig *execution_kernel = nullptr,
                      const TraceKvEvents *trace_kv = nullptr);
} // namespace TileSim::Core
