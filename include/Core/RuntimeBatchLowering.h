#ifndef TILESIM_CORE_RUNTIME_BATCH_LOWERING_H
#define TILESIM_CORE_RUNTIME_BATCH_LOWERING_H

#include "Core/SimulationTypes.h"

namespace TileSim {
namespace Core {

struct RuntimeLoweringResult {
    S2ExecutionTrace s2_trace;
    S1RuntimeEventTrace event_trace;
};

struct RuntimeKvPressureWindow {
    std::string request_id;
    uint64_t pressure_time_ps = 0;
    uint64_t relief_time_ps = 0;
    bool has_relief_time = false;
};

struct RuntimeBatchCompletionConstraint {
    std::string batch_id;
    uint64_t service_time_ps = 0;
};

struct RuntimeNetworkPressureWindow {
    uint64_t pressure_time_ps = 0;
    uint64_t relief_time_ps = 0;
    bool has_relief_time = false;
};

class RuntimeBatchLowering {
public:
    void validate(const S1RuntimeTrace& trace, bool physical_resource_host = false) const;
    S2ExecutionTrace lower(const S1RuntimeTrace& trace) const;
    RuntimeLoweringResult lower_with_events(const S1RuntimeTrace& trace) const;
    RuntimeLoweringResult
    lower_with_events(const S1RuntimeTrace &trace,
                      const std::vector<RuntimeKvPressureWindow> &kv_pressure_windows) const;
    RuntimeLoweringResult lower_with_events(
        const S1RuntimeTrace &trace,
        const std::vector<RuntimeKvPressureWindow> &kv_pressure_windows,
        const std::vector<RuntimeBatchCompletionConstraint> &batch_completion_constraints) const;
    RuntimeLoweringResult lower_with_events(
        const S1RuntimeTrace &trace,
        const std::vector<RuntimeKvPressureWindow> &kv_pressure_windows,
        const std::vector<RuntimeBatchCompletionConstraint> &batch_completion_constraints,
        const std::vector<RuntimeNetworkPressureWindow> &network_pressure_windows) const;
};

} // namespace Core
} // namespace TileSim

#endif // TILESIM_CORE_RUNTIME_BATCH_LOWERING_H
