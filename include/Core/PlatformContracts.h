#ifndef TILESIM_CORE_PLATFORM_CONTRACTS_H
#define TILESIM_CORE_PLATFORM_CONTRACTS_H

#include "Core/SimulationTypes.h"

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace TileSim {
namespace Core {

inline constexpr const char *kPlatformContractSchemaVersion = "tilesim.platform.contracts.v1";

enum class TimeUnit { Picosecond };

enum class ByteUnit { Byte };

enum class GpuParticipationMode { GpuFree, GpuAssistedTrace, GpuInLoop };

enum class EvidenceGrade {
    SyntheticConsistency,
    CompatibilityCrossCheck,
    RealCalibration,
    HeldOutRealValidation
};

enum class ErrorCategory {
    InvalidInput,
    UnsupportedFeature,
    DependencyUnavailable,
    ContractViolation,
    InternalFailure
};

enum class ResultStatus { Succeeded, Rejected, Failed, Unsupported };

enum class TargetStateDomain {
    RequestQueue,
    LogicalCachePolicy,
    PhysicalCacheResidency,
    ExecutionProgress,
    DeviceResources,
    CollectiveProgress,
    NetworkResources,
    GlobalTimeline,
    MetricsAndAttribution
};

enum class StateOwner {
    InferenceRuntime,
    KvCacheModel,
    ExecutionSemantics,
    DevicePerformanceModel,
    CollectiveSemantics,
    NetworkHardwareResources,
    SimulationKernel,
    CalibrationValidationAttribution
};

struct ContractError {
    ErrorCategory category = ErrorCategory::InternalFailure;
    std::string code;
    std::string message;
    std::string field_path;
    bool retriable = false;
};

struct ContractResult {
    ResultStatus status = ResultStatus::Failed;
    std::vector<ContractError> errors;

    bool succeeded() const noexcept;
};

ContractResult contract_success();
ContractResult contract_fail_closed(ErrorCategory category, const std::string &code,
                                    const std::string &message, const std::string &field_path = "",
                                    bool retriable = false);

struct ContractHeader {
    std::string schema_version = kPlatformContractSchemaVersion;
    std::string contract_kind;
    std::string object_id;
    TraceSourceMode source_mode = TraceSourceMode::SyntheticTrace;
    GpuParticipationMode gpu_participation_mode = GpuParticipationMode::GpuFree;
    FidelityTier fidelity_tier = FidelityTier::Analytical;
    EvidenceGrade evidence_grade = EvidenceGrade::SyntheticConsistency;
};

struct RequestContract {
    ContractHeader header;
    std::string request_id;
    std::string model_id;
    uint64_t arrival_time_ps = 0;
};

struct EngineDecisionContract {
    ContractHeader header;
    std::string decision_id;
    std::string request_id;
    std::string decision_kind;
};

struct ModelExecutionCallContract {
    ContractHeader header;
    std::string call_id;
    std::string decision_id;
    std::string request_id;
};

struct ExecutionFragmentContract {
    ContractHeader header;
    std::string fragment_id;
    std::string model_execution_call_id;
    std::string partition_reference;
    std::vector<std::string> dependency_fragment_ids;
};

struct ResourceOperationContract {
    ContractHeader header;
    std::string operation_id;
    std::string fragment_id;
    std::string resource_kind;
    uint64_t bytes = 0;
};

struct CommunicationDemandContract {
    ContractHeader header;
    std::string demand_id;
    std::string resource_operation_id;
    std::string source_endpoint;
    std::string destination_endpoint;
    uint64_t bytes = 0;
};

struct SimulationEventContract {
    ContractHeader header;
    std::string event_id;
    std::string subject_id;
    std::string event_kind;
    uint64_t event_time_ps = 0;
    std::vector<std::string> dependency_event_ids;
};

struct RunConfigurationContract {
    ContractHeader header;
    std::string run_id;
    TimeUnit time_unit = TimeUnit::Picosecond;
    ByteUnit byte_unit = ByteUnit::Byte;
};

struct SimulationResultContract {
    ContractHeader header;
    std::string run_id;
    ContractResult result;
    std::vector<std::string> output_artifact_ids;
};

struct PlatformContractBundle {
    std::string schema_version = kPlatformContractSchemaVersion;
    RequestContract request;
    EngineDecisionContract engine_decision;
    ModelExecutionCallContract model_execution_call;
    ExecutionFragmentContract execution_fragment;
    ResourceOperationContract resource_operation;
    CommunicationDemandContract communication_demand;
    SimulationEventContract simulation_event;
    RunConfigurationContract run_configuration;
    SimulationResultContract simulation_result;
};

struct PlatformContractParseResult {
    ContractResult result;
    PlatformContractBundle bundle;
};

std::string to_string(TimeUnit value);
std::string to_string(ByteUnit value);
std::string to_string(GpuParticipationMode value);
std::string to_string(EvidenceGrade value);
std::string to_string(ErrorCategory value);
std::string to_string(ResultStatus value);
std::string to_string(TargetStateDomain value);
std::string to_string(StateOwner value);

StateOwner state_owner(TargetStateDomain domain);
std::vector<std::pair<TargetStateDomain, StateOwner>> canonical_state_ownership();

ContractResult validate_platform_contract_bundle(const PlatformContractBundle &bundle);
std::string serialize_platform_contract_bundle(const PlatformContractBundle &bundle);
PlatformContractParseResult parse_platform_contract_bundle(const std::string &json) noexcept;

} // namespace Core
} // namespace TileSim

#endif // TILESIM_CORE_PLATFORM_CONTRACTS_H
