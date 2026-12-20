#pragma once

#include "DenseRuntimePlan.h"
#include "Core/PublishedPrefixIndex.h"
#include "S6_Fabric/FlowDesFabricModule.h"
#include <any>
#include <functional>

namespace TileSim::Core {
// Payload contains copies of actual owners, not a re-execution recipe.
class DenseRuntimeSnapshot {
  public:
    using Encoder=std::function<std::string(const DenseRuntimeSnapshot&)>;
    const Encoder encode;
    const std::any owners;
    const DesCheckpoint checkpoint;
    const std::string identity_sha256;
    const std::map<std::string, std::shared_ptr<const Fabric::FlowDesFabricModule>> fabric;
    DenseRuntimeSnapshot(std::any state, DesCheckpoint events, std::string identity,
                         std::map<std::string, std::shared_ptr<const Fabric::FlowDesFabricModule>> modules, Encoder encoder = {})
        : encode(std::move(encoder)), owners(std::move(state)), checkpoint(std::move(events)),
          identity_sha256(std::move(identity)), fabric(std::move(modules)) {}
};

namespace DenseRuntime {

struct BufferWait {
    std::string stage, ready_event;
    uint64_t ready_time;
};
struct FabricWake { std::string domain; uint64_t epoch; };
struct FabricIntervention { std::string domain; uint64_t value; };

// Exact type and order of the captured owner values. The live bindings are
// declared only once in the host, for both freeze and restore.
using SavedOwners = std::tuple<
    S7Host, // 0: coordinator
    Runtime::RuntimeStateMachine, // 1: machine
    S7HostResult, // 2: output
    std::map<std::string, S1RuntimeRequest>, // 3: sources
    std::set<PartitionWindowKey>, // 4: consumed_partition_windows
    std::map<std::string, RuntimeInterruption>, // 5: pending_recovery
    std::set<std::pair<std::string, uint64_t>>, // 6: applied_interruptions
    std::map<std::string, uint64_t>, // 7: allocated
    std::map<std::string, std::string>, // 8: handoff_requests
    std::set<std::string>, // 9: prefix_sources_ready
    PublishedPrefixIndex, // 10: prefix_index
    std::string, // 11: current_control_event
    std::map<std::string, std::string>, // 12: prefix_results
    std::map<std::string, bool>, // 13: prefix_tail_budget
    std::map<std::string, std::pair<std::string, bool>>, // 14: swap_calls
    std::vector<std::string>, // 15: swap_out_batch
    size_t, // 16: swap_out_pending
    uint64_t, // 17: swap_sequence
    std::map<std::string, Runtime::RuntimeRequestInput>, // 18: prefix_ready_inputs
    std::map<std::string, std::vector<Runtime::RuntimeRequestInput>>, // 19: prefix_waiting
    std::map<std::string, Runtime::ModelExecutionCall>, // 20: calls
    std::map<std::string, std::vector<FragmentResourceIntent>>, // 21: stages
    std::map<std::string, std::pair<std::string, size_t>>, // 22: stage_location
    std::map<std::string, size_t>, // 23: stage_dependencies
    std::map<std::string, size_t>, // 24: remaining_stages
    std::map<std::string, std::vector<std::string>>, // 25: stage_successors
    std::set<std::string>, // 26: completed_stages
    Execution::FragmentBufferState, // 27: buffers
    std::vector<BufferWait>, // 28: buffer_waiters
    std::map<std::string, uint64_t>, // 29: buffer_ready_times
    std::map<std::string, std::string>, // 30: demand_stage
    std::map<std::string, uint64_t>, // 31: pending
    std::map<std::string, NetworkDemandRecord>, // 32: demands
    std::map<std::string, std::string>, // 33: demand_call
    std::map<std::string, std::vector<std::string>>, // 34: demand_runtime_scopes
    std::map<std::string, std::vector<std::string>>, // 35: demand_runtime_request_ids
    std::set<std::string>, // 36: committed_feedback_ids
    std::map<uint64_t, std::vector<Runtime::RuntimeRequestInput>>, // 37: arrivals
    std::map<std::string, Fabric::TransferResult>, // 38: async_results
    std::map<std::string, std::string>, // 39: async_ready_events
    std::map<std::string, FabricWake>, // 40: fabric_wakes
    std::map<std::string, FabricIntervention>, // 41: fabric_interventions
    std::set<std::string>, // 42: async_started
    uint64_t, // 43: event_sequence
    std::map<std::string, uint64_t>, // 44: reservations
    std::set<std::string>, // 45: handoff_done_requests
    std::vector<Runtime::RuntimeTrigger>, // 46: pending_kv_pressure_triggers
    std::set<std::string>, // 47: active_kv_pressure_domains
    std::set<std::string>, // 48: kv_pressure_blocked_requests
    std::map<std::string, uint64_t>>; // 49: distributed_allocated

void validate_owners(SavedOwners &v, const DesCheckpoint &checkpoint, const Plan &plan,
                     const std::map<std::string, uint64_t> &buffer_capacities);
std::shared_ptr<const DenseRuntimeSnapshot> load_snapshot(
    const std::string &path, const std::string &joint_sha, const Plan &plan,
    const std::map<std::string, uint64_t> &buffer_capacities,
    const std::function<SavedOwners()> &capture_owners);
DenseRuntimeSnapshot::Encoder snapshot_encoder(bool parallel_owners);

} // namespace DenseRuntime
} // namespace TileSim::Core
