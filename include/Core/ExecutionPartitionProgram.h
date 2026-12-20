#pragma once
#include "Core/ExecutionPartitionTrace.h"
#include "Core/ExecutionResourceIntentBuilder.h"
#include "Core/SimulationTypes.h"
#include "S6_Fabric/ModularFabric.h"
#include <set>
#include <tuple>
namespace TileSim::Core {
struct TraceNetworkEvents;
using PartitionWindowKey = std::tuple<std::string, bool, uint64_t, uint64_t>;
struct PartitionResourceSpec {
    ExecutionResourceDescriptor descriptor;
    std::string placement;
    std::optional<S4::DeviceResourceTask> kernel;
};
struct PartitionBufferPool {
    std::string placement;
    uint64_t capacity_bytes = 0;
};
struct PartitionWindow {
    Execution::TilePartitionDescription partition;
    std::map<std::string, PartitionResourceSpec> resources;
    std::map<std::string, std::vector<Execution::FragmentBufferOutput>> buffer_outputs;
};
struct NetworkProxyProgressProfile {
    std::string profile_id, domain_id, communicator_id;
    uint64_t post_service_ps = 0, completion_service_ps = 0, channel_credits = 0;
    std::map<std::string, uint64_t> channels;
    std::map<std::string, std::vector<std::pair<uint64_t, uint64_t>>> unavailable;

    uint64_t advance(const std::string &endpoint, uint64_t ready, uint64_t service) const;
};
// Parsed once per run; costs are explicit demands, never measured completion times.
struct ExecutionPartitionProgram {
    std::string program_id, model_id, model_revision;
    std::map<PartitionWindowKey, PartitionWindow> windows;
    std::map<std::string, PartitionBufferPool> buffers;
    std::map<std::string, uint32_t> device_compute_lanes;
    std::optional<NetworkProxyProgressProfile> network_proxy_progress;
    uint64_t event_budget = 0;
};
ExecutionPartitionProgram parse_execution_partition_program(const std::string &json);
void validate_partition_program(const ExecutionPartitionProgram &program,
                                const S1RuntimeTrace &trace, const Fabric::TopologySpec &topology);
std::vector<FragmentResourceIntent> build_partition_execution(
    const ExecutionPartitionProgram &program, const Runtime::ModelExecutionCall &call,
    std::vector<FragmentResourceIntent> cache_stages, std::set<PartitionWindowKey> &consumed,
    const TraceNetworkEvents *trace_network = nullptr);
} // namespace TileSim::Core
