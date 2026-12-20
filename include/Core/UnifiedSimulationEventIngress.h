#ifndef TILESIM_CORE_UNIFIED_SIMULATION_EVENT_INGRESS_H
#define TILESIM_CORE_UNIFIED_SIMULATION_EVENT_INGRESS_H

#include "Core/PlatformContracts.h"

#include <cstdint>
#include <string>
#include <vector>

namespace TileSim {
namespace Core {

inline constexpr const char *kUnifiedEventIngressSchemaVersion =
    "tilesim.simulation.event_ingress.v1";

enum class StableSimulationBoundary {
    Unspecified,
    Request,
    InferenceEngineState,
    ModelExecutionCall,
    ExecutionFragment,
    ResourceOperation,
    CommunicationDemand
};

enum class SimulationEventOrigin {
    InferenceRuntime,
    ExecutionSemantics,
    KvCacheModel,
    DevicePerformanceModel,
    CollectiveSemantics,
    NetworkHardwareResources
};

struct SimulationEventIngressRecord {
    StableSimulationBoundary boundary = StableSimulationBoundary::Unspecified;
    SimulationEventOrigin origin = SimulationEventOrigin::InferenceRuntime;
    SimulationEventContract event;
};

struct SimulationEventIngressBatch {
    std::string schema_version = kUnifiedEventIngressSchemaVersion;
    std::vector<SimulationEventIngressRecord> records;
};

struct SimulationEventLoadResult {
    ContractResult result;
    std::vector<SimulationEventIngressRecord> ordered_records;
    uint64_t first_event_time_ps = 0;
    uint64_t last_event_time_ps = 0;

    bool succeeded() const noexcept;
};

class UnifiedSimulationEventIngress {
  public:
    SimulationEventLoadResult
    load(const SimulationEventIngressBatch &batch, uint64_t current_global_time_ps,
         const std::vector<std::string> &completed_event_ids = {}) const noexcept;
};

std::string to_string(SimulationEventOrigin origin);
std::string to_string(StableSimulationBoundary boundary);

} // namespace Core
} // namespace TileSim

#endif // TILESIM_CORE_UNIFIED_SIMULATION_EVENT_INGRESS_H
