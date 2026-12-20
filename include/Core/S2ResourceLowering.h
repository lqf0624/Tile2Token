#ifndef TILESIM_CORE_S2_RESOURCE_LOWERING_H
#define TILESIM_CORE_S2_RESOURCE_LOWERING_H

#include "Core/SimulationTypes.h"

namespace TileSim {
namespace Core {

S3MemoryTrace lower_s2_execution_to_s3_trace(const S2ExecutionTrace& trace);
S4DeviceTrace lower_s2_execution_to_s4_trace(const S2ExecutionTrace& trace);

} // namespace Core
} // namespace TileSim

#endif // TILESIM_CORE_S2_RESOURCE_LOWERING_H
