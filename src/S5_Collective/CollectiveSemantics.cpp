#include "S5_Collective/CollectiveSemantics.h"

namespace TileSim {
namespace Collective {

CollectivePlan CollectiveTranslator::build_plan(const CollectiveDemand& demand,
                                                const TopologyView& topology) const {
    Fabric::HierarchicalCollectivePlanner planner;
    return planner.plan_request(demand, topology);
}

} // namespace Collective
} // namespace TileSim
