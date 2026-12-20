#ifndef TILESIM_CORE_RESOURCE_BOUNDARY_EXECUTION_H
#define TILESIM_CORE_RESOURCE_BOUNDARY_EXECUTION_H
#include "Core/DeterministicDesKernel.h"
#include "Core/LayerAdapters.h"
#include <memory>
namespace TileSim::Core {
// An immutable, exact in-process snapshot of this runner's real state owners.
// It is not a serialized Dense checkpoint or an arbitrary backend importer.
class ResourceBoundarySnapshot;
struct ResourceKVRange {
    std::string owner, content, pool, fragment_id, call_id;
    uint64_t bytes = 0;
};
// Already-lowered execution fragments entering the same resource/DES runner.
struct ResourceBoundaryProgram {
    std::string name, entry;
    uint64_t start = 0;
    Memory::KVCacheStateMachineConfig kv;
    S4::DeviceResourceProfile device;
    std::vector<FragmentResourceIntent> intents;
    std::string initial_kv_state;
    std::optional<ResourceKVRange> kv_read, kv_write;
};
void validate_resource_boundary_program(const ResourceBoundaryProgram &,
                                        const Fabric::TopologySpec &);

struct ResourceBoundaryExecutionResult {
    S7ResourceSemanticReport resources;
    DesRunResult des;
    std::string input_sha256, topology_sha256, entry_kind, start_mode;
    std::string physical_state_json, kv_owner_state;
    std::shared_ptr<const ResourceBoundarySnapshot> snapshot;
};
ResourceBoundaryExecutionResult
execute_resource_boundary(const std::string &program_json, const std::string &topology_path,
                          uint64_t stop_time_ps = UINT64_MAX,
                          const std::shared_ptr<const ResourceBoundarySnapshot> &snapshot = {},
                          bool stop_before_network = false);
ResourceBoundaryExecutionResult execute_resource_boundary(
    const ResourceBoundaryProgram &, const std::string &topology_path,
    const std::shared_ptr<const ResourceBoundarySnapshot> &completed_previous_call = {});
std::string to_json(const ResourceBoundaryExecutionResult &result);
} // namespace TileSim::Core
#endif
