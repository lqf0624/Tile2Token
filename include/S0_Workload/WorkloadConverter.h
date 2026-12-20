#ifndef TILESIM_S0_WORKLOAD_WORKLOAD_CONVERTER_H
#define TILESIM_S0_WORKLOAD_WORKLOAD_CONVERTER_H

#include "Core/SimulationTypes.h"
#include "S0_Workload/WorkloadModel.h"

namespace TileSim {
namespace Workload {

class WorkloadToRuntimeTraceConverter {
public:
    TileSim::Core::S1RuntimeTrace convert(const WorkloadTrace& trace) const;
};

} // namespace Workload
} // namespace TileSim

#endif // TILESIM_S0_WORKLOAD_WORKLOAD_CONVERTER_H
