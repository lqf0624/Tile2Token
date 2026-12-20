#include "Core/DenseModelExecution.h"
#include "Core/Sha256.h"
#include <sstream>
#include <algorithm>
#include <cmath>
#include <limits>
#include <stdexcept>
#include <set>

namespace TileSim::Core {
namespace {
uint64_t exact(long double value) {
    if (!std::isfinite(value) || value < 0 || value > 9007199254740991.L ||
        std::floor(value) != value)
        throw std::runtime_error("MOE_DEMAND_OVERFLOW");
    return static_cast<uint64_t>(value);
}
} // namespace
uint64_t observed_moe_expert(const DenseExecutionProfile& p,const Runtime::ModelExecutionCall& call,
                             const S1RuntimeRequest& request,uint64_t layer,uint64_t token,uint64_t choice) {
    if(call.moe_routing_mode!=Runtime::MoeRoutingMode::OfflineObserved||layer>=p.layers||p.moe_des.dense_ffn_layers.count(layer)||choice>=p.moe_des.top_k)
        throw std::runtime_error("MOE_OBSERVED_ROUTE_CONTEXT_INVALID");
    uint64_t position=call.is_decode(request.request_id)?request.prompt_tokens+token-1:token;
    uint64_t span=request.prompt_tokens+request.decode_tokens-1;
    const auto window=call.observed_route_token_windows.find(request.request_id);
    if(window!=call.observed_route_token_windows.end()) {
        const auto begin=window->second.first,end=window->second.second;
        if(end<=begin||begin!=call.token_begin.at(request.request_id)||end!=call.token_end.at(request.request_id)||token<begin||token>=end||call.observed_routing_tables.count(request.request_id))
            throw std::runtime_error("MOE_CALL_ROUTE_WINDOW_MISMATCH");
        position=token-begin;span=end-begin;
    }
    const auto& table=call.observed_assignments_for(request.request_id);
    if(position>=span||table.size()!=exact(static_cast<long double>(p.moe_des.routed_layers_before(p.layers))*span*p.moe_des.top_k))
        throw std::runtime_error("MOE_OBSERVED_TOKEN_INVALID");
    const auto expert=table.at((p.moe_des.routed_layers_before(layer)*span+position)*p.moe_des.top_k+choice);
    if(expert>=p.moe_des.expert_devices.size())throw std::runtime_error("MOE_OBSERVED_EXPERT_INVALID");
    return expert;
}
std::vector<FragmentResourceIntent>
build_moe_expert_des(const DenseExecutionProfile &p, const Runtime::ModelExecutionCall &call,
                     const std::map<std::string, S1RuntimeRequest> &requests,
                     const Execution::ExecutionFragment &router) {
    if (!p.moe_des.enabled || call.request_ids.empty() ||
        (call.moe_routing_mode != Runtime::MoeRoutingMode::OnlineDeferred &&
         call.moe_routing_mode != Runtime::MoeRoutingMode::OfflineObserved))
        throw std::runtime_error("MOE_ROUTING_CONTEXT_INVALID");
    const auto &m = p.moe_des;
    const auto &fp8 = m.fp8_experts;
    const auto select_grouped_efficiency = [&](S4::DeviceResourceTask &task,
                                               const MoeFusedKernelVariant *kernel = nullptr) {
        if (task.kernel_family != "moe_grouped_matmul")
            return;
        if (task.kernel_variant_dtype.empty())
            task.kernel_variant_dtype = m.expert_dtype;
        const auto placement = p.device_placements.find(task.placement_id);
        const auto &device_profile = placement == p.device_placements.end()
                                         ? p.device_profile_id : placement->second.profile_id;
        const auto apply = [&](const MoeGroupedGemmEfficiency &efficiency) {
            if (!efficiency.parameters || task.kernel_variant_dtype != efficiency.dtype ||
                efficiency.phase != Runtime::to_string(call.phase) || device_profile != efficiency.device_profile_id ||
                task.kernel_size < efficiency.token_rows || task.kernel_size > efficiency.last_row() ||
                task.matrix_m != efficiency.block_m || p.hidden_size != efficiency.hidden_size ||
                p.intermediate_size != efficiency.intermediate_size ||
                m.expert_devices.size() != efficiency.expert_count || m.top_k != efficiency.top_k)
                return false;
            if ((efficiency.max_token_rows || !m.grouped_gemm_efficiency_ranges.empty()) && kernel &&
                (kernel->config.at("BLOCK_SIZE_N") != efficiency.parameters->tile_n ||
                 kernel->config.at("BLOCK_SIZE_K") != efficiency.parameters->tile_k))
                return false;
            if (efficiency.sparse_dispatch_reread_fraction) {
                const auto routes = task.kernel_size * m.top_k;
                if (task.matrix_batch_count > routes)
                    throw std::runtime_error("MOE_SPARSE_DISPATCH_ISSUED_TILES_INVALID");
                const auto extra_tiles = routes - task.matrix_batch_count;
                const long double weight_bytes = static_cast<long double>(task.matrix_n) * task.matrix_k * p.element_bytes;
                task.memory_bytes = exact(task.memory_bytes + std::floor(
                    *efficiency.sparse_dispatch_reread_fraction * static_cast<double>(extra_tiles) * weight_bytes));
                task.flop_count = static_cast<double>(exact(task.flop_count +
                    2.L * extra_tiles * task.matrix_m * task.matrix_n * task.matrix_k));
                task.matrix_batch_count = routes;
                task.kernel_key += "/sparse-direct-v1";
            }
            task.grouped_efficiency_override = efficiency.parameters;
            task.grouped_efficiency_profile_id = efficiency.profile_id;
            return true;
        };
        if (m.grouped_gemm_efficiency_ranges.empty()) {
            apply(m.grouped_gemm_efficiency);
            return;
        }
        for (const auto &scope : m.grouped_gemm_efficiency_ranges)
            if (apply(scope)) return;
    };
    const auto quantized_row_bytes = [&](uint64_t width) {
        return width + 4 * ((width + fp8.activation_block_size - 1) / fp8.activation_block_size);
    };
    const auto fp8_matrix = [&](S4::DeviceResourceTask &task, uint64_t rows, uint64_t k) {
        task.kernel_variant_dtype = "fp8";
        task.matrix_peak_tflops = fp8.peak_tflops;
        const long double quant_work = 3.L * rows * k;
        task.scalar_flops += static_cast<double>(exact(quant_work));
        task.flop_count += static_cast<double>(exact(quant_work));
        // Unfused dynamic input quantization, packed tensor and block-scale
        // traffic, FP8 weights, BF16 output. Network payload keeps its declared dtype.
        task.memory_bytes = exact(static_cast<long double>(task.memory_bytes) +
            2.L * rows * quantized_row_bytes(k));
        task.kernel_key += "/fp8-block-v1/w" + std::to_string(fp8.weight_block_rows) + "x" +
            std::to_string(fp8.weight_block_columns) + "/a" + std::to_string(fp8.activation_block_size);
    };
    std::set<std::set<std::string>> expert_groups;
    for (size_t expert = 0; expert < m.expert_devices.size(); ++expert) {
        const auto group = m.expert_tp_groups.empty()
            ? std::vector<std::string>{m.expert_devices[expert]} : m.expert_tp_groups.at(expert);
        expert_groups.emplace(group.begin(), group.end());
    }
    const uint64_t ep_degree = expert_groups.size();
    const bool observed = call.moe_routing_mode == Runtime::MoeRoutingMode::OfflineObserved;
    if (observed != (m.routing_rule == "observed_tokens_v1"))
        throw std::runtime_error("MOE_ROUTING_RULE_MODE_MISMATCH");
    uint64_t layer = 0;
    if (observed || m.routing_rule == "hashed_uniform_v1" ||
        (!m.fused_call_variants.empty() && !resolve_moe_fused_variant(m, call.call_id).kernel_variants.empty())) {
        bool found = false;
        for (; layer < p.layers; ++layer)
            if (router.operation_kind == "layer_" + std::to_string(layer) + "::moe_router") {
                found = true;
                break;
            }
        if (!found)
            throw std::runtime_error("MOE_OBSERVED_LAYER_INVALID");
    }
    const bool sample_decode = !observed && call.phase == Runtime::ModelCallPhase::Decode &&
                               m.decode_route_population;
    const auto sample_width = sample_decode ? m.routed_layers_before(p.layers) * m.top_k : 0;
    std::map<std::string, uint64_t> routing_seeds;
    if (m.routing_rule == "hashed_uniform_v1")
        for (const auto &owner : call.request_ids) {
            uint64_t hash = 14695981039346656037ULL;
            for (const unsigned char byte : owner)
                hash = (hash ^ byte) * 1099511628211ULL;
            routing_seeds.emplace(owner, sample_decode ? hash :
                                     hash ^ m.seed ^ ((layer + 1) * 0x9e3779b97f4a7c15ULL));
        }
    const auto select_expert = [&](const std::string &owner, uint64_t token, uint64_t choice) {
        uint64_t expert = 0;
        if (observed) {
            expert = observed_moe_expert(p,call,requests.at(owner),layer,token,choice);
        } else if (sample_decode) {
            auto mixed = routing_seeds.at(owner) ^ (m.seed + token * 0x9e3779b97f4a7c15ULL);
            mixed = (mixed ^ (mixed >> 30)) * 0xbf58476d1ce4e5b9ULL;
            mixed = (mixed ^ (mixed >> 27)) * 0x94d049bb133111ebULL;
            const auto sample_count = m.decode_route_population->size() / sample_width;
            const auto sample = (mixed ^ (mixed >> 31)) % sample_count;
            expert = m.decode_route_population->at(sample * sample_width +
                m.routed_layers_before(layer) * m.top_k + choice);
        } else if (m.routing_rule == "hashed_uniform_v1") {
            const uint64_t position = call.is_prefill(owner) ? token : requests.at(owner).prompt_tokens + token - 1;
            uint64_t mixed = routing_seeds.at(owner) + position * 0x9e3779b97f4a7c15ULL;
            mixed = (mixed ^ (mixed >> 30)) * 0xbf58476d1ce4e5b9ULL;
            mixed = (mixed ^ (mixed >> 27)) * 0x94d049bb133111ebULL;
            expert = ((mixed ^ (mixed >> 31)) % m.expert_devices.size() + choice) % m.expert_devices.size();
        } else {
            expert = (m.seed + choice + (m.routing_rule == "round_robin_v1" ? token : 0)) %
                     m.expert_devices.size();
        }
        if (expert >= m.expert_devices.size())
            throw std::runtime_error("MOE_OBSERVED_EXPERT_INVALID");
        return expert;
    };
    if (m.execution_strategy == "rank_grouped_v1") {
        const auto &source = requests.at(call.request_ids.front()).participants.front();
        std::vector<uint64_t> histogram(m.expert_devices.size());
        for (const auto &owner : call.request_ids) {
            const auto begin = call.token_begin.at(owner), end = call.token_end.at(owner);
            if (end <= begin || requests.at(owner).participants.front() != source)
                throw std::runtime_error("MOE_RANK_GROUPED_WINDOW_INVALID");
            for (auto token = begin; token < end; ++token)
                for (uint64_t choice = 0; choice < m.top_k; ++choice)
                    ++histogram[select_expert(owner, token, choice)];
        }
        struct RankWork { uint64_t rows = 0, blocks = 0, experts = 0; };
        std::map<std::string, RankWork> ranks;
        for (size_t i = 0; i < histogram.size(); ++i) {
            if (!histogram[i]) continue;
            auto &rank = ranks[m.expert_devices[i]];
            rank.rows += histogram[i];
            rank.blocks += 1 + (histogram[i] - 1) / m.tile_tokens;
            ++rank.experts;
        }
        std::vector<FragmentResourceIntent> grouped;
        const auto h = p.hidden_size, f = p.intermediate_size, b = p.element_bytes;
        for (const auto &entry : ranks) {
            const auto &rank = entry.first;
            const auto &work = entry.second;
            const auto rows = work.rows;
            if (static_cast<long double>(rows) * (2.L * h + 3.L * f) * b > m.buffer_capacity_bytes)
                throw std::runtime_error("MOE_RANK_SCRATCH_CAPACITY_EXCEEDED");
            const uint64_t bytes = exact(static_cast<long double>(rows) * h * b);
            const auto stem = router.fragment_id + "/grouped/" + std::to_string(grouped.size());
            auto predecessor = router.fragment_id;
            const auto add = [&](const std::string &name) -> FragmentResourceIntent& {
                FragmentResourceIntent intent;
                auto &fragment = intent.fragment;
                fragment = router;
                fragment.fragment_id = stem;
                fragment.fragment_id.append("/").append(name);
                fragment.local_partition_id = name;
                fragment.operation_kind = name;
                fragment.tensor_shape = {rows, h};
                fragment.tensor_offset = {0, 0};
                fragment.tensor_extent = fragment.tensor_shape;
                fragment.dependency_fragment_ids = {predecessor};
                predecessor = fragment.fragment_id;
                grouped.push_back(std::move(intent));
                return grouped.back();
            };
            const auto transfer = [&](const std::string &name, const std::string &from,
                                      const std::string &to) {
                if (from == to) return;
                auto &intent = add(name);
                auto &op = intent.collective_operation.emplace();
                op.collective_id = intent.fragment.fragment_id + "::sendrecv";
                op.request_id = router.request_id;
                op.fragment_id = intent.fragment.fragment_id;
                op.model_execution_call_id = call.call_id;
                op.collective_type = "sendrecv";
                op.participants = {from, to};
                op.message_bytes = bytes;
            };
            const auto matmul = [&](const std::string &name, uint64_t n, uint64_t k,
                                    long double scalar, long double operand_bytes) {
                auto &intent = add(name);
                auto &task = intent.device_task.emplace();
                task.task_id = intent.fragment.fragment_id + "::device";
                task.request_id = router.request_id;
                task.fragment_id = intent.fragment.fragment_id;
                task.model_execution_call_id = call.call_id;
                task.placement_id = rank;
                task.tensor_parallel_degree = 1;
                task.expert_parallel_degree = ep_degree;
                task.kind = S4::DeviceTaskKind::ComputeAndMemory;
                task.operation_kind = name;
                task.kernel_family = "moe_grouped_matmul";
                task.matrix_m = m.tile_tokens;
                task.matrix_n = n;
                task.matrix_k = k;
                task.matrix_batch_count = work.blocks;
                task.flop_count = static_cast<double>(exact(2.L * m.tile_tokens * work.blocks * n * k + scalar));
                task.scalar_flops = static_cast<double>(exact(scalar));
                task.memory_bytes = exact(static_cast<long double>(work.experts) * fp8.weight_bytes(n, k, b) + operand_bytes);
                task.shape = {rows, n};
                task.kernel_size = rows;
                task.kernel_key = name + "/" + Runtime::to_string(call.phase) + "/rank-grouped-v1/m" +
                    std::to_string(m.tile_tokens) + "/n" + std::to_string(n) + "/k" + std::to_string(k) +
                    "/blocks" + std::to_string(work.blocks) + "/experts" + std::to_string(work.experts);
                if (fp8.enabled()) fp8_matrix(task, rows, k);
                select_grouped_efficiency(task);
            };
            transfer("moe_grouped_dispatch", source, rank);
            matmul("moe_grouped_rank_gate_up", 2 * f, h, 0,
                   static_cast<long double>(rows) * (h + 2 * f) * b);
            matmul("moe_grouped_rank_down", h, f, 8.L * rows * f,
                   static_cast<long double>(rows) * (2 * f + h) * b);
            transfer("moe_grouped_return", rank, source);
        }
        return grouped;
    }
    if (m.execution_strategy == "vllm06_fused_tp1_v1") {
        // One actual grouped launch per chunk and GEMM, not one launch per expert.
        // Only the expert histogram is consumed by this admitted single-chunk
        // schedule. Keep the immutable source routes, not a second M x top-k
        // table with a heap allocation for every row.
        uint64_t rows = 0;
        for (const auto &owner : call.request_ids) {
            if (requests.at(owner).participants != std::vector<std::string>{m.expert_devices.front()})
                throw std::runtime_error("FUSED_MOE_REQUIRES_LOCAL_TP1");
            const auto begin = call.token_begin.at(owner), end = call.token_end.at(owner);
            if (end <= begin || end - begin > 1048576)
                throw std::runtime_error("MOE_TOKEN_WINDOW_INVALID");
            rows = exact(static_cast<long double>(rows) + end - begin);
        }
        const auto variant = resolve_moe_fused_variant(m, call.call_id, rows);
        if (rows > variant.chunk_tokens)
            throw std::runtime_error("FUSED_MOE_MULTICHUNK_NOT_SUPPORTED");
        std::vector<uint64_t> histogram(m.expert_devices.size(), 0);
        for (const auto &owner : call.request_ids)
            for (uint64_t token = call.token_begin.at(owner); token < call.token_end.at(owner); ++token)
                for (uint64_t choice = 0; choice < m.top_k; ++choice)
                    ++histogram[select_expert(owner, token, choice)];
        std::vector<FragmentResourceIntent> grouped;
        grouped.reserve(4);
        std::string predecessor = router.fragment_id;
        {
            const size_t offset = 0;
            uint64_t blocks = 0, active = 0;
            std::string histogram_key;
            for (const auto count : histogram) {
                if (!histogram_key.empty()) histogram_key += ",";
                histogram_key += std::to_string(count);
                if (count) { ++active; blocks += 1 + (count - 1) / variant.block_size_m; }
            }
            const long double weight_reads = active +
                static_cast<long double>(blocks - active) * m.fused_weight_reread_fraction;
            const auto routed = exact(static_cast<long double>(rows) * m.top_k);
            const auto padded = exact(static_cast<long double>(blocks) * variant.block_size_m);
            const long double h = p.hidden_size, f = p.intermediate_size, b = p.element_bytes;
            const auto allocation_rows = exact(static_cast<long double>(routed) +
                m.expert_devices.size() * (static_cast<long double>(variant.block_size_m) - 1));
            const auto allocation_blocks = 1 + (allocation_rows - 1) / variant.block_size_m;
            const auto scratch = exact(static_cast<long double>(routed) * (3 * f + h) * b +
                (static_cast<long double>(allocation_rows) + allocation_blocks + 1) * 4 +
                rows * h * b + 8.L * routed);
            if (scratch > m.buffer_capacity_bytes)
                throw std::runtime_error("FUSED_MOE_SCRATCH_CAPACITY_EXCEEDED");
            const auto add = [&](const std::string &kind, uint64_t n, uint64_t k,
                                 long double flops, long double bytes) {
                FragmentResourceIntent intent;
                auto &fragment = intent.fragment;
                fragment.fragment_id = router.fragment_id + "/fused/chunk" +
                                       std::to_string(offset / variant.chunk_tokens) + "/" + kind;
                fragment.model_execution_call_id = call.call_id;
                fragment.request_id = router.request_id;
                fragment.partition_reference = p.model_revision + "::vllm06_fused_tp1_v1";
                fragment.local_partition_id = kind;
                fragment.operation_kind = kind;
                fragment.modeling_granularity = "operator";
                fragment.dependency_fragment_ids = {predecessor};
                fragment.tensor_shape = {static_cast<uint64_t>(rows), p.hidden_size};
                fragment.tensor_offset = {static_cast<uint64_t>(offset), 0};
                fragment.tensor_extent = fragment.tensor_shape;
                fragment.completion_condition = "all_resources_completed";
                predecessor = fragment.fragment_id;
                auto &task = intent.device_task.emplace();
                task.task_id = fragment.fragment_id + "::device";
                task.request_id = router.request_id; task.fragment_id = fragment.fragment_id;
                task.model_execution_call_id = call.call_id;
                task.placement_id = !p.pd_prefill_device.empty() && call.phase != Runtime::ModelCallPhase::Prefill
                    ? p.pd_decode_device : m.expert_devices.front();
                task.tensor_parallel_degree = 1; task.expert_parallel_degree = 1;
                task.kind = S4::DeviceTaskKind::ComputeAndMemory;
                task.operation_kind = kind;
                task.kernel_family = n ? "moe_grouped_matmul" : "elementwise";
                task.matrix_m = n ? variant.block_size_m : 0;
                task.matrix_n = n; task.matrix_k = k;
                task.matrix_batch_count = n ? blocks : 1;
                task.flop_count = static_cast<double>(exact(flops));
                task.scalar_flops = kind == "moe_grouped_down" ? static_cast<double>(routed * p.hidden_size) : (n ? 0 : task.flop_count);
                task.shape = {static_cast<uint64_t>(rows), n ? n : p.hidden_size};
                task.kernel_size = rows;
                task.kernel_key = kind + "/" + Runtime::to_string(call.phase) +
                    "/vllm06-fused-tp1/bm" + std::to_string(variant.block_size_m) +
                    "/h" + std::to_string(p.hidden_size) + "/f" + std::to_string(p.intermediate_size) +
                    "/hist[" + histogram_key + "]";
                if (n && fp8.enabled()) {
                    const auto weight_traffic = weight_reads * fp8.weight_bytes(n, k, p.element_bytes);
                    const auto old_traffic = weight_reads * n * k * b;
                    task.memory_bytes = exact(std::ceil(bytes - old_traffic + weight_traffic));
                    fp8_matrix(task, kind == "moe_grouped_down" ? routed : rows, k);
                } else {
                    task.memory_bytes = exact(std::ceil(bytes));
                }
                const MoeFusedKernelVariant *selected_kernel = nullptr;
                if (n && !variant.kernel_variants.empty()) {
                    const auto &kernel = variant.kernel_variants.at("layer_" + std::to_string(layer) + "::" + kind);
                    selected_kernel = &kernel;
                    task.kernel_variant_dtype=kernel.dtype;
                    std::ostringstream identity;
                    identity << task.kernel_key << '|' << kernel.dtype << '|' << kernel.implementation_sha256
                             << '|' << kernel.compiled_kernel_sha256 << '|' << variant.chunk_tokens;
                    for (const auto &[name, value] : kernel.config)
                        identity << '|' << name.size() << ':' << name << '=' << value;
                    // Actual ordered assignment and context, not observed completion labels.
                    // The histogram alone cannot distinguish different routing/locality patterns.
                    for (const auto &owner : call.request_ids) {
                        const auto begin = call.token_begin.at(owner), end = call.token_end.at(owner);
                        const auto context = call.is_prefill(owner)
                            ? end : requests.at(owner).prompt_tokens + begin;
                        identity << "|window=" << begin << ',' << end << ',' << context;
                        for (uint64_t token = begin; token < end; ++token) {
                            identity << ";token=" << token;
                            for (uint64_t choice = 0; choice < m.top_k; ++choice)
                                identity << ',' << select_expert(owner, token, choice);
                        }
                    }
                    task.kernel_key += "/scope-" + Core::sha256_content(identity.str());
                }
                select_grouped_efficiency(task, selected_kernel);
                grouped.push_back(std::move(intent));
            };
            add("moe_align", 0, 0, routed, (routed + padded + blocks + 1.L) * 4);
            add("moe_grouped_gate_up", 2 * p.intermediate_size, p.hidden_size,
                4.L * padded * h * f, (2.L * weight_reads * h * f + rows * h + 2.L * routed * f) * b);
            add("moe_silu_mul", 0, 0, 8.L * routed * f, 3.L * routed * f * b);
            add("moe_grouped_down", p.hidden_size, p.intermediate_size,
                2.L * padded * h * f + routed * h, (weight_reads * h * f + routed * (f + h)) * b);
        }
        if (grouped.empty()) throw std::runtime_error("MOE_EMPTY_ROUTING");
        return grouped;
    }
    std::vector<FragmentResourceIntent> out;
    std::vector<std::string> slot_release(m.buffer_slots, router.fragment_id);
    uint64_t tile = 0;
    struct CapacityWave {
        uint64_t rows = 0, index = 0;
        std::vector<std::string> previous, terminals;
    };
    std::vector<CapacityWave> waves(m.expert_devices.size());
    std::vector<uint64_t> routed_rows(m.expert_devices.size(), 0);
    const bool queued = m.expert_capacity_tokens &&
                        m.capacity_overflow_policy == "queue_waves_v1";
    for (const auto &owner : call.request_ids) {
        const auto &source = requests.at(owner).participants.front();
        const auto begin = call.token_begin.at(owner), end = call.token_end.at(owner);
        if (end <= begin || end - begin > 1048576)
            throw std::runtime_error("MOE_TOKEN_WINDOW_INVALID");
        // Workload rule, evaluated only after the host commits router completion.
        // No numerical output or observed assignment is inferred from placeholder tensors.
        std::vector<std::vector<uint64_t>> assigned(m.expert_devices.size());
        for (uint64_t token = begin; token < end; ++token)
            for (uint64_t choice = 0; choice < m.top_k; ++choice) {
                const auto expert = select_expert(owner, token, choice);
                ++routed_rows[expert];
                if (m.capacity_overflow_policy == "reject_v1" &&
                    routed_rows[expert] > m.expert_capacity_tokens)
                    throw std::runtime_error("MOE_EXPERT_TOKEN_CAPACITY_EXCEEDED");
                assigned[expert].push_back(token);
            }
        for (size_t expert = 0; expert < assigned.size(); ++expert) {
            const auto &tokens = assigned[expert];
            const auto &device = m.expert_devices[expert];
            const auto group = m.expert_tp_groups.empty() ? std::vector<std::string>{device}
                                                          : m.expert_tp_groups.at(expert);
            for (size_t offset = 0; offset < tokens.size();) {
                auto &wave = waves[expert];
                auto rows = std::min(static_cast<size_t>(m.tile_tokens), tokens.size() - offset);
                if (queued)
                    rows = std::min(rows, static_cast<size_t>(m.expert_capacity_tokens - wave.rows));
                std::vector<uint64_t> indices(tokens.begin() + static_cast<std::ptrdiff_t>(offset),
                                              tokens.begin() +
                                                  static_cast<std::ptrdiff_t>(offset + rows));
                auto stem = router.fragment_id;
                stem += "/expert";
                stem += std::to_string(expert);
                if (queued)
                    stem += "/wave" + std::to_string(wave.index);
                stem += "/tile";
                stem += std::to_string(tile);
                std::string predecessor = slot_release[tile % m.buffer_slots];
                const auto add = [&](const std::string &kind) -> FragmentResourceIntent & {
                    FragmentResourceIntent intent;
                    auto &f = intent.fragment;
                    f.fragment_id = stem;
                    f.fragment_id += "/";
                    f.fragment_id += kind;
                    f.model_execution_call_id = call.call_id;
                    f.request_id = router.request_id;
                    f.data_request_id = owner;
                    f.partition_reference = p.model_revision + "::moe_expert_tiles_v1";
                    f.local_partition_id = kind;
                    f.operation_kind = kind;
                    f.modeling_granularity = "tile";
                    f.dependency_fragment_ids = {predecessor};
                    if (queued && kind == "moe_pack") {
                        const std::set<std::string> predecessors(wave.previous.begin(), wave.previous.end());
                        for (const auto &previous : predecessors)
                            if (previous != predecessor)
                                f.dependency_fragment_ids.push_back(previous);
                    }
                    f.data_begin_token = begin;
                    f.data_end_token = end;
                    f.data_token_indices = indices;
                    f.expert_assignments = {static_cast<uint64_t>(expert)};
                    f.tensor_shape = {static_cast<uint64_t>(rows), p.hidden_size};
                    f.tensor_offset = {0, 0};
                    f.tensor_extent = f.tensor_shape;
                    f.completion_condition = "all_resources_completed";
                    predecessor = f.fragment_id;
                    out.push_back(std::move(intent));
                    return out.back();
                };
                const auto compute = [&](const std::string &kind, const std::string &placement,
                                         uint64_t n, uint64_t k, long double scalar,
                                         long double bytes, const std::string &suffix = "") {
                    auto &intent = add(kind + suffix);
                    auto &task = intent.device_task.emplace();
                    task.task_id = intent.fragment.fragment_id + "::device";
                    task.request_id = router.request_id;
                    task.fragment_id = intent.fragment.fragment_id;
                    task.model_execution_call_id = call.call_id;
                    task.operation_kind = kind;
                    // S7Host::device_for selects independent per-placement queues.
                    // Kernels mapped to the same GPU still share its lane/stream state.
                    task.placement_id = placement;
                    task.tensor_parallel_degree = group.size();
                    task.expert_parallel_degree = ep_degree;
                    task.stream_id = "moe_expert_tiles";
                    task.kind = S4::DeviceTaskKind::ComputeAndMemory;
                    task.kernel_family = "matmul";
                    task.matrix_m = rows;
                    task.matrix_n = n;
                    task.matrix_k = k;
                    task.flop_count = static_cast<double>(exact(2.L * rows * n * k + scalar));
                    task.scalar_flops = static_cast<double>(exact(scalar));
                    task.memory_bytes = exact(bytes);
                    task.shape = {static_cast<uint64_t>(rows), n};
                    task.kernel_size = rows;
                    task.kernel_key =
                        kind +
                        "/" + Runtime::to_string(call.phase) +
                        "/moe-v1/n" + std::to_string(n) + "/k" + std::to_string(k);
                    if (fp8.enabled()) {
                        const auto unquantized_weights = static_cast<long double>(n) * k * p.element_bytes;
                        task.memory_bytes = exact(static_cast<long double>(task.memory_bytes) - unquantized_weights +
                                                  fp8.weight_bytes(n, k, p.element_bytes));
                        fp8_matrix(task, rows, k);
                    }
                };
                {
                    auto &intent = add("moe_pack");
                    auto &task = intent.device_task.emplace();
                    task.task_id = intent.fragment.fragment_id + "::device";
                    task.request_id = router.request_id;
                    task.fragment_id = intent.fragment.fragment_id;
                    task.model_execution_call_id = call.call_id;
                    task.kind = S4::DeviceTaskKind::Memory;
                    task.kernel_family = "elementwise";
                    task.operation_kind = "moe_pack";
                    task.placement_id = source;
                    task.tensor_parallel_degree = 1;
                    task.expert_parallel_degree = ep_degree;
                    task.memory_bytes = exact(2.L * rows * p.hidden_size * p.element_bytes);
                    task.shape = {static_cast<uint64_t>(rows), p.hidden_size};
                }
                const auto communicate = [&](const std::string &kind, const std::string &from,
                                             const std::string &to) {
                    if (from == to)
                        return;
                    auto &intent = add(kind);
                    auto &op = intent.collective_operation.emplace();
                    op.collective_id = intent.fragment.fragment_id + "::sendrecv";
                    op.request_id = router.request_id;
                    op.fragment_id = intent.fragment.fragment_id;
                    op.model_execution_call_id = call.call_id;
                    op.collective_type = "sendrecv";
                    op.participants = {from, to};
                    op.message_bytes =
                        exact(static_cast<long double>(rows) * p.hidden_size * p.element_bytes);
                };
                const auto packed = predecessor;
                std::vector<std::string> partials;
                const uint64_t shard = p.intermediate_size / group.size();
                const long double h = p.hidden_size, f = shard, b = p.element_bytes;
                for (size_t rank = 0; rank < group.size(); ++rank) {
                    predecessor = packed;
                    const auto suffix =
                        group.size() == 1 ? std::string{} : "/rank" + std::to_string(rank);
                    communicate("moe_dispatch" + suffix, source, group[rank]);
                    compute("moe_gate_up", group[rank], 2 * shard, p.hidden_size, 0,
                            (2 * h * f + rows * (h + 2 * f)) * b, suffix);
                    compute("moe_activation_down", group[rank], p.hidden_size, shard,
                            8.L * rows * f, (h * f + rows * (2 * f + h)) * b, suffix);
                    partials.push_back(predecessor);
                }
                if (group.size() > 1) {
                    auto &intent = add("moe_tp_reduce");
                    intent.fragment.dependency_fragment_ids = partials;
                    auto &op = intent.collective_operation.emplace();
                    op.collective_id = intent.fragment.fragment_id + "::allreduce";
                    op.request_id = router.request_id;
                    op.fragment_id = intent.fragment.fragment_id;
                    op.model_execution_call_id = call.call_id;
                    op.collective_type = "allreduce";
                    op.participants = group;
                    op.message_bytes =
                        exact(static_cast<long double>(rows) * p.hidden_size * p.element_bytes);
                }
                communicate("moe_return", device, source);
                slot_release[tile % m.buffer_slots] = predecessor;
                if (queued) {
                    wave.rows += rows;
                    wave.terminals.push_back(predecessor);
                    if (wave.rows == m.expert_capacity_tokens) {
                        wave.previous = std::move(wave.terminals);
                        wave.terminals.clear();
                        wave.rows = 0;
                        ++wave.index;
                    }
                }
                offset += rows;
                ++tile;
            }
        }
    }
    if (out.empty())
        throw std::runtime_error("MOE_EMPTY_ROUTING");
    return out;
}
} // namespace TileSim::Core
