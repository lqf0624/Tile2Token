#include "Core/DenseModelExecution.h"
#include <algorithm>
#include <cmath>
#include <stdexcept>

namespace TileSim::Core {
namespace {
uint64_t exact(long double value) {
    if (!std::isfinite(value) || value < 0 || value > 9007199254740991.L ||
        std::floor(value) != value)
        throw std::runtime_error("GEMM_DES_DEMAND_OVERFLOW");
    return static_cast<uint64_t>(value);
}
struct Rows {
    std::string request;
    uint64_t token_begin, count;
};
} // namespace
std::vector<FragmentResourceIntent>
expand_dense_gemm_des(const DenseExecutionProfile &p, const Runtime::ModelExecutionCall &call,
                      const std::map<std::string, S1RuntimeRequest> &requests,
                      const std::vector<FragmentResourceIntent> &operators) {
    validate_dense_execution_profile(p);
    if (!p.kernel_execution.operations.empty())
        return expand_unified_kernels(p, call, requests, operators);
    if (!p.gemm_des.enabled)
        return operators;
    const auto &g = p.gemm_des;
    std::vector<FragmentResourceIntent> out;
    std::map<std::string, std::vector<std::string>> completed;
    const auto dependencies = [&](const auto &stage, size_t index) {
        auto ids = stage.fragment.dependency_fragment_ids;
        // Preserve same-owner ordering before replacing operator identities.
        // Cross-member KV allocation order belongs to the host, not a request dependency.
        if (index > 0 && stage.fragment.modeling_granularity != "tile" &&
            operators[index - 1].fragment.request_id == stage.fragment.request_id)
            ids.push_back(operators[index - 1].fragment.fragment_id);
        std::vector<std::string> expanded;
        for (const auto &id : ids) {
            auto found = completed.find(id);
            if (found == completed.end())
                throw std::runtime_error("GEMM_DES_DEPENDENCY_INVALID");
            expanded.insert(expanded.end(), found->second.begin(), found->second.end());
        }
        ids = std::move(expanded);
        std::sort(ids.begin(), ids.end());
        ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
        return ids;
    };
    const auto append = [&](FragmentResourceIntent v) {
        if (out.size() >= 1000000)
            throw std::runtime_error("GEMM_DES_FRAGMENT_BUDGET");
        out.push_back(std::move(v));
    };
    for (size_t i = 0; i < operators.size(); ++i) {
        const auto &base = operators[i];
        auto ready = dependencies(base, i);
        // Internal Attention GEMMs already have their own blocked causal algorithm.
        if (!base.device_task || base.device_task->kernel_family != "matmul" ||
            base.fragment.modeling_granularity != "operator") {
            auto v = base;
            v.fragment.dependency_fragment_ids = ready;
            completed[base.fragment.fragment_id] = {base.fragment.fragment_id};
            append(std::move(v));
            continue;
        }
        const auto &task = *base.device_task;
        if (!g.operation_selectors.empty()) {
            const auto &name = task.operation_kind;
            const auto sep = name.rfind("::");
            const auto semantic = sep == std::string::npos ? name : name.substr(sep + 2);
            const auto selector = std::string(call.phase == Runtime::ModelCallPhase::Prefill
                                                  ? "prefill/" : "decode/") + semantic;
            if (std::find(g.operation_selectors.begin(), g.operation_selectors.end(), selector) ==
                g.operation_selectors.end()) {
                auto v = base;
                v.fragment.dependency_fragment_ids = ready;
                completed[base.fragment.fragment_id] = {base.fragment.fragment_id};
                append(std::move(v));
                continue;
            }
        }
        const auto m = task.matrix_m, n = task.matrix_n, k = task.matrix_k;
        if (!m || !n || !k || exact(task.flop_count - task.scalar_flops) != exact(2.L * m * n * k))
            throw std::runtime_error("GEMM_DES_SHAPE_WORK_MISMATCH");
        const bool head = base.fragment.operation_kind == "final_norm_lm_head";
        std::vector<Rows> rows;
        uint64_t total_rows = 0;
        for (const auto &id : call.request_ids) {
            const auto begin = call.token_begin.at(id), end = call.token_end.at(id);
            if (end <= begin)
                throw std::runtime_error("GEMM_DES_TOKEN_RANGE_INVALID");
            if (head && call.phase == Runtime::ModelCallPhase::Prefill &&
                end != requests.at(id).prompt_tokens)
                continue;
            const uint64_t count = head ? 1 : end - begin;
            rows.push_back({id, head ? end - 1 : begin, count});
            total_rows += count;
        }
        if (total_rows != m)
            throw std::runtime_error("GEMM_DES_BATCH_ROWS_MISMATCH");
        const FragmentResourceIntent *communication = nullptr;
        if (i + 1 < operators.size()) {
            const auto &next = operators[i + 1];
            if (next.collective_operation &&
                next.collective_operation->collective_type == "allreduce" &&
                next.fragment.dependency_fragment_ids ==
                    std::vector<std::string>{base.fragment.fragment_id}) {
                if (next.collective_operation->message_bytes !=
                    exact(static_cast<long double>(m) * n * p.element_bytes))
                    throw std::runtime_error("GEMM_DES_COMMUNICATION_SHAPE_MISMATCH");
                communication = &next;
            }
        }
        auto reference = p.model_revision + "::gemm_output_blocks_v1::m" +
                         std::to_string(g.tile_rows) + "::n" + std::to_string(g.tile_columns) +
                         "::reload_operands::slots" + std::to_string(g.output_buffer_slots);
        if (g.tile_k) {
            reference += "::k_pipeline_v1::k";
            reference += std::to_string(g.tile_k);
            reference += "::inputs";
            reference += std::to_string(g.input_buffer_slots);
        }
        reference += "::group";
        reference += std::to_string(g.communication_group_tiles);
        bool launch = true;
        const auto initialize = [&](FragmentResourceIntent &v, const std::string &suffix) {
            auto &f = v.fragment;
            f.fragment_id = base.fragment.fragment_id + "/" + suffix;
            f.local_partition_id = base.fragment.local_partition_id + "/" + suffix;
            f.operation_kind = base.fragment.operation_kind + "/" + suffix;
            f.partition_reference = reference;
            f.modeling_granularity = "tile";
            if (v.device_task) {
                auto &t = *v.device_task;
                t.task_id = f.fragment_id + "::device";
                t.fragment_id = f.fragment_id;
                t.operation_kind = task.operation_kind; // Preserve the base kernel factor identity.
                t.kernel_key = reference;
                t.kernel_key += "::";
                t.kernel_key += task.kernel_key;
                t.kernel_key += "/";
                t.kernel_key += suffix == "prepare_inputs" ? "prepare_inputs" : "matmul";
                t.charge_launch_overhead = launch;
                launch = false;
            }
        };
        // Separate fused scalar work so every output column consumes normalized/activated inputs.
        if (task.scalar_flops > 0) {
            auto v = base;
            initialize(v, "prepare_inputs");
            v.fragment.dependency_fragment_ids = ready;
            auto &t = *v.device_task;
            t.kernel_family = "elementwise";
            t.flop_count = t.scalar_flops;
            t.memory_bytes = exact(2.L * m * k * p.element_bytes);
            ready = {v.fragment.fragment_id};
            append(std::move(v));
        }
        std::string previous_compute, previous_communication;
        std::vector<std::string> producers;
        std::vector<std::string> releases;
        std::vector<Execution::ExecutionFragment> group;
        const auto flush_group = [&]() {
            if (group.empty())
                return;
            auto c = *communication;
            c.fragment = group.front();
            c.fragment.fragment_id += "::reduce";
            c.fragment.operation_kind = communication->fragment.operation_kind;
            c.fragment.operation_kind += "/group/";
            c.fragment.operation_kind += group.front().local_partition_id;
            c.fragment.local_partition_id = c.fragment.operation_kind;
            c.fragment.dependency_fragment_ids.clear();
            uint64_t width = 0;
            for (const auto &f : group) {
                c.fragment.dependency_fragment_ids.push_back(f.fragment_id);
                width += f.tensor_extent.at(1);
            }
            if (!previous_communication.empty())
                c.fragment.dependency_fragment_ids.push_back(previous_communication);
            c.fragment.tensor_extent[1] = width;
            auto &op = *c.collective_operation;
            op.collective_id = c.fragment.fragment_id + "::collective";
            op.fragment_id = c.fragment.fragment_id;
            op.message_bytes = exact(static_cast<long double>(c.fragment.tensor_extent[0]) * width *
                                     p.element_bytes);
            previous_communication = c.fragment.fragment_id;
            releases.insert(releases.end(), group.size(), previous_communication);
            append(std::move(c));
            group.clear();
        };
        uint64_t row_base = 0;
        for (const auto &segment : rows) {
            for (uint64_t local_row = 0; local_row < segment.count; local_row += g.tile_rows) {
                const auto height = std::min(g.tile_rows, segment.count - local_row);
                for (uint64_t column = 0; column < n; column += g.tile_columns) {
                    const auto width = std::min(g.tile_columns, n - column);
                    auto v = base;
                    const auto suffix =
                        "r" + std::to_string(row_base + local_row) + "c" + std::to_string(column);
                    initialize(v, suffix);
                    auto &f = v.fragment;
                    f.data_request_id = segment.request;
                    f.data_begin_token = segment.token_begin + local_row;
                    f.data_end_token = f.data_begin_token + height;
                    f.tensor_shape = {m, n};
                    f.tensor_offset = {row_base + local_row, column};
                    f.tensor_extent = {height, width};
                    if (g.cta_wave_slots) {
                        f.dependency_fragment_ids = ready;
                        if (producers.size() >= g.cta_wave_slots)
                            f.dependency_fragment_ids.push_back(producers[producers.size() - g.cta_wave_slots]);
                    } else {
                        f.dependency_fragment_ids = previous_compute.empty() ? ready : std::vector<std::string>{previous_compute};
                    }
                    const auto produced_count = releases.size() + group.size();
                    if (communication && produced_count >= g.output_buffer_slots)
                        f.dependency_fragment_ids.push_back(
                            releases.at(produced_count - g.output_buffer_slots));
                    auto &t = *v.device_task;
                    if (g.cta_wave_slots)
                        t.stream_id = "gemm_wave_slot_" + std::to_string(producers.size() % g.cta_wave_slots);
                    t.matrix_m = height;
                    t.matrix_n = width;
                    t.matrix_k = k;
                    t.shape = {height, width};
                    t.kernel_size = height;
                    // M is the calibration curve axis; N/K, phase and TP must be exact matches.
                    t.kernel_key += "/n";
                    t.kernel_key += std::to_string(width);
                    t.kernel_key += "/k";
                    t.kernel_key += std::to_string(k);
                    t.scalar_flops = 0;
                    t.flop_count = static_cast<double>(exact(2.L * height * width * k));
                    // Explicit no-inter-block-cache-reuse model, not divided whole-kernel timing.
                    t.memory_bytes = exact((static_cast<long double>(height) * k +
                                            static_cast<long double>(k) * width +
                                            static_cast<long double>(height) * width) *
                                           p.element_bytes);
                    if (g.tile_k) {
                        // Bounded operand prefetch; partial sums stay in the reserved output slot.
                        std::vector<std::string> consumed;
                        std::string partial;
                        for (uint64_t kb = 0; kb < k; kb += g.tile_k) {
                            const auto depth = std::min(g.tile_k, k - kb);
                            const auto tag = "/k" + std::to_string(kb);
                            auto read = v;
                            auto &rf = read.fragment;
                            rf.fragment_id += tag + "/read";
                            rf.local_partition_id += tag + "/read";
                            rf.operation_kind += "/read_operands";
                            if (consumed.size() >= g.input_buffer_slots)
                                rf.dependency_fragment_ids.push_back(
                                    consumed[consumed.size() - g.input_buffer_slots]);
                            auto &rt = *read.device_task;
                            rt.task_id = rf.fragment_id + "::device";
                            rt.fragment_id = rf.fragment_id;
                            rt.operation_kind = rf.operation_kind;
                            rt.kind = S4::DeviceTaskKind::Memory;
                            rt.kernel_family = "elementwise";
                            rt.matrix_k = depth;
                            rt.kernel_key = t.kernel_key.substr(0, t.kernel_key.rfind("/k"));
                            rt.kernel_key += "/k";
                            rt.kernel_key += std::to_string(depth);
                            rt.kernel_key += "/read_operands";
                            rt.flop_count = rt.scalar_flops = 0;
                            rt.memory_bytes = exact((static_cast<long double>(height) + width) *
                                                    depth * p.element_bytes);
                            rt.stream_id = "gemm_operand_load";
                            rt.charge_launch_overhead = kb == 0 && t.charge_launch_overhead;
                            rt.reduction_begin = kb;
                            rt.reduction_end = kb + depth;
                            const auto read_id = rf.fragment_id;
                            append(std::move(read));
                            auto compute = v;
                            auto &cf = compute.fragment;
                            cf.fragment_id += tag + "/accumulate";
                            cf.local_partition_id += tag + "/accumulate";
                            cf.dependency_fragment_ids = {read_id};
                            if (!partial.empty())
                                cf.dependency_fragment_ids.push_back(partial);
                            auto &ct = *compute.device_task;
                            ct.task_id = cf.fragment_id + "::device";
                            ct.fragment_id = cf.fragment_id;
                            ct.kind = S4::DeviceTaskKind::Compute;
                            ct.matrix_k = depth;
                            ct.reduction_begin = kb;
                            ct.reduction_end = kb + depth;
                            ct.kernel_key = t.kernel_key.substr(0, t.kernel_key.rfind("/k"));
                            ct.kernel_key += "/k";
                            ct.kernel_key += std::to_string(depth);
                            ct.kernel_key += "/accumulate";
                            ct.flop_count =
                                static_cast<double>(exact(2.L * height * width * depth));
                            ct.memory_bytes = 0;
                            ct.charge_launch_overhead = false;
                            partial = cf.fragment_id;
                            consumed.push_back(partial);
                            append(std::move(compute));
                        }
                        f.dependency_fragment_ids = {partial};
                        t.kind = S4::DeviceTaskKind::Memory;
                        t.operation_kind += "/write_output";
                        f.operation_kind = t.operation_kind;
                        t.kernel_family = "elementwise";
                        t.kernel_key += "/write_output";
                        t.flop_count = 0;
                        t.memory_bytes =
                            exact(static_cast<long double>(height) * width * p.element_bytes);
                        t.charge_launch_overhead = false;
                        t.stream_id = "gemm_output_store";
                    }
                    previous_compute = f.fragment_id;
                    producers.push_back(f.fragment_id);
                    auto produced = f;
                    append(std::move(v));
                    if (communication) {
                        group.push_back(std::move(produced));
                        if (group.size() == g.communication_group_tiles || column + width == n)
                            flush_group();
                    }
                }
            }
            row_base += segment.count;
        }
        completed[base.fragment.fragment_id] = g.cta_wave_slots ? producers : std::vector<std::string>{previous_compute};
        if (communication) {
            completed[communication->fragment.fragment_id] = {previous_communication};
            ++i;
        }
    }
    for (auto &v : out)
        v.expected_fragment_count_for_call = out.size();
    return out;
}
} // namespace TileSim::Core
