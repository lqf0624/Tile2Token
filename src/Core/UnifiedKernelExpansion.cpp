#include "Core/DenseModelExecution.h"
#include <algorithm>
#include <cmath>
#include <stdexcept>

namespace TileSim::Core {
std::vector<FragmentResourceIntent>
expand_unified_kernels(const DenseExecutionProfile &p, const Runtime::ModelExecutionCall &call,
                       const std::map<std::string, S1RuntimeRequest> &requests,
                       const std::vector<FragmentResourceIntent> &operators) {
    std::vector<FragmentResourceIntent> out;
    std::map<std::string, std::vector<std::string>> completed;
    std::string previous, previous_owner;
    for (const auto &base : operators) {
        auto dependencies = base.fragment.dependency_fragment_ids;
        if (!previous.empty() && base.fragment.modeling_granularity != "tile" &&
            previous_owner == base.fragment.request_id)
            dependencies.push_back(previous);
        std::vector<std::string> ready;
        for (const auto &id : dependencies) {
            const auto parent = completed.find(id);
            if (parent == completed.end())
                throw std::runtime_error("KERNEL_EXECUTION_DEPENDENCY_MISSING");
            ready.insert(ready.end(), parent->second.begin(), parent->second.end());
        }
        std::sort(ready.begin(), ready.end());
        ready.erase(std::unique(ready.begin(), ready.end()), ready.end());
        const auto source_id = base.fragment.fragment_id;
        previous = source_id;
        previous_owner = base.fragment.request_id;
        auto &children = completed[source_id];
        const auto &name = base.fragment.operation_kind;
        const auto sep = name.rfind("::");
        const auto operation = sep == std::string::npos ? name : name.substr(sep + 2);
        const auto selector =
            std::string(call.phase == Runtime::ModelCallPhase::Prefill ? "prefill/" : "decode/") +
            operation;
        const auto selected = p.kernel_execution.operations.find(selector);
        if (selected == p.kernel_execution.operations.end()) {
            auto v = base;
            v.fragment.dependency_fragment_ids = std::move(ready);
            children.push_back(source_id);
            out.push_back(std::move(v));
            continue;
        }
        if (!base.device_task || base.device_task->kernel_family != "matmul" ||
            base.fragment.modeling_granularity != "operator")
            throw std::runtime_error("KERNEL_EXECUTION_STRATEGY_NOT_APPLICABLE");
        const auto &t = *base.device_task;
        const long double expected =
            2.L * t.matrix_m * t.matrix_n * t.matrix_k * t.matrix_batch_count;
        if (static_cast<long double>(t.flop_count) - t.scalar_flops != expected)
            throw std::runtime_error("KERNEL_EXECUTION_WORK_MISMATCH");
        auto descriptor = std::make_shared<KernelLaunchDescriptor>();
        descriptor->launch_id = source_id;
        descriptor->source_kernel_key = t.kernel_key;
        descriptor->operation = t.operation_kind;
        descriptor->strategy = selected->second.strategy;
        if (!p.kernel_execution.layered_memory_timing_enabled)
            descriptor->strategy.layered_memory.reset();
        descriptor->m = t.matrix_m;
        descriptor->n = t.matrix_n;
        descriptor->k = t.matrix_k;
        descriptor->batch_count = t.matrix_batch_count;
        descriptor->scalar_flops = t.scalar_flops;
        descriptor->allow_compute_memory_overlap = t.allow_compute_memory_overlap;
        const auto blocks = kernel_block_count(*descriptor);
        const bool expanded = selected->second.view == "expanded";
        const auto copies = expanded ? blocks : 1;
        if (out.size() + copies > 1000000)
            throw std::runtime_error("KERNEL_EXECUTION_FRAGMENT_BUDGET");
        for (uint64_t index = 0; index < copies; ++index) {
            auto v = base;
            auto &f = v.fragment;
            auto &task = *v.device_task;
            f.dependency_fragment_ids = ready;
            task.kernel_launch = descriptor;
            task.kernel_expanded = expanded;
            task.kernel_block_index = index;
            // Same key/config in both views; old whole-operator corrections cannot leak in.
            task.kernel_key += '/' + kernel_strategy_identity(descriptor->strategy);
            if (expanded) {
                const auto region = kernel_block_region(*descriptor, index);
                f.fragment_id += "/cta" + std::to_string(index);
                f.local_partition_id += "/cta" + std::to_string(index);
                f.partition_reference =
                    p.model_revision + "::" + kernel_strategy_identity(descriptor->strategy);
                f.modeling_granularity = "tile";
                f.tensor_shape = {descriptor->m, descriptor->n};
                f.tensor_offset = {region.row, region.column};
                f.tensor_extent = {region.rows, region.columns};
                f.data_request_id.clear();
                f.data_begin_token = f.data_end_token = 0;
                // A CTA may span batch members; retain tensor coordinates, never invent an owner.
                uint64_t row_base = 0;
                for (const auto &id : call.request_ids) {
                    const auto begin = call.token_begin.at(id), end = call.token_end.at(id);
                    const bool head = operation == "final_norm_lm_head";
                    if (head && call.phase == Runtime::ModelCallPhase::Prefill &&
                        end != requests.at(id).prompt_tokens)
                        continue;
                    const auto rows = head ? 1 : end - begin;
                    if (region.row >= row_base && region.row + region.rows <= row_base + rows) {
                        f.data_request_id = id;
                        f.data_begin_token = (head ? end - 1 : begin) + region.row - row_base;
                        f.data_end_token = f.data_begin_token + (head ? 1 : region.rows);
                        break;
                    }
                    row_base += rows;
                }
                task.fragment_id = f.fragment_id;
                task.task_id = f.fragment_id + "::device";
                task.shape = {region.rows, region.columns};
                task.matrix_m = region.rows;
                task.matrix_n = region.columns;
                task.matrix_batch_count = 1;
                task.scalar_flops = index == 0 ? descriptor->scalar_flops : 0;
                task.flop_count =
                    static_cast<double>(2.L * region.rows * region.columns * descriptor->k) +
                    task.scalar_flops;
                // Contract bytes attribute the original operator's logical demand.
                // Physical reload/reuse demand belongs to the shared KernelLaunchPlan.
                // This deterministic allocation is not measured per-CTA HBM traffic.
                task.memory_bytes = t.memory_bytes / blocks + (index < t.memory_bytes % blocks);
                task.charge_launch_overhead = index == 0;
            }
            children.push_back(f.fragment_id);
            out.push_back(std::move(v));
        }
    }
    for (auto &v : out)
        v.expected_fragment_count_for_call = out.size();
    return out;
}
} // namespace TileSim::Core
