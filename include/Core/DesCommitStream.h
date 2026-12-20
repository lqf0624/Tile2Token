#pragma once
#include "Core/DeterministicDesKernel.h"

namespace TileSim::Core {
// Summary-only, unbounded runs. Consumers observe committed events in order,
// cannot emit events, and must not retain references to recycled slots.
using DesCommitObserver = std::function<void(const SimulationEventIngressRecord &)>;
DesRunResult run_des_stream(const DesRunConfiguration &, const SimulationEventIngressBatch &,
                            const DesTransitionHandler &, const DesCommitObserver &);
} // namespace TileSim::Core
