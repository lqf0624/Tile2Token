#ifndef TILESIM_CORE_RESOURCE_SEMANTIC_OPERATION_CONTRACTS_H
#define TILESIM_CORE_RESOURCE_SEMANTIC_OPERATION_CONTRACTS_H

#include "Core/KernelExecution.h"
#include "Core/KernelEfficiency.h"

#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace TileSim {
namespace Memory {

enum class KVOperationKind { Allocate, Grow, Release, Migrate, RemoteRead, Publish, Window };

// v2 physical placement is a frozen rank/device/pool identity, not a string
// assembled by a consumer from a resource operation's attributes.
struct KVPlacementRef {
    std::string rank_id;
    std::string device_id;
    std::string pool_id;
    std::string device_profile_id;
};

struct KVCacheOperation {
    std::string schema_version = "tilesim.kv-cache.operation.v1";
    std::string operation_id;
    std::string request_id;
    std::string fragment_id;
    std::string model_execution_call_id;
    KVOperationKind kind = KVOperationKind::Allocate;
    std::string content_key;
    uint64_t bytes = 0;
    // Absolute logical KV-byte range. Window is an owner intent; only the KV
    // module changes page references, occupancy, and physical visibility.
    uint64_t range_begin_bytes = 0, range_end_bytes = 0;
    std::string source_pool;
    std::string destination_pool;
    bool allow_prefix_reuse = false;
    bool require_prefix_reuse = false;
    bool data_ready = true;
    uint64_t event_time_ps = 0;
    std::string transfer_purpose = "pd_handoff";
    KVPlacementRef source;
    KVPlacementRef destination;
    std::vector<std::string> page_ids;
    std::string pd_handoff_id;
    std::string disaggregation_group_id;
};

} // namespace Memory

namespace Core { struct DeviceProfileSelection; }
namespace S4 {

enum class DeviceTaskKind { Compute, Memory, Copy, ComputeAndMemory, Control };

struct DeviceResourceTask {
    std::string task_id;
    std::string request_id;
    std::string fragment_id;
    std::string model_execution_call_id;
    DeviceTaskKind kind = DeviceTaskKind::Compute;
    std::string operation_kind;
    std::vector<uint64_t> shape;
    // Kernel cost descriptors; flop_count includes scalar_flops.
    std::string kernel_family, kernel_key;
    uint64_t kernel_size = 0, matrix_m = 0, matrix_n = 0, matrix_k = 0;
    // Independent matrices sharing M/N/K; FLOPs and bytes already cover the whole batch.
    uint64_t matrix_batch_count = 1;
    uint64_t reduction_begin = 0, reduction_end = 0;
    uint64_t attention_blocks = 0;
    double scalar_flops = 0;
    double flop_count = 0.0;
    uint64_t memory_bytes = 0;
    uint64_t copy_bytes = 0;
    std::string placement_id;
    std::string stream_id = "default";
    bool allow_compute_memory_overlap = true;
    bool charge_launch_overhead = true;
    uint64_t ready_time_ps = 0;
    // Explicit source-program costs, not same-run measurements or calibrated Profile residuals.
    uint64_t declared_service_ps = 0;
    std::string source_program_sha256, source_kernel_sha256, source_operation_id;
    std::string source_selection_id, source_operator_instance, source_operation_kind;
    std::string source_cost_profile_id, source_cost_asset_id, source_cost_asset_sha256;
    std::string source_cost_source_mode, source_cost_source_id, source_cost_run_id;
    std::string source_cost_generation_method, source_cost_service_origin;
    // Actual grouped-kernel input dtype, not the dtype of unrelated kernels in the call.
    std::string kernel_variant_dtype;
    double matrix_peak_tflops = 0; // Explicit per-dtype dense tensor rate, zero selects the device default.
    std::string source_cost_schema, source_cost_point_id; // Optional v2 exact operation-coordinate selection.
    // Same immutable launch semantics in aggregate and expanded observation views.
    std::shared_ptr<const Core::KernelLaunchDescriptor> kernel_launch;
    std::shared_ptr<const Core::DeviceProfileSelection> performance_selection;
    std::shared_ptr<const Core::KernelEfficiencyConfig> grouped_efficiency_override;
    std::string grouped_efficiency_profile_id;
    std::string performance_profile_fallback_reason;
    bool kernel_expanded = false;
    uint64_t kernel_block_index = 0;
    // Zero leaves context to the owning dense call; expert lowering sets actual group degrees.
    uint64_t tensor_parallel_degree = 0, expert_parallel_degree = 0;
};

} // namespace S4

namespace Collective {

enum class CollectiveAlgorithm { Ring, Tree, Hierarchical, WholeGroup };

struct CollectiveOperation {
    std::string collective_id;
    std::string request_id;
    std::string fragment_id;
    std::string model_execution_call_id;
    std::string collective_type = "allreduce";
    CollectiveAlgorithm algorithm = CollectiveAlgorithm::Ring;
    std::vector<std::string> participants;
    std::map<std::string, std::string> participant_groups;
    uint64_t message_bytes = 0;
    uint64_t chunk_bytes = 0;
    uint64_t ready_time_ps = 0;
};

} // namespace Collective
} // namespace TileSim

#endif // TILESIM_CORE_RESOURCE_SEMANTIC_OPERATION_CONTRACTS_H
