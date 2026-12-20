#pragma once
#include "Core/JsonValue.h"
#include <cstdint>
#include <map>
#include <string>
#include <vector>
namespace TileSim::Core {
struct KernelEfficiencyPoint {
    uint64_t size = 0;
    double service_scale = 1;
    double reference_service_ps = 0;
};
struct KernelEfficiencyCurve {
    std::string key, source;
    std::vector<KernelEfficiencyPoint> points;
};
// Optional observations correct a portable hardware/algorithm estimate, not replace it.
struct KernelEfficiencyFactors {
    double compute = 0.75, memory = 0.8;
};
struct KernelEfficiencyConfig {
    bool enabled = false;
    uint64_t compute_units = 1;
    double scalar_tflops = 1;
    double compute_efficiency = 0.75, memory_efficiency = 0.8;
    uint64_t tile_m = 64, tile_n = 128, tile_k = 32, attention_tile_q = 64;
    // Independent HBM saturation threshold; zero preserves compute_units.
    uint64_t memory_saturation_blocks = 0;
    std::string target_profile_id, calibration_basis;
    uint64_t target_launch_ps = 0;
    double target_peak_tflops = 0, target_memory_GBps = 0;
    std::map<std::string, KernelEfficiencyFactors> kernel_factors;
    std::map<std::string, uint64_t> memory_saturation_blocks_by_family;
    std::map<std::string, uint64_t> launch_overhead_ps_by_family;
    // Optional operation-specific algorithm boundary. Zero disables the GEMV path.
    // Unspecified operations retain the portable <=4-row fallback.
    std::map<std::string, uint64_t> gemv_max_rows_by_operation;
    std::vector<KernelEfficiencyCurve> curves;
    // Same N/K weights across M tiles during dense Decode.
    bool decode_weight_columns = false;
};
std::string kernel_efficiency_basis(const KernelEfficiencyConfig &);
void validate_kernel_efficiency(const KernelEfficiencyConfig &);
KernelEfficiencyConfig parse_kernel_efficiency(const JsonObject &);
std::string kernel_efficiency_json(const KernelEfficiencyConfig &);
} // namespace TileSim::Core
