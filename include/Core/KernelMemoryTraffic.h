#pragma once
#include "Core/KernelExecution.h"

namespace TileSim::Core {
// Sector replay can export shape-bound traffic and evaluate it with the device wave timing model.
std::string kernel_memory_traffic_json(const KernelLaunchDescriptor &, const KernelLaunchPlan &,
                                       const KernelHardwareLimits &hardware,
                                       const JsonObject &profiles, const JsonObject &scenario,
                                       const KernelModelRates *rates = nullptr);
} // namespace TileSim::Core
