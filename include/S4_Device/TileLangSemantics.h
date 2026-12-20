#ifndef TILESIM_S4_DEVICE_TILELANG_SEMANTICS_H
#define TILESIM_S4_DEVICE_TILELANG_SEMANTICS_H

#include <string>
#include <vector>

namespace TileSim {
namespace S4 {

struct DevicePipelineDesc {
    int num_stages = 1;
    bool enable_overlap = false;
    std::string optimization_target;
};

struct DeviceParallelDesc {
    int num_threads = 1;
    std::string mapping_strategy;
    std::vector<int> thread_affinity;
};

struct TileBuffer {
    std::string id;
    std::vector<int> shape;
    std::string memory_location;
};

struct DeviceProfile {
    std::string profile_id = "analytical_default";
    double peak_tflops = 100.0;
    double memory_bandwidth_gbps = 2000.0;
    double launch_overhead_us = 2.0;
    double overlap_efficiency = 0.0;
    double occupancy_floor = 0.25;
};

struct DeviceCostEstimate {
    double estimated_latency_us = 0.0;
    double compute_time_us = 0.0;
    double memory_time_us = 0.0;
    double overlap_savings_us = 0.0;
    double occupancy = 1.0;
    std::string dominant_component;
};

struct DeviceExecutionTask {
    std::string task_id;
    std::string operation_type;
    TileBuffer input_tile;
    TileBuffer output_tile;
    DevicePipelineDesc pipeline_config;
    DeviceParallelDesc parallel_config;
};

class DeviceCostModel {
public:
    DeviceCostEstimate estimate(const DeviceExecutionTask& task,
                                const DeviceProfile& profile = DeviceProfile()) const;
};

} // namespace S4
} // namespace TileSim

#endif // TILESIM_S4_DEVICE_TILELANG_SEMANTICS_H
