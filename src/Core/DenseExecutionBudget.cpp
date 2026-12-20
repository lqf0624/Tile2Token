#include "Core/AttentionWindow.h"
#include "Core/DenseModelExecution.h"
#include "Core/TileLangModelExecution.h"
#include <algorithm>
#include <cmath>
#include <limits>
#include <map>
#include <set>
#include <stdexcept>

namespace TileSim::Core {
uint64_t dense_execution_event_budget(const S1RuntimeTrace &trace) {
    const auto &p = trace.dense_execution;
    validate_dense_execution_profile(p);
    if (trace.requests.empty())
        throw std::runtime_error("DENSE_EVENT_BUDGET_EMPTY");
    if (!trace.runtime_replay.enabled())
        for (const auto &request : trace.requests)
            if (!request.prompt_tokens || request.prompt_tokens > 1048576 || !request.decode_tokens ||
                request.decode_tokens > 1048576)
                throw std::runtime_error("DENSE_EVENT_BUDGET_WINDOW");
    const auto tp = trace.requests.front().participants.size();
    if (!tp || p.attention_heads % tp || (!p.mla.enabled() && p.kv_heads % tp) || p.hidden_size % tp ||
        p.intermediate_size % tp || p.vocab_size % tp)
        throw std::runtime_error("DENSE_EVENT_BUDGET_TP");
    const long double ranks = tp;
    const long double network = ranks * (ranks - 1);
    const long double legacy_prefill_stages = p.uses_legacy_split_prefill() ? 5 : 0;
    const long double norm_stages = (p.attention_qk_norm == "none" ? 0 : 2) +
                                    (p.uses_separate_block_norms() ? 2 : 0);
    const auto stages = [&](bool prefill) {
        if (p.uses_explicit_kernel_boundaries())
            return 12.L + norm_stages + (!prefill && p.decode_dispatch.enabled() ? 1 : 0);
        const auto layout_stages = prefill ? legacy_prefill_stages :
            (p.prefill_kernel_layout == "vllm06_eager_bf16_paged_kv_v1" ? 1 : 0);
        return 7.L + norm_stages + layout_stages + (p.uses_separate_rotary_paged_kv() ? 2 : 0) +
               (!prefill && p.decode_dispatch.enabled() ? 1 : 0);
    };
    const auto routed_layers = p.moe_des.enabled ? p.moe_des.routed_layers_before(p.layers) : 0;
    const auto base = [&](bool prefill) {
        const bool service = prefill ? trace.policy.runtime_prefill_service_ps != 0
                                     : trace.policy.runtime_decode_service_ps != 0;
        return 2 * (stages(prefill) * p.layers + 6) + 1 +
               (p.uses_explicit_kernel_boundaries() ? 2 : 0) + (service || !p.runner_envelope_json.empty() ||
                (!p.logical_host_work_json.empty() && !trace.runtime_replay.enabled()) ? 1 : 0) +
               (trace.policy.runtime_prefill_dispatch_ps || trace.policy.runtime_decode_dispatch_ps || !p.runner_envelope_json.empty() ? 1 : 0) +
               2 * (4.L * p.layers + 3) * network;
    };
    long double bound = static_cast<long double>(trace.requests.size()) *
                        (trace.policy.prefill_decode_separation ? 7 : 1);
    if (trace.policy.request_boundary_cost.enabled())
        for (const auto &request : trace.requests)
            bound += 2.L + request.decode_tokens;
    for (const auto &request : trace.requests)
        if (request.prefix_reuse_tokens || request.automatic_prefix_cache)
            bound += 2; // possible physical tail-copy task
    const auto blocks = [](uint64_t n, uint64_t tile) { return 1 + (n - 1) / tile; };
    // Count each member independently: batch sharing cannot increase this upper bound.
    const auto add_window = [&](uint64_t rows, uint64_t context, bool prefill, bool sampled) {
        if (!rows || !context || rows > context)
            throw std::runtime_error("DENSE_EVENT_BUDGET_WINDOW");
        long double extra = 0, rank_local_extra = 0;
        for (const auto &[selector, selection] : p.kernel_execution.operations) {
            if (selection.view != "expanded" ||
                selector.substr(0, selector.find('/')) != (prefill ? "prefill" : "decode"))
                continue;
            const auto op = selector.substr(selector.find('/') + 1);
            if (op == "final_norm_lm_head" && !sampled)
                continue;

            uint64_t m = rows, n = p.hidden_size;
            if (op == "norm_qkv")
                n = ((p.attention_heads + 2 * p.kv_heads) * p.attention_head_dimension()) / tp;
            else if (op == "norm_gate_up") n = 2 * p.intermediate_size / tp;
            else if (op == "final_norm_lm_head") { m = 1; n = p.vocab_size / tp; }
            const auto &s = selection.strategy;
            const long double pieces = static_cast<long double>(blocks(m, s.tile_m)) * blocks(n, s.tile_n);
            const auto repeats = op == "final_norm_lm_head" ? 1 : p.layers;
            extra += repeats * pieces;
            rank_local_extra += repeats * pieces;
        }
        if (p.moe_des.enabled) {
            if (p.moe_des.execution_strategy == "vllm06_fused_tp1_v1") {
                // The admitted local, dropless, single-chunk path adds four
                // grouped device stages per layer. Charge three event pairs
                // per stage for submission/completion and control/feedback;
                // router/combine are already in base(). Count each member,
                // so shared batches only make this bound more conservative.
                // No per-expert fallback is admitted by this strategy.
                extra += 12.L * routed_layers;
            } else if (p.moe_des.execution_strategy == "rank_grouped_v1") {
                const std::set<std::string> ranks(p.moe_des.expert_devices.begin(), p.moe_des.expert_devices.end());
                extra += 6.L * routed_layers *
                    std::min(static_cast<long double>(ranks.size()), static_cast<long double>(rows) * p.moe_des.top_k);
            } else {
                size_t expert_ranks = 1;
                for (const auto &group : p.moe_des.expert_tp_groups)
                    expert_ranks = std::max(expert_ranks, group.size());
                const long double n = expert_ranks;
                const long double assignments = static_cast<long double>(rows) * p.moe_des.top_k;
                const auto rows_per_tile = p.moe_des.expert_capacity_tokens ? 1 : p.moe_des.tile_tokens;
                // Empty experts produce no tiles. The rounding overhead cannot
                // exceed the number of active experts or total assignments.
                const long double tiles = std::min(assignments, assignments / rows_per_tile +
                    std::min(assignments, static_cast<long double>(p.moe_des.expert_devices.size())));
                extra += (5 * n + 5 + 2 * n * (n - 1)) * routed_layers * tiles;
            }
        }
        if (p.mla.enabled()) {
            const auto extra_attention_stages = p.mla.q_lora_rank ? 10 : 9;
            extra += p.layers * extra_attention_stages;
            rank_local_extra += p.layers * extra_attention_stages;
        }
        if (p.moe_des.shared_expert_intermediate_size) {
            const auto shared_stages = prefill && legacy_prefill_stages > 0 ? 4 : 3;
            extra += routed_layers * (shared_stages + (tp > 1 ? 1 + 2 * network : 0));
            rank_local_extra += routed_layers * shared_stages;
        }
        if (p.attention_des.enabled) {
            const auto &a = p.attention_des;
            const long double queries = blocks(rows, a.query_tile_tokens);
            // Earliest query has the largest KV union for this call.
            const auto context_begin = attention_window_begin(context - rows, p.attention_window_tokens);
            const long double keys = blocks(context - context_begin, a.key_tile_tokens);
            extra += p.layers * queries * (2 + 4 * keys);
            rank_local_extra += p.layers * queries * (2 + 4 * keys);
        }
        if (p.gemm_des.enabled) {
            const auto &g = p.gemm_des;
            const auto gemm = [&](const char *operation, uint64_t m, uint64_t n, uint64_t k,
                                  uint64_t repeats, bool reduce) {
                const std::string selector = std::string(prefill ? "prefill/" : "decode/") +
                                             operation;
                if (!g.operation_selectors.empty() &&
                    std::find(g.operation_selectors.begin(), g.operation_selectors.end(),
                              selector) == g.operation_selectors.end())
                    return;
                const long double pieces =
                    static_cast<long double>(blocks(m, g.tile_rows)) * blocks(n, g.tile_columns);
                const long double stages = g.tile_k ? 2.L * blocks(k, g.tile_k) + 1 : 1;
                extra += repeats * (pieces * stages + 1);
                rank_local_extra += repeats * (pieces * stages + 1);
                // Unaggregated collectives are an upper bound for grouped messages too.
                if (reduce && tp > 1)
                    extra += repeats * pieces * (1 + 2 * network);
            };
            const auto h = p.hidden_size;
            gemm("norm_qkv", rows, (p.attention_heads + 2 * p.kv_heads) * p.attention_head_dimension() / tp,
                 h, p.layers, false);
            gemm("attention_output", rows, h, p.attention_heads * p.attention_head_dimension() / tp, p.layers, true);
            gemm("norm_gate_up", rows, 2 * p.intermediate_size / tp, h, p.layers, false);
            gemm("activation_down", rows, h, p.intermediate_size / tp, p.layers, true);
            // Intermediate prefill and recompute calls do not sample a token.
            // Charge the refined head only where DenseModelExecution emits it.
            if (sampled)
                gemm("final_norm_lm_head", 1, p.vocab_size / tp, h, 1, false);
        }
        for(const auto& selection:p.tilelang_kernels){
            if(selection.phase!=(prefill?"prefill":"decode"))continue;
            if(selection.operation=="final_norm_lm_head" && !sampled)continue;
            const auto program=parse_tilelang_kernel_program(selection.program);
            size_t maximum_ops=program.ops.size();
            for(const auto &[rank,encoded]:selection.rank_programs) {
                (void)rank;maximum_ops=std::max(maximum_ops,parse_tilelang_kernel_program(encoded).ops.size());
            }
            const auto repeats=selection.instances.empty()?(selection.operation=="final_norm_lm_head"?1:p.layers):selection.instances.size();
            extra+=2.L*maximum_ops*repeats;
            rank_local_extra+=2.L*maximum_ops*repeats;
            if(selection.output_policy=="tile_ready_allreduce" && tp>1)
                extra+=repeats*tilelang_output_slice_count(selection)*(1+2*network);
        }
        bound += (p.tilelang_kernels.empty() && !p.decode_dispatch.enabled() ? 1 : 2) * base(prefill) + 2 * extra;
        if (p.explicit_rank_execution)
            bound += 2 * (ranks - 1) * (stages(prefill) * p.layers + 6 + rank_local_extra);
        if (bound > kDenseExecutionEventLimit)
            throw DenseEventEstimateExceeded("DENSE_EVENT_BUDGET_EXCEEDED: conservative DES event bound "
                                     "exceeds 10000000; reduce TP, layers, tokens or requests");
    };
    if (trace.runtime_replay.enabled()) {
        std::map<std::string, uint64_t> prompts;
        for (const auto &r : trace.requests)
            prompts.emplace(r.request_id, r.prompt_tokens);
        for (const auto &call : trace.runtime_replay.calls)
            for (const auto &id : call.request_ids) {
                const auto begin = call.token_begin.at(id), end = call.token_end.at(id);
                if (end <= begin || end > 2097152 || prompts.at(id) > 1048576)
                    throw std::runtime_error("DENSE_EVENT_BUDGET_WINDOW");
                add_window(end - begin, call.prefill ? end : prompts.at(id) + begin,
                           call.prefill, !call.prefill || end == prompts.at(id));
            }
    } else {
        const bool mixed = trace.engine_semantic_version == "vllm.v1.mixed_batch.v1" ||
                           trace.engine_semantic_version == "vllm.v1.running_first_fcfs.v1" ||
                           trace.engine_semantic_version == "vllm.v1.tilesim_parallel.v1";
        const auto chunk_limit =
            attention_prefill_chunk_limit(trace.policy.chunked_prefill_tokens, p.attention_window_tokens);
        uint64_t guaranteed_prefill_rows = 1;
        if (mixed && trace.policy.max_batch_tokens) {
            uint64_t largest_member = 1;
            for (const auto &request : trace.requests)
                largest_member = std::max(largest_member,
                    chunk_limit ? std::min(chunk_limit, request.prompt_tokens) : request.prompt_tokens);
            const auto batch_limit = std::min<uint64_t>(trace.requests.size(),
                std::min(trace.policy.max_batch_size, trace.policy.max_active_requests));
            const auto competitors = batch_limit ? batch_limit - 1 : 0;
            const auto token_limit = trace.policy.max_batch_tokens;
            if (competitors <= (token_limit - 1) / largest_member)
                guaranteed_prefill_rows = token_limit - competitors * largest_member;
        }
        for (const auto &r : trace.requests) {
            // A partial prefill may see any admissible peers in the same iteration.
            // Charge their maximum rows before using the guaranteed remainder.
            const auto prefill_limit = chunk_limit ? chunk_limit : r.prompt_tokens;
            const auto chunk = mixed ? std::min(prefill_limit, guaranteed_prefill_rows) :
                trace.policy.max_batch_tokens ? std::min(prefill_limit, trace.policy.max_batch_tokens) : prefill_limit;
            for (uint64_t begin = 0; begin < r.prompt_tokens;) {
                const auto rows = std::min(chunk, r.prompt_tokens - begin);
                begin += rows;
                add_window(rows, begin, true, begin == r.prompt_tokens);
            }
            for (uint64_t generated = 1; generated < r.decode_tokens; ++generated)
                add_window(1, r.prompt_tokens + generated, false, true);
        }
    }
    if (trace.policy.pressure_policy != "disabled") {
        uint64_t output_bound = 0;
        for (const auto &r : trace.requests) {
            if (r.decode_tokens > 10000000 - output_bound)
                throw std::runtime_error("DENSE_PRESSURE_EVENT_BUDGET_EXCEEDED");
            output_bound += r.decode_tokens;
        }
        // Match the runtime's full-lifetime, page-rounded token reservations.
        const auto multiply = [](uint64_t a, uint64_t b) {
            if (b && a > std::numeric_limits<uint64_t>::max() / b)
                throw std::runtime_error("DENSE_PRESSURE_EVENT_BUDGET_OVERFLOW");
            return a * b;
        };
        const auto ceil_divide = [](uint64_t a, uint64_t b) { return a / b + (a % b != 0); };
        const uint64_t bytes_per_token = p.kv_group_token_bytes(tp, p.layers);
        const uint64_t page_bytes = multiply(16384, tp);
        const auto capacity =
            std::min(trace.policy.kv_capacity_tokens,
                     multiply(p.kv_capacity_bytes_per_rank, tp) / bytes_per_token);
        const auto limit =
            trace.policy.kv_admission_watermark >= 1.0
                ? capacity
                : static_cast<uint64_t>(std::floor(static_cast<long double>(capacity) *
                                                   trace.policy.kv_admission_watermark));
        uint64_t total_reserved = 0;
        bool all_fit = true;
        for (const auto &r : trace.requests) {
            const auto bytes = multiply(r.prompt_tokens + r.decode_tokens - 1, bytes_per_token);
            const auto rounded = multiply(ceil_divide(bytes, page_bytes), page_bytes);
            const auto reservation = ceil_divide(rounded, bytes_per_token);
            if (reservation > limit - total_reserved) {
                all_fit = false;
                break;
            }
            total_reserved += reservation;
        }
        if (!all_fit) {
            std::map<int, std::vector<const S1RuntimeRequest *>, std::greater<int>> levels;
            for (const auto &r : trace.requests)
                levels[r.priority_class].push_back(&r);
            uint64_t higher_admissions = 0;
            for (const auto &[priority, requests] : levels) {
                (void)priority;
                const auto evictions = std::min(output_bound, higher_admissions);
                uint64_t level_admissions = 0;
                for (const auto *r : requests) {
                    // Each eviction makes a strictly higher-priority queued request
                    // admissible. Its later re-admission is charged recursively to
                    // still-higher priorities; equal priorities never evict each other.
                    const auto request_evictions = r->decode_tokens > 1 ? evictions : 0;
                    level_admissions =
                        std::min(output_bound, level_admissions + 1 + request_evictions);
                    const auto context = r->prompt_tokens + r->decode_tokens - 1;
                    for (uint64_t n = 0; n < request_evictions; ++n) {
                        if (trace.policy.pressure_policy == "tilesim.priority_swap.v1") {
                            // Each direction emits stage_submit, network_ready,
                            // network_complete, stage_complete and swap_complete.
                            // Runtime offload/restore decisions occur inside these events.
                            bound += 2 * 5;
                        } else {
                            bound += 4;
                            add_window(context, context, true, false);
                        }
                    }
                }
                higher_admissions = std::min(output_bound, higher_admissions + level_admissions);
            }
        }
    }
    for (const auto &item : trace.runtime_interruptions) {
        bound += 4;
        if (item.rank_failover) {
            bound += 2 + item.rank_failover->max_attempts;
            for (const auto &peer : trace.requests) {
                if (peer.request_id == item.request_id) continue;
                bound += 4;
                const auto context = peer.prompt_tokens + item.after_output_tokens - 1;
                add_window(context, context, true, false);
            }
        }
        if (item.cache_policy == "recompute") {
            const auto found = std::find_if(
                trace.requests.begin(), trace.requests.end(),
                [&](const auto &request) { return request.request_id == item.request_id; });
            if (found == trace.requests.end())
                throw std::runtime_error("RUNTIME_INTERRUPTION_REQUEST_UNKNOWN");
            const auto context = found->prompt_tokens + item.after_output_tokens - 1;
            add_window(context, context, true, false);
        }
    }
    if (p.parallel_plan.enabled())
        bound *= 2 + p.parallel_plan.replicas.front().stages.size() * tp;
    if (bound > kDenseExecutionEventLimit)
        throw DenseEventEstimateExceeded("DENSE_EVENT_BUDGET_EXCEEDED");
    return static_cast<uint64_t>(bound);
}
} // namespace TileSim::Core
