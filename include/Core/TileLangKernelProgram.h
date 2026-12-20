#pragma once
#include <cstdint>
#include <map>
#include <string>
#include <vector>
namespace TileSim::Core {
// Execution semantics modeling module, fragment boundary, shared DES timeline.
// Integer test payloads and declared service costs, never measured GPU fidelity.
struct TileLangTask {
    uint64_t id, worker, iteration, tile, row, column;
};
struct TileLangOp {
    std::string id, kind;
    uint64_t task, k, slot;
    std::vector<std::string> deps;
};
struct TileLangProgram {
    uint64_t M, N, K, BM, BN, BK, stages, workers, threads, group, kc, tiles, copy_rate,
        compute_rate, control, epilogue;
    bool primitive;
    bool materialize_payload = true;
    std::string dtype;
    std::string source_sha, selected;
    std::vector<TileLangTask> tasks;
    std::map<std::string, TileLangOp> ops;
    std::map<std::string, uint64_t> remaining;
    std::map<std::string, std::vector<std::string>> followers;
};
// Parse identity, dimensions and operations only: never execute a kernel to obtain a cost.
TileLangProgram parse_tilelang_kernel_program(const std::string &);
struct TileLangSelection {
    std::string id, phase, operation, program;
    std::vector<std::string> instances;
    std::map<std::string, std::string> rank_programs; // Placement -> rank-local partition, same logical shape.
    std::string cost_profile; // Optional versioned per-source/variant operation costs.
    std::map<std::string, std::string> rank_cost_profiles; // Placement ID -> exact scoped source costs.
    std::string output_policy = "operator_barrier"; // Optional data-ready allreduce slices.
    uint64_t output_buffer_slots = 0; // Per-worker output leases; zero preserves unbounded stores.
    std::string output_admission_policy = "direct_v1";
};
struct TileLangKernelRunOptions {
    uint64_t stop_time_ps = UINT64_MAX;
    uint64_t max_events = 40000;
    std::string checkpoint;
    bool save_checkpoint = false;
};
struct TileLangKernelRunResult {
    std::string report, checkpoint;
};
TileLangKernelRunResult run_tilelang_kernel_program(const std::string &program,
                                                    const TileLangKernelRunOptions &options = {});
std::string execute_tilelang_kernel_program(const std::string &program);
} // namespace TileSim::Core
