#ifndef TILESIM_CORE_S2_COLLECTIVE_LOWERING_H
#define TILESIM_CORE_S2_COLLECTIVE_LOWERING_H

#include "Core/SimulationTypes.h"
#include "S6_Fabric/ModularFabric.h"

#include <vector>

namespace TileSim {
namespace Core {

class S2CollectiveLowering {
public:
    void validate(const S2KernelTrace& trace) const;
    std::vector<Fabric::RequestSpec> lower(const S2KernelTrace& trace) const;
};

} // namespace Core
} // namespace TileSim

#endif // TILESIM_CORE_S2_COLLECTIVE_LOWERING_H
