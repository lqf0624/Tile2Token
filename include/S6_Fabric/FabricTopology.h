#ifndef TILESIM_S6_FABRIC_FABRIC_TOPOLOGY_H
#define TILESIM_S6_FABRIC_FABRIC_TOPOLOGY_H

#include "S6_Fabric/ModularFabric.h"

#include <string>

namespace TileSim {
namespace FabricSystem {

using TopologySpec = Fabric::TopologySpec;
using ScenarioSpec = Fabric::ScenarioSpec;
using SimulationReport = Fabric::SimulationReport;

class TopologyLoader {
public:
    ScenarioSpec load_scenario(const std::string& path) const;
    TopologySpec load_topology(const std::string& path) const;
};

class FabricExecutor {
public:
    SimulationReport run(const ScenarioSpec& scenario) const;
};

void register_builtin_modules();

} // namespace FabricSystem
} // namespace TileSim

#endif // TILESIM_S6_FABRIC_FABRIC_TOPOLOGY_H
