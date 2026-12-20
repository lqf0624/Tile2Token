#ifndef TILESIM_CORE_STABLE_BOUNDARY_DES_HOST_H
#define TILESIM_CORE_STABLE_BOUNDARY_DES_HOST_H

#include "Core/DeterministicDesKernel.h"

#include <map>
#include <string>
#include <vector>

namespace TileSim {
namespace Core {

inline constexpr const char *kStableBoundaryDeclarationSchemaVersion =
    "tilesim.simulation.stable_boundary.v1";

enum class BoundaryStartMode { SnapshotContinuation, IdleResources, Prewarmed };

struct StableBoundaryDeclaration {
    std::string schema_version = kStableBoundaryDeclarationSchemaVersion;
    StableSimulationBoundary start_boundary = StableSimulationBoundary::Request;
    StableSimulationBoundary stop_boundary = StableSimulationBoundary::CommunicationDemand;
    BoundaryStartMode start_mode = BoundaryStartMode::IdleResources;
    uint64_t start_time_ps = 0;
    uint64_t stop_time_ps = UINT64_MAX;
    std::vector<std::string> active_object_ids;
    std::vector<std::string> readonly_fact_ids;
    std::vector<std::string> history_state_ids;
    std::vector<std::string> static_reference_ids;
    std::vector<std::string> performance_profile_ids;
    std::vector<std::string> active_modules;
    std::vector<std::string> completed_dependency_ids;
    std::map<std::string, std::string> completion_routes;
    SimulationEventIngressBatch initial_events;
    bool request_metric_inputs_complete = false;
};

struct BoundaryResultScope {
    bool request_metrics_allowed = false;
    bool model_call_completion_allowed = false;
    bool execution_fragment_results_allowed = false;
    bool resource_results_allowed = false;
    bool network_results_allowed = false;
    std::string claim_scope;
};

struct StableBoundaryLoadResult {
    ContractResult result;
    DesCheckpoint checkpoint;
    BoundaryResultScope result_scope;

    bool succeeded() const noexcept;
};

class StableBoundaryLoader {
  public:
    StableBoundaryLoadResult load(const DesRunConfiguration &configuration,
                                  const StableBoundaryDeclaration &declaration) const;
};

struct StableBoundaryRunResult {
    ContractResult result;
    DesRunResult des_result;
    BoundaryResultScope result_scope;
};

class StableBoundaryDesHost {
  public:
    StableBoundaryRunResult run(const DesRunConfiguration &configuration,
                                const StableBoundaryDeclaration &declaration,
                                const DesTransitionHandler &handler = {}) const;
};

std::string to_string(BoundaryStartMode mode);

} // namespace Core
} // namespace TileSim

#endif
