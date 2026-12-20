#ifndef TILESIM_S0_WORKLOAD_WORKLOAD_DESCRIPTION_H
#define TILESIM_S0_WORKLOAD_WORKLOAD_DESCRIPTION_H

#include "Core/PlatformContracts.h"
#include "Core/SimulationTypes.h"

#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace TileSim {
namespace Workload {

inline constexpr const char *kWorkloadDescriptionSchemaVersion = "tilesim.workload.description.v1";

enum class FieldProductionMode { FixedConfig, ReplayFact, DynamicDecision, Derived };

enum class ConstraintFamily { TaskScenario, SystemStructure, ExecutionProcess };

struct FieldSource {
    std::string field_path;
    FieldProductionMode production_mode = FieldProductionMode::FixedConfig;
    std::string source_reference;
};

struct TaskScenarioVariables {
    std::string scenario_kind;
    std::string arrival_process;
    uint64_t request_count = 0;
    uint64_t prompt_tokens_min = 0;
    uint64_t prompt_tokens_max = 0;
    uint64_t decode_tokens_min = 0;
    uint64_t decode_tokens_max = 0;
    uint64_t measurement_start_ps = 0;
    uint64_t measurement_end_ps = 0;
    uint64_t burst_size = 1;
    std::vector<std::string> tenant_ids;
};

struct SystemStructureVariables {
    std::string model_id;
    std::string engine_type;
    std::string engine_semantic_version;
    std::vector<std::string> device_ids;
    std::vector<std::string> endpoint_ids;
    std::vector<std::string> network_domain_ids;
    std::map<std::string, std::string> device_to_endpoint;
    uint64_t tensor_parallel_degree = 1;
    uint64_t pipeline_parallel_degree = 1;
    uint64_t expert_parallel_degree = 1;
    uint64_t moe_expert_count = 0;
    uint64_t experts_per_token = 0;
    uint64_t kv_capacity_tokens = 0;
};

struct ExecutionStageRule {
    std::string stage_id;
    std::string stage_kind;
    std::vector<std::string> dependency_stage_ids;
    uint64_t data_range_tokens = 0;
    std::vector<std::string> collective_participants;
    std::string cache_transition;
};

struct ExecutionProcessVariables {
    bool continuous_batching = false;
    uint64_t max_active_requests = 0;
    uint64_t max_batch_size = 0;
    uint64_t chunked_prefill_tokens = 0;
    std::string tile_partition_reference;
    std::string communication_domain_id;
    std::string moe_routing_mode;
    std::string offline_routing_source;
    std::vector<ExecutionStageRule> stages;
};

struct WorkloadEvidence {
    TileSim::Core::TraceSourceMode source_mode = TileSim::Core::TraceSourceMode::Unknown;
    TileSim::Core::AllowedClaimScope allowed_claim_scope =
        TileSim::Core::AllowedClaimScope::Unknown;
    std::string source_id;
    std::string generation_method;
};

struct WorkloadDescription {
    std::string schema_version = kWorkloadDescriptionSchemaVersion;
    std::string description_id;
    uint64_t random_seed = 0;
    TaskScenarioVariables task_scenario;
    SystemStructureVariables system_structure;
    ExecutionProcessVariables execution_process;
    WorkloadEvidence evidence;
    std::vector<FieldSource> field_sources;
};

struct ConstraintViolation {
    ConstraintFamily family = ConstraintFamily::TaskScenario;
    TileSim::Core::ContractError error;
};

struct WorkloadDescriptionValidation {
    TileSim::Core::ContractResult result;
    std::vector<ConstraintViolation> violations;

    bool valid() const noexcept;
};

struct FrozenWorkloadConfiguration {
    WorkloadDescription description;
    std::string canonical_summary;
    std::string fingerprint;
};

struct WorkloadDescriptionLoadResult {
    TileSim::Core::ContractResult result;
    WorkloadDescriptionValidation validation;
    FrozenWorkloadConfiguration frozen_configuration;

    bool succeeded() const noexcept;
};

class WorkloadDescriptionLoader {
  public:
    WorkloadDescriptionLoadResult load_from_file(const std::string &path) const noexcept;
    WorkloadDescriptionLoadResult load_from_json(const std::string &json) const noexcept;

    static WorkloadDescriptionValidation validate(const WorkloadDescription &description);
    static FrozenWorkloadConfiguration freeze(const WorkloadDescription &description);
};

std::string to_string(FieldProductionMode value);
std::string to_string(ConstraintFamily value);

} // namespace Workload
} // namespace TileSim

#endif // TILESIM_S0_WORKLOAD_WORKLOAD_DESCRIPTION_H
