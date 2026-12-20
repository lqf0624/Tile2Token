#include "S4_Device/DeviceResourceStateMachine.h"
#include <algorithm>
#include <limits>
#include <stdexcept>

namespace TileSim::S4 {
namespace {
void need(bool ok, const char *why) {
    if (!ok)
        throw std::runtime_error(std::string("KERNEL_EXECUTION_INVALID: ") + why);
}
uint64_t add(uint64_t a, uint64_t b) {
    need(b <= std::numeric_limits<uint64_t>::max() - a, "timeline overflow");
    return a + b;
}
size_t lane(const std::vector<uint64_t> &v) {
    return static_cast<size_t>(std::min_element(v.begin(), v.end()) - v.begin());
}
uint64_t share(uint64_t value, uint64_t index, uint64_t count) {
    return value / count + (index < value % count);
}
} // namespace

Core::ContractResult
DeviceResourceStateMachine::build_kernel_submission_plan(const DeviceResourceTask &task,
                                                         SubmissionPlan &p) const {
    const auto &d = *task.kernel_launch;
    const auto count = Core::kernel_block_count(d);
    const auto &c = profile_.kernel_efficiency;
    need(profile_.compute_engines == 1 && profile_.memory_engines == 1,
         "v1 wave model requires one shared compute/HBM reservation domain");
    double compute = c.compute_efficiency, memory = c.memory_efficiency;
    const auto sep = d.operation.rfind("::");
    const auto op = sep == std::string::npos ? d.operation : d.operation.substr(sep + 2);
    auto factor = c.kernel_factors.find(op);
    if (factor == c.kernel_factors.end())
        factor = c.kernel_factors.find("matmul");
    if (factor != c.kernel_factors.end()) {
        compute = factor->second.compute;
        memory = factor->second.memory;
    }
    need(c.enabled && profile_.kernel_hardware.target_profile_id == profile_.profile_id &&
             c.compute_units == profile_.kernel_hardware.compute_units,
         "hardware target and efficiency profile must match");
    need(c.curves.empty() || (c.target_profile_id == profile_.profile_id &&
                              c.target_peak_tflops == profile_.peak_tflops &&
                              c.target_memory_GBps == profile_.memory_bandwidth_gbps &&
                              c.target_launch_ps == profile_.launch_overhead_ps),
         "calibration hardware target mismatch");
    need(task.kind == DeviceTaskKind::ComputeAndMemory && task.kernel_family == "matmul" &&
             task.operation_kind == d.operation && task.kernel_size == d.m &&
             task.kernel_key ==
                 d.source_kernel_key + '/' + Core::kernel_strategy_identity(d.strategy) &&
             task.matrix_k == d.k &&
             task.allow_compute_memory_overlap == d.allow_compute_memory_overlap,
         "task differs from launch semantics");
    uint64_t m = d.m, n = d.n, batch = d.batch_count;
    double scalar = d.scalar_flops;
    if (task.kernel_expanded) {
        const auto region = Core::kernel_block_region(d, task.kernel_block_index);
        m = region.rows;
        n = region.columns;
        batch = 1;
        scalar = task.kernel_block_index == 0 ? d.scalar_flops : 0;
    } else {
        need(task.kernel_block_index == 0, "aggregate view cannot index a CTA");
    }
    need(task.matrix_m == m && task.matrix_n == n && task.matrix_batch_count == batch &&
             task.scalar_flops == scalar &&
             static_cast<long double>(task.flop_count) == 2.L * m * n * d.k * batch + scalar &&
             task.charge_launch_overhead == (!task.kernel_expanded || task.kernel_block_index == 0),
         "task shape/work/launch charge differs from descriptor");
    const auto existing = kernel_reservations_.find(d.launch_id);
    if (existing != kernel_reservations_.end()) {
        const auto &reservation = existing->second;
        need(reservation.expanded && task.kernel_expanded &&
                 reservation.plan->descriptor_fingerprint == Core::kernel_launch_fingerprint(d) &&
                 reservation.stream_id == task.stream_id &&
                 reservation.request_id == task.request_id &&
                 reservation.model_execution_call_id == task.model_execution_call_id &&
                 !reservation.submitted_blocks.count(task.kernel_block_index),
             "duplicate or incompatible launch binding");
        p.kernel_plan = reservation.plan;
        p.kernel_start_ps = reservation.start_ps;
        p.kernel_finish_ps = reservation.finish_ps;
        p.execution.resource_lane = reservation.resource_lane;
    } else {
        p.kernel_plan = std::make_shared<const Core::KernelLaunchPlan>(Core::model_kernel_launch(
            d, profile_.kernel_hardware,
            {profile_.peak_tflops / profile_.service_scale,
             c.scalar_tflops / profile_.service_scale,
             profile_.memory_bandwidth_gbps / profile_.service_scale, compute, memory,
             profile_.launch_overhead_ps, c.memory_saturation_blocks}));
        for (const auto &curve : c.curves)
            need(curve.key != p.kernel_plan->identity,
                 "wave-model calibration needs an explicit new basis; legacy curves cannot be "
                 "applied");
        p.compute_lane = lane(compute_lane_available_ps_);
        p.memory_lane = lane(memory_lane_available_ps_);
        const auto stream = stream_available_ps_.find(task.stream_id);
        p.kernel_start_ps =
            std::max({task.ready_time_ps, compute_lane_available_ps_[p.compute_lane],
                      memory_lane_available_ps_[p.memory_lane],
                      stream == stream_available_ps_.end() ? 0 : stream->second});
        p.kernel_finish_ps = add(p.kernel_start_ps, p.kernel_plan->duration_ps);
        p.execution.resource_lane = "compute:" + std::to_string(p.compute_lane) +
                                    "+memory:" + std::to_string(p.memory_lane);
        p.new_kernel_launch = true;
    }
    p.compute_efficiency = compute;
    p.memory_efficiency = memory;
    p.service_scale = profile_.service_scale;
    p.matrix_algorithm = "explicit_tiled_gemm";
    p.efficiency_source = "kernel_wave_model_uncalibrated";
    const auto &plan = *p.kernel_plan;
    p.execution.task_id = task.task_id;
    p.execution.ready_time_ps = task.ready_time_ps;
    if (!task.kernel_expanded) {
        p.execution.start_time_ps = p.kernel_start_ps;
        p.execution.finish_time_ps = p.kernel_finish_ps;
        p.execution.compute_service_ps = plan.compute_ps;
        p.execution.memory_service_ps = plan.memory_ps;
    } else {
        // Model owns internal scheduling; stream ordering applies to the launch as a whole.
        const auto wave =
            std::upper_bound(plan.waves.begin(), plan.waves.end(), task.kernel_block_index,
                             [](uint64_t index, const auto &w) { return index < w.first_block; });
        need(wave != plan.waves.begin(), "CTA wave missing");
        const auto &w = *(wave - 1);
        need(task.kernel_block_index < w.first_block + w.block_count &&
                 task.kernel_block_index < count,
             "CTA wave index invalid");
        p.execution.start_time_ps = add(p.kernel_start_ps, w.begin_ps);
        p.execution.finish_time_ps = add(p.kernel_start_ps, w.end_ps);
        const auto local = task.kernel_block_index - w.first_block;
        // Additive demand attribution, not the sum of overlapping CTA wall-clock intervals.
        p.execution.compute_service_ps = share(w.compute_ps, local, w.block_count);
        p.execution.memory_service_ps = share(w.memory_ps, local, w.block_count);
    }
    need(task.ready_time_ps <= p.execution.start_time_ps,
         "late internal dependency invalidates reserved kernel plan");
    p.execution.contention_delay_ps = p.execution.start_time_ps - task.ready_time_ps;
    return Core::contract_success();
}
} // namespace TileSim::S4
