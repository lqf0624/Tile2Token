#include "S6_Fabric/FabricTopology.h"

namespace TileSim {
namespace FabricSystem {

ScenarioSpec TopologyLoader::load_scenario(const std::string& path) const {
    Fabric::ScenarioLoader loader;
    return loader.load_from_file(path);
}

TopologySpec TopologyLoader::load_topology(const std::string& path) const {
    return load_scenario(path).topology;
}

SimulationReport FabricExecutor::run(const ScenarioSpec& scenario) const {
    Fabric::AstraStyleEventExecutor executor;
    return executor.run(scenario);
}

void register_builtin_modules() {
    Fabric::register_builtin_fabric_modules();
}

} // namespace FabricSystem
} // namespace TileSim
