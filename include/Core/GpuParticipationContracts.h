#ifndef TILESIM_CORE_GPU_PARTICIPATION_CONTRACTS_H
#define TILESIM_CORE_GPU_PARTICIPATION_CONTRACTS_H

#include "Core/PlatformContracts.h"

#include <cstdint>
#include <string>
#include <vector>

namespace TileSim {
namespace Core {

inline constexpr const char *kGpuEnvironmentSchemaVersion = "tilesim.gpu.environment.v1";
inline constexpr const char *kGpuTaskFragmentSchemaVersion = "tilesim.gpu.task_fragment.v1";
inline constexpr const char *kGpuObservationSchemaVersion = "tilesim.gpu.network_observation.v1";
inline constexpr const char *kGpuExecutionReceiptSchemaVersion = "tilesim.gpu.execution_receipt.v2";
inline constexpr const char *kGpuCommunicationDemandBatchSchemaVersion =
    "tilesim.gpu.communication_demand_batch.v1";

struct GpuEnvironmentManifest {
    std::string schema_version = kGpuEnvironmentSchemaVersion;
    std::string environment_id;
    std::string physical_run_id;
    std::string gpu_model;
    std::string gpu_uuid;
    std::string driver_version;
    std::string cuda_runtime_version;
    std::string inference_engine;
    std::string inference_engine_version;
    std::string compiler;
    std::string compiler_version;
    std::string communication_library;
    std::string communication_library_version;
    std::size_t warm_up_iterations = 0;
    std::string synchronization_method;
    std::uint64_t capture_start_ns = 0;
    std::uint64_t capture_end_ns = 0;
    std::string clock_domain;
    std::string instrumentation_overhead_status;
};

struct GpuTaskFragment {
    std::string schema_version = kGpuTaskFragmentSchemaVersion;
    std::string task_id;
    std::string fragment_id;
    std::string operation_kind;
    std::vector<std::uint64_t> shape;
    std::string layout;
    std::string data_type;
    std::string device_id;
    std::string communication_kind;
    std::string communication_algorithm;
    std::vector<std::string> communication_participants;
    std::uint64_t communication_bytes = 0;
    bool numerical_output_may_drive_simulation_semantics = false;
};

struct GpuNetworkObservation {
    std::string schema_version = kGpuObservationSchemaVersion;
    std::string observation_id;
    std::string physical_run_id;
    std::string task_id;
    std::string clock_domain;
    std::uint64_t observed_start_ns = 0;
    std::uint64_t observed_end_ns = 0;
    std::uint64_t observed_bytes = 0;
    std::size_t dropped_record_count = 0;
    bool truncated = false;
    bool may_drive_simulated_network_completion = false;
};

struct GpuParticipationRequest {
    GpuParticipationMode mode = GpuParticipationMode::GpuFree;
    bool hardware_available = false;
    bool has_environment_manifest = false;
    GpuEnvironmentManifest environment;
    bool has_task_fragment = false;
    GpuTaskFragment task;
};

struct GpuExecutionReceipt {
    std::string schema_version = kGpuExecutionReceiptSchemaVersion;
    std::string adapter_id;
    std::string physical_run_id;
    std::string task_id;
    std::string device_id;
    std::string clock_domain;
    std::uint64_t execution_start_ns = 0;
    std::uint64_t execution_end_ns = 0;
    bool synchronized = false;
    bool numerical_output_used_for_simulation = false;
};

struct GpuCommunicationRound {
    std::uint64_t round_index = 0;
    std::vector<CommunicationDemandContract> demands;
};

struct GpuCommunicationDemandBatch {
    std::string schema_version = kGpuCommunicationDemandBatchSchemaVersion;
    std::string task_id;
    std::string communication_kind;
    std::string communication_algorithm;
    std::vector<std::string> participants;
    std::uint64_t payload_bytes = 0;
    std::uint64_t expected_wire_bytes = 0;
    std::vector<GpuCommunicationRound> rounds;
};

struct GpuCommunicationLoweringResult {
    ContractResult result;
    GpuCommunicationDemandBatch batch;
};

ContractResult validate_gpu_environment_manifest(const GpuEnvironmentManifest &manifest);
ContractResult validate_gpu_task_fragment(const GpuTaskFragment &fragment);
ContractResult validate_gpu_network_observation(const GpuNetworkObservation &observation);
ContractResult validate_gpu_observation_context(const GpuParticipationRequest &request,
                                                const GpuNetworkObservation &observation);
ContractResult validate_gpu_participation_request(const GpuParticipationRequest &request);
ContractResult validate_gpu_execution_receipt(const GpuParticipationRequest &request,
                                              const GpuExecutionReceipt &receipt,
                                              const std::string &expected_adapter_id);
ContractResult validate_gpu_communication_demand_batch(const GpuCommunicationDemandBatch &batch);
GpuCommunicationLoweringResult lower_gpu_task_communication(const GpuTaskFragment &fragment);

class IGpuCommunicationDemandSink {
  public:
    virtual ~IGpuCommunicationDemandSink() = default;
    virtual ContractResult preflight(const GpuCommunicationDemandBatch &batch) const = 0;
    virtual ContractResult ingest(const GpuCommunicationDemandBatch &batch) = 0;
};

class IGpuObservationEvidenceSink {
  public:
    virtual ~IGpuObservationEvidenceSink() = default;
    virtual ContractResult ingest(const GpuNetworkObservation &observation) = 0;
};
std::string to_json(const GpuEnvironmentManifest &manifest);
std::string to_json(const GpuNetworkObservation &observation);

} // namespace Core
} // namespace TileSim

#endif // TILESIM_CORE_GPU_PARTICIPATION_CONTRACTS_H
