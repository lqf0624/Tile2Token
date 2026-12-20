#pragma once
#include "Core/KernelEfficiency.h"
#include "Core/KernelExecution.h"
#include "Core/ResourceSemanticOperationContracts.h"
#include "Core/TileLangKernelProgram.h"
#include "Core/ResourceSemanticOperationContracts.h"
#include <cstdint>
#include <iterator>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>
namespace TileSim::Core {
struct AttentionDesProfile {
    bool enabled = false;
    uint64_t query_tile_tokens = 64, key_tile_tokens = 64;
    uint64_t buffer_slots = 2, buffer_capacity_bytes = 0;
};
struct FlashDecodeDispatchProfile {
    std::string schema_version, backend, dtype, source_id, table_policy;
    uint64_t compute_units = 0, page_tokens = 0, buffer_capacity_bytes = 0;
    int64_t window_left = -1, window_right = -1;
    bool enabled() const { return !schema_version.empty(); }
};
struct GemmDesProfile {
    bool enabled = false;
    uint64_t tile_rows = 0, tile_columns = 0;
    uint64_t output_buffer_slots = 0, output_buffer_bytes = 0;
    uint64_t tile_k = 0, input_buffer_slots = 0, input_buffer_bytes = 0;
    uint64_t communication_group_tiles = 1;
    // Empty preserves legacy all-GEMM expansion; otherwise select phase/operator pairs.
    std::vector<std::string> operation_selectors;
    uint64_t cta_wave_slots = 0; // Optional bounded eligibility; shared device lanes remain authoritative.
};
struct MoeFusedKernelVariant {
    std::string dtype, implementation_sha256, compiled_kernel_sha256;
    // Keep additional tuning knobs: ignoring them would collapse distinct kernels.
    std::map<std::string, uint64_t> config;
};
struct MoeFusedCallVariant {
    uint64_t block_size_m = 0, chunk_tokens = 0;
    // Optional complete per-layer grouped-kernel identity; empty preserves legacy estimates.
    std::map<std::string, MoeFusedKernelVariant> kernel_variants;
    MoeFusedCallVariant() = default;
    MoeFusedCallVariant(uint64_t block, uint64_t chunk) : block_size_m(block), chunk_tokens(chunk) {}
};
struct MoeFp8ExpertProfile {
    uint64_t weight_block_rows = 0, weight_block_columns = 0, activation_block_size = 0;
    double peak_tflops = 0;
    bool enabled() const { return weight_block_rows != 0; }
    uint64_t weight_bytes(uint64_t rows, uint64_t columns, uint64_t ordinary_width) const {
        if (!enabled()) return rows * columns * ordinary_width;
        return rows * columns + 4 * ((rows + weight_block_rows - 1) / weight_block_rows) *
                                    ((columns + weight_block_columns - 1) / weight_block_columns);
    }
};
struct MoeGroupedGemmEfficiency {
    std::string profile_id, device_profile_id, execution_strategy, phase, dtype;
    uint64_t token_rows = 0, block_m = 0, hidden_size = 0, intermediate_size = 0;
    uint64_t expert_count = 0, top_k = 0;
    // Optional inclusive upper bound. Without it token_rows is an exact match.
    uint64_t max_token_rows = 0;
    uint64_t last_row() const { return max_token_rows ? max_token_rows : token_rows; }
    // An explicitly selected sparse direct launch issues one M tile per route.
    std::optional<double> sparse_dispatch_reread_fraction;
    std::shared_ptr<const KernelEfficiencyConfig> parameters;
};
struct MoeDesProfile {
    bool enabled = false;
    bool norm_topk_prob = false;
    MoeFp8ExpertProfile fp8_experts;
    MoeGroupedGemmEfficiency grouped_gemm_efficiency;
    // List form of grouped_gemm_efficiency permits distinct launch geometries by row range.
    std::vector<MoeGroupedGemmEfficiency> grouped_gemm_efficiency_ranges;
    std::string expert_dtype; // Explicit for generated BF16/FP16 grouped kernels.
    std::vector<std::string> expert_devices;
    // Routed layers are the complement of the explicitly declared Dense FFNs.
    std::map<uint64_t, uint64_t> dense_ffn_layers;
    // Combined width of the always-active, local SwiGLU experts on each routed layer.
    uint64_t shared_expert_intermediate_size = 0;
    uint64_t routed_layers_before(uint64_t end) const {
        return end - static_cast<uint64_t>(
                         std::distance(dense_ffn_layers.begin(), dense_ffn_layers.lower_bound(end)));
    }
    uint64_t non_routed_ffn_width(uint64_t layer) const {
        const auto dense = dense_ffn_layers.find(layer);
        return dense == dense_ffn_layers.end() ? shared_expert_intermediate_size : dense->second;
    }
    // Optional per-expert ordered TP group; first rank is the return anchor.
    std::vector<std::vector<std::string>> expert_tp_groups;
    uint64_t top_k = 1, tile_tokens = 32, buffer_slots = 2, buffer_capacity_bytes = 0, seed = 0;
    std::string routing_rule = "round_robin_v1";
    // Each sample stores the full routed-layer x Top-K assignment for one token.
    std::shared_ptr<const std::vector<uint8_t>> decode_route_population;
    // Explicit engine variant; grouped tasks share launches across experts.
    std::string execution_strategy = "per_expert_tiles_v1";
    uint64_t fused_block_size_m = 0, fused_chunk_tokens = 0;
    // Bounded launch selection within the same fused implementation, keyed by emitted rows.
    std::map<uint64_t, uint64_t> fused_block_size_by_max_rows;
    // Fraction of the repeated M-tile weight footprint served by HBM.
    double fused_weight_reread_fraction = 0;
    // Immutable observed kernel configuration keyed by model-execution call.
    // Mutually exclusive with the legacy constant variant; never selected by timing.
    std::map<std::string, MoeFusedCallVariant> fused_call_variants;
    // Per model-call/layer admission bound, not global expert residency.
    // Zero preserves existing unlimited routing. No assignments are dropped.
    uint64_t expert_capacity_tokens = 0;
    std::string capacity_overflow_policy = "unbounded";
};
struct DevicePlacementProfile {
    std::string profile_id;
    double peak_tflops = 0, memory_bandwidth_GBps = 0, copy_bandwidth_GBps = 0;
    uint64_t launch_overhead_ps = 0, device_memory_bytes = 0;
    KernelEfficiencyConfig kernel_efficiency;
    std::string schema_version, calibration_asset_id, claim_scope;
    std::string lineage_id, source_mode, generation_method, calibration_level;
    std::vector<std::string> observed_fields, inferred_fields;
    uint64_t kv_capacity_bytes = 0;
};
struct MlaAttentionProfile {
    uint64_t q_lora_rank = 0, kv_lora_rank = 0;
    uint64_t qk_nope_head_dim = 0, qk_rope_head_dim = 0, v_head_dim = 0;
    bool enabled() const { return kv_lora_rank != 0; }
};
// Explicit model geometry; empty schema selects legacy fixtures.
struct ParallelStage {
    std::string stage_id;
    uint64_t layer_begin = 0, layer_end = 0;
    std::vector<std::string> tp_devices;
    std::vector<std::string> decode_tp_devices;
    std::vector<std::vector<std::string>> expert_tp_groups;
};
struct ParallelReplica { std::string replica_id; std::vector<ParallelStage> stages; };
struct ParallelExecutionPlan {
    std::string schema_version;
    std::string routing_policy = "round_robin";
    uint64_t max_inflight_microbatches = 1;
    uint64_t kv_page_tokens = 0;
    std::vector<ParallelReplica> replicas;
    bool enabled() const { return !schema_version.empty(); }
};
struct DenseExecutionProfile {
    std::string schema_version;
    std::string model_id;
    std::string model_revision;
    uint64_t layers = 0, hidden_size = 0, intermediate_size = 0;
    uint64_t attention_heads = 0, kv_heads = 0, vocab_size = 0;
    // Zero preserves legacy inferred head width; explicit widths may differ from hidden/heads.
    uint64_t head_dim = 0;
    uint64_t attention_head_dimension() const {
        return head_dim ? head_dim : (attention_heads ? hidden_size / attention_heads : 0);
    }
    // Zero is full history; nonzero uses absolute token positions throughout.
    uint64_t attention_window_tokens = 0;
    MlaAttentionProfile mla;
    uint64_t kv_group_token_bytes(uint64_t tp, uint64_t layer_count) const {
        // MLA stores one latent and one RoPE key per token on every attention rank.
        const auto width = mla.enabled() ? (mla.kv_lora_rank + mla.qk_rope_head_dim) * tp
                                        : 2 * kv_heads * attention_head_dimension();
        return width * layer_count * element_bytes;
    }
    uint64_t attention_weight_elements(uint64_t tp) const {
        if (!mla.enabled())
            return 2 * hidden_size * (attention_heads + kv_heads) * attention_head_dimension();
        const auto &a = mla;
        const auto q = attention_heads * (a.qk_nope_head_dim + a.qk_rope_head_dim);
        const auto kv = attention_heads * (a.qk_nope_head_dim + a.v_head_dim);
        return (hidden_size * (a.kv_lora_rank + a.qk_rope_head_dim + a.q_lora_rank)) * tp +
            (a.q_lora_rank ? a.q_lora_rank : hidden_size) * q +
            a.kv_lora_rank * kv + hidden_size * attention_heads * a.v_head_dim;
    }
    uint64_t element_bytes = 2;
    Collective::CollectiveAlgorithm tp_allreduce_algorithm = Collective::CollectiveAlgorithm::Ring;
    std::string device_profile_id;
    std::string device_performance_profile_json, device_profile_environment_json;
    std::string device_profile_scope_policy = "strict";
    double peak_tflops = 0, memory_bandwidth_GBps = 0;
    uint64_t launch_overhead_ps = 0;
    uint64_t device_memory_bytes = 0;
    uint64_t kv_capacity_bytes_per_rank = 0;
    std::string pd_prefill_device, pd_decode_device;
    // Multi-rank PD uses the request's ordered participants as the prefill
    // owner group and this equally sized ordered group as decode owners.
    std::vector<std::string> pd_decode_devices;
    KernelEfficiencyConfig kernel_efficiency;
    // Source-declared command structure and separately versioned host service.
    std::string device_command_program_json, logical_host_work_json, runner_envelope_json;
    AttentionDesProfile attention_des;
    FlashDecodeDispatchProfile decode_dispatch;
    GemmDesProfile gemm_des;
    KernelExecutionConfig kernel_execution;
    std::vector<TileLangSelection> tilelang_kernels;
    std::string tilelang_model_dtype;
    MoeDesProfile moe_des;
    // Versioned operator boundaries. The legacy config key also covers layouts spanning all phases.
    std::string prefill_kernel_layout = "aggregate_v1";
    std::string model_execution_layout = "aggregate_v1";
    bool uses_explicit_kernel_boundaries() const {
        return model_execution_layout == "explicit_kernel_boundaries_v1" ||
               model_execution_layout == "vllm06_explicit_kernel_boundaries_v1";
    }
    bool uses_legacy_split_prefill() const {
        return prefill_kernel_layout == "vllm06_eager_bf16_v1" ||
               prefill_kernel_layout == "vllm06_eager_bf16_paged_kv_v1";
    }
    bool uses_separate_block_norms() const {
        return prefill_kernel_layout == "split_block_norm_rope_paged_kv_v1";
    }
    bool uses_separate_rotary_paged_kv() const {
        return prefill_kernel_layout == "aggregate_rope_paged_kv_v1" ||
               uses_separate_block_norms();
    }
    // Full-width and per-head RMSNorm have distinct reduction axes and cost identities.
    std::string attention_qk_norm = "none";
    bool explicit_rank_execution = false;
    ParallelExecutionPlan parallel_plan;
    std::map<std::string, DevicePlacementProfile> device_placements;
    bool enabled() const {
        return !schema_version.empty();
    }
};
} // namespace TileSim::Core
