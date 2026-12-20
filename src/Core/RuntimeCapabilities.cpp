#include "Core/RuntimeCapabilities.h"

#include <filesystem>
#include <sstream>

#ifndef TILESIM_ENABLE_VERILATOR_CYCLE
#define TILESIM_ENABLE_VERILATOR_CYCLE 0
#endif

#ifndef TILESIM_VERILATOR_PACKAGE_REVISION
#define TILESIM_VERILATOR_PACKAGE_REVISION ""
#endif

namespace TileSim {
namespace Core {

namespace {

std::string quote(const std::string &value) {
    std::string escaped;
    for (const char character : value) {
        if (character == '\\' || character == '"') {
            escaped.push_back('\\');
        }
        escaped.push_back(character);
    }
    return '"' + escaped + '"';
}

std::string capability_json(const RuntimeDependencyCapability &capability) {
    std::ostringstream output;
    output << "{\"available\":" << (capability.available ? "true" : "false")
           << ",\"version\":" << quote(capability.version)
           << ",\"reason\":" << quote(capability.reason) << '}';
    return output.str();
}

std::string topology_node_capability_json(const TopologyNodeCapability &capability) {
    std::ostringstream output;
    output << "{\"device_type\":" << quote(capability.device_type)
           << ",\"role\":" << quote(capability.role)
           << ",\"id_prefix\":" << quote(capability.id_prefix)
           << ",\"participant\":" << (capability.participant ? "true" : "false") << '}';
    return output.str();
}

} // namespace

RuntimeCapabilities discover_runtime_capabilities() {
    RuntimeCapabilities capabilities;
#if defined(__linux__)
    capabilities.gpu_hardware.available =
        std::filesystem::exists("/dev/nvidiactl") && std::filesystem::exists("/dev/nvidia0");
    capabilities.gpu_hardware.reason = capabilities.gpu_hardware.available
                                           ? "nvidia_device_nodes_detected"
                                           : "nvidia_device_nodes_missing";
#else
    capabilities.gpu_hardware.reason = "gpu_discovery_supported_on_linux_wsl_only";
#endif

#if TILESIM_ENABLE_VERILATOR_CYCLE
    capabilities.verilator_cycle.available = true;
    capabilities.verilator_cycle.version = TILESIM_VERILATOR_PACKAGE_REVISION;
    capabilities.verilator_cycle.reason = "pinned_backend_built";
#else
    capabilities.verilator_cycle.reason = "build_without_TILESIM_ENABLE_VERILATOR_CYCLE";
#endif
    capabilities.astra_sim.reason = "real_ASTRA_executable_and_Chakra_root_not_configured";
    capabilities.topology_node_types = {
        {"GPU", "compute", "gpu", true},
        {"Switch", "network", "sw", false},
    };
    return capabilities;
}

std::string to_json(const RuntimeCapabilities &capabilities) {
    std::ostringstream output;
    output << "{\"schema_version\":" << quote(capabilities.schema_version)
           << ",\"default_gpu_participation_mode\":"
           << quote(capabilities.default_gpu_participation_mode)
           << ",\"cycle_scope\":" << quote(capabilities.cycle_scope)
           << ",\"topology_node_types\":[";
    for (std::size_t index = 0; index < capabilities.topology_node_types.size(); ++index) {
        if (index != 0) {
            output << ',';
        }
        output << topology_node_capability_json(capabilities.topology_node_types[index]);
    }
    output << "]"
           << ",\"dependencies\":{\"gpu_hardware\":" << capability_json(capabilities.gpu_hardware)
           << ",\"verilator_cycle\":" << capability_json(capabilities.verilator_cycle)
           << ",\"astra_sim\":" << capability_json(capabilities.astra_sim) << "}}";
    return output.str();
}

} // namespace Core
} // namespace TileSim
