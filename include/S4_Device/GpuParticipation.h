#ifndef TILESIM_S4_DEVICE_GPU_PARTICIPATION_H
#define TILESIM_S4_DEVICE_GPU_PARTICIPATION_H

#include "Core/GpuParticipationContracts.h"
#include "Core/PlatformContracts.h"

#include <memory>
#include <vector>

namespace TileSim {
namespace Device {

enum class GpuParticipationCommitState {
    NoPhysicalExecution,
    PhysicalExecutionCommitted,
    PartiallyCommitted,
    FullyCommitted
};

struct GpuParticipationExecutionResult {
    Core::ContractResult result;
    Core::GpuParticipationMode mode = Core::GpuParticipationMode::GpuFree;
    GpuParticipationCommitState commit_state = GpuParticipationCommitState::NoPhysicalExecution;
    bool retry_safe = true;
    bool communication_demand_emitted = false;
    bool communication_network_execution_completed = false;
    std::vector<Core::CommunicationDemandContract> communication_demands;
    Core::GpuCommunicationDemandBatch communication_demand_batch;
    bool execution_receipt_emitted = false;
    Core::GpuExecutionReceipt execution_receipt;
    bool independent_observation_evidence_emitted = false;
    Core::GpuNetworkObservation independent_observation_evidence;
};

class IGpuTaskExecutionAdapter {
  public:
    virtual ~IGpuTaskExecutionAdapter() = default;
    virtual std::string adapter_id() const = 0;
    virtual Core::ContractResult execute(const Core::GpuEnvironmentManifest &environment,
                                         const Core::GpuTaskFragment &task,
                                         Core::GpuExecutionReceipt &receipt) = 0;
};

class GpuParticipationExecutor {
  public:
    explicit GpuParticipationExecutor(
        std::shared_ptr<IGpuTaskExecutionAdapter> execution_adapter = nullptr,
        std::shared_ptr<Core::IGpuCommunicationDemandSink> communication_sink = nullptr,
        std::shared_ptr<Core::IGpuObservationEvidenceSink> observation_sink = nullptr);
    GpuParticipationExecutionResult
    execute(const Core::GpuParticipationRequest &request,
            const Core::GpuNetworkObservation *observation = nullptr) const;

  private:
    std::shared_ptr<IGpuTaskExecutionAdapter> execution_adapter_;
    std::shared_ptr<Core::IGpuCommunicationDemandSink> communication_sink_;
    std::shared_ptr<Core::IGpuObservationEvidenceSink> observation_sink_;
};

} // namespace Device
} // namespace TileSim

#endif // TILESIM_S4_DEVICE_GPU_PARTICIPATION_H
