#ifndef TILESIM_S5_COLLECTIVE_COLLECTIVE_SEMANTICS_H
#define TILESIM_S5_COLLECTIVE_COLLECTIVE_SEMANTICS_H

#include "S6_Fabric/ModularFabric.h"

namespace TileSim {
namespace Collective {

using CollectiveDemand = Fabric::RequestSpec;
using CollectivePhase = Fabric::CollectivePhase;
using CollectivePlan = Fabric::CollectivePlan;
using TopologyView = Fabric::TopologySpec;

class CollectiveTranslator {
public:
    CollectivePlan build_plan(const CollectiveDemand& demand,
                              const TopologyView& topology) const;
};

} // namespace Collective
} // namespace TileSim

#endif // TILESIM_S5_COLLECTIVE_COLLECTIVE_SEMANTICS_H
