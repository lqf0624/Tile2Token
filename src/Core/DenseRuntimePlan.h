#pragma once

#include "Core/LayerAdapters.h"
#include "Core/DeviceCommandProgram.h"
#include "Core/LogicalHostWork.h"
#include "Core/RunnerEnvelope.h"
#include "Core/ExecutionPartitionProgram.h"
#include "Core/CalibrationProfileJson.h"
#include "Core/TraceIterationEvents.h"
#include "Core/TraceResourceEvents.h"
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <tuple>
#include <vector>

namespace TileSim::Core::DenseRuntime {

inline void checked(const ContractResult &result) {
    if (!result.succeeded()) {
        const auto &e = result.errors.front();
        throw std::runtime_error(e.code + ": " + e.message + " [" + e.field_path + "]");
    }
}

// One per execution. The request and trace outlive this plan. A prepared
// profile can refer to its measured points, so keep the owner stationary.
class Plan {
public:
    Plan(const S7HostRequest &request, const S1RuntimeTrace &trace,
         const S4::DeviceResourceProfile &host_device);
    Plan(const Plan &) = delete;
    Plan &operator=(const Plan &) = delete;

    const Fabric::DomainSpec *select_network_domain(const std::string &source,
                                                    const std::string &destination) const;
    void select_scoped_device_profile(S4::DeviceResourceTask &task, const Runtime::ModelExecutionCall &call);

    const SubsystemExecutionRequest &input;
    const S1RuntimeTrace &trace;
    const DenseExecutionProfile &p;
    const RequestBoundaryCost &boundary_cost;
    bool fair_prefill{};
    bool dispatch_cost{};
    bool partial_boundary{};
    bool parallel_pd{};
    bool joint_checkpoint{};
    bool pd{};
    bool multirank_pd{};
    bool incremental{};
    bool token_budget{};
    bool running_first_fcfs{};
    bool online_return{};
    bool automatic_prefix{};
    bool prefix_cache{};
    bool swap_pressure{};
    bool automatic_pressure{};
    Runtime::EngineSemanticProfileLoadResult loaded{};
    std::vector<std::string> participants{};
    uint64_t tp{};
    std::optional<DeviceCommandProgram> device_commands{};
    std::optional<LogicalHostWork> host_work{};
    std::optional<RunnerEnvelope> envelope{};
    std::map<std::string, S1RuntimeRequest> sources{};
    const RankFailover *failover{};
    std::optional<ExecutionPartitionProgram> partition_program{};
    std::optional<TraceIterationEvents> trace_iteration{};
    std::optional<TraceKvEvents> trace_kv{};
    std::optional<TraceNetworkEvents> trace_network{};

    uint64_t event_budget{};
    bool estimate_exceeded{};
    bool needs_native_history{};
    std::map<std::string, uint64_t> pressure_interval_limits{};

    std::optional<DevicePerformanceProfile> measured_profile{};
    DeviceProfileCondition profile_environment{};
    S4::DeviceResourceProfile device{};
    Memory::KVCacheStateMachineConfig kv{};
    uint64_t kv_page_bytes_per_rank{};
    uint64_t aggregate_kv_page_bytes{};
    uint64_t admission_capacity{};
    std::map<std::string, S4::DeviceResourceProfile> placement_profiles{};

private:
    void prepare_sources();
    void prepare_trace_programs();
    void prepare_budget(const S7HostRequest &request);
    void prepare_profiles(const S4::DeviceResourceProfile &host_device);
    void prepare_pools();

    using SelectionKey = std::tuple<std::string, std::string, std::string, std::string,
                                    uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t>;
    std::optional<PreparedDevicePerformanceProfile> prepared_device_profile{};
    std::set<std::string> measured_operator_families{};
    bool representative_profile{};
    bool allow_uncovered_profile{};
    std::map<SelectionKey, std::shared_ptr<const DeviceProfileSelection>> per_call_selections{};
    std::string selection_call_id{};
};
} // namespace TileSim::Core::DenseRuntime
