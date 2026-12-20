#ifndef TILESIM_CORE_RESOURCE_CONVERGENCE_H
#define TILESIM_CORE_RESOURCE_CONVERGENCE_H

#include "Core/SimulationTypes.h"
#include "S6_Fabric/ModularFabric.h"

#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace TileSim {
namespace Core {

struct ResourceConvergenceInput {
    S3MemoryTrace s3_trace;
    S4DeviceTrace s4_trace;
    S5CollectiveTrace s5_trace;
    TileSim::Fabric::TopologySpec topology;
    std::unordered_map<std::string, uint64_t> release_times;
    std::string scenario_name = "resource_converged_s6";
};

struct ResourceConvergenceIssue {
    std::string issue_id;
    std::string phase_id;
    std::string node_id;
    std::string detail;
};

struct ResourceConvergenceReport {
    size_t collective_phase_count = 0;
    size_t pd_handoff_event_count = 0;
    size_t converged_request_count = 0;
    size_t converged_pd_handoff_count = 0;
    size_t missing_memory_event_count = 0;
    size_t missing_device_task_count = 0;
    std::vector<ResourceConvergenceIssue> issues;

    bool complete() const {
        return !issues.empty() ? false : (collective_phase_count + pd_handoff_event_count) == converged_request_count;
    }
};

struct ResourceConvergenceResult {
    TileSim::Fabric::ScenarioSpec scenario;
    ResourceConvergenceReport report;
};

ResourceConvergenceResult converge_resource_semantics_to_s6(
    const ResourceConvergenceInput& input);

TileSim::Fabric::ScenarioSpec converge_resource_semantics_to_s6_scenario(
    const ResourceConvergenceInput& input);

} // namespace Core
} // namespace TileSim

#endif // TILESIM_CORE_RESOURCE_CONVERGENCE_H
