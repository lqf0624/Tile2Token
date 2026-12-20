#include "S4_Device/TileLangSemantics.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <numeric>

namespace TileSim {
namespace S4 {

namespace {

uint64_t element_count(const TileBuffer& tile) {
    if (tile.shape.empty()) {
        return 0;
    }
    uint64_t count = 1;
    for (const int dim : tile.shape) {
        count *= static_cast<uint64_t>(std::max(1, dim));
    }
    return count;
}

uint64_t tensor_bytes(const TileBuffer& tile) {
    constexpr uint64_t kBytesPerElement = 2;
    return element_count(tile) * kBytesPerElement;
}

double operation_flops(const DeviceExecutionTask& task) {
    const auto& shape = task.input_tile.shape;
    if ((task.operation_type == "GEMM" || task.operation_type == "gemm" || task.operation_type == "prefill") &&
        shape.size() >= 3) {
        return 2.0 * static_cast<double>(std::max(1, shape[0])) *
               static_cast<double>(std::max(1, shape[1])) *
               static_cast<double>(std::max(1, shape[2]));
    }
    const double elements = static_cast<double>(std::max<uint64_t>(1, element_count(task.input_tile)));
    if (task.operation_type == "decode") {
        return elements * 8.0;
    }
    if (task.operation_type == "attention") {
        return elements * 32.0;
    }
    return elements * 16.0;
}

} // namespace


DeviceCostEstimate DeviceCostModel::estimate(const DeviceExecutionTask& task,
                                             const DeviceProfile& profile) const {
    DeviceCostEstimate estimate;
    const double peak_tflops = std::max(1.0, profile.peak_tflops);
    const double bandwidth_gbps = std::max(1.0, profile.memory_bandwidth_gbps);
    const double flops = operation_flops(task);
    const uint64_t bytes = std::max<uint64_t>(1024, tensor_bytes(task.input_tile) + tensor_bytes(task.output_tile));

    estimate.compute_time_us = (flops / (peak_tflops * 1.0e12)) * 1.0e6;
    estimate.memory_time_us = (static_cast<double>(bytes) / (bandwidth_gbps * 1.0e9)) * 1.0e6;
    const double thread_occupancy = static_cast<double>(std::max(1, task.parallel_config.num_threads)) / 256.0;
    estimate.occupancy = std::min(1.0, std::max(profile.occupancy_floor, thread_occupancy));

    const double compute_with_occupancy = estimate.compute_time_us / estimate.occupancy;
    const double base_time_us = std::max(compute_with_occupancy, estimate.memory_time_us);
    if (task.pipeline_config.enable_overlap) {
        estimate.overlap_savings_us = std::min(compute_with_occupancy, estimate.memory_time_us) *
                                      std::max(0.0, std::min(1.0, profile.overlap_efficiency));
    }
    estimate.estimated_latency_us = std::max(
        0.0,
        profile.launch_overhead_us + base_time_us - estimate.overlap_savings_us);
    estimate.dominant_component = compute_with_occupancy >= estimate.memory_time_us
        ? "compute"
        : "memory";
    return estimate;
}

} // namespace S4
} // namespace TileSim
