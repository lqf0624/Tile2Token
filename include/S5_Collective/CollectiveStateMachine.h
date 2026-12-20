#ifndef TILESIM_S5_COLLECTIVE_COLLECTIVE_STATE_MACHINE_H
#define TILESIM_S5_COLLECTIVE_COLLECTIVE_STATE_MACHINE_H

#include "Core/ResourceSemanticOperationContracts.h"
#include "Core/ResourceSemanticTypes.h"

#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace TileSim {
namespace Collective {

inline constexpr const char *kCollectiveStateSchemaVersion = "tilesim.collective.state.v1";

enum class CollectiveStepState { Waiting, Ready, InFlight, Completed };

struct CollectiveStep {
    std::string step_id;
    std::string demand_id;
    std::string phase;
    uint64_t round = 0;
    uint64_t chunk = 0;
    std::string source_endpoint;
    std::string destination_endpoint;
    uint64_t bytes = 0;
    std::vector<std::string> dependency_step_ids;
    CollectiveStepState state = CollectiveStepState::Waiting;
    uint64_t completion_time_ps = 0;
    uint64_t earliest_ready_time_ps = 0;
};

struct CollectiveSubmissionResult {
    TileSim::Core::ContractResult result;
    TileSim::Core::ResourceOperationRecord operation;
    std::vector<TileSim::Core::NetworkDemandRecord> ready_demands;
    uint64_t planned_wire_bytes = 0;

    bool succeeded() const noexcept {
        return result.succeeded();
    }
};

struct CollectiveProgressResult {
    TileSim::Core::ContractResult result;
    std::vector<TileSim::Core::ResourceOperationRecord> operations;
    std::vector<TileSim::Core::NetworkDemandRecord> newly_ready_demands;
    std::vector<TileSim::Core::ResourceFeedback> feedback;
    bool collective_completed = false;

    bool succeeded() const noexcept {
        return result.succeeded();
    }
};

class CollectiveStateMachine {
  public:
    // Explicit data-only owner state; configuration is rebound by the verified Dense host.
    template<class A> void dense_archive(A &a) { a(operations_,plans_,demand_index_); }

    TileSim::Core::ContractResult
    preflight_submit(const CollectiveOperation &operation) const noexcept;
    CollectiveSubmissionResult submit(const CollectiveOperation &operation) noexcept;
    CollectiveProgressResult complete_network_demand(const std::string &demand_id,
                                                     uint64_t completion_time_ps) noexcept;
    TileSim::Core::ResourceInvariantReport check_invariants() const noexcept;

    const std::map<std::string, std::vector<CollectiveStep>> &plans() const noexcept;

  private:
    std::map<std::string, CollectiveOperation> operations_;
    std::map<std::string, std::vector<CollectiveStep>> plans_;
    std::map<std::string, std::pair<std::string, size_t>> demand_index_;

    std::vector<CollectiveStep> build_ring(const CollectiveOperation &operation) const;
    std::vector<CollectiveStep> build_tree(const CollectiveOperation &operation) const;
    std::vector<CollectiveStep> build_hierarchical(const CollectiveOperation &operation) const;
    std::vector<TileSim::Core::NetworkDemandRecord>
    collect_ready_demands(const std::string &collective_id);
};

std::string to_string(CollectiveAlgorithm algorithm);
std::string to_string(CollectiveStepState state);

} // namespace Collective
} // namespace TileSim

#endif // TILESIM_S5_COLLECTIVE_COLLECTIVE_STATE_MACHINE_H
