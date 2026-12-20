#ifndef TILESIM_CORE_DETERMINISTIC_DES_KERNEL_H
#define TILESIM_CORE_DETERMINISTIC_DES_KERNEL_H

#include "Core/UnifiedSimulationEventIngress.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <vector>

namespace TileSim {
namespace Core {

inline constexpr const char *kDeterministicDesKernelSchemaVersion =
    "tilesim.simulation.des_kernel.v1";

enum class DesTermination {
    Completed,
    BoundaryReached,
    DependencyDeadlock,
    ModelStall,
    ExternalBackendFailure,
    CongestionInstability,
    ZeroTimeLoop,
    EventBudgetExceeded,
    ContractFailure
};

struct DesRunConfiguration {
    std::string schema_version = kDeterministicDesKernelSchemaVersion;
    std::string run_id;
    std::string attempt_id = "attempt-0";
    std::string configuration_digest;
    StableSimulationBoundary start_boundary = StableSimulationBoundary::Unspecified;
    StableSimulationBoundary stop_boundary = StableSimulationBoundary::Unspecified;
    uint64_t start_time_ps = 0;
    uint64_t stop_time_ps = UINT64_MAX;
    size_t max_committed_events = 100000;
    size_t max_same_time_commits = 10000;
    bool retain_completed_checkpoint = true;
};

enum class DesFailureKind { None, ModelStall, ExternalBackendFailure, CongestionInstability };

struct DesTransition {
    ContractResult result = contract_success();
    std::vector<SimulationEventIngressRecord> emitted_events;
    bool model_can_progress = true;
    DesFailureKind failure_kind = DesFailureKind::None;
};

using DesTransitionHandler =
    std::function<DesTransition(const SimulationEventIngressRecord &, uint64_t subject_version)>;

struct DesCheckpoint {
    std::string run_id;
    std::string attempt_id;
    std::string configuration_digest;
    uint64_t logical_time_ps = 0;
    std::vector<SimulationEventIngressRecord> pending_events;
    std::vector<std::string> completed_event_ids;
    std::map<std::string, uint64_t> subject_versions;
    std::vector<SimulationEventIngressRecord> committed_events;
};

struct DesRunResult {
    ContractResult result;
    DesTermination termination = DesTermination::ContractFailure;
    uint64_t logical_time_ps = 0;
    std::vector<SimulationEventIngressRecord> committed_events;
    std::string committed_event_digest;
    DesCheckpoint checkpoint;

    bool completed() const noexcept;
};

class DeterministicDesKernel {
  public:
    DesRunResult run(const DesRunConfiguration &configuration,
                     const SimulationEventIngressBatch &initial_events,
                     const DesTransitionHandler &handler = {}) const;

    DesRunResult resume(const DesRunConfiguration &configuration, const DesCheckpoint &checkpoint,
                        const DesTransitionHandler &handler = {}) const;
};

bool deterministic_des_event_less(const SimulationEventIngressRecord &lhs,
                                  const SimulationEventIngressRecord &rhs);
std::string deterministic_des_event_digest(const DesRunConfiguration &configuration,
                                           const std::vector<SimulationEventIngressRecord> &events);

std::string to_string(DesTermination termination);
std::string to_string(DesFailureKind failure_kind);

} // namespace Core
} // namespace TileSim

#endif
