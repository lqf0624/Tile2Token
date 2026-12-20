#pragma once
#include "Core/JsonValue.h"
#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace TileSim::Core {
// Hardware limits and program strategy are independent of observation granularity.
struct KernelHardwareLimits {
    std::string target_profile_id, matrix_dtype;
    uint64_t compute_units = 0, threads_per_unit = 0, blocks_per_unit = 0;
    uint64_t shared_bytes_per_unit = 0, registers_per_unit = 0, threads_per_block = 0;
};
struct WaveMemoryTraffic {
    uint64_t blocks = 0, l2_read = 0, l2_write = 0, hbm_read = 0, hbm_writeback = 0;
};
struct LayeredMemoryTiming {
    std::string hardware_id, strategy_basis, cache_state;
    uint64_t m = 0, n = 0, k = 0, batch_count = 0;
    double l2_to_hbm_bandwidth = 0;
    std::vector<WaveMemoryTraffic> waves;
};
std::string layered_memory_json(const LayeredMemoryTiming &);
struct KernelStrategy {
    std::string implementation_id, source, dtype, accumulator_dtype;
    std::string memory_policy = "reload_operands";
    // v1 explicitly declares one output region per CTA; persistent/Split-K need other mappings.
    std::string mapping = "output_tile_per_block";
    uint64_t tile_m = 0, tile_n = 0, tile_k = 0;
    uint64_t threads = 0, pipeline_stages = 0, shared_bytes = 0, registers_per_thread = 0;
    std::string source_reference;
    std::vector<uint64_t> launch_grid;
    std::shared_ptr<const LayeredMemoryTiming> layered_memory;
};
struct KernelExecutionSelection {
    std::string view = "aggregate";
    KernelStrategy strategy;
};
struct KernelExecutionConfig {
    KernelHardwareLimits hardware;
    std::map<std::string, KernelExecutionSelection> operations;
    bool layered_memory_timing_enabled = false;
};
struct KernelLaunchDescriptor {
    std::string launch_id, source_kernel_key, operation;
    KernelStrategy strategy;
    uint64_t m = 0, n = 0, k = 0, batch_count = 1;
    double scalar_flops = 0;
    bool allow_compute_memory_overlap = true;
};
struct KernelBlockRegion {
    uint64_t row = 0, column = 0, rows = 0, columns = 0, batch = 0;
};
struct KernelWave {
    uint64_t first_block = 0, block_count = 0;
    uint64_t begin_ps = 0, end_ps = 0, compute_ps = 0, memory_ps = 0;
};
struct KernelLaunchPlan {
    std::vector<KernelWave> waves;
    uint64_t block_count = 0, resident_blocks_per_unit = 0;
    uint64_t duration_ps = 0, compute_ps = 0, memory_ps = 0, modeled_memory_bytes = 0;
    std::string identity;
    std::string descriptor_fingerprint;
};
struct KernelModelRates {
    double matrix_tflops = 0, scalar_tflops = 0, memory_GBps = 0;
    double compute_efficiency = 0, memory_efficiency = 0;
    uint64_t launch_ps = 0, memory_saturation_blocks = 0;
};
void validate_kernel_execution(const KernelExecutionConfig &);
void validate_kernel_strategy(const KernelStrategy &);
KernelHardwareLimits parse_kernel_hardware(const JsonObject &);
KernelStrategy parse_kernel_strategy(const JsonObject &);
KernelExecutionConfig parse_kernel_execution(const JsonObject &);
std::string kernel_execution_json(const KernelExecutionConfig &);
std::string kernel_strategy_identity(const KernelStrategy &);
std::string kernel_launch_fingerprint(const KernelLaunchDescriptor &);
uint64_t kernel_block_count(const KernelLaunchDescriptor &);
KernelBlockRegion kernel_block_region(const KernelLaunchDescriptor &, uint64_t index);
KernelLaunchPlan model_kernel_launch(const KernelLaunchDescriptor &, const KernelHardwareLimits &,
                                     const KernelModelRates &);
} // namespace TileSim::Core
