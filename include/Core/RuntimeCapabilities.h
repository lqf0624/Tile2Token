#ifndef TILESIM_CORE_RUNTIME_CAPABILITIES_H
#define TILESIM_CORE_RUNTIME_CAPABILITIES_H

#include <string>
#include <vector>

namespace TileSim {
namespace Core {

struct RuntimeDependencyCapability {
    bool available = false;
    std::string version;
    std::string reason;
};

struct TopologyNodeCapability {
    std::string device_type;
    std::string role;
    std::string id_prefix;
    bool participant = false;
};

struct RuntimeCapabilities {
    std::string schema_version = "tilesim.runtime_capabilities.v1";
    RuntimeDependencyCapability gpu_hardware;
    RuntimeDependencyCapability verilator_cycle;
    RuntimeDependencyCapability astra_sim;
    std::string default_gpu_participation_mode = "gpu_free";
    std::string cycle_scope = "S6_hotspot_refinement_only";
    std::vector<TopologyNodeCapability> topology_node_types;
};

RuntimeCapabilities discover_runtime_capabilities();
std::string to_json(const RuntimeCapabilities &capabilities);

} // namespace Core
} // namespace TileSim

#endif // TILESIM_CORE_RUNTIME_CAPABILITIES_H
