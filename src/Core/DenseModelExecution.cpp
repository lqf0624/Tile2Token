#include "Core/DenseModelExecution.h"
#include "Core/AttentionWindow.h"
#include "Core/CalibrationProfileJson.h"
#include "Core/TextSupport.h"
#include "Core/DeviceCommandProgram.h"
#include "Core/LogicalHostWork.h"
#include "Core/RunnerEnvelope.h"
#include "Core/TileLangModelExecution.h"
#include "Core/TraceResourceEvents.h"
#include <bitset>
#include <cmath>
#include <iomanip>
#include <limits>
#include <set>
#include <sstream>
#include <stdexcept>
#include <tuple>

namespace TileSim::Core {
namespace {
uint64_t count(long double value) {
    if (!std::isfinite(value) || value < 0 || value > 9007199254740991.L)
        throw std::runtime_error("DENSE_DEMAND_OVERFLOW: demand exceeds exact supported range");
    return static_cast<uint64_t>(std::ceil(value));
}
void require(bool ok, const std::string &why) {
    if (!ok)
        throw std::runtime_error("DENSE_PROFILE_INVALID: " + why);
}
} // namespace
MoeFusedCallVariant resolve_moe_fused_variant(const MoeDesProfile &p, const std::string &call_id,
                                              uint64_t launch_rows) {
    if (p.fused_call_variants.empty()) {
        auto block_m = p.fused_block_size_m;
        if (!p.fused_block_size_by_max_rows.empty()) {
            require(launch_rows > 0, "launch rows required for the fused shape policy");
            const auto it = p.fused_block_size_by_max_rows.lower_bound(launch_rows);
            if (it != p.fused_block_size_by_max_rows.end())
                block_m = it->second;
        }
        return {block_m, p.fused_chunk_tokens};
    }
    const auto it = p.fused_call_variants.find(call_id);
    if (it == p.fused_call_variants.end())
        throw std::runtime_error("FUSED_MOE_CALL_VARIANT_MISSING: " + call_id);
    return it->second;
}
void validate_dense_execution_profile(const DenseExecutionProfile &p) {
    validate_parallel_plan(p);
    validate_kernel_execution(p.kernel_execution);
    validate_tilelang_model_config(p);
    if (p.decode_dispatch.enabled()) {
        const auto &decode = p.decode_dispatch;
        require(decode.schema_version == "tilesim.flash_decode_dispatch.v1" &&
                    decode.backend == "vllm_flash_attn_v262_paged16_d128" &&
                    (decode.dtype == "bf16" || decode.dtype == "fp16") &&
                    !decode.source_id.empty() && decode.source_id.size() <= 4096 &&
                    decode.table_policy == "active_extent_v1" && decode.page_tokens == 16 &&
                    decode.compute_units > 0 && decode.compute_units <= 4096 &&
                    decode.buffer_capacity_bytes > 0 && decode.buffer_capacity_bytes <= 9007199254740991ULL &&
                    decode.window_left >= -1 && decode.window_left <= 1048576 &&
                    decode.window_right >= -1 && decode.window_right <= 0,
                "FLASH_DECODE_DISPATCH_CONFIG_INVALID");
        require(p.element_bytes == 2 && p.attention_head_dimension() == 128 && p.kernel_efficiency.enabled &&
                    p.kernel_efficiency.compute_units == decode.compute_units,
                "FLASH_DECODE_DISPATCH_DEVICE_SCOPE");
        require(!p.attention_des.enabled && !p.attention_window_tokens && !p.mla.enabled() && !p.moe_des.enabled &&
                    !p.explicit_rank_execution && !p.parallel_plan.enabled() && p.pd_prefill_device.empty() &&
                    p.device_placements.empty() && !p.gemm_des.enabled && p.tilelang_kernels.empty() &&
                    p.device_command_program_json.empty() && p.kernel_execution.operations.empty(),
                "FLASH_DECODE_DISPATCH_COMBINATION_UNSUPPORTED");
    }
    if (p.mla.enabled()) {
        const auto &a = p.mla;
        require(a.kv_lora_rank <= 65536 && a.q_lora_rank <= 65536 &&
                    a.qk_nope_head_dim && a.qk_nope_head_dim <= 4096 &&
                    a.qk_rope_head_dim && a.qk_rope_head_dim <= 4096 &&
                    a.v_head_dim && a.v_head_dim <= 4096,
                "invalid MLA projection or latent-cache dimensions");
        require(!p.attention_des.enabled && !p.gemm_des.enabled && p.tilelang_kernels.empty() &&
                    p.kernel_execution.operations.empty() && p.attention_qk_norm == "none" &&
                    p.prefill_kernel_layout == "aggregate_v1",
                "MLA uses its own projection and attention partition");
    }
    if (!p.kernel_execution.operations.empty()) {
        require(!p.gemm_des.enabled && !p.moe_des.enabled && p.device_placements.empty(),
                "unified kernel strategies cannot mix legacy GEMM expansion, MoE or heterogeneous profiles");
        require(p.kernel_efficiency.enabled &&
                    p.kernel_execution.hardware.compute_units == p.kernel_efficiency.compute_units &&
                    p.kernel_execution.hardware.target_profile_id == p.device_profile_id,
                "explicit kernel hardware must match the efficiency/device profile");
        for (const auto &[key, selection] : p.kernel_execution.operations) {
            (void)key;
            require(selection.strategy.dtype == "bf16" || selection.strategy.dtype == "fp16",
                    "dense v1 accepts two-byte kernel inputs only");
        }
    }
    require(p.prefill_kernel_layout == "aggregate_v1" || p.uses_legacy_split_prefill() ||
                p.uses_separate_rotary_paged_kv(),
            "unsupported prefill kernel layout");
    require(p.model_execution_layout == "aggregate_v1" || p.uses_explicit_kernel_boundaries(),
            "unsupported model execution layout");
    if (p.uses_explicit_kernel_boundaries())
        require(p.head_dim && p.element_bytes == 2 && !p.mla.enabled() && !p.moe_des.enabled &&
                    !p.uses_separate_rotary_paged_kv() && p.device_command_program_json.empty(),
                "explicit Dense kernel boundaries require declared head dimensions and one operator owner");
    if (p.uses_separate_rotary_paged_kv())
        require(p.device_command_program_json.empty() && p.tilelang_kernels.empty() &&
                    p.kernel_execution.operations.empty() && !p.attention_des.enabled,
                "separate RoPE/paged KV applies to generated operator Attention");
    require(p.attention_qk_norm == "none" || p.attention_qk_norm == "rmsnorm_per_head_v1" ||
                (p.attention_qk_norm == "rmsnorm_full_width_v1" &&
                 p.attention_heads == p.kv_heads),
            "full-width Q/K RMSNorm requires equal query and KV heads");
    require((p.pd_prefill_device.empty() && p.pd_decode_device.empty()) ||
                (!p.pd_prefill_device.empty() && !p.pd_decode_device.empty() &&
                 p.pd_prefill_device != p.pd_decode_device),
            "PD requires two distinct device identities");
    if (p.attention_des.enabled) {
        const auto &a = p.attention_des;
        require(a.query_tile_tokens > 0 && a.query_tile_tokens <= 4096 && a.key_tile_tokens > 0 &&
                    a.key_tile_tokens <= 4096 && a.buffer_slots > 0 && a.buffer_slots <= 16 &&
                    a.buffer_capacity_bytes > 0 && a.buffer_capacity_bytes <= 9007199254740991ULL,
                "invalid attention DES partition or buffer capacity");
    }
    if (p.gemm_des.enabled) {
        const auto &g = p.gemm_des;
        require(g.cta_wave_slots <= g.output_buffer_slots && (!g.cta_wave_slots || !g.tile_k),
                "CTA wave slots exceed output slots or unsupported K pipeline");
        const std::set<std::string> supported = {
            "prefill/norm_qkv", "prefill/attention_output", "prefill/norm_gate_up",
            "prefill/activation_down", "prefill/final_norm_lm_head",
            "decode/norm_qkv", "decode/attention_output", "decode/norm_gate_up",
            "decode/activation_down", "decode/final_norm_lm_head"};
        std::set<std::string> unique;
        for (const auto &selector : g.operation_selectors)
            require(supported.count(selector) && unique.insert(selector).second,
                    "invalid or duplicate gemm_des operation selector");
        require(g.tile_rows > 0 && g.tile_rows <= 4096 && g.tile_columns > 0 &&
                    g.tile_columns <= 65536 && g.output_buffer_slots > 0 &&
                    g.output_buffer_slots <= 64 && g.output_buffer_bytes > 0 &&
                    g.output_buffer_bytes <= 9007199254740991ULL,
                "invalid gemm_des partition or output buffer");
        require(static_cast<long double>(g.tile_rows) * g.tile_columns *
                        (g.tile_k ? 4 : p.element_bytes) * g.output_buffer_slots <=
                    g.output_buffer_bytes,
                "gemm_des output buffer capacity exceeded");
        require(g.communication_group_tiles >= 1 &&
                    g.communication_group_tiles <= g.output_buffer_slots,
                "gemm_des communication group exceeds output slots");
        require((g.tile_k == 0 && g.input_buffer_slots == 0 && g.input_buffer_bytes == 0) ||
                    (g.tile_k > 0 && g.tile_k <= 65536 && g.input_buffer_slots > 0 &&
                     g.input_buffer_slots <= 16 && g.input_buffer_bytes > 0 &&
                     g.input_buffer_bytes <= 9007199254740991ULL),
                "gemm_des requires complete bounded K pipeline configuration");
        if (g.tile_k)
            require(static_cast<long double>(g.tile_rows + g.tile_columns) * g.tile_k *
                            p.element_bytes * g.input_buffer_slots <=
                        g.input_buffer_bytes,
                    "gemm_des input buffer capacity exceeded");
    }
    if (p.moe_des.enabled) {
        const auto &m = p.moe_des;
        require(m.expert_dtype.empty() || (m.fp8_experts.enabled() ? m.expert_dtype == "fp8"
                    : m.expert_dtype == "bf16" || m.expert_dtype == "fp16"),
                "expert dtype must agree with the declared precision path");
        const auto verify_grouped = [&](const MoeGroupedGemmEfficiency &grouped) {
            require(bool(grouped.parameters), "grouped GEMM efficiency scope requires parameters");
            validate_kernel_efficiency(*grouped.parameters);
            require(!grouped.profile_id.empty() && !grouped.device_profile_id.empty() &&
                        grouped.parameters->enabled && grouped.parameters->curves.empty() &&
                        grouped.execution_strategy == m.execution_strategy &&
                        (grouped.execution_strategy == "vllm06_fused_tp1_v1" ||
                         grouped.execution_strategy == "rank_grouped_v1") &&
                        (grouped.phase == "prefill" || grouped.phase == "decode" || grouped.phase == "mixed") &&
                        (grouped.dtype == "bf16" || grouped.dtype == "fp16" || grouped.dtype == "fp8") &&
                        (grouped.dtype == "fp8") == m.fp8_experts.enabled() &&
                        grouped.token_rows &&
                        (!grouped.max_token_rows || grouped.max_token_rows >= grouped.token_rows) &&
                        grouped.block_m && grouped.hidden_size &&
                        grouped.intermediate_size && grouped.expert_count &&
                        grouped.top_k && grouped.top_k <= grouped.expert_count,
                    "invalid grouped GEMM efficiency scope");
            if (grouped.sparse_dispatch_reread_fraction) {
                const auto fraction = *grouped.sparse_dispatch_reread_fraction;
                require(grouped.execution_strategy == "vllm06_fused_tp1_v1" && grouped.phase == "decode" &&
                            grouped.dtype == "bf16" && grouped.last_row() <= grouped.expert_count / grouped.top_k / 4 &&
                            std::isfinite(fraction) && fraction >= 0 && fraction <= 1,
                        "invalid sparse direct grouped GEMM scope");
            }
        };
        if (m.grouped_gemm_efficiency.parameters)
            verify_grouped(m.grouped_gemm_efficiency);
        const auto &ranges = m.grouped_gemm_efficiency_ranges;
        require(ranges.size() <= 64 && (ranges.empty() || !m.grouped_gemm_efficiency.parameters),
                "use either one grouped GEMM scope or a range table");
        const auto key = [](const MoeGroupedGemmEfficiency &scope) {
            return std::tie(scope.device_profile_id, scope.phase, scope.dtype, scope.block_m,
                            scope.hidden_size, scope.intermediate_size, scope.expert_count, scope.top_k);
        };
        for (size_t i = 0; i < ranges.size(); ++i) {
            verify_grouped(ranges[i]);
            for (size_t j = 0; j < i; ++j)
                require(key(ranges[i]) != key(ranges[j]) ||
                            ranges[i].last_row() < ranges[j].token_rows ||
                            ranges[j].last_row() < ranges[i].token_rows,
                        "overlapping grouped GEMM efficiency rows");
        }
        if (m.fp8_experts.enabled()) {
            const auto &q = m.fp8_experts;
            require(q.weight_block_rows <= 4096 && q.weight_block_columns && q.weight_block_columns <= 4096 &&
                        q.activation_block_size && q.activation_block_size <= 4096 &&
                        std::isfinite(q.peak_tflops) && q.peak_tflops > 0 && q.peak_tflops <= 1e6,
                    "invalid FP8 expert block dimensions or matrix rate");
        }
        require(!m.expert_devices.empty() && m.top_k > 0 &&
                    m.top_k <= m.expert_devices.size() && m.tile_tokens > 0 &&
                    m.tile_tokens <= 4096 && m.buffer_slots > 0 && m.buffer_slots <= 64 &&
                    m.seed <= 1048576 &&
                    (m.routing_rule == "round_robin_v1" || m.routing_rule == "hotspot_v1" ||
                     m.routing_rule == "observed_tokens_v1" || m.routing_rule == "hashed_uniform_v1"),
                "invalid MoE routing or bounded tile configuration");
        if (m.decode_route_population) {
            require(m.dense_ffn_layers.size() < p.layers && m.expert_devices.size() <= 256 &&
                        m.routing_rule == "hashed_uniform_v1" && !m.decode_route_population->empty(),
                    "decode route population requires bounded online expert identities");
            const auto routed_layers = m.routed_layers_before(p.layers);
            const auto sample_count = m.decode_route_population->size();
            require(routed_layers && routed_layers <= sample_count / m.top_k &&
                        sample_count % (routed_layers * m.top_k) == 0,
                    "decode route population shape mismatch");
        }
        require(m.dense_ffn_layers.size() < p.layers &&
                    m.shared_expert_intermediate_size <= 262144,
                "MoE needs at least one routed layer and a valid shared FFN width");
        for (const auto &[layer, width] : m.dense_ffn_layers)
            require(layer < p.layers && width > 0 && width <= 262144,
                    "invalid Dense FFN layer index or width");
        require((m.expert_capacity_tokens == 0 && m.capacity_overflow_policy == "unbounded") ||
                    (m.expert_capacity_tokens > 0 && m.expert_capacity_tokens <= 1048576 &&
                     (m.capacity_overflow_policy == "queue_waves_v1" ||
                      m.capacity_overflow_policy == "reject_v1")),
                "MoE expert capacity requires an explicit bounded overflow policy");
        require(m.execution_strategy == "per_expert_tiles_v1" ||
                    m.execution_strategy == "vllm06_fused_tp1_v1" ||
                    m.execution_strategy == "rank_grouped_v1", "unknown MoE execution strategy");
        if (m.execution_strategy == "rank_grouped_v1")
            require(!m.expert_capacity_tokens &&
                        std::all_of(m.expert_tp_groups.begin(), m.expert_tp_groups.end(),
                                    [](const auto &group) { return group.size() == 1; }),
                    "rank-grouped MoE requires dropless, device-local experts");
        if (m.execution_strategy == "vllm06_fused_tp1_v1") {
            const bool constant = m.fused_call_variants.empty();
            require(constant ? (m.fused_block_size_m > 0 && m.fused_block_size_m <= 256 &&
                                m.fused_chunk_tokens > 0 && m.fused_chunk_tokens <= 65536)
                             : (m.fused_block_size_m == 0 && m.fused_chunk_tokens == 0),
                    "choose exactly one generated or call-keyed fused variant");
            require((constant || m.fused_block_size_by_max_rows.empty()) &&
                        m.fused_block_size_by_max_rows.size() <= 64 &&
                        std::isfinite(m.fused_weight_reread_fraction) &&
                        m.fused_weight_reread_fraction >= 0 && m.fused_weight_reread_fraction <= 1,
                    "invalid fused launch selector or weight reread fraction");
            for (const auto &[max_rows, bm] : m.fused_block_size_by_max_rows)
                require(max_rows && max_rows <= m.fused_chunk_tokens && bm && bm <= 256,
                        "invalid fused launch row boundary or M tile");
            for (const auto &[id, variant] : m.fused_call_variants)
                require(!id.empty() && variant.block_size_m > 0 && variant.block_size_m <= 256 &&
                            variant.chunk_tokens > 0 && variant.chunk_tokens <= 65536,
                        "invalid call-keyed fused kernel variant");
            for (const auto &[id, variant] : m.fused_call_variants) {
                (void)id;
                if (variant.kernel_variants.empty()) continue;
                require(variant.kernel_variants.size() == 2 * m.routed_layers_before(p.layers),
                        "full fused kernel identity requires both grouped kernels of every layer");
                const auto sha = [](const std::string &v) {
                    return v.size() == 64 && std::all_of(v.begin(), v.end(), [](char c) {
                        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
                    });
                };
                for (uint64_t layer = 0; layer < p.layers; ++layer) {
                    if (m.dense_ffn_layers.count(layer))
                        continue;
                    for (const auto *kind : {"moe_grouped_gate_up", "moe_grouped_down"}) {
                        const auto key = "layer_" + std::to_string(layer) + "::" + kind;
                        const auto it = variant.kernel_variants.find(key);
                        require(it != variant.kernel_variants.end(), "fused kernel identity coverage missing");
                        const auto &kernel = it->second;
                        require((m.fp8_experts.enabled() ? kernel.dtype == "fp8"
                                                                         : (kernel.dtype == "bf16" || kernel.dtype == "fp16")) &&
                                p.element_bytes == 2 &&
                                sha(kernel.implementation_sha256) && sha(kernel.compiled_kernel_sha256),
                                "fused kernel identity dtype or digest invalid");
                        for (const auto *name : {"BLOCK_SIZE_M", "BLOCK_SIZE_N", "BLOCK_SIZE_K", "GROUP_SIZE_M", "num_warps", "num_stages"})
                            require(kernel.config.count(name) != 0, "full fused tuning configuration missing");
                        require(kernel.config.at("BLOCK_SIZE_M") == variant.block_size_m && kernel.config.size() <= 64,
                                "fused kernel BM mismatch or excessive configuration");
                        for (const auto &[name, value] : kernel.config)
                            require(!name.empty() && name.size() <= 128 && value <= 65536 &&
                                    (value > 0 || name == "num_stages"), "invalid fused tuning value");
                    }
                }
            }
            require(
                        m.expert_capacity_tokens == 0 && m.expert_tp_groups.empty() &&
                        std::set<std::string>(m.expert_devices.begin(), m.expert_devices.end()).size() == 1,
                    "fused MoE requires local TP1 dropless placement and explicit bounded kernel variant");
        } else
            require(m.fused_block_size_m == 0 && m.fused_chunk_tokens == 0 && m.fused_call_variants.empty() &&
                        m.fused_block_size_by_max_rows.empty() && m.fused_weight_reread_fraction == 0,
                    "fused variant parameters require fused execution strategy");
        for (const auto &device : m.expert_devices)
            require(!device.empty(), "MoE expert device missing");
        require(m.expert_tp_groups.empty() || m.expert_tp_groups.size() == m.expert_devices.size(),
                "one TP group per expert required");
        for (size_t i = 0; i < m.expert_tp_groups.size(); ++i) {
            const auto &group = m.expert_tp_groups[i];
            const std::set<std::string> unique(group.begin(), group.end());
            require(!group.empty() && group.size() <= 8 && unique.size() == group.size() &&
                        !unique.count("") && group.front() == m.expert_devices[i] &&
                        p.intermediate_size % group.size() == 0,
                    "invalid expert TP group or indivisible intermediate dimension");
        }
        require(
            static_cast<long double>(m.tile_tokens) *
                        (2.L * p.hidden_size + 2.L * p.intermediate_size) * p.element_bytes *
                        m.buffer_slots <=
                    m.buffer_capacity_bytes &&
                m.buffer_capacity_bytes <= 9007199254740991ULL &&
                (!p.device_placements.empty() || m.buffer_capacity_bytes < p.device_memory_bytes),
            "MoE scratch buffer capacity exceeded");
        require(!p.gemm_des.enabled, "MoE cannot combine dense GEMM output tiling");
        if(!p.pd_prefill_device.empty())
            require(m.execution_strategy=="vllm06_fused_tp1_v1" && m.expert_tp_groups.empty() &&
                        p.pd_decode_devices.empty() && !p.explicit_rank_execution &&
                        std::all_of(m.expert_devices.begin(),m.expert_devices.end(),[&](const auto &id){return id==p.pd_prefill_device;}),
                    "MoE PD requires phase-local fused TP1 expert replicas");
    }
    require(!p.explicit_rank_execution ||
                ((!p.moe_des.enabled || p.parallel_plan.enabled()) &&
                 (p.pd_prefill_device.empty() || !p.pd_decode_devices.empty())),
            "explicit dense ranks need a declared PD decode rank group");
    if (!p.pd_decode_devices.empty()) {
        require(p.explicit_rank_execution && p.pd_decode_devices.size() >= 2 &&
                    p.pd_decode_devices.size() <= 16 &&
                    p.pd_decode_devices.front() == p.pd_decode_device &&
                    std::set<std::string>(p.pd_decode_devices.begin(),
                                          p.pd_decode_devices.end()).size() ==
                        p.pd_decode_devices.size() &&
                    !p.pd_prefill_device.empty(),
                "multi-rank PD requires an ordered unique decode group");
    }
    validate_device_placements(p.device_placements);
    validate_kernel_efficiency(p.kernel_efficiency);
    if (!p.kernel_efficiency.curves.empty())
        require(p.kernel_efficiency.target_profile_id == p.device_profile_id &&
                    p.kernel_efficiency.target_peak_tflops == p.peak_tflops &&
                    p.kernel_efficiency.target_memory_GBps == p.memory_bandwidth_GBps &&
                    p.kernel_efficiency.target_launch_ps == p.launch_overhead_ps,
                "kernel calibration target mismatch");
    require(p.schema_version == "tilesim.dense_execution.v1", "unsupported schema");
    require(!p.model_id.empty() && !p.model_revision.empty() && !p.device_profile_id.empty(),
            "model identity, revision and device profile must be explicit");
    require(p.layers > 0 && p.layers <= 256 && p.hidden_size > 0 && p.hidden_size <= 65536 &&
                p.intermediate_size > 0 && p.intermediate_size <= 262144 && p.attention_heads > 0 &&
                p.kv_heads > 0 && p.vocab_size > 0 && p.vocab_size <= 1048576,
            "unsupported or missing model dimensions");
    require(p.attention_heads <= 65536 && p.kv_heads <= p.attention_heads &&
                p.head_dim <= 4096 &&
                (p.head_dim != 0 || p.hidden_size % p.attention_heads == 0) &&
                p.attention_heads % p.kv_heads == 0,
            "GQA dimensions must divide evenly");
    require(p.element_bytes == 2, "v1 supports unquantized two-byte weights/activations/KV only");
    require(std::isfinite(p.peak_tflops) && p.peak_tflops > 0 && p.peak_tflops <= 1e6 &&
                std::isfinite(p.memory_bandwidth_GBps) && p.memory_bandwidth_GBps > 0 &&
                p.memory_bandwidth_GBps <= 1e7,
            "device rates must be positive and finite");
    require(
        p.launch_overhead_ps > 0 && p.launch_overhead_ps <= 1000000000000ULL &&
            p.device_memory_bytes > 0 && p.device_memory_bytes <= 9007199254740991ULL &&
            p.kv_capacity_bytes_per_rank > 0 &&
            p.kv_capacity_bytes_per_rank <= 9007199254740991ULL &&
            (!p.device_placements.empty() || p.kv_capacity_bytes_per_rank < p.device_memory_bytes),
        "explicit device memory, KV budget and launch overhead required");
}
DenseExecutionProfile parse_dense_execution_profile(const JsonObject &root, bool permit_runtime_work) {
    DenseExecutionProfile p;
    const auto it = root.find("dense_execution");
    if (it == root.end())
        return p;
    require(it->second.is_object(), "dense_execution must be an object");
    const auto &o = it->second.as_object();
    const std::set<std::string> keys = {"attention_window_tokens",
                                        "prefill_kernel_layout",
                                        "model_execution_layout",
                                        "decode_dispatch",
                                        "schema_version",
                                        "model_id",
                                        "model_revision",
                                        "device_profile_id",
                                        "layers",
                                        "hidden_size",
                                        "intermediate_size",
                                        "attention_heads",
                                        "head_dim",
                                        "mla",
                                        "kv_heads",
                                        "vocab_size",
                                        "element_bytes",
                                        "launch_overhead_ps",
                                        "device_memory_bytes",
                                        "kv_capacity_bytes_per_rank",
                                        "peak_tflops",
                                        "memory_bandwidth_GBps",
                                        "kernel_efficiency", "device_command_program", "logical_host_work", "runner_envelope",
                                        "attention_des",
                                        "gemm_des",
                                        "kernel_execution",
                                        "tilelang_kernels",
                                        "tilelang_model_dtype",
                                        "pd_prefill_device",
                                        "pd_decode_device",
                                        "pd_decode_devices",
                                        "moe_des",
                                        "device_placements",
                                        "attention_qk_norm",
                                        "explicit_rank_execution",
                                        "parallel_plan",
                                        "tp_allreduce_algorithm",
                                        "device_performance_profile",
                                        "device_profile_environment",
                                        "device_profile_scope_policy"};
    for (const auto &[key, value] : o) {
        (void)value;
        require(keys.count(key) != 0, "unknown profile field: " + key);
    }
    if (o.count("runner_envelope")) {
        require(permit_runtime_work, "runner envelope requires runtime execution");
        p.runner_envelope_json = profile_json(o.at("runner_envelope"));
        (void)parse_runner_envelope(p.runner_envelope_json);
    }
    if (!permit_runtime_work && (o.count("device_command_program") || o.count("logical_host_work")))
        throw std::runtime_error("DEVICE_COMMAND_HOST_WORK_REQUIRES_LOCAL_DENSE_REPLAY");
    if (o.count("device_command_program"))
        p.device_command_program_json = profile_json(o.at("device_command_program"));
    if (o.count("logical_host_work"))
        p.logical_host_work_json = profile_json(o.at("logical_host_work"));
    if (o.count("device_performance_profile") != o.count("device_profile_environment"))
        throw std::runtime_error("DEVICE_PROFILE_ENVIRONMENT_REQUIRED");
    p.device_profile_scope_policy = get_string(o, "device_profile_scope_policy", "strict");
    require(p.device_profile_scope_policy == "strict" ||
                p.device_profile_scope_policy == "matching_only" ||
                p.device_profile_scope_policy == "homogeneous_matching_only",
            "unsupported device profile scope policy");
    if (o.count("device_performance_profile")) {
        parse_device_performance_profile(o.at("device_performance_profile").as_object());
        parse_device_profile_condition(o.at("device_profile_environment").as_object());
        p.device_performance_profile_json = profile_json(o.at("device_performance_profile"));
        p.device_profile_environment_json = profile_json(o.at("device_profile_environment"));
    }
    const auto integer = [&](const char *key) {
        const auto found = o.find(key);
        require(found != o.end() && found->second.is_number(),
                std::string("missing number: ") + key);
        const double v = found->second.as_number();
        require(std::isfinite(v) && v >= 0 && v <= 9007199254740991. && std::floor(v) == v,
                std::string("invalid integer: ") + key);
        return static_cast<uint64_t>(v);
    };
    p.schema_version = get_string(o, "schema_version");
    if (const auto algorithm = o.find("tp_allreduce_algorithm"); algorithm != o.end()) {
        require(algorithm->second.is_string(), "tp_allreduce_algorithm must be ring or tree");
        const auto &name = algorithm->second.as_string();
        require(name == "ring" || name == "tree", "tp_allreduce_algorithm must be ring or tree");
        if (name == "tree")
            p.tp_allreduce_algorithm = Collective::CollectiveAlgorithm::Tree;
    }
    if (o.count("kernel_execution")) {
        require(o.at("kernel_execution").is_object(), "kernel_execution object required");
        p.kernel_execution = parse_kernel_execution(o.at("kernel_execution").as_object());
    }
    p.tilelang_model_dtype=get_string(o,"tilelang_model_dtype");
    if(o.count("tilelang_kernels"))for(const auto& item:o.at("tilelang_kernels").as_array()){
        const auto& x=item.as_object();for(const auto& [key,value]:x){(void)value;require(std::set<std::string>{"selection_id","phase","operation","instances","program","cost_profile","rank_cost_profiles","rank_programs","output_policy","output_buffer_slots","output_admission_policy"}.count(key),"unknown TileLang selection field");}
        TileLangSelection s;s.id=get_string(x,"selection_id");s.phase=get_string(x,"phase");s.operation=get_string(x,"operation");
        require(!x.count("output_policy") || x.at("output_policy").is_string(),"TILELANG_OUTPUT_POLICY_UNSUPPORTED");s.output_policy=get_string(x,"output_policy","operator_barrier");s.instances=get_string_array(x,"instances");s.program=profile_json(x.at("program"));if(x.count("cost_profile"))s.cost_profile=profile_json(x.at("cost_profile"));
        require(!x.count("output_admission_policy") || x.at("output_admission_policy").is_string(),
                "TILELANG_OUTPUT_ADMISSION_POLICY_UNSUPPORTED");
        s.output_admission_policy=get_string(x,"output_admission_policy","direct_v1");
        if(x.count("output_buffer_slots")) {
            const auto &v=x.at("output_buffer_slots");
            require(v.is_number() && std::isfinite(v.as_number()) && v.as_number()>=0 &&
                    v.as_number()<=4096 && std::floor(v.as_number())==v.as_number(),
                    "TILELANG_OUTPUT_BUFFER_SLOTS_INVALID");
            s.output_buffer_slots=static_cast<uint64_t>(v.as_number());
        }
        if(x.count("rank_programs")) {
            require(x.at("rank_programs").is_object(),"TILELANG_RANK_PROGRAM_OBJECT_REQUIRED");
            require(x.at("rank_programs").as_object().size()==2,"TILELANG_RANK_PROGRAM_COVERAGE_REQUIRED");
            for(const auto &[rank,program]:x.at("rank_programs").as_object()) {
                require(!rank.empty() && program.is_object(),"TILELANG_RANK_PROGRAM_OBJECT_REQUIRED");
                s.rank_programs.emplace(rank,profile_json(program));
            }
        }
        if(x.count("rank_cost_profiles")) {
            require(x.at("rank_cost_profiles").is_object(),"SOURCE_RANK_COST_OBJECT_REQUIRED");
            require(!x.at("rank_cost_profiles").as_object().empty() && x.at("rank_cost_profiles").as_object().size()<=2,"SOURCE_RANK_COST_COVERAGE_REQUIRED");
            for(const auto &[rank,point]:x.at("rank_cost_profiles").as_object()) {
                require(!rank.empty() && point.is_object(),"SOURCE_RANK_COST_OBJECT_REQUIRED");
                s.rank_cost_profiles.emplace(rank,profile_json(point));
            }
        }
        p.tilelang_kernels.push_back(std::move(s));
        }
    if (o.count("attention_window_tokens"))
        p.attention_window_tokens = integer("attention_window_tokens");
    p.attention_qk_norm = get_string(o, "attention_qk_norm", "none");
    p.model_id = get_string(o, "model_id");
    p.model_revision = get_string(o, "model_revision");
    p.device_profile_id = get_string(o, "device_profile_id");
    if (o.count("prefill_kernel_layout"))
        p.prefill_kernel_layout = get_string(o, "prefill_kernel_layout");
    p.model_execution_layout = get_string(o, "model_execution_layout", "aggregate_v1");
    if (o.count("decode_dispatch")) {
        const auto &spec = o.at("decode_dispatch").as_object();
        const std::set<std::string> fields = {"schema_version", "backend", "dtype", "source_id", "table_policy",
            "compute_units", "page_tokens", "buffer_capacity_bytes", "window_left", "window_right"};
        require(spec.size() == fields.size(), "decode_dispatch exact fields required");
        for (const auto &field : fields)
            require(spec.count(field), "decode_dispatch missing field: " + field);
        const auto number = [&](const std::string &key, int64_t minimum) {
            const auto value = spec.at(key).as_number();
            require(std::isfinite(value) && value >= static_cast<double>(minimum) &&
                        value <= 9007199254740991. && std::floor(value) == value,
                    "decode_dispatch integer required: " + key);
            return static_cast<int64_t>(value);
        };
        auto &decode = p.decode_dispatch;
        decode.schema_version = get_string(spec, "schema_version");
        require(!decode.schema_version.empty(), "decode_dispatch schema_version required");
        decode.backend = get_string(spec, "backend");
        decode.dtype = get_string(spec, "dtype");
        decode.source_id = get_string(spec, "source_id");
        decode.table_policy = get_string(spec, "table_policy");
        decode.compute_units = static_cast<uint64_t>(number("compute_units", 1));
        decode.page_tokens = static_cast<uint64_t>(number("page_tokens", 1));
        decode.buffer_capacity_bytes = static_cast<uint64_t>(number("buffer_capacity_bytes", 1));
        decode.window_left = number("window_left", -1);
        decode.window_right = number("window_right", -1);
    }
    if (o.count("parallel_plan")) p.parallel_plan = parse_parallel_plan(o.at("parallel_plan").as_object());
    if (o.count("explicit_rank_execution")) {
        require(o.at("explicit_rank_execution").is_bool(),
                "explicit_rank_execution must be boolean");
        p.explicit_rank_execution = o.at("explicit_rank_execution").as_bool();
    }
    if (o.count("device_placements")) {
        require(o.at("device_placements").is_object(), "device_placements object required");
        p.device_placements = parse_device_placements(o.at("device_placements").as_object());
    }
    if (o.count("pd_prefill_device") || o.count("pd_decode_device")) {
        require(o.count("pd_prefill_device") && o.count("pd_decode_device") &&
                    o.at("pd_prefill_device").is_string() && o.at("pd_decode_device").is_string(),
                "PD requires two string device identities");
        p.pd_prefill_device = get_string(o, "pd_prefill_device");
        p.pd_decode_device = get_string(o, "pd_decode_device");
        require(!p.pd_prefill_device.empty() && !p.pd_decode_device.empty(), "empty PD placement");
    }
    if (o.count("pd_decode_devices")) {
        require(o.at("pd_decode_devices").is_array(), "PD decode group must be an array");
        for (const auto &v : o.at("pd_decode_devices").as_array()) {
            require(v.is_string() && !v.as_string().empty(), "PD rank identity required");
            p.pd_decode_devices.push_back(v.as_string());
        }
    }
    if (o.count("moe_des")) {
        require(o.at("moe_des").is_object(), "moe_des must be an object");
        const auto &m = o.at("moe_des").as_object();
        std::set<std::string> fields = {"schema_version", "expert_devices", "top_k",
                                        "tile_tokens",    "buffer_slots",   "buffer_capacity_bytes",
                                        "seed",           "routing_rule"};
        if (m.count("expert_tp_groups"))
            fields.insert("expert_tp_groups");
        if (m.count("decode_route_population_hex"))
            fields.insert("decode_route_population_hex");
        if (m.count("dense_ffn_layers"))
            fields.insert("dense_ffn_layers");
        if (m.count("fp8_experts"))
            fields.insert("fp8_experts");
        if (m.count("grouped_gemm_efficiency"))
            fields.insert("grouped_gemm_efficiency");
        if (m.count("expert_dtype"))
            fields.insert("expert_dtype");
        if (m.count("shared_expert_intermediate_size"))
            fields.insert("shared_expert_intermediate_size");
        if (m.count("expert_capacity_tokens") || m.count("capacity_overflow_policy")) {
            fields.insert("expert_capacity_tokens");
            fields.insert("capacity_overflow_policy");
        }
        if (m.count("fused_call_variants")) {
            fields.insert("execution_strategy"); fields.insert("fused_call_variants");
        } else if (m.count("fused_block_size_m") || m.count("fused_chunk_tokens")) {
            fields.insert("execution_strategy"); fields.insert("fused_block_size_m"); fields.insert("fused_chunk_tokens");
        } else if (m.count("execution_strategy")) {
            fields.insert("execution_strategy");
        }
        if (m.count("fused_block_size_by_max_rows"))
            fields.insert("fused_block_size_by_max_rows");
        if (m.count("fused_weight_reread_fraction"))
            fields.insert("fused_weight_reread_fraction");
        if(m.count("norm_topk_prob"))fields.insert("norm_topk_prob");
        require(m.size() == fields.size(), "moe_des requires complete explicit fields");
        for (const auto &[key, value] : m) {
            require(fields.count(key), "unknown moe_des field");
            if (key != "schema_version" && key != "expert_devices" && key != "routing_rule" &&
                key != "expert_tp_groups" && key != "capacity_overflow_policy" && key != "execution_strategy" &&
                key != "fused_call_variants" && key != "norm_topk_prob" && key != "dense_ffn_layers" &&
                key != "fp8_experts" && key != "grouped_gemm_efficiency" && key != "expert_dtype" &&
                key != "fused_block_size_by_max_rows" && key != "fused_weight_reread_fraction" &&
                key != "decode_route_population_hex")
                require(value.is_number() && value.as_number() >= 0 &&
                            value.as_number() <= 9007199254740991. &&
                            std::floor(value.as_number()) == value.as_number(),
                        "moe_des requires bounded integers");
        }
        require(get_string(m, "schema_version") == "tilesim.moe_des.v1" &&
                    m.at("expert_devices").is_array(),
                "MoE schema or placement invalid");
        auto &config = p.moe_des;
        config.enabled = true;
        config.expert_dtype = m.count("expert_dtype") ? m.at("expert_dtype").as_string() : "";
        if (m.count("grouped_gemm_efficiency")) {
            const auto parse_grouped = [&](const JsonObject &scope) {
                require(scope.size() == 12 + scope.count("max_token_rows") +
                            scope.count("sparse_dispatch_reread_fraction") && scope.count("parameters"),
                        "grouped GEMM efficiency requires a complete scope and parameters");
                const auto number = [&](const char *name) {
                    const auto value = scope.at(name).as_number();
                    require(value >= 1 && value <= 9007199254740991. && std::floor(value) == value,
                            "grouped GEMM efficiency requires positive exact integer geometry");
                    return static_cast<uint64_t>(value);
                };
                MoeGroupedGemmEfficiency entry;
                entry.profile_id = scope.at("profile_id").as_string();
                entry.device_profile_id = scope.at("device_profile_id").as_string();
                entry.execution_strategy = scope.at("execution_strategy").as_string();
                entry.phase = scope.at("phase").as_string();
                entry.dtype = scope.at("dtype").as_string();
                entry.token_rows = number("token_rows");
                if (scope.count("max_token_rows"))
                    entry.max_token_rows = number("max_token_rows");
                if (scope.count("sparse_dispatch_reread_fraction"))
                    entry.sparse_dispatch_reread_fraction = scope.at("sparse_dispatch_reread_fraction").as_number();
                entry.block_m = number("block_m");
                entry.hidden_size = number("hidden_size");
                entry.intermediate_size = number("intermediate_size");
                entry.expert_count = number("expert_count");
                entry.top_k = number("top_k");
                entry.parameters = std::make_shared<const KernelEfficiencyConfig>(
                    parse_kernel_efficiency(scope.at("parameters").as_object()));
                return entry;
            };
            const auto &scopes = m.at("grouped_gemm_efficiency");
            if (scopes.is_array()) {
                require(!scopes.as_array().empty() && scopes.as_array().size() <= 64,
                        "grouped GEMM efficiency needs a bounded nonempty range table");
                for (const auto &scope : scopes.as_array())
                    config.grouped_gemm_efficiency_ranges.push_back(parse_grouped(scope.as_object()));
            } else {
                config.grouped_gemm_efficiency = parse_grouped(scopes.as_object());
            }
        }
        if (m.count("fp8_experts")) {
            const auto &q = m.at("fp8_experts").as_object();
            require(q.size() == 4 && q.count("peak_tflops"), "FP8 expert format requires blocks and peak_tflops");
            const auto block = [&](const char *name) {
                const auto value = q.at(name).as_number();
                require(value >= 1 && value <= 4096 && std::floor(value) == value, "invalid FP8 block");
                return static_cast<uint64_t>(value);
            };
            config.fp8_experts = {block("weight_block_rows"), block("weight_block_columns"),
                                  block("activation_block_size"), q.at("peak_tflops").as_number()};
        }
        if(m.count("norm_topk_prob")) {
            require(m.at("norm_topk_prob").is_bool(),"norm_topk_prob requires boolean");
            config.norm_topk_prob=m.at("norm_topk_prob").as_bool();
        }
        for (const auto &v : m.at("expert_devices").as_array()) {
            require(v.is_string() && !v.as_string().empty(), "MoE expert device string required");
            config.expert_devices.push_back(v.as_string());
        }
        if (m.count("expert_tp_groups")) {
            const auto &groups = m.at("expert_tp_groups");
            require(groups.is_array() && groups.as_array().size() == config.expert_devices.size(),
                    "expert TP group list required");
            for (const auto &group : groups.as_array()) {
                require(group.is_array() && !group.as_array().empty() &&
                            group.as_array().size() <= 8,
                        "bounded expert TP group required");
                std::vector<std::string> members;
                for (const auto &rank : group.as_array()) {
                    require(rank.is_string() && !rank.as_string().empty(),
                            "TP rank identity required");
                    members.push_back(rank.as_string());
                }
                config.expert_tp_groups.push_back(std::move(members));
            }
        }
        if (m.count("dense_ffn_layers")) {
            const auto &layers = m.at("dense_ffn_layers");
            require(layers.is_array(), "dense_ffn_layers must be an array");
            for (const auto &item : layers.as_array()) {
                require(item.is_object() && item.as_object().size() == 2 &&
                            item.as_object().count("layer") && item.as_object().count("intermediate_size"),
                        "expected layer and intermediate_size");
                const auto &layer = item.as_object().at("layer");
                const auto &width = item.as_object().at("intermediate_size");
                require(layer.is_number() && layer.as_number() >= 0 && layer.as_number() <= 262144 &&
                            std::floor(layer.as_number()) == layer.as_number() &&
                            width.is_number() && width.as_number() > 0 && width.as_number() <= 262144 &&
                            std::floor(width.as_number()) == width.as_number(),
                        "invalid Dense FFN layer index or width");
                require(config.dense_ffn_layers.emplace(static_cast<uint64_t>(layer.as_number()),
                                                       static_cast<uint64_t>(width.as_number())).second,
                        "duplicate Dense FFN layer");
            }
        }
        if (m.count("shared_expert_intermediate_size"))
            config.shared_expert_intermediate_size =
                static_cast<uint64_t>(m.at("shared_expert_intermediate_size").as_number());
        config.top_k = static_cast<uint64_t>(m.at("top_k").as_number());
        config.tile_tokens = static_cast<uint64_t>(m.at("tile_tokens").as_number());
        config.buffer_slots = static_cast<uint64_t>(m.at("buffer_slots").as_number());
        config.buffer_capacity_bytes =
            static_cast<uint64_t>(m.at("buffer_capacity_bytes").as_number());
        config.seed = static_cast<uint64_t>(m.at("seed").as_number());
        if (m.count("decode_route_population_hex")) {
            const auto &hex = m.at("decode_route_population_hex").as_string();
            require(!hex.empty() && hex.size() % 2 == 0 && hex.size() <= 16777216,
                    "invalid decode route population encoding size");
            const auto nibble = [](char c) -> uint8_t {
                if (c >= '0' && c <= '9') return static_cast<uint8_t>(c - '0');
                if (c >= 'a' && c <= 'f') return static_cast<uint8_t>(c - 'a' + 10);
                throw std::runtime_error("DENSE_PROFILE_INVALID: invalid decode route population hex digit");
            };
            auto samples = std::make_shared<std::vector<uint8_t>>();
            samples->reserve(hex.size() / 2);
            for (size_t i = 0; i < hex.size(); i += 2) {
                const auto expert = static_cast<uint8_t>((nibble(hex[i]) << 4) | nibble(hex[i + 1]));
                require(expert < config.expert_devices.size(), "decode route population expert is out of range");
                samples->push_back(expert);
            }
            require(config.top_k && config.top_k <= config.expert_devices.size() &&
                        samples->size() % config.top_k == 0,
                    "decode route population needs complete top-k rows");
            for (size_t offset = 0; offset < samples->size(); offset += config.top_k) {
                std::bitset<256> selected;
                for (size_t choice = 0; choice < config.top_k; ++choice) {
                    const auto expert = (*samples)[offset + choice];
                    require(!selected.test(expert), "duplicate decode route population expert in top-k row");
                    selected.set(expert);
                }
            }
            config.decode_route_population = std::move(samples);
        }
        config.routing_rule = get_string(m, "routing_rule");
        config.execution_strategy = get_string(m, "execution_strategy", "per_expert_tiles_v1");
        if (m.count("fused_call_variants")) {
            const auto &variants = m.at("fused_call_variants");
            require(variants.is_object() && !variants.as_object().empty(), "nonempty fused call variants required");
            for (const auto &[id, item] : variants.as_object()) {
                require(!id.empty() && item.is_object(), "fused call variant object required");
                const auto &v = item.as_object();
                require((v.size() == 2 || (v.size() == 3 && v.count("kernel_variants"))) &&
                        v.count("block_size_m") && v.count("chunk_tokens"),
                        "fused call variant requires block_size_m, chunk_tokens and optional kernel_variants");
                for (const auto *key : {"block_size_m", "chunk_tokens"}) {
                    const auto &value = v.at(key);
                    require(value.is_number() && value.as_number() > 0 &&
                                value.as_number() <= 65536 && std::floor(value.as_number()) == value.as_number(),
                            "fused call variant requires bounded positive integers");
                }
                MoeFusedCallVariant variant{static_cast<uint64_t>(v.at("block_size_m").as_number()),
                                           static_cast<uint64_t>(v.at("chunk_tokens").as_number())};
                if (v.count("kernel_variants")) {
                    const auto &kernels = v.at("kernel_variants");
                    require(kernels.is_object() && !kernels.as_object().empty() && kernels.as_object().size() <= 8192,
                            "fused kernel variants require bounded nonempty object");
                    for (const auto &[key, value] : kernels.as_object()) {
                        const auto &o = value.as_object();
                        require(o.size() == 4 && o.count("dtype") && o.count("implementation_sha256") &&
                                o.count("compiled_kernel_sha256") && o.count("config"), "full fused kernel fields required");
                        MoeFusedKernelVariant kernel;
                        kernel.dtype = o.at("dtype").as_string();
                        kernel.implementation_sha256 = o.at("implementation_sha256").as_string();
                        kernel.compiled_kernel_sha256 = o.at("compiled_kernel_sha256").as_string();
                        for (const auto &[name, number] : o.at("config").as_object()) {
                            require(number.is_number() && std::isfinite(number.as_number()) && number.as_number() >= 0 &&
                                    number.as_number() <= 65536 && std::floor(number.as_number()) == number.as_number(),
                                    "fused tuning requires bounded nonnegative integers");
                            kernel.config.emplace(name, static_cast<uint64_t>(number.as_number()));
                        }
                        variant.kernel_variants.emplace(key, std::move(kernel));
                    }
                }
                config.fused_call_variants.emplace(id, std::move(variant));
            }
        }
        if (m.count("fused_block_size_by_max_rows")) {
            const auto &rows = m.at("fused_block_size_by_max_rows").as_array();
            require(!rows.empty() && rows.size() <= 64, "invalid fused launch table size");
            for (const auto &item : rows) {
                const auto &entry = item.as_object();
                require(entry.size() == 2 && entry.count("max_rows") && entry.count("block_size_m"),
                        "fused launch table requires max_rows and block_size_m");
                auto exact = [&](const char *key) {
                    const auto value = entry.at(key).as_number();
                    require(std::isfinite(value) && value >= 1 && value <= 65536 &&
                                std::floor(value) == value,
                            "invalid fused launch table coordinate");
                    return static_cast<uint64_t>(value);
                };
                require(config.fused_block_size_by_max_rows.emplace(exact("max_rows"),
                                                                   exact("block_size_m")).second,
                        "duplicate fused launch row class");
            }
        }
        if (m.count("fused_weight_reread_fraction"))
            config.fused_weight_reread_fraction = m.at("fused_weight_reread_fraction").as_number();
        if (m.count("fused_block_size_m")) {
            config.fused_block_size_m = static_cast<uint64_t>(m.at("fused_block_size_m").as_number());
            config.fused_chunk_tokens = static_cast<uint64_t>(m.at("fused_chunk_tokens").as_number());
        }
        if (m.count("expert_capacity_tokens")) {
            config.expert_capacity_tokens =
                static_cast<uint64_t>(m.at("expert_capacity_tokens").as_number());
            config.capacity_overflow_policy = get_string(m, "capacity_overflow_policy");
        }
    }
    if (o.count("mla")) {
        const auto &a = o.at("mla").as_object();
        require(a.size() == 5, "MLA requires Q/KV ranks and QK/V head dimensions");
        const auto dim = [&](const char *name, double min) {
            const auto value = a.at(name).as_number();
            require(value >= min && value <= 65536 && std::floor(value) == value, "invalid MLA dimension");
            return static_cast<uint64_t>(value);
        };
        p.mla = {dim("q_lora_rank", 0), dim("kv_lora_rank", 1), dim("qk_nope_head_dim", 1),
                 dim("qk_rope_head_dim", 1), dim("v_head_dim", 1)};
    }
    p.layers = integer("layers");
    p.hidden_size = integer("hidden_size");
    p.intermediate_size = integer("intermediate_size");
    p.attention_heads = integer("attention_heads");
    if (o.count("head_dim")) {
        p.head_dim = integer("head_dim");
        require(p.head_dim > 0, "explicit head_dim must be positive");
    }
    p.kv_heads = integer("kv_heads");
    p.vocab_size = integer("vocab_size");
    p.element_bytes = integer("element_bytes");
    p.launch_overhead_ps = integer("launch_overhead_ps");
    p.device_memory_bytes = integer("device_memory_bytes");
    p.kv_capacity_bytes_per_rank = integer("kv_capacity_bytes_per_rank");
    p.peak_tflops = get_number(o, "peak_tflops");
    p.memory_bandwidth_GBps = get_number(o, "memory_bandwidth_GBps");
    if (o.count("kernel_efficiency")) {
        require(o.at("kernel_efficiency").is_object(), "kernel_efficiency must be an object");
        p.kernel_efficiency = parse_kernel_efficiency(o.at("kernel_efficiency").as_object());
    }
    if (o.count("attention_des")) {
        require(o.at("attention_des").is_object(), "attention_des must be an object");
        const auto &a = o.at("attention_des").as_object();
        const std::set<std::string> fields = {"schema_version", "query_tile_tokens",
                                              "key_tile_tokens", "buffer_slots",
                                              "buffer_capacity_bytes"};
        require(a.size() == fields.size(), "attention_des requires all fields");
        for (const auto &[key, value] : a) {
            require(fields.count(key) != 0, "unknown attention_des field");
            if (key != "schema_version")
                require(value.is_number() && std::isfinite(value.as_number()) &&
                            value.as_number() > 0 && value.as_number() <= 9007199254740991. &&
                            std::floor(value.as_number()) == value.as_number(),
                        "attention_des integer required");
        }
        require(get_string(a, "schema_version") == "tilesim.attention_des.v1",
                "attention DES schema");
        p.attention_des = {true, static_cast<uint64_t>(a.at("query_tile_tokens").as_number()),
                           static_cast<uint64_t>(a.at("key_tile_tokens").as_number()),
                           static_cast<uint64_t>(a.at("buffer_slots").as_number()),
                           static_cast<uint64_t>(a.at("buffer_capacity_bytes").as_number())};
    }
    if (o.count("gemm_des")) {
        require(o.at("gemm_des").is_object(), "gemm_des must be an object");
        const auto &g = o.at("gemm_des").as_object();
        const std::set<std::string> fields = {"schema_version",      "tile_rows",
                                              "tile_columns",        "output_buffer_slots",
                                              "output_buffer_bytes", "memory_policy"};
        const std::set<std::string> optional = {"tile_k", "input_buffer_slots",
                                                "input_buffer_bytes", "communication_group_tiles",
                                                "operation_selectors", "cta_wave_slots"};
        for (const auto &key : fields)
            require(g.count(key) != 0, "gemm_des requires all fields");
        for (const auto &[key, value] : g) {
            require(fields.count(key) != 0 || optional.count(key) != 0, "unknown gemm_des field");
            if (key != "schema_version" && key != "memory_policy" &&
                key != "operation_selectors")
                require(value.is_number() && std::isfinite(value.as_number()) &&
                            value.as_number() > 0 && value.as_number() <= 9007199254740991. &&
                            std::floor(value.as_number()) == value.as_number(),
                        "gemm_des integer required");
        }
        require(get_string(g, "schema_version") == "tilesim.gemm_des.v1" &&
                    get_string(g, "memory_policy") == "reload_operands",
                "gemm_des schema or memory policy");
        p.gemm_des = {true, static_cast<uint64_t>(g.at("tile_rows").as_number()),
                      static_cast<uint64_t>(g.at("tile_columns").as_number()),
                      static_cast<uint64_t>(g.at("output_buffer_slots").as_number()),
                      static_cast<uint64_t>(g.at("output_buffer_bytes").as_number())};
        auto &config = p.gemm_des;
        if (g.count("cta_wave_slots"))
            config.cta_wave_slots = static_cast<uint64_t>(g.at("cta_wave_slots").as_number());
        if (g.count("tile_k"))
            config.tile_k = static_cast<uint64_t>(g.at("tile_k").as_number());
        if (g.count("input_buffer_slots"))
            config.input_buffer_slots =
                static_cast<uint64_t>(g.at("input_buffer_slots").as_number());
        if (g.count("input_buffer_bytes"))
            config.input_buffer_bytes =
                static_cast<uint64_t>(g.at("input_buffer_bytes").as_number());
        if (g.count("communication_group_tiles"))
            config.communication_group_tiles =
                static_cast<uint64_t>(g.at("communication_group_tiles").as_number());
        if (g.count("operation_selectors")) {
            require(g.at("operation_selectors").is_array() &&
                        !g.at("operation_selectors").as_array().empty(),
                    "gemm_des operation_selectors must be a nonempty array");
            for (const auto &selector : g.at("operation_selectors").as_array()) {
                require(selector.is_string(), "gemm_des operation selector must be a string");
                config.operation_selectors.push_back(selector.as_string());
            }
        }
    }
    validate_dense_execution_profile(p);
    if (!p.device_command_program_json.empty())
        (void)parse_device_command_program(p.device_command_program_json);
    if (!p.logical_host_work_json.empty())
        (void)parse_logical_host_work(p.logical_host_work_json);
    return p;
}
std::string dense_execution_profile_json(const DenseExecutionProfile &p) {
    std::ostringstream o;
    o << std::setprecision(17) << "{";
    const auto s = [&](const char *k, const std::string &v) {
        o << '"' << k << "\":\"" << escape_json_string(v) << "\",";
    };
    const auto n = [&](const char *k, auto v) { o << '"' << k << "\":" << v << ','; };
    s("schema_version", p.schema_version);
    s("model_id", p.model_id);
    s("model_revision", p.model_revision);
    s("device_profile_id", p.device_profile_id);
    n("layers", p.layers);
    n("hidden_size", p.hidden_size);
    n("intermediate_size", p.intermediate_size);
    n("attention_heads", p.attention_heads);
    if (p.head_dim) n("head_dim", p.head_dim);
    if (p.mla.enabled()) {
        const auto &a = p.mla;
        o << "\"mla\":{\"q_lora_rank\":" << a.q_lora_rank
          << ",\"kv_lora_rank\":" << a.kv_lora_rank
          << ",\"qk_nope_head_dim\":" << a.qk_nope_head_dim
          << ",\"qk_rope_head_dim\":" << a.qk_rope_head_dim
          << ",\"v_head_dim\":" << a.v_head_dim << "},";
    }
    n("kv_heads", p.kv_heads);
    n("vocab_size", p.vocab_size);
    n("element_bytes", p.element_bytes);
    // Retain the canonical representation of existing Ring profiles.
    if (p.tp_allreduce_algorithm == Collective::CollectiveAlgorithm::Tree)
        s("tp_allreduce_algorithm", "tree");
    n("peak_tflops", p.peak_tflops);
    n("memory_bandwidth_GBps", p.memory_bandwidth_GBps);
    n("launch_overhead_ps", p.launch_overhead_ps);
    n("device_memory_bytes", p.device_memory_bytes);
    o << "\"kv_capacity_bytes_per_rank\":" << p.kv_capacity_bytes_per_rank;
    if (p.attention_window_tokens)
        o << ",\"attention_window_tokens\":" << p.attention_window_tokens;
    if (!p.device_command_program_json.empty())
        o << ",\"device_command_program\":" << p.device_command_program_json;
    if (!p.runner_envelope_json.empty())
        o << ",\"runner_envelope\":" << p.runner_envelope_json;
    if (!p.logical_host_work_json.empty())
        o << ",\"logical_host_work\":" << p.logical_host_work_json;
    if (p.attention_qk_norm != "none")
        o << ",\"attention_qk_norm\":\"" << p.attention_qk_norm << "\"";
    if (!p.device_performance_profile_json.empty())
        o << ",\"device_performance_profile\":" << p.device_performance_profile_json
          << ",\"device_profile_environment\":" << p.device_profile_environment_json
          << ",\"device_profile_scope_policy\":\"" << p.device_profile_scope_policy << "\"";
    if (p.prefill_kernel_layout != "aggregate_v1")
        o << ",\"prefill_kernel_layout\":\"" << escape_json_string(p.prefill_kernel_layout)
          << "\"";
    if (p.model_execution_layout != "aggregate_v1")
        o << ",\"model_execution_layout\":\"" << escape_json_string(p.model_execution_layout) << "\"";
    if (p.decode_dispatch.enabled()) {
        const auto &decode = p.decode_dispatch;
        o << ",\"decode_dispatch\":{\"schema_version\":\"" << escape_json_string(decode.schema_version)
          << "\",\"backend\":\"" << escape_json_string(decode.backend)
          << "\",\"dtype\":\"" << escape_json_string(decode.dtype)
          << "\",\"source_id\":\"" << escape_json_string(decode.source_id)
          << "\",\"table_policy\":\"" << escape_json_string(decode.table_policy)
          << "\",\"compute_units\":" << decode.compute_units << ",\"page_tokens\":" << decode.page_tokens
          << ",\"buffer_capacity_bytes\":" << decode.buffer_capacity_bytes
          << ",\"window_left\":" << decode.window_left << ",\"window_right\":" << decode.window_right << '}';
    }
    if (!p.pd_prefill_device.empty())
        o << ",\"pd_prefill_device\":\"" << escape_json_string(p.pd_prefill_device)
          << "\",\"pd_decode_device\":\"" << escape_json_string(p.pd_decode_device) << "\"";
    if (!p.pd_decode_devices.empty()) {
        o << ",\"pd_decode_devices\":[";
        for (size_t i = 0; i < p.pd_decode_devices.size(); ++i) {
            if (i) o << ',';
            o << '"' << escape_json_string(p.pd_decode_devices[i]) << '"';
        }
        o << ']';
    }
    if (p.parallel_plan.enabled()) o << ",\"parallel_plan\":" << parallel_plan_json(p.parallel_plan);
    if (p.explicit_rank_execution)
        o << ",\"explicit_rank_execution\":true";
    if (!p.device_placements.empty())
        o << ",\"device_placements\":" << device_placements_json(p.device_placements);
    if (p.moe_des.enabled) {
        const auto &m = p.moe_des;
        o << ",\"moe_des\":{\"schema_version\":\"tilesim.moe_des.v1\",\"expert_devices\":[";
        for (size_t i = 0; i < m.expert_devices.size(); ++i) {
            if (i)
                o << ',';
            o << '\"' << escape_json_string(m.expert_devices[i]) << '\"';
        }
        o << ']';
        if (!m.expert_tp_groups.empty()) {
            o << ",\"expert_tp_groups\":[";
            for (size_t i = 0; i < m.expert_tp_groups.size(); ++i) {
                if (i)
                    o << ',';
                o << '[';
                for (size_t j = 0; j < m.expert_tp_groups[i].size(); ++j) {
                    if (j)
                        o << ',';
                    o << '\"' << escape_json_string(m.expert_tp_groups[i][j]) << '\"';
                }
                o << ']';
            }
            o << ']';
        }
        o << ",\"top_k\":" << m.top_k << ",\"tile_tokens\":" << m.tile_tokens
          << ",\"buffer_slots\":" << m.buffer_slots
          << ",\"buffer_capacity_bytes\":" << m.buffer_capacity_bytes << ",\"seed\":" << m.seed
          << ",\"routing_rule\":\"" << m.routing_rule << "\"";
        if (m.decode_route_population) {
            constexpr std::string_view digits = "0123456789abcdef";
            o << ",\"decode_route_population_hex\":\"";
            for (const auto id : *m.decode_route_population)
                o << digits[id >> 4] << digits[id & 15];
            o << '\"';
        }
        if (!m.dense_ffn_layers.empty()) {
            o << ",\"dense_ffn_layers\":[";
            bool first = true;
            for (const auto &[layer, width] : m.dense_ffn_layers) {
                if (!first) o << ',';
                first = false;
                o << "{\"layer\":" << layer << ",\"intermediate_size\":" << width << '}';
            }
            o << ']';
        }
        if (m.shared_expert_intermediate_size)
            o << ",\"shared_expert_intermediate_size\":" << m.shared_expert_intermediate_size;
        if (m.fp8_experts.enabled()) {
            const auto &q = m.fp8_experts;
            o << ",\"fp8_experts\":{\"weight_block_rows\":" << q.weight_block_rows
              << ",\"weight_block_columns\":" << q.weight_block_columns
              << ",\"activation_block_size\":" << q.activation_block_size
              << ",\"peak_tflops\":" << q.peak_tflops << '}';
        }
        if (!m.expert_dtype.empty())
            o << ",\"expert_dtype\":\"" << escape_json_string(m.expert_dtype) << '\"';
        const auto write_grouped = [&](const MoeGroupedGemmEfficiency &scope) {
            o << "{\"profile_id\":\"" << escape_json_string(scope.profile_id)
              << "\",\"device_profile_id\":\"" << escape_json_string(scope.device_profile_id)
              << "\",\"execution_strategy\":\"" << escape_json_string(scope.execution_strategy)
              << "\",\"phase\":\"" << escape_json_string(scope.phase)
              << "\",\"dtype\":\"" << escape_json_string(scope.dtype)
              << "\",\"token_rows\":" << scope.token_rows << ",\"block_m\":" << scope.block_m
              << ",\"hidden_size\":" << scope.hidden_size << ",\"intermediate_size\":" << scope.intermediate_size
              << ",\"expert_count\":" << scope.expert_count << ",\"top_k\":" << scope.top_k;
            if (scope.max_token_rows)
                o << ",\"max_token_rows\":" << scope.max_token_rows;
            if (scope.sparse_dispatch_reread_fraction)
                o << ",\"sparse_dispatch_reread_fraction\":" << *scope.sparse_dispatch_reread_fraction;
            o << ",\"parameters\":" << kernel_efficiency_json(*scope.parameters) << '}';
        };
        if (m.grouped_gemm_efficiency.parameters) {
            o << ",\"grouped_gemm_efficiency\":";
            write_grouped(m.grouped_gemm_efficiency);
        } else if (!m.grouped_gemm_efficiency_ranges.empty()) {
            o << ",\"grouped_gemm_efficiency\":[";
            bool first = true;
            for (const auto &scope : m.grouped_gemm_efficiency_ranges) {
                if (!first) o << ',';
                first = false;
                write_grouped(scope);
            }
            o << ']';
        }
        if (!m.fused_block_size_by_max_rows.empty()) {
            o << ",\"fused_block_size_by_max_rows\":[";
            bool first = true;
            for (const auto &[max_rows, bm] : m.fused_block_size_by_max_rows) {
                if (!first)
                    o << ',';
                first = false;
                o << "{\"max_rows\":" << max_rows << ",\"block_size_m\":" << bm << '}';
            }
            o << ']';
        }
        if (m.fused_weight_reread_fraction != 0.0)
            o << ",\"fused_weight_reread_fraction\":" << m.fused_weight_reread_fraction;
        if(m.norm_topk_prob)o << ",\"norm_topk_prob\":true";
        if (m.execution_strategy != "per_expert_tiles_v1")
            o << ",\"execution_strategy\":\"" << m.execution_strategy << "\"";
        if (m.execution_strategy == "vllm06_fused_tp1_v1") {
            if (m.fused_call_variants.empty())
                o << ",\"fused_block_size_m\":" << m.fused_block_size_m
                  << ",\"fused_chunk_tokens\":" << m.fused_chunk_tokens;
            else {
                o << ",\"fused_call_variants\":{";
                bool first = true;
                for (const auto &[id, variant] : m.fused_call_variants) {
                    if (!first) o << ',';
                    first = false;
                    o << '\"' << escape_json_string(id) << "\":{\"block_size_m\":" << variant.block_size_m
                      << ",\"chunk_tokens\":" << variant.chunk_tokens;
                    if (!variant.kernel_variants.empty()) {
                        o << ",\"kernel_variants\":{";
                        bool first_kernel = true;
                        for (const auto &[key, kernel] : variant.kernel_variants) {
                            if (!first_kernel) o << ',';
                            first_kernel = false;
                            o << '\"' << escape_json_string(key) << "\":{\"dtype\":\"" << kernel.dtype
                              << "\",\"implementation_sha256\":\"" << kernel.implementation_sha256
                              << "\",\"compiled_kernel_sha256\":\"" << kernel.compiled_kernel_sha256 << "\",\"config\":{";
                            bool first_config = true;
                            for (const auto &[name, value] : kernel.config) {
                                if (!first_config) o << ',';
                                first_config = false;
                                o << '\"' << escape_json_string(name) << "\":" << value;
                            }
                            o << "}}";
                        }
                        o << '}';
                    }
                    o << '}';
                }
                o << '}';
            }
        }
        if (m.expert_capacity_tokens)
            o << ",\"expert_capacity_tokens\":" << m.expert_capacity_tokens
              << ",\"capacity_overflow_policy\":\"" << m.capacity_overflow_policy << "\"";
        o << '}';
    }
    if (p.kernel_efficiency.enabled)
        o << ",\"kernel_efficiency\":" << kernel_efficiency_json(p.kernel_efficiency);
    if (!p.kernel_execution.operations.empty())
        o << ",\"kernel_execution\":" << kernel_execution_json(p.kernel_execution);
    if (p.attention_des.enabled) {
        const auto &a = p.attention_des;
        o << ",\"attention_des\":{\"schema_version\":\"tilesim.attention_des.v1\","
          << "\"query_tile_tokens\":" << a.query_tile_tokens
          << ",\"key_tile_tokens\":" << a.key_tile_tokens << ",\"buffer_slots\":" << a.buffer_slots
          << ",\"buffer_capacity_bytes\":" << a.buffer_capacity_bytes << '}';
    }
    if (p.gemm_des.enabled) {
        const auto &g = p.gemm_des;
        o << ",\"gemm_des\":{\"schema_version\":\"tilesim.gemm_des.v1\","
          << "\"memory_policy\":\"reload_operands\",\"tile_rows\":" << g.tile_rows
          << ",\"tile_columns\":" << g.tile_columns
          << ",\"output_buffer_slots\":" << g.output_buffer_slots
          << ",\"output_buffer_bytes\":" << g.output_buffer_bytes;
        if (g.tile_k)
            o << ",\"tile_k\":" << g.tile_k << ",\"input_buffer_slots\":" << g.input_buffer_slots
              << ",\"input_buffer_bytes\":" << g.input_buffer_bytes;
        if (g.cta_wave_slots)
            o << ",\"cta_wave_slots\":" << g.cta_wave_slots;
        if (g.communication_group_tiles != 1)
            o << ",\"communication_group_tiles\":" << g.communication_group_tiles;
        if (!g.operation_selectors.empty()) {
            o << ",\"operation_selectors\":[";
            for (size_t i = 0; i < g.operation_selectors.size(); ++i) {
                if (i) o << ',';
                o << '"' << escape_json_string(g.operation_selectors[i]) << '"';
            }
            o << ']';
        }
        o << '}';
    }
    if(!p.tilelang_kernels.empty()){
        o<<",\"tilelang_model_dtype\":\""<<escape_json_string(p.tilelang_model_dtype)<<"\",\"tilelang_kernels\":[";
        bool comma=false;for(const auto& s:p.tilelang_kernels){if(comma)o<<',';comma=true;
            o<<"{\"selection_id\":\""<<escape_json_string(s.id)<<"\",\"phase\":\""<<s.phase<<"\",\"operation\":\""<<s.operation<<"\",\"instances\":[";
            for(size_t i=0;i<s.instances.size();++i){if(i)o<<',';o<<'"'<<escape_json_string(s.instances[i])<<'"';}
            o<<"],\"program\":"<<s.program;if(!s.cost_profile.empty())o<<",\"cost_profile\":"<<s.cost_profile;
            if(!s.rank_programs.empty()) { o<<",\"rank_programs\":{";bool first=true;for(const auto &[rank,program]:s.rank_programs){if(!first)o<<',';first=false;o<<'"'<<escape_json_string(rank)<<"\":"<<program;}o<<'}'; }
            if(!s.rank_cost_profiles.empty()) { o<<",\"rank_cost_profiles\":{";bool first=true;for(const auto &[rank,point]:s.rank_cost_profiles){if(!first)o<<',';first=false;o<<'"'<<escape_json_string(rank)<<"\":"<<point;}o<<'}'; }
            if(s.output_admission_policy!="direct_v1")o<<",\"output_admission_policy\":\""<<escape_json_string(s.output_admission_policy)<<"\"";
            if(s.output_buffer_slots)o<<",\"output_buffer_slots\":"<<s.output_buffer_slots;
            if(s.output_policy!="operator_barrier") { o<<",\"output_policy\":\""<<escape_json_string(s.output_policy)<<"\""; }
            o<<'}';
        }
        o<<']';
    }
    o << '}';
    return o.str();
}
std::vector<FragmentResourceIntent>
build_dense_execution(const DenseExecutionProfile &p, const Runtime::ModelExecutionCall &call,
                      const std::map<std::string, S1RuntimeRequest> &requests,
                      std::map<std::string, uint64_t> &allocated, uint64_t page_bytes,
                      bool cache_only, const KernelEfficiencyConfig *execution_kernel,
                      const TraceKvEvents *trace_kv) {
    validate_dense_execution_profile(p);
    require(!call.request_ids.empty() && page_bytes > 0, "empty call or invalid page size");
    const auto &first = requests.at(call.request_ids.front());
    const uint64_t tp = first.participants.size();
    const auto &rank_group = !p.pd_decode_devices.empty() &&
                                     call.phase != Runtime::ModelCallPhase::Prefill
                                 ? p.pd_decode_devices
                                 : first.participants;
    require(tp > 0 && first.tp_degree == static_cast<int>(tp) && (p.mla.enabled() || p.kv_heads % tp == 0) &&
                p.attention_heads % tp == 0 && p.intermediate_size % tp == 0 &&
                p.vocab_size % tp == 0,
            "v1 requires evenly sharded TP including KV heads and vocabulary");
    const long double h = p.hidden_size, d = p.attention_head_dimension();
    const long double q = p.attention_heads * d, k = p.kv_heads * d, b = p.element_bytes;
    // Both explicit and inferred head dimensions describe the same local projections.
    // Activations on the residual stream stay replicated; Q/K/V widths are per rank.
    const long double local_q = q / tp, local_k = k / tp;
    const long double layer_weights = p.attention_weight_elements(tp) + 3 * h * p.intermediate_size;
    // Untied input/output embedding tables, both vocabulary-sharded.
    const auto weight_bytes = count((layer_weights * p.layers + 2 * h * p.vocab_size) * b / tp);
    require(p.parallel_plan.enabled() || p.moe_des.enabled || !p.device_placements.empty() ||
                weight_bytes <= p.device_memory_bytes - p.kv_capacity_bytes_per_rank,
            "weights plus reserved KV exceed per-rank device memory");
    std::vector<FragmentResourceIntent> stages;
    const auto add = [&](const std::string &name,
                         const std::string &owner) -> FragmentResourceIntent & {
        FragmentResourceIntent v;
        v.fragment.fragment_id = call.call_id + "::" + std::to_string(stages.size()) + "::" + name;
        v.fragment.request_id = owner;
        v.fragment.model_execution_call_id = call.call_id;
        v.fragment.batch_id = call.batch_id;
        v.fragment.iteration_id = call.iteration_id;
        v.fragment.partition_reference =
            p.model_revision +
            (p.mla.enabled() ? (p.moe_des.enabled ? "::moe_mla_swiglu_v1" : "::dense_mla_swiglu_v1")
                             : (p.moe_des.enabled ? "::moe_gqa_swiglu_v1" : "::dense_gqa_swiglu_v1"));
        v.fragment.local_partition_id = name;
        v.fragment.operation_kind = name;
        v.fragment.modeling_granularity = "operator";
        v.fragment.completion_condition = "all_resources_completed";
        v.fragment.data_begin_token = call.token_begin.at(owner);
        v.fragment.data_end_token = call.token_end.at(owner);
        if (!stages.empty() && stages.back().fragment.request_id == owner)
            v.fragment.dependency_fragment_ids = {stages.back().fragment.fragment_id};
        stages.push_back(std::move(v));
        return stages.back();
    };
    const auto kv_bytes_per_token = p.kv_group_token_bytes(tp, p.layers);
    long double tokens = 0, pairs = 0, context_tokens = 0, sampled = 0;
    long double prefill_rows = 0, prefill_pairs = 0, prefill_keys = 0;
    long double decode_rows = 0, decode_pairs = 0, decode_keys = 0;
    uint64_t prefill_blocks = 0, decode_blocks = 0;
    const auto &efficiency = execution_kernel ? *execution_kernel : p.kernel_efficiency;
    uint64_t attention_blocks = 0, first_n = 0, first_context = 0;
    bool uniform = true, fresh_prefill = true;
    for (const auto &id : call.request_ids) {
        const auto &r = requests.at(id);
        require(r.model_id == p.model_id && r.participants == first.participants &&
                    r.tp_degree == first.tp_degree,
                "one homogeneous model and TP group required");
        const auto begin = call.token_begin.at(id), end = call.token_end.at(id);
        require(end > begin, "empty token window");
        const bool prefill = call.is_prefill(id);
        const long double n = end - begin;
        const long double context =
            prefill ? end : static_cast<long double>(r.prompt_tokens) + begin;
        if (first_n == 0) {
            first_n = count(n);
            first_context = count(context);
        } else
            uniform = uniform && first_n == count(n) && first_context == count(context);
        fresh_prefill = fresh_prefill && begin == 0;
        const auto member_blocks = count(std::ceil(n / (efficiency.enabled ? efficiency.attention_tile_q : 64))) *
                                   (p.attention_heads / tp);
        attention_blocks += member_blocks;
        tokens += n;
        const auto absolute_end = count(context);
        const auto absolute_begin = prefill ? begin : absolute_end - (end - begin);
        const auto key_begin = attention_window_begin(absolute_begin, p.attention_window_tokens);
        const long double member_pairs = p.attention_window_tokens
            ? attention_window_pairs(absolute_begin, absolute_end, p.attention_window_tokens)
            : (prefill ? n * begin + n * (n + 1) / 2 : n * context);
        const auto member_keys = absolute_end - key_begin;
        pairs += member_pairs;
        context_tokens += member_keys;
        (prefill ? prefill_rows : decode_rows) += n;
        (prefill ? prefill_pairs : decode_pairs) += member_pairs;
        (prefill ? prefill_keys : decode_keys) += member_keys;
        (prefill ? prefill_blocks : decode_blocks) += member_blocks;
        if (!call.recompute && (!prefill || end == r.prompt_tokens))
            ++sampled;
        const uint64_t prefix_bytes = count(static_cast<long double>(r.prefix_reuse_tokens) * kv_bytes_per_token);
        const auto tail_bytes = prefix_bytes % page_bytes;
        if (prefill && begin == r.prefix_reuse_tokens && tail_bytes &&
            allocated[id] == prefix_bytes) {
            auto &copy = add("prefix_tail_copy", id);
            copy.fragment.data_request_id = id;
            auto &task = copy.device_task.emplace();
            task.task_id = copy.fragment.fragment_id + "::device";
            task.request_id = id;
            task.fragment_id = copy.fragment.fragment_id;
            task.model_execution_call_id = call.call_id;
            task.kind = S4::DeviceTaskKind::Memory;
            task.operation_kind = "prefix_tail_copy";
            task.kernel_family = "elementwise";
            task.memory_bytes = 2 * tail_bytes / tp;
            task.shape = {tail_bytes / tp};
            task.kernel_size = tail_bytes / tp;
            task.kernel_key = "prefix_tail_copy/v1/bytes" + std::to_string(tail_bytes / tp);
        }
        // Aggregate KV across TP ranks; fill an exclusive copied tail before new pages.
        const uint64_t needed = count(context * kv_bytes_per_token);
        uint64_t rounded =
            count(std::ceil(static_cast<long double>(needed) / page_bytes) * page_bytes);
        if (trace_kv) {
            const PartitionWindowKey key{id, prefill, begin, end};
            const auto found = trace_kv->required_resident_bytes.find(key);
            require(found != trace_kv->required_resident_bytes.end(),
                    "missing KV demand for execution window");
            require(found->second >= rounded && found->second >= allocated[id] &&
                        found->second % page_bytes == 0,
                    "KV demand below required context, nonmonotonic or unaligned");
            rounded = found->second;
        }
        if (p.attention_window_tokens) {
            auto &v = add("kv_active_window", id);
            Memory::KVCacheOperation op;
            op.operation_id = v.fragment.fragment_id + "::kv";
            op.request_id = id;
            op.fragment_id = v.fragment.fragment_id;
            op.model_execution_call_id = call.call_id;
            op.kind = Memory::KVOperationKind::Window;
            op.range_begin_bytes = count(static_cast<long double>(key_begin) * kv_bytes_per_token);
            op.range_end_bytes = needed;
            op.bytes = needed - op.range_begin_bytes;
            op.data_ready = false;
            op.destination_pool = "tp_group";
            op.content_key = id;
            v.kv_operation = op;
            allocated[id] = needed;
        } else if (rounded > allocated[id]) {
            auto &v = add("kv_grow", id);
            Memory::KVCacheOperation op;
            op.operation_id = v.fragment.fragment_id + "::kv";
            op.request_id = id;
            op.fragment_id = v.fragment.fragment_id;
            op.model_execution_call_id = call.call_id;
            op.kind =
                allocated[id] ? Memory::KVOperationKind::Grow : Memory::KVOperationKind::Allocate;
            op.bytes = rounded - allocated[id];
            op.data_ready = false;
            op.destination_pool = p.pd_prefill_device.empty()
                                      ? "tp_group"
                                      : (prefill ? p.pd_prefill_device : p.pd_decode_device);
            op.content_key = id;
            v.kv_operation = op;
            allocated[id] = rounded;
        }
    }
    if (cache_only)
        return stages;
    const auto owner = first.request_id;
    const bool explicit_boundaries = p.uses_explicit_kernel_boundaries();
    const bool native_boundaries = p.model_execution_layout == "vllm06_explicit_kernel_boundaries_v1";
    const bool separate_rotary_kv = p.uses_separate_rotary_paged_kv();
    const bool split_block_norms = p.uses_separate_block_norms();
    const bool paged_kv_scatter = separate_rotary_kv ||
        (call.phase == Runtime::ModelCallPhase::Decode &&
         p.prefill_kernel_layout == "vllm06_eager_bf16_paged_kv_v1");
    const bool split_prefill = explicit_boundaries ||
        (call.phase == Runtime::ModelCallPhase::Prefill && p.uses_legacy_split_prefill());
    const bool separate_input_norm = split_prefill || split_block_norms;
    const auto compute = [&](const std::string &name, long double flops, long double bytes,
                             uint64_t ffn_width = 0) {
        const long double f = ffn_width ? ffn_width : p.intermediate_size;
        auto &v = add(name, owner);
        S4::DeviceResourceTask t;
        t.task_id = v.fragment.fragment_id + "::device";
        t.request_id = owner;
        t.fragment_id = v.fragment.fragment_id;
        t.model_execution_call_id = call.call_id;
        t.kind = S4::DeviceTaskKind::ComputeAndMemory;
        t.operation_kind = name;
        t.flop_count = static_cast<double>(count(flops));
        t.memory_bytes = count(bytes);
        t.shape = {count(tokens), p.hidden_size};
        const auto sep = name.rfind("::");
        const auto op = sep == std::string::npos ? name : name.substr(sep + 2);
        const bool prefill = call.phase == Runtime::ModelCallPhase::Prefill;
        t.kernel_family = "matmul";
        t.matrix_m = count(tokens);
        t.matrix_n = p.hidden_size;
        t.matrix_k = p.hidden_size;
        long double scalar = 0;
        if (op == "norm_qkv") {
            t.matrix_n = count((q + 2 * k) / tp);
            scalar = separate_input_norm ? 0 : 5 * tokens * h;
        } else if (op == "attention_output")
            t.matrix_k = count(q / tp);
        else if (op == "norm_gate_up" || op == "shared_expert_gate_up") {
            t.matrix_n = count(2 * f / tp);
            scalar = separate_input_norm || op == "shared_expert_gate_up" ? 0 : 5 * tokens * h;
        } else if (op == "activation_down" || op == "shared_expert_activation_down") {
            t.matrix_k = count(f / tp);
            scalar = split_prefill
                         ? 0
                         : 8 * tokens * f / tp;
        } else if (op == "final_norm_lm_head") {
            t.matrix_m = count(sampled);
            t.matrix_n = p.vocab_size / tp;
            scalar = explicit_boundaries ? 0 : 5 * sampled * h;
        } else if (op == "moe_router") {
            t.matrix_n = p.moe_des.expert_devices.size();
            scalar = 5 * tokens *
                         ((p.moe_des.shared_expert_intermediate_size || split_block_norms ? 0 : h) +
                          p.moe_des.expert_devices.size()) +
                     (p.moe_des.norm_topk_prob ? 3 * tokens * p.moe_des.top_k : 0);
        } else if (op == "attention") {
            t.kernel_family = call.phase == Runtime::ModelCallPhase::Mixed ? "attention_mixed" :
                              (prefill ? "attention_prefill" : "attention_decode");
            t.attention_blocks = attention_blocks;
            scalar = 5 * pairs * p.attention_heads / tp;
            // The portable mixed launch shares block occupancy. Its Decode
            // QK/AV work uses the same scalar rate as an all-Decode launch.
            if (call.phase == Runtime::ModelCallPhase::Mixed)
                scalar += 4 * decode_pairs * q / tp;
        } else {
            t.kernel_family = "elementwise";
            scalar = flops;
        }
        if (op == "attention_q_rms_norm" || op == "attention_k_rms_norm") {
            const bool query = op == "attention_q_rms_norm";
            if (p.attention_qk_norm == "rmsnorm_per_head_v1") {
                t.matrix_m = count(tokens * (query ? p.attention_heads : p.kv_heads) / tp);
                t.matrix_n = p.attention_head_dimension();
            } else {
                // Full-width reduction uses the projected Q/K width, which need
                // not equal hidden_size when head_dim is explicit.
                t.matrix_m = count(tokens);
                t.matrix_n = count((query ? q : k) / tp);
            }
            t.matrix_k = 0; // Elementwise reduction, not a GEMM contraction.
            t.shape = {t.matrix_m, t.matrix_n};
            v.fragment.tensor_shape = t.shape;
            v.fragment.tensor_offset = {0, 0};
            v.fragment.tensor_extent = t.shape;
        }
        t.scalar_flops = static_cast<double>(count(scalar));
        t.kernel_size = t.matrix_m;
        if (op == "attention" && call.phase != Runtime::ModelCallPhase::Mixed) {
            t.kernel_size = prefill ? first_n : first_context - 1;
            if (!prefill && p.attention_window_tokens)
                t.kernel_size = std::min(t.kernel_size, p.attention_window_tokens - 1);
        }
        std::ostringstream key;
        key << op << '/' << (call.phase == Runtime::ModelCallPhase::Mixed ? "mixed" :
                             (prefill ? "prefill" : "decode")) << "/operator-v1"
            << "/h" << p.hidden_size << "/f" << count(f) << "/qh" << p.attention_heads
            << "/kvh" << p.kv_heads << "/v" << p.vocab_size << "/tp" << tp;
        if (p.head_dim) key << "/d" << p.head_dim;
        if (split_block_norms &&
            (op == "qkv_rms_norm" || op == "mlp_rms_norm" || op == "norm_qkv" ||
             op == "norm_gate_up" || op == "moe_router"))
            key << "/separate_block_norm";
        if (p.moe_des.norm_topk_prob)
            key << "/normalized-topk-v1";
        if (op == "moe_combine" && p.moe_des.shared_expert_intermediate_size)
            key << "/shared_ffn" << p.moe_des.shared_expert_intermediate_size;
        if (p.attention_qk_norm == "rmsnorm_per_head_v1")
            key << "/qknorm=" << p.attention_qk_norm;
        if (op == "attention") {
            if (p.attention_window_tokens)
                key << "/window" << p.attention_window_tokens;
            key << "/b" << call.request_ids.size();
            if (!uniform || (prefill && !fresh_prefill))
                key << "/mixed_or_cached";
            if (paged_kv_scatter)
                key << "/separate_kv_scatter";
        }
        if (p.moe_des.execution_strategy == "vllm06_fused_tp1_v1" && op.find("moe_") == 0) {
            const auto variant = resolve_moe_fused_variant(p.moe_des, call.call_id, count(tokens));
            key << "/vllm06-fused-tp1/bm" << variant.block_size_m
                << "/chunk" << variant.chunk_tokens;
        }
        t.kernel_key = key.str();
        t.stream_id = "homogeneous_tp_group";
        v.device_task = t;
    };
    const auto communicate = [&](const std::string &name, const std::string &kind,
                                 long double bytes) {
        if (tp == 1)
            return;
        auto &v = add(name, owner);
        Collective::CollectiveOperation op;
        op.collective_id = v.fragment.fragment_id + "::collective";
        op.request_id = owner;
        op.fragment_id = v.fragment.fragment_id;
        op.model_execution_call_id = call.call_id;
        op.collective_type = kind;
        if (kind == "allreduce")
            op.algorithm = p.tp_allreduce_algorithm;
        op.participants = rank_group;
        op.message_bytes = count(bytes);
        v.collective_operation = op;
    };
    const auto mla_projection = [&](const std::string &name, long double rows, uint64_t input,
                                    uint64_t output, uint64_t matrices, long double bytes) {
        compute(name, 2.L * rows * input * output * matrices, bytes);
        auto &task = *stages.back().device_task;
        task.kernel_family = "matmul";
        task.matrix_m = count(rows);
        task.matrix_n = output;
        task.matrix_k = input;
        task.matrix_batch_count = matrices;
        task.scalar_flops = 0;
        task.kernel_size = task.matrix_m;
        task.kernel_key += "/mla/m" + std::to_string(task.matrix_m) + "/n" + std::to_string(output) +
                           "/k" + std::to_string(input) + "/b" + std::to_string(matrices);
    };
    const auto mla_attention = [&](const std::string &prefix) {
        const auto &a = p.mla;
        const auto heads = p.attention_heads / tp;
        const auto qk = a.qk_nope_head_dim + a.qk_rope_head_dim;
        const auto latent = a.kv_lora_rank + a.qk_rope_head_dim;
        compute(prefix + "mla_input_norm", 5 * tokens * h, 2 * tokens * h * b);
        if (a.q_lora_rank)
            mla_projection(prefix + "mla_q_down", tokens, p.hidden_size, a.q_lora_rank, 1,
                           (h * a.q_lora_rank + tokens * (h + a.q_lora_rank)) * b);
        mla_projection(prefix + "mla_kv_down", tokens, p.hidden_size, latent, 1,
                       (h * latent + tokens * (h + latent)) * b);
        const auto normalized_width = a.kv_lora_rank + a.q_lora_rank;
        compute(prefix + "mla_latent_norm", 5 * tokens * normalized_width,
                2 * tokens * normalized_width * b);
        const auto query_input = a.q_lora_rank ? a.q_lora_rank : p.hidden_size;
        mla_projection(prefix + "mla_q_up", tokens, query_input, heads * qk, 1,
                       (static_cast<long double>(query_input) * heads * qk +
                        tokens * (query_input + heads * qk)) * b);
        const auto rotary_width = (heads + 1) * a.qk_rope_head_dim;
        compute(prefix + "mla_rotary", 4 * tokens * rotary_width, 2 * tokens * rotary_width * b);
        compute(prefix + "mla_kv_write", 0, tokens * (2 * latent * b + 8));
        stages.back().device_task->kind = S4::DeviceTaskKind::Memory;
        if (prefill_rows > 0) {
            const auto width = heads * (a.qk_nope_head_dim + a.v_head_dim);
            mla_projection(prefix + "mla_prefill_kv_expand", prefill_keys, a.kv_lora_rank, width, 1,
                           (static_cast<long double>(a.kv_lora_rank) * width +
                            prefill_keys * (latent + width)) * b);
            const auto softmax = 5 * prefill_pairs * heads;
            compute(prefix + "mla_prefill_attention",
                    2 * prefill_pairs * heads * (qk + a.v_head_dim) + softmax,
                    (prefill_keys * (width + a.qk_rope_head_dim) +
                     prefill_rows * heads * (qk + a.v_head_dim)) * b);
            auto &task = *stages.back().device_task;
            task.kernel_family = "attention_prefill";
            task.attention_blocks = prefill_blocks;
            task.scalar_flops = static_cast<double>(count(softmax));
        }
        if (decode_rows > 0) {
            const auto query_width = a.qk_nope_head_dim;
            mla_projection(prefix + "mla_decode_query_absorb", decode_rows, query_width, a.kv_lora_rank, heads,
                           (static_cast<long double>(heads) * query_width * a.kv_lora_rank +
                            decode_rows * heads * (query_width + a.kv_lora_rank)) * b);
            const auto softmax = 5 * decode_pairs * heads;
            compute(prefix + "mla_decode_attention",
                    2 * decode_pairs * heads * (latent + a.kv_lora_rank) + softmax,
                    (decode_keys * latent + decode_rows * heads * (latent + a.kv_lora_rank)) * b);
            auto &task = *stages.back().device_task;
            task.kernel_family = "attention_decode";
            task.attention_blocks = decode_blocks;
            task.scalar_flops = static_cast<double>(count(softmax));
            mla_projection(prefix + "mla_decode_value_expand", decode_rows, a.kv_lora_rank, a.v_head_dim, heads,
                           (static_cast<long double>(heads) * a.v_head_dim * a.kv_lora_rank +
                            decode_rows * heads * (a.v_head_dim + a.kv_lora_rank)) * b);
        }
        const auto output_width = heads * a.v_head_dim;
        mla_projection(prefix + "mla_output", tokens, output_width, p.hidden_size, 1,
                       (h * output_width + tokens * (output_width + h)) * b);
    };
    const auto block_norm = [&](const std::string &name, bool add_residual) {
        const long double elements = tokens * h;
        // RMSNorm with optional fused residual addition, one gamma vector per rank.
        compute(name, (add_residual ? 6 : 5) * elements,
                ((add_residual ? 4 : 2) * elements + h) * b);
    };
    compute("embedding", tokens * h, tokens * h * b / tp);
    communicate("embedding_reduce", "allreduce", tokens * h * b);
    for (uint64_t layer = 0; layer < p.layers; ++layer) {
        const auto prefix = "layer_" + std::to_string(layer) + "::";
        if (p.mla.enabled()) {
            mla_attention(prefix);
        } else {
            if (native_boundaries)
                block_norm(prefix + (layer > 0 ? "qkv_fused_add_rms_norm" : "qkv_rms_norm"), layer > 0);
            else if (split_block_norms)
                block_norm(prefix + "qkv_rms_norm", layer > 0);
            else if (split_prefill)
                compute(prefix + "qkv_rms_norm", 5 * tokens * h, 2 * tokens * h * b);
            compute(prefix + "norm_qkv", 2 * tokens * h * (q + 2 * k) / tp +
                                            (separate_input_norm ? 0 : 5 * tokens * h),
                    (h * (q + 2 * k) / tp + tokens * (h + local_q + 2 * local_k)) * b);
            if (p.attention_qk_norm != "none") {
                compute(prefix + "attention_q_rms_norm", 5 * tokens * q / tp, 2 * tokens * q * b / tp);
                compute(prefix + "attention_k_rms_norm", 5 * tokens * k / tp, 2 * tokens * k * b / tp);
            }
            if (split_prefill) {
                compute(prefix + "rotary_embedding", 4 * tokens * (local_q + local_k),
                        2 * tokens * (local_q + local_k) * b +
                            (native_boundaries ? tokens * p.attention_head_dimension() * b + 8 * tokens : 0));
                if (explicit_boundaries) {
                    compute(prefix + "kv_cache_write", 0, (4 * k * b / tp + 8) * tokens);
                    stages.back().device_task->kind = S4::DeviceTaskKind::Memory;
                } else {
                    compute(prefix + "kv_cache_write", 2 * tokens * k / tp, 2 * tokens * k / tp * b);
                }
            }
            if (separate_rotary_kv) {
                const auto rotary_elements = tokens * (q + k) / tp;
                compute(prefix + "rotary_embedding", 4 * rotary_elements, 2 * rotary_elements * b);
            }
            if (paged_kv_scatter && !explicit_boundaries) {
                // A paged write reads K/V, writes the same values and reads one slot index
                // per new KV token. Historical keys are read by the following Attention.
                compute(prefix + "kv_cache_write", 0, (4 * k * b / tp + 8) * tokens);
                stages.back().device_task->kind = S4::DeviceTaskKind::Memory;
            }
            // Causal attention: QK and AV, plus softmax. No materialized O(S^2) matrix.
            if (p.decode_dispatch.enabled() && call.phase == Runtime::ModelCallPhase::Decode) {
                auto detailed = build_flash_decode_dispatch(p, call, requests, prefix, stages.back().fragment.fragment_id);
                stages.insert(stages.end(), detailed.begin(), detailed.end());
            } else if (p.attention_des.enabled) {
                auto detailed =
                    build_attention_des(p, call, requests, prefix, stages.back().fragment.fragment_id);
                stages.insert(stages.end(), detailed.begin(), detailed.end());
            } else {
                compute(prefix + "attention", (4 * pairs * q + 5 * pairs * p.attention_heads) / tp,
                        (2 * context_tokens * k / tp + 2 * tokens * q / tp) * b);
            }
            compute(prefix + "attention_output", 2 * tokens * h * q / tp,
                    (h * q / tp + tokens * (local_q + h)) * b);
        }
        communicate(prefix + "attention_reduce", "allreduce", tokens * h * b);
        const auto &moe = p.moe_des;
        if (native_boundaries)
            block_norm(prefix + "mlp_fused_add_rms_norm", true);
        else if (split_block_norms)
            block_norm(prefix + "mlp_rms_norm", true);
        if (moe.enabled && !moe.dense_ffn_layers.count(layer)) {
            const auto shared_width = moe.shared_expert_intermediate_size;
            if (shared_width) {
                require(shared_width % tp == 0, "shared expert width must shard evenly");
                const long double f = shared_width;
                if (!split_block_norms)
                    compute(prefix + "mlp_rms_norm", 5 * tokens * h, 2 * tokens * h * b);
                compute(prefix + "shared_expert_gate_up", 4 * tokens * h * f / tp,
                        (2 * h * f / tp + tokens * (h + 2 * f / tp)) * b, shared_width);
                if (split_prefill)
                    compute(prefix + "shared_expert_act_and_mul", 8 * tokens * f / tp,
                            3 * tokens * f / tp * b, shared_width);
                compute(prefix + "shared_expert_activation_down", 2 * tokens * h * f / tp +
                                                    (split_prefill ? 0 : 8 * tokens * f / tp),
                        (h * f / tp + tokens * (2 * f / tp + h)) * b, shared_width);
                communicate(prefix + "shared_expert_reduce", "allreduce", tokens * h * b);
            }
            const long double experts = p.moe_des.expert_devices.size();
            const bool separate_mlp_norm = split_block_norms || shared_width;
            compute(prefix + "moe_router", 2 * tokens * h * experts +
                    5 * tokens * ((separate_mlp_norm ? 0 : h) + experts) +
                    (p.moe_des.norm_topk_prob ? 3 * tokens * p.moe_des.top_k : 0),
                    (h * experts + tokens * ((separate_mlp_norm ? h : 2 * h) + experts)) * b);
            const bool fused_moe = p.moe_des.execution_strategy == "vllm06_fused_tp1_v1";
            // Fused down applies routing weights; final moe_sum only reduces top-k rows.
            compute(prefix + "moe_combine", tokens * h *
                    ((fused_moe ? p.moe_des.top_k - 1.L : 2.L * p.moe_des.top_k) +
                     (shared_width ? 1 : 0)),
                    (p.moe_des.top_k + 1.L + (shared_width ? 1 : 0)) * tokens * h * b);
            if (fused_moe && p.moe_des.top_k == 1 && !shared_width)
                stages.back().device_task->kind = S4::DeviceTaskKind::Memory;
            continue;
        }
        const auto ffn_width = moe.enabled ? moe.dense_ffn_layers.at(layer) : p.intermediate_size;
        require(ffn_width % tp == 0, "Dense FFN width must shard evenly");
        const long double f = ffn_width;
        if (split_prefill && !native_boundaries)
            compute(prefix + "mlp_rms_norm", 5 * tokens * h, 2 * tokens * h * b);
        // With separate norm and activation kernels the GEMMs read only their
        // materialized inputs. The fused down projection consumes both gate and up.
        const long double gate_inputs = separate_input_norm ? h : 2 * h;
        const long double down_inputs = (split_prefill ? f : 2 * f) / tp;
        compute(prefix + "norm_gate_up", 4 * tokens * h * f / tp +
                                           (separate_input_norm ? 0 : 5 * tokens * h),
                (2 * h * f / tp + tokens * (gate_inputs + 2 * f / tp)) * b,
                ffn_width);
        if (split_prefill)
            compute(prefix + "act_and_mul", 8 * tokens * f / tp, 3 * tokens * f / tp * b, ffn_width);
        compute(prefix + "activation_down", 2 * tokens * h * f / tp +
                                             (split_prefill ? 0 : 8 * tokens * f / tp),
                (h * f / tp + tokens * (down_inputs + h)) * b, ffn_width);
        communicate(prefix + "mlp_reduce", "allreduce", tokens * h * b);
    }
    if (sampled > 0) {
        if (native_boundaries)
            block_norm("final_fused_add_rms_norm", true);
        else if (explicit_boundaries)
            compute("final_rms_norm", 5 * tokens * h, 2 * tokens * h * b);
        compute(
            "final_norm_lm_head", 2 * sampled * h * p.vocab_size / tp + (explicit_boundaries ? 0 : 5 * sampled * h),
            (h * p.vocab_size / tp + sampled * (h + static_cast<long double>(p.vocab_size) / tp)) *
                b);
        communicate("logits_gather", "allgather", sampled * p.vocab_size * b);
        compute("sampling", 5 * sampled * p.vocab_size, 2 * sampled * p.vocab_size * b);
    }
    if (p.gemm_des.enabled || !p.kernel_execution.operations.empty())
        stages = expand_dense_gemm_des(p, call, requests, stages);
    const bool distinct_rank_programs = std::any_of(p.tilelang_kernels.begin(), p.tilelang_kernels.end(),
        [](const auto &s) { return !s.rank_programs.empty(); });
    if (distinct_rank_programs)
        stages = expand_distinct_rank_programs(p, call, rank_group, stages);
    else {
        if(!p.tilelang_kernels.empty())stages=expand_tilelang_model_kernels(p,call,stages);
        if (p.explicit_rank_execution)
            stages = expand_rank_execution(p, call, rank_group, stages);
    }
    for (auto &s : stages)
        s.expected_fragment_count_for_call = stages.size();
    return stages;
}
} // namespace TileSim::Core
