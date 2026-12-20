#include "Core/RuntimeReplay.h"
#include "Core/DenseExecutionProfile.h"
#ifndef TILESIM_S0_WORKLOAD_WORKLOAD_MODEL_H
#define TILESIM_S0_WORKLOAD_WORKLOAD_MODEL_H

#include "Core/SimulationTypes.h"

#include <cstdint>
#include <string>
#include <vector>

namespace TileSim {
namespace Workload {

enum class InputMode {
    Replay,
    Synthetic
};

struct RequestRecord {
    std::string request_id;
    std::string model_id;
    uint64_t arrival_time_ps = 0;
    uint64_t prompt_tokens = 0;
    uint64_t decode_tokens = 0;
    int priority_class = 0;
    std::string burst_id;
    std::string disaggregation_group_id, kv_handoff_id;
    uint64_t prefix_reuse_tokens = 0;
    std::string prefix_source_request_id;
    bool automatic_prefix_cache = false;
    std::vector<uint64_t> prompt_token_ids;
    std::string moe_routing_mode = "not_applicable";
    std::vector<uint64_t> observed_expert_assignments;
    // Request classification metadata; independent of scheduling priority and placement.
    std::string business_group_id = "";
};

struct RuntimeConfig {
    uint64_t kv_capacity_tokens = 0;
    uint64_t initial_kv_tokens = 0;
    uint64_t max_active_requests = 0;
    uint64_t max_batch_size = 0;
    std::string batch_scheduler = "decode_priority";
    std::string runtime_service_profile_id;
    uint64_t runtime_prefill_service_ps = 0, runtime_decode_service_ps = 0;
    uint64_t runtime_prefill_dispatch_ps = 0, runtime_decode_dispatch_ps = 0;
    Core::RequestBoundaryCost request_boundary_cost;
    uint64_t pd_handoff_delay_ps = 0;
    uint64_t pd_handoff_queue_service_ps = 0;
    uint64_t kv_page_size_tokens = 16;
    double kv_fragmentation_overhead = 0.0;
    double kv_admission_watermark = 1.0;
    std::string pressure_policy = "disabled";
    std::string swap_endpoint;
    uint64_t swap_capacity_bytes = 0;
    uint64_t long_context_threshold_tokens = 2048;
    double decode_penalty_per_threshold = 0.10;
    int default_tp_degree = 1;
    std::vector<std::string> default_participants;
    std::string prefill_collective_type = "AllGather";
    std::string decode_collective_type = "AllReduce";
    uint64_t prefill_message_size_bytes = 0;
    uint64_t decode_message_size_bytes = 0;
    double kv_tokens_per_prompt_token = 1.0;
    uint64_t min_kv_tokens_per_request = 1;
    uint64_t chunked_prefill_tokens = 0;
    uint64_t max_batch_tokens = 0;
    bool prefill_decode_separation = false;
};

struct SyntheticProfile {
    uint64_t seed = 1;
    uint64_t request_count = 0;
    std::string request_id_prefix = "req";
    std::string model_id = "llama";
    uint64_t start_time_ps = 0;
    uint64_t base_interarrival_ps = 1;
    uint64_t burst_size = 1;
    uint64_t burst_gap_ps = 0;
    uint64_t arrival_jitter_ps = 0;
    uint64_t prompt_tokens_min = 128;
    uint64_t prompt_tokens_max = 128;
    uint64_t decode_tokens_min = 0;
    uint64_t decode_tokens_max = 0;
    int priority_class_min = 0;
    int priority_class_max = 0;
};

struct WorkloadTrace {
    std::string trace_name;
    InputMode input_mode = InputMode::Replay;
    TileSim::Core::TraceProvenance trace_provenance;
    RuntimeConfig runtime_config;
    std::vector<RequestRecord> requests;
    std::string source_name;
    std::string generator_name;
    std::string engine_type = "legacy_generic";
    std::string engine_semantic_version = "legacy_generic.v1";
    std::vector<std::string> requested_features;
    TileSim::Core::DenseExecutionProfile dense_execution;
    std::vector<TileSim::Core::RuntimeInterruption> runtime_interruptions;
    TileSim::Core::RuntimeReplayProgram runtime_replay;
};

std::string to_string(InputMode mode);

} // namespace Workload
} // namespace TileSim

#endif // TILESIM_S0_WORKLOAD_WORKLOAD_MODEL_H
