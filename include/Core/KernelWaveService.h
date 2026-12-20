#pragma once
#include <algorithm>
#include <cstdint>

namespace TileSim::Core {
// Per-direction pipelined L2/HBM service. Effective rates include occupancy and efficiency.
inline long double layered_transfer_ps(uint64_t l2_bytes, uint64_t hbm_bytes, long double hbm_GBps,
                                       long double l2_to_hbm_bandwidth) {
    return 1000.L * std::max(l2_bytes / (hbm_GBps * l2_to_hbm_bandwidth), hbm_bytes / hbm_GBps);
}
inline long double kernel_wave_service_ps(long double compute, long double load, long double store,
                                          uint64_t iterations, bool pipeline) {
    if (!pipeline)
        return compute + load + store;
    return (compute + load) / iterations + (iterations - 1) * std::max(compute, load) / iterations +
           store;
}
} // namespace TileSim::Core
