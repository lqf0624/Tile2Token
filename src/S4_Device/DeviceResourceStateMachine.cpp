#include "Core/TextSupport.h"
#include <sstream>
#include "Core/CalibrationProfiles.h"
#include "S4_Device/DeviceResourceStateMachine.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <set>

namespace TileSim {
namespace S4 {

namespace {

using TileSim::Core::ErrorCategory;
using TileSim::Core::ResourceFeedbackKind;
using TileSim::Core::StateOwner;

bool positive_ps(const double value, uint64_t &result) {
    result = 0;
    if (!std::isfinite(value)) {
        return false;
    }
    if (value <= 0.0) {
        return true;
    }
    const double rounded = std::ceil(value);
    if (static_cast<long double>(rounded) >
        static_cast<long double>(std::numeric_limits<uint64_t>::max())) {
        return false;
    }
    result = static_cast<uint64_t>(rounded);
    return true;
}

bool checked_add(const uint64_t left, const uint64_t right, uint64_t &result) {
    if (left > std::numeric_limits<uint64_t>::max() - right) {
        return false;
    }
    result = left + right;
    return true;
}

size_t earliest_lane(const std::vector<uint64_t> &availability) {
    return static_cast<size_t>(std::distance(
        availability.begin(), std::min_element(availability.begin(), availability.end())));
}

double shape_efficiency(const std::vector<uint64_t> &shape) {
    if (shape.empty()) {
        return 0.5;
    }
    uint64_t elements = 1;
    for (const uint64_t dimension : shape) {
        if (dimension == 0 || elements > std::numeric_limits<uint64_t>::max() / dimension) {
            return 0.0;
        }
        elements *= dimension;
    }
    double efficiency =
        elements >= 1'048'576 ? 1.0 : 0.55 + 0.45 * static_cast<double>(elements) / 1'048'576.0;
    if (shape.back() % 128 != 0) {
        efficiency *= 0.85;
    }
    return std::max(0.10, std::min(1.0, efficiency));
}

bool valid_profile(const DeviceResourceProfile &profile) {
    try {
        Core::validate_kernel_efficiency(profile.kernel_efficiency);
    } catch (...) {
        return false;
    }
    return std::isfinite(profile.peak_tflops) && profile.peak_tflops > 0.0 &&
           std::isfinite(profile.memory_bandwidth_gbps) && profile.memory_bandwidth_gbps > 0.0 &&
           std::isfinite(profile.copy_bandwidth_gbps) && profile.copy_bandwidth_gbps > 0.0 &&
           profile.compute_engines > 0 && profile.memory_engines > 0 && profile.copy_engines > 0 &&
           std::isfinite(profile.overlap_efficiency) && profile.overlap_efficiency >= 0.0 &&
           profile.overlap_efficiency <= 1.0 && std::isfinite(profile.service_scale) &&
           profile.service_scale > 0.0;
}

} // namespace

DeviceResourceStateMachine::DeviceResourceStateMachine(DeviceResourceProfile profile)
    : profile_(std::move(profile)),
      compute_lane_available_ps_(std::max<uint32_t>(1, profile_.compute_engines), 0),
      memory_lane_available_ps_(std::max<uint32_t>(1, profile_.memory_engines), 0),
      copy_lane_available_ps_(std::max<uint32_t>(1, profile_.copy_engines), 0) {}

TileSim::Core::ContractResult
DeviceResourceStateMachine::build_submission_plan(const DeviceResourceTask &task,
                                                  SubmissionPlan &plan) const noexcept {
    plan.effective_profile = profile_;
    if (profile_.schema_version != kDeviceResourceProfileSchemaVersion) {
        return TileSim::Core::contract_fail_closed(
            ErrorCategory::InvalidInput, "DEVICE_PROFILE_VERSION_UNSUPPORTED",
            "device resource profile version is unsupported", "profile.schema_version");
    }
    if (!valid_profile(profile_)) {
        return TileSim::Core::contract_fail_closed(
            ErrorCategory::InvalidInput, "DEVICE_PROFILE_INVALID",
            "device service rates and overlap efficiency must be finite and valid", "profile");
    }
    if (task.task_id.empty() || task.request_id.empty() || task.fragment_id.empty() ||
        task.model_execution_call_id.empty()) {
        return TileSim::Core::contract_fail_closed(
            ErrorCategory::InvalidInput, "DEVICE_TASK_IDENTITY_MISSING",
            "device tasks require task, request, fragment, and model-call identity", "task");
    }
    const bool source=!task.source_program_sha256.empty();
    const auto sha=[](const std::string& s){return s.size()==64 && s.find_first_not_of("0123456789abcdef")==std::string::npos;};
    if ((source && (!sha(task.source_program_sha256) || !sha(task.source_kernel_sha256) || task.source_operation_id.empty() ||
                    task.source_selection_id.empty() || task.source_operator_instance.empty() || task.source_operation_kind.empty() ||
                    !task.declared_service_ps || task.declared_service_ps>1000000000ULL || task.kernel_launch || task.performance_selection || task.charge_launch_overhead)) ||
        (!source && (task.declared_service_ps || task.kind==DeviceTaskKind::Control)))
        return Core::contract_fail_closed(ErrorCategory::InvalidInput,"DEVICE_SOURCE_COST_CONTRACT_INVALID","source service requires frozen identity, bounded cost and no second timing backend",task.task_id);
    const bool scoped_cost = !task.source_cost_profile_id.empty();
    const bool cost_metadata = scoped_cost || !task.source_cost_asset_id.empty() ||
        !task.source_cost_asset_sha256.empty() || !task.source_cost_source_mode.empty() ||
        !task.source_cost_source_id.empty() || !task.source_cost_run_id.empty() ||
        !task.source_cost_generation_method.empty() || !task.source_cost_service_origin.empty();
    if (cost_metadata && (!source || !scoped_cost || task.source_cost_asset_id.empty() ||
        !sha(task.source_cost_asset_sha256) || task.source_cost_source_id.empty() || task.source_cost_run_id.empty() ||
        task.source_cost_generation_method.empty() ||
        (task.source_cost_service_origin!="observed" && task.source_cost_service_origin!="inferred") ||
        (task.source_cost_source_mode!="synthetic_trace" && task.source_cost_source_mode!="real_trace" && task.source_cost_source_mode!="compatibility_harness_trace")))
        return Core::contract_fail_closed(ErrorCategory::InvalidInput,"DEVICE_SOURCE_PROFILE_IDENTITY_INVALID",
            "source cost provider requires complete source/evidence identity",task.task_id);
    if ((!task.source_cost_schema.empty() &&
         (task.source_cost_schema!="tilesim.source-kernel-cost.v2" || !scoped_cost)) ||
        (!task.source_cost_point_id.empty() && (task.source_cost_schema.empty() || task.source_cost_point_id!=task.source_operation_id)))
        return Core::contract_fail_closed(ErrorCategory::InvalidInput,"DEVICE_SOURCE_COORDINATE_IDENTITY_INVALID",
            "coordinate costs require their exact source operation and versioned profile",task.task_id);
    plan.uses_compute =
        task.kind == DeviceTaskKind::Compute || task.kind == DeviceTaskKind::ComputeAndMemory;
    plan.uses_memory =
        task.kind == DeviceTaskKind::Memory || task.kind == DeviceTaskKind::ComputeAndMemory;
    plan.uses_copy = task.kind == DeviceTaskKind::Copy;
    if (task.kernel_family == "workspace_init" &&
        (task.kind != DeviceTaskKind::Memory || task.flop_count != 0 ||
         task.scalar_flops != 0 || !task.memory_bytes || task.copy_bytes))
        return Core::contract_fail_closed(ErrorCategory::InvalidInput, "WORKSPACE_INIT_WORK_INVALID",
            "workspace initialization requires positive writes without arithmetic or copy work", task.task_id);
    if ((plan.uses_compute && (!std::isfinite(task.flop_count) || (task.flop_count < 0.0 || (task.flop_count==0 && !(source && task.source_operation_kind=="epilogue"))))) ||
        (plan.uses_memory && task.memory_bytes == 0) || (plan.uses_copy && task.copy_bytes == 0)) {
        return TileSim::Core::contract_fail_closed(
            ErrorCategory::InvalidInput, "DEVICE_TASK_SERVICE_MISSING",
            "device task service demand must match its task kind", "task");
    }
    if (submitted_task_ids_.count(task.task_id) != 0) {
        return TileSim::Core::contract_fail_closed(
            ErrorCategory::ContractViolation, "DEVICE_TASK_DUPLICATE",
            "device task identifiers must be unique", task.task_id);
    }

    if (task.kind == DeviceTaskKind::Copy && task.performance_selection)
        return Core::contract_fail_closed(ErrorCategory::UnsupportedFeature,
            "DEVICE_PROFILE_COPY_POINT_UNSUPPORTED", "DV-1 compute/memory point does not define copy service", task.task_id);

    if (task.kernel_launch && task.performance_selection)
        return Core::contract_fail_closed(ErrorCategory::UnsupportedFeature,
            "DEVICE_PROFILE_KERNEL_PLAN_UNSUPPORTED", "scoped residual cannot modify an immutable launch plan", task.task_id);
    if (task.kernel_launch) {
        try {
            return build_kernel_submission_plan(task, plan);
        } catch (const std::exception &e) {
            return Core::contract_fail_closed(ErrorCategory::InvalidInput,
                "KERNEL_EXECUTION_INVALID", e.what(), task.task_id);
        }
    }

    plan.effective_profile = profile_;
    if (task.performance_selection) {
        const auto& selection = *task.performance_selection;
        if (selection.input.m != task.matrix_m || selection.input.n != task.matrix_n ||
            selection.input.k != task.matrix_k ||
            (selection.input.operator_family != task.kernel_family &&
             selection.input.operator_family != task.operation_kind.substr(task.operation_kind.rfind("::") == std::string::npos ? 0 : task.operation_kind.rfind("::") + 2)))
            return Core::contract_fail_closed(ErrorCategory::InvalidInput,
                "DEVICE_PROFILE_TASK_SHAPE_MISMATCH", "selected point does not match task", task.task_id);
        auto applied = Core::apply_device_performance_profile(selection, plan.effective_profile);
        if (!applied.succeeded()) return applied;
    }
    const auto& effective = plan.effective_profile;
    const double efficiency = shape_efficiency(task.shape);
    if (efficiency == 0.0) {
        return TileSim::Core::contract_fail_closed(
            ErrorCategory::InvalidInput, "DEVICE_TASK_SHAPE_INVALID",
            "device task shape must contain non-zero dimensions without overflow", "task.shape");
    }

    uint64_t compute_service = 0, memory_service = 0, copy_service = 0;
    if (!std::isfinite(task.matrix_peak_tflops) || task.matrix_peak_tflops < 0 ||
        (task.matrix_peak_tflops != 0.0 && (task.kernel_variant_dtype != "fp8" ||
                                     !std::isfinite(task.scalar_flops) ||
                                     task.scalar_flops < 0 || task.scalar_flops > task.flop_count)))
        return Core::contract_fail_closed(ErrorCategory::InvalidInput, "DEVICE_TASK_DTYPE_RATE_INVALID",
                                          "matrix rate override requires an FP8 task", task.task_id);
    const double tensor_rate = task.matrix_peak_tflops != 0.0 ? task.matrix_peak_tflops : profile_.peak_tflops;
    double compute_ps = task.matrix_peak_tflops != 0.0
        ? (task.flop_count - task.scalar_flops) / (tensor_rate * efficiency) +
              task.scalar_flops / (profile_.peak_tflops * efficiency)
        : task.flop_count / (profile_.peak_tflops * efficiency);
    double memory_ps = static_cast<double>(task.memory_bytes) * 1000.0 /
                       (profile_.memory_bandwidth_gbps * efficiency);
    plan.compute_efficiency = plan.memory_efficiency = efficiency;
    if (task.kernel_family == "moe_grouped_matmul") {
        plan.efficiency_source = "uncalibrated_grouped_shape";
        plan.matrix_algorithm = "grouped_gemm";
    }
    if (task.grouped_efficiency_override &&
        (task.kernel_family != "moe_grouped_matmul" || task.grouped_efficiency_profile_id.empty() ||
         !task.grouped_efficiency_override->enabled || !task.grouped_efficiency_override->curves.empty()))
        return Core::contract_fail_closed(ErrorCategory::InvalidInput, "DEVICE_GROUPED_EFFICIENCY_INVALID",
                                          "grouped efficiency requires a portable grouped GEMM scope", task.task_id);
    const bool scoped_grouped = task.grouped_efficiency_override && !task.performance_selection;
    const auto &c = scoped_grouped ? *task.grouped_efficiency_override : profile_.kernel_efficiency;
    if (c.enabled && !plan.uses_copy && !source) {
        try {
            Core::validate_kernel_efficiency(c);
        } catch (...) {
            return Core::contract_fail_closed(ErrorCategory::InvalidInput,
                                              "KERNEL_EFFICIENCY_INVALID",
                                              "invalid kernel efficiency profile", "profile");
        }
        if ((!c.curves.empty() && (c.target_profile_id != profile_.profile_id ||
                                   c.target_peak_tflops != profile_.peak_tflops ||
                                   c.target_memory_GBps != profile_.memory_bandwidth_gbps ||
                                   c.target_launch_ps != profile_.launch_overhead_ps)) ||
            !std::isfinite(task.scalar_flops) || task.scalar_flops < 0 ||
            task.scalar_flops > task.flop_count)
            return Core::contract_fail_closed(
                ErrorCategory::InvalidInput, "KERNEL_EFFICIENCY_TARGET_OR_TASK_INVALID",
                "kernel target or scalar demand mismatch", task.task_id);
        const auto ceil_div = [](uint64_t x, uint64_t y) -> double {
            return std::ceil(static_cast<double>(x) / static_cast<double>(y));
        };
        double compute_factor = c.compute_efficiency, memory_factor = c.memory_efficiency;
        const auto sep = task.operation_kind.rfind("::");
        const auto op =
            sep == std::string::npos ? task.operation_kind : task.operation_kind.substr(sep + 2);
        auto factors = c.kernel_factors.find(op);
        if (factors == c.kernel_factors.end())
            factors = c.kernel_factors.find(task.kernel_family);
        if (factors != c.kernel_factors.end()) {
            compute_factor = factors->second.compute;
            memory_factor = factors->second.memory;
        }
        double utilization = 1, blocks = static_cast<double>(c.compute_units);
        double matrix_rate = tensor_rate;
        if (task.kernel_family == "matmul" || task.kernel_family == "moe_grouped_matmul") {
            if (!task.matrix_m || !task.matrix_n || !task.matrix_k || !task.matrix_batch_count)
                return Core::contract_fail_closed(
                    ErrorCategory::InvalidInput, "KERNEL_SHAPE_INVALID",
                    "matmul requires M/N/K and a positive batch count", task.task_id);
            // Kernel selection is workload/engine dependent; an explicit profile may
            // override the portable small-row fallback for each matrix operation.
            const auto algorithm = c.gemv_max_rows_by_operation.find(op);
            const uint64_t gemv_max_rows = algorithm == c.gemv_max_rows_by_operation.end()
                                               ? 4
                                               : algorithm->second;
            if (task.matrix_peak_tflops == 0.0 && task.kernel_family != "moe_grouped_matmul" && task.matrix_m <= gemv_max_rows) {
                plan.matrix_algorithm = "gemv";
                matrix_rate = c.scalar_tflops;
                // A scalar block covers one N tile of each independent small-row matrix.
                blocks = ceil_div(task.matrix_n, c.tile_n) *
                         static_cast<double>(task.matrix_batch_count);
            } else {
                plan.matrix_algorithm = task.kernel_family == "moe_grouped_matmul" ? "grouped_gemm" : "gemm";
                const double padded_m =
                    ceil_div(task.matrix_m, c.tile_m) * static_cast<double>(c.tile_m);
                const double padded_n =
                    ceil_div(task.matrix_n, c.tile_n) * static_cast<double>(c.tile_n);
                const double padded_k =
                    ceil_div(task.matrix_k, c.tile_k) * static_cast<double>(c.tile_k);
                utilization = (task.kernel_family == "moe_grouped_matmul" ? 1.0 :
                               static_cast<double>(task.matrix_m) / padded_m) *
                              (static_cast<double>(task.matrix_n) / padded_n) *
                              (static_cast<double>(task.matrix_k) / padded_k);
                // Batch matrices add independent blocks, not additional FLOPs or padding.
                blocks = (task.kernel_family == "moe_grouped_matmul" ? 1.0 :
                          ceil_div(task.matrix_m, c.tile_m)) * ceil_div(task.matrix_n, c.tile_n) *
                         static_cast<double>(task.matrix_batch_count);
            }
        } else if (task.kernel_family == "attention_prefill" || task.kernel_family == "attention_decode" ||
                   task.kernel_family == "attention_mixed" ||
                   task.kernel_family == "attention_splitkv_partial" || task.kernel_family == "attention_splitkv_combine") {
            if (!task.attention_blocks)
                return Core::contract_fail_closed(
                    ErrorCategory::InvalidInput, "KERNEL_SHAPE_INVALID",
                    "attention requires parallel block count", task.task_id);
            blocks = static_cast<double>(task.attention_blocks);
            if (task.kernel_family == "attention_decode" || task.kernel_family == "attention_splitkv_combine")
                matrix_rate = c.scalar_tflops;
        } else if (task.kernel_family != "elementwise" && task.kernel_family != "workspace_init") {
            return Core::contract_fail_closed(
                ErrorCategory::UnsupportedFeature, "KERNEL_FAMILY_UNSUPPORTED",
                "portable model requires a known kernel family", task.task_id);
        }
        const double units = static_cast<double>(c.compute_units);
        const double waves = blocks / (std::ceil(blocks / units) * units);
        plan.compute_efficiency = compute_factor * utilization * waves;
        const auto family_saturation = c.memory_saturation_blocks_by_family.find(task.kernel_family);
        const uint64_t saturation = family_saturation == c.memory_saturation_blocks_by_family.end()
                                        ? c.memory_saturation_blocks : family_saturation->second;
        const double memory_saturation = saturation ? static_cast<double>(saturation) : units;
        // The dense operator charges one read of K x N regardless of M.
        // Count independent weight strips for the bandwidth bound. Extra M
        // tiles still affect compute waves and the activation byte demand.
        const bool shared_weights = c.decode_weight_columns && task.kernel_family == "matmul" &&
            task.kernel_key.find("/decode/operator-v1/") != std::string::npos;
        const double memory_blocks = shared_weights
            ? ceil_div(task.matrix_n, c.tile_n) * static_cast<double>(task.matrix_batch_count)
            : blocks;
        plan.memory_efficiency = memory_factor * std::min(1.0, memory_blocks / memory_saturation);
        const auto family_launch = c.launch_overhead_ps_by_family.find(task.kernel_family);
        if (!task.performance_selection && family_launch != c.launch_overhead_ps_by_family.end())
            plan.effective_profile.launch_overhead_ps = family_launch->second;
        compute_ps =
            (task.flop_count - task.scalar_flops) / (matrix_rate * plan.compute_efficiency) +
            task.scalar_flops / (c.scalar_tflops * compute_factor * waves);
        memory_ps = static_cast<double>(task.memory_bytes) * 1000.0 /
                    (profile_.memory_bandwidth_gbps * plan.memory_efficiency);
        plan.efficiency_source = task.kernel_family == "moe_grouped_matmul"
            ? "uncalibrated_grouped_portable" : "portable_kernel_estimate";
        const bool unadmitted_fused_variant = task.kernel_key.find("/vllm06-fused-tp1/") != std::string::npos;
        if (unadmitted_fused_variant)
            plan.efficiency_source = task.kernel_family == "moe_grouped_matmul"
                ? "uncalibrated_grouped_portable" : "uncalibrated_fused_portable";
        for (const auto &curve : c.curves) {
            // BM/histogram alone is not a full tuning/engine identity. Until
            // BN/BK/warps/stages are in the formal contract, no fused curve is admissible.
            if (unadmitted_fused_variant) continue;
            if (curve.key != task.kernel_key || task.kernel_size < curve.points.front().size ||
                task.kernel_size > curve.points.back().size)
                continue;
            const auto hi = std::lower_bound(
                curve.points.begin(), curve.points.end(), task.kernel_size,
                [](const auto &point, uint64_t size) { return point.size < size; });
            if (hi->size == task.kernel_size) {
                plan.service_offset_ps = hi->reference_service_ps * (hi->service_scale - 1);
                plan.efficiency_source = "kernel_calibration_exact";
            } else {
                const auto &lo = *(hi - 1);
                const double weight = static_cast<double>(task.kernel_size - lo.size) /
                                      static_cast<double>(hi->size - lo.size);
                const double low_offset = lo.reference_service_ps * (lo.service_scale - 1);
                plan.service_offset_ps =
                    low_offset +
                    weight * (hi->reference_service_ps * (hi->service_scale - 1) - low_offset);
                plan.efficiency_source = "kernel_calibration_interpolated";
            }
            plan.calibration_source = curve.source;
            break;
        }
    }
    // Profile rates are aggregate device budgets, not rates duplicated per lane.
    // Fixed equal partitions conserve capacity without retroactively rescheduling tasks.
    compute_ps *= profile_.compute_engines;
    memory_ps *= profile_.memory_engines;
    if (task.performance_selection) {
        const auto& point = task.performance_selection->point;
        compute_ps = point.compute_service_ps;
        memory_ps = point.memory_service_ps;
        // A resource with zero measured service does not occupy a lane.
        // The task still carries its declared demand for attribution.
        plan.uses_compute = plan.uses_compute && compute_ps > 0;
        plan.uses_memory = plan.uses_memory && memory_ps > 0;
        if (!plan.uses_compute && !plan.uses_memory)
            return Core::contract_fail_closed(
                ErrorCategory::InvalidInput, "DEVICE_PROFILE_SERVICE_INAPPLICABLE",
                "the selected point has no service on a resource requested by this task",
                task.task_id);
        plan.service_offset_ps = 0;
        plan.efficiency_source = "device_performance_profile";
        plan.calibration_source = task.performance_selection->evidence.asset_id;
    }
    if(source){
        compute_ps=static_cast<double>(task.declared_service_ps);memory_ps=static_cast<double>(task.declared_service_ps);
        plan.compute_efficiency=plan.memory_efficiency=1;plan.efficiency_source=task.source_cost_profile_id.empty()?"tilelang_declared_cost_uncalibrated":"tilelang_source_scoped_point_unverified";
    }
    compute_ps *= source?1:effective.service_scale;
    memory_ps *= source?1:effective.service_scale;
    if (!c.curves.empty() && (profile_.compute_engines != 1 || profile_.memory_engines != 1))
        return Core::contract_fail_closed(ErrorCategory::UnsupportedFeature,
            "PARTITIONED_DEVICE_CALIBRATION_UNSUPPORTED",
            "whole-device calibration offsets cannot be reused for partitioned lanes", task.task_id);
    const bool service_time_valid =
        (!plan.uses_compute || positive_ps(compute_ps, compute_service)) &&
        (!plan.uses_memory || positive_ps(memory_ps, memory_service)) &&
        (!plan.uses_copy ||
         positive_ps(static_cast<double>(task.copy_bytes) * 1000.0 * profile_.copy_engines /
                         profile_.copy_bandwidth_gbps * effective.service_scale,
                     copy_service));
    if (!service_time_valid) {
        return TileSim::Core::contract_fail_closed(
            ErrorCategory::InvalidInput, "DEVICE_TIMELINE_OVERFLOW",
            "device service time exceeds the uint64 simulation timeline", task.task_id);
    }

    plan.compute_lane = earliest_lane(compute_lane_available_ps_);
    plan.memory_lane = earliest_lane(memory_lane_available_ps_);
    plan.copy_lane = earliest_lane(copy_lane_available_ps_);
    const auto stream_it = stream_available_ps_.find(task.stream_id);
    const uint64_t stream_available =
        stream_it == stream_available_ps_.end() ? 0 : stream_it->second;
    uint64_t start_time = std::max(task.ready_time_ps, stream_available);
    std::string lane;
    if (plan.uses_compute) {
        start_time = std::max(start_time, compute_lane_available_ps_[plan.compute_lane]);
        lane += "compute:" + std::to_string(plan.compute_lane);
    }
    if (plan.uses_memory) {
        start_time = std::max(start_time, memory_lane_available_ps_[plan.memory_lane]);
        if (!lane.empty()) {
            lane += "+";
        }
        lane += "memory:" + std::to_string(plan.memory_lane);
    }
    if (plan.uses_copy) {
        start_time = std::max(start_time, copy_lane_available_ps_[plan.copy_lane]);
        lane = "copy:" + std::to_string(plan.copy_lane);
    }

    if(task.kind==DeviceTaskKind::Control)lane="control";
    uint64_t service_time = copy_service;
    if (plan.uses_compute && plan.uses_memory) {
        uint64_t combined_service = 0;
        if (!checked_add(compute_service, memory_service, combined_service)) {
            return TileSim::Core::contract_fail_closed(
                ErrorCategory::InvalidInput, "DEVICE_TIMELINE_OVERFLOW",
                "combined device service exceeds the uint64 simulation timeline", task.task_id);
        }
        if (c.enabled && !task.performance_selection && task.allow_compute_memory_overlap) {
            service_time = std::max(compute_service, memory_service);
        } else if (task.allow_compute_memory_overlap) {
            const uint64_t overlapped = std::min(compute_service, memory_service);
            const uint64_t saved = static_cast<uint64_t>(
                std::floor(static_cast<double>(overlapped) * effective.overlap_efficiency));
            service_time = combined_service - saved;
        } else {
            service_time = combined_service;
        }
    } else if (plan.uses_compute) {
        service_time = compute_service;
    } else if (plan.uses_memory) {
        service_time = memory_service;
    }
    const double adjusted_service = static_cast<double>(service_time) + plan.service_offset_ps;
    if (service_time > 0)
        plan.service_scale = adjusted_service / static_cast<double>(service_time);
    if (c.enabled && !source && (adjusted_service <= 0 || !positive_ps(adjusted_service, service_time)))
        return Core::contract_fail_closed(ErrorCategory::InvalidInput, "DEVICE_TIMELINE_OVERFLOW",
                                          "kernel correction exceeds timeline", task.task_id);
    if(source)service_time=task.declared_service_ps;
    service_time = std::max<uint64_t>(1, service_time);
    uint64_t service_with_launch = 0;
    uint64_t finish_time = 0;
    if (!checked_add(service_time, task.charge_launch_overhead ? effective.launch_overhead_ps : 0,
                     service_with_launch) ||
        !checked_add(start_time, service_with_launch, finish_time)) {
        return TileSim::Core::contract_fail_closed(
            ErrorCategory::InvalidInput, "DEVICE_TIMELINE_OVERFLOW",
            "device completion time exceeds the uint64 simulation timeline", task.task_id);
    }
    plan.execution = {task.task_id,    lane,           task.ready_time_ps,
                      start_time,      finish_time,    start_time - task.ready_time_ps,
                      compute_service, memory_service, copy_service};
    return TileSim::Core::contract_success();
}

TileSim::Core::ContractResult
DeviceResourceStateMachine::preflight_submit(const DeviceResourceTask &task) const noexcept {
    SubmissionPlan plan;
    return build_submission_plan(task, plan);
}

DeviceResourceStepResult
DeviceResourceStateMachine::submit(const DeviceResourceTask &task) noexcept {
    DeviceResourceStepResult output;
    SubmissionPlan plan;
    output.result = build_submission_plan(task, plan);
    if (!output.result.succeeded()) {
        return output;
    }

    if (plan.uses_compute && (!plan.kernel_plan || plan.new_kernel_launch)) {
        compute_lane_available_ps_[plan.compute_lane] = plan.kernel_plan ? plan.kernel_finish_ps
                                                                       : plan.execution.finish_time_ps;
    }
    if (plan.uses_memory && (!plan.kernel_plan || plan.new_kernel_launch)) {
        memory_lane_available_ps_[plan.memory_lane] = plan.kernel_plan ? plan.kernel_finish_ps
                                                                     : plan.execution.finish_time_ps;
    }
    if (plan.uses_copy) {
        copy_lane_available_ps_[plan.copy_lane] = plan.execution.finish_time_ps;
    }
    if (!plan.kernel_plan || plan.new_kernel_launch)
        stream_available_ps_[task.stream_id] = plan.kernel_plan ? plan.kernel_finish_ps
                                                              : plan.execution.finish_time_ps;
    if (plan.kernel_plan) {
        if (plan.new_kernel_launch) {
            KernelReservation reservation;
            reservation.descriptor = task.kernel_launch;
            reservation.plan = plan.kernel_plan;
            reservation.stream_id = task.stream_id;
            reservation.resource_lane = plan.execution.resource_lane;
            reservation.request_id = task.request_id;
            reservation.model_execution_call_id = task.model_execution_call_id;
            reservation.expanded = task.kernel_expanded;
            reservation.start_ps = plan.kernel_start_ps;
            reservation.finish_ps = plan.kernel_finish_ps;
            kernel_reservations_.emplace(task.kernel_launch->launch_id, std::move(reservation));
        }
        kernel_reservations_.at(task.kernel_launch->launch_id).submitted_blocks.insert(task.kernel_block_index);
    }

    output.execution = plan.execution;
    executions_.push_back(output.execution);
    submitted_task_ids_.insert(task.task_id);

    output.operation.contract.header.contract_kind = "resource_operation";
    output.operation.contract.header.object_id = task.task_id;
    output.operation.contract.operation_id = task.task_id;
    output.operation.contract.fragment_id = task.fragment_id;
    output.operation.contract.resource_kind = "device";
    output.operation.contract.bytes = task.memory_bytes + task.copy_bytes;
    output.operation.owner = StateOwner::DevicePerformanceModel;
    output.operation.operation_kind = to_string(task.kind);
    output.operation.state = "completed";
    // Standalone device submissions must still carry a stable resource owner.
    // Hosted S7 execution replaces this trace-scoped value with the runtime
    // request ID when it appends the operation to the report.
    output.operation.attributes["resource_owner_request_id"] = task.request_id;
    output.operation.attributes["request_id"] = task.request_id;
    output.operation.attributes["data_request_id"] = task.request_id;
    output.operation.start_time_ps = output.execution.start_time_ps;
    output.operation.completion_time_ps = output.execution.finish_time_ps;
    output.operation.attributes["launch_overhead_ps"] =
        std::to_string(task.charge_launch_overhead ? plan.effective_profile.launch_overhead_ps : 0);
    output.operation.attributes["profile_id"] = (task.performance_selection ? plan.effective_profile : profile_).profile_id;
    if (task.performance_selection) {
        output.operation.attributes["profile_point_id"] = task.performance_selection->point.point_id;
        output.operation.attributes["profile_operator_family"] = task.performance_selection->input.operator_family;
        if (!task.performance_selection->input.execution_signature.empty())
            output.operation.attributes["profile_execution_signature"] = task.performance_selection->input.execution_signature;
        output.operation.attributes["profile_sequence_length"] = std::to_string(task.performance_selection->input.sequence_length);
        output.operation.attributes["profile_batch"] = std::to_string(task.performance_selection->input.batch);
        output.operation.attributes["profile_tp_degree"] = std::to_string(task.performance_selection->input.tp);
        output.operation.attributes["profile_ep_degree"] = std::to_string(task.performance_selection->input.ep);
        output.operation.attributes["profile_residual_scale"] = std::to_string(task.performance_selection->point.service_scale);
    }
    output.operation.attributes["execution_tp_degree"] = std::to_string(task.tensor_parallel_degree);
    output.operation.attributes["execution_ep_degree"] = std::to_string(task.expert_parallel_degree);
    output.operation.attributes["profile_scope_fallback_reason"] = task.performance_profile_fallback_reason;
    output.operation.attributes["profile_selection"] = (task.performance_selection ? plan.effective_profile : profile_).profile_selection;
    output.operation.attributes["calibration_basis"] = (task.performance_selection ? plan.effective_profile : profile_).calibration_basis;
    output.operation.attributes["calibration_asset_id"] = (task.performance_selection ? plan.effective_profile : profile_).calibration_asset_id;
    output.operation.attributes["calibration_asset_sha256"] = (task.performance_selection ? plan.effective_profile : profile_).calibration_asset_sha256;
    output.operation.attributes["profile_source_id"] = (task.performance_selection ? plan.effective_profile : profile_).profile_source_id;
    output.operation.attributes["profile_generation_path"] = (task.performance_selection ? plan.effective_profile : profile_).profile_generation_path;
    output.operation.attributes["profile_source_mode"] =
        Core::to_string((task.performance_selection ? plan.effective_profile : profile_).provenance.source_mode);
    output.operation.attributes["profile_calibration_level"] =
        Core::to_string((task.performance_selection ? plan.effective_profile : profile_).provenance.calibration_level);
    output.operation.attributes["profile_claim_scope"] =
        (task.performance_selection ? plan.effective_profile : profile_).profile_claim_scope;
    output.operation.attributes["resource_lane"] = output.execution.resource_lane;
    output.operation.attributes["stream_id"] = task.stream_id;
    output.operation.attributes["placement_id"] = task.placement_id;
    output.operation.attributes["operation_kind"] = task.operation_kind;
    output.operation.attributes["kernel_view"] = !task.source_program_sha256.empty()?"source_operations":task.kernel_expanded ? "expanded" : "aggregate";
    if(!task.source_program_sha256.empty()){
        auto& a=output.operation.attributes;
        a["contention_delay_ps"]=std::to_string(output.execution.contention_delay_ps);
        a["source_program_sha256"]=task.source_program_sha256;a["source_kernel_sha256"]=task.source_kernel_sha256;
        a["source_operation_id"]=task.source_operation_id;a["source_operation_kind"]=task.source_operation_kind;
        a["source_selection_id"]=task.source_selection_id;a["source_operator_instance"]=task.source_operator_instance;
        a["declared_service_ps"]=std::to_string(task.declared_service_ps);a["source_cost_scope"]="declared_uncalibrated_not_compiled_gpu_timing";
        a["profile_selection"]="source_declared_cost";a["profile_claim_scope"]="exploratory";
        a["profile_calibration_level"]="uncalibrated";a["profile_source_mode"]="synthetic_trace";
        a["calibration_basis"]="declared_source_cost";a["calibration_asset_id"]="";a["calibration_asset_sha256"]="";
        if (!task.source_cost_profile_id.empty()) {
            a["source_cost_profile_id"]=task.source_cost_profile_id;
            a["profile_selection"]="source_scoped_point";
            a["source_cost_scope"]="source_variant_operation_costs_unverified_evidence";
            a["calibration_basis"]="source_kernel_cost.v1";
            if(!task.source_cost_schema.empty()) {
                a["source_cost_schema"]=task.source_cost_schema;
                a["source_cost_point_id"]=task.source_cost_point_id;
                a["profile_selection"]=task.source_cost_point_id.empty()?"source_coordinate_default":"source_coordinate_point";
                a["source_cost_scope"]="source_variant_exact_coordinates_unverified_evidence";
                a["calibration_basis"]="source_kernel_cost.v2";
            }
            a["calibration_asset_id"]=task.source_cost_asset_id;
            a["calibration_asset_sha256"]=task.source_cost_asset_sha256;
            a["profile_source_id"]=task.source_cost_source_id;
            a["source_cost_physical_run_id"]=task.source_cost_run_id;
            a["profile_generation_path"]=task.source_cost_generation_method;
            a["source_cost_service_origin"]=task.source_cost_service_origin;
            a["source_cost_observed_fields"]=task.source_cost_service_origin=="observed"?"[\"service_ps\"]":"[]";
            a["source_cost_inferred_fields"]=task.source_cost_service_origin=="inferred"?"[\"service_ps\"]":"[]";
            a["profile_source_mode"]=task.source_cost_source_mode;
            a["profile_claim_scope"]=task.source_cost_source_mode=="real_trace" ? "awaiting_calibration" : "synthetic_consistency";
        }
        a["source_control_service_ps"]=task.kind==DeviceTaskKind::Control?std::to_string(task.declared_service_ps):"0";
    }
    if (task.grouped_efficiency_override && !task.performance_selection)
        output.operation.attributes["grouped_efficiency_profile_id"] = task.grouped_efficiency_profile_id;
    if(!task.kernel_variant_dtype.empty())output.operation.attributes["kernel_variant_dtype"]=task.kernel_variant_dtype;
    if (task.matrix_peak_tflops != 0.0)
        output.operation.attributes["matrix_peak_tflops"] = std::to_string(task.matrix_peak_tflops);
    output.operation.attributes["kernel_strategy"] = !task.source_program_sha256.empty()?"tilelang_source":task.kernel_launch ? "explicit" : "opaque";
    if (plan.kernel_plan) {
        const auto &d = *task.kernel_launch;
        const auto &s = d.strategy;
        const auto &k = *plan.kernel_plan;
        auto &a = output.operation.attributes;
        a["kernel_launch_id"] = d.launch_id;
        a["kernel_implementation_id"] = s.implementation_id;
        a["kernel_strategy_source"] = s.source;
        a["kernel_configuration"] = Core::kernel_strategy_identity(s);
        a["kernel_dtype"] = s.dtype;
        a["kernel_accumulator_dtype"] = s.accumulator_dtype;
        a["kernel_threads"] = std::to_string(s.threads);
        a["kernel_pipeline_stages"] = std::to_string(s.pipeline_stages);
        a["kernel_shared_bytes"] = std::to_string(s.shared_bytes);
        a["kernel_registers_per_thread"] = std::to_string(s.registers_per_thread);
        a["kernel_tile_shape"] = "[" + std::to_string(s.tile_m) + "," + std::to_string(s.tile_n) + "," + std::to_string(s.tile_k) + "]";
        a["kernel_memory_policy"] = s.memory_policy;
        if (s.layered_memory) {
            a["kernel_memory_timing"] = "layered_bandwidth";
            a["kernel_cache_state"] = s.layered_memory->cache_state;
        }
        a["kernel_block_count"] = std::to_string(k.block_count);
        a["kernel_wave_count"] = std::to_string(k.waves.size());
        a["kernel_resident_blocks_per_unit"] = std::to_string(k.resident_blocks_per_unit);
        a["kernel_launch_begin_ps"] = std::to_string(plan.kernel_start_ps);
        a["kernel_launch_end_ps"] = std::to_string(plan.kernel_finish_ps);
        a["kernel_modeled_memory_bytes"] = std::to_string(k.modeled_memory_bytes);
        uint64_t attributed_service = plan.kernel_finish_ps - plan.kernel_start_ps;
        if (task.kernel_expanded) {
            const auto wave = std::upper_bound(
                k.waves.begin(), k.waves.end(), task.kernel_block_index,
                [](uint64_t index, const auto &w) { return index < w.first_block; });
            const auto &w = *(wave - 1);
            const auto duration = w.end_ps - w.begin_ps;
            const auto local = task.kernel_block_index - w.first_block;
            attributed_service = duration / w.block_count + (local < duration % w.block_count);
        }
        a["kernel_service_attribution_ps"] = std::to_string(attributed_service);
        a["memory_bytes_basis"] = "operator_logical_demand_attribution";

        a["kernel_timing_evidence"] = "modeled_synchronized_waves_not_measured_cta_timing";
        a["kernel_block_index"] = std::to_string(task.kernel_block_index);
        a["kernel_grid"] = "[" + std::to_string(1 + (d.n - 1) / s.tile_n) + "," +
                           std::to_string(1 + (d.m - 1) / s.tile_m) + "," + std::to_string(d.batch_count) + "]";
        a["kernel_launch_queue_delay_ps"] = std::to_string(
            plan.kernel_start_ps > task.ready_time_ps ? plan.kernel_start_ps - task.ready_time_ps : 0);
        a["kernel_internal_wait_ps"] = std::to_string(output.execution.start_time_ps - plan.kernel_start_ps);
    }
    output.operation.attributes["kernel_family"] = task.kernel_family;
    output.operation.attributes["matrix_algorithm"] = plan.matrix_algorithm;
    output.operation.attributes["kernel_key"] = task.kernel_key;
    output.operation.attributes["kernel_size"] = std::to_string(task.kernel_size);
    output.operation.attributes["attention_blocks"] = std::to_string(task.attention_blocks);
    output.operation.attributes["matrix_m"] = std::to_string(task.matrix_m);
    output.operation.attributes["matrix_n"] = std::to_string(task.matrix_n);
    output.operation.attributes["matrix_k"] = std::to_string(task.matrix_k);
    output.operation.attributes["efficiency_source"] = plan.efficiency_source;
    output.operation.attributes["compute_efficiency"] = std::to_string(plan.compute_efficiency);
    output.operation.attributes["memory_efficiency"] = std::to_string(plan.memory_efficiency);
    output.operation.attributes["service_scale"] = std::to_string(plan.service_scale);
    output.operation.attributes["service_offset_ps"] = std::to_string(plan.service_offset_ps);
    output.operation.attributes["calibration_source"] = plan.calibration_source;
    output.operation.attributes["compute_service_ps"] =
        std::to_string(output.execution.compute_service_ps);
    output.operation.attributes["memory_service_ps"] =
        std::to_string(output.execution.memory_service_ps);
    output.operation.attributes["scalar_flops"] = std::to_string(task.scalar_flops);
    output.operation.attributes["matrix_m"] = std::to_string(task.matrix_m);
    output.operation.attributes["matrix_n"] = std::to_string(task.matrix_n);
    output.operation.attributes["matrix_k"] = std::to_string(task.matrix_k);
    output.operation.attributes["matrix_batch_count"] = std::to_string(task.matrix_batch_count);
    output.operation.attributes["reduction_begin"] = std::to_string(task.reduction_begin);
    output.operation.attributes["reduction_end"] = std::to_string(task.reduction_end);

    output.completion_feedback = {ResourceFeedbackKind::OperationCompleted,
                                  task.request_id,
                                  task.fragment_id,
                                  task.model_execution_call_id,
                                  task.task_id,
                                  output.execution.finish_time_ps,
                                  false,
                                  output.execution.contention_delay_ps == 0
                                      ? "device_task_completed"
                                      : "device_task_completed_after_contention"};
    output.result = TileSim::Core::contract_success();
    return output;
}

TileSim::Core::ResourceInvariantReport
DeviceResourceStateMachine::check_invariants(bool require_complete_kernels) const noexcept {
    TileSim::Core::ResourceInvariantReport report;
    if (profile_.schema_version != kDeviceResourceProfileSchemaVersion ||
        !valid_profile(profile_)) {
        report.result = TileSim::Core::contract_fail_closed(
            ErrorCategory::InvalidInput, "DEVICE_PROFILE_INVARIANT_FAILED",
            "device profile must remain versioned with finite service rates and overlap",
            "profile");
        return report;
    }
    std::set<std::string> task_ids;
    for (const auto &execution : executions_) {
        if (submitted_task_ids_.size() != executions_.size() ||
            submitted_task_ids_.count(execution.task_id) == 0 ||
            !task_ids.insert(execution.task_id).second ||
            execution.finish_time_ps < execution.start_time_ps ||
            execution.start_time_ps < execution.ready_time_ps ||
            execution.contention_delay_ps != execution.start_time_ps - execution.ready_time_ps ||
            execution.resource_lane.empty()) {
            report.result = TileSim::Core::contract_fail_closed(
                ErrorCategory::ContractViolation, "DEVICE_EXECUTION_INVARIANT_FAILED",
                "device executions must preserve identity, readiness, and time order",
                execution.task_id);
            return report;
        }
    }
    report.owned_object_count = executions_.size();
    for (const auto &[id, reservation] : kernel_reservations_) {
        if (!reservation.plan || reservation.finish_ps < reservation.start_ps ||
            reservation.finish_ps - reservation.start_ps != reservation.plan->duration_ps ||
            reservation.submitted_blocks.size() > (reservation.expanded ? reservation.plan->block_count : 1) ||
            (require_complete_kernels && reservation.submitted_blocks.size() !=
                 (reservation.expanded ? reservation.plan->block_count : 1))) {
            report.result = Core::contract_fail_closed(ErrorCategory::ContractViolation,
                "KERNEL_RESERVATION_INVARIANT_FAILED", "invalid immutable launch reservation", id);
            return report;
        }
    }
    report.result = TileSim::Core::contract_success();
    return report;
}

const std::vector<DeviceTaskExecution> &DeviceResourceStateMachine::executions() const noexcept {
    return executions_;
}

void DeviceResourceStateMachine::validate_snapshot_executions(const std::vector<DeviceTaskExecution>& expected,
                                                               const std::map<std::string,std::string>& streams) const {
    const auto need=[](bool ok){if(!ok)throw std::runtime_error("TILELANG_JOINT_DEVICE_RESERVATION_MISMATCH");};
    need(kernel_reservations_.empty() && executions_.size()==expected.size());
    std::vector<uint64_t> compute(compute_lane_available_ps_.size()),memory(memory_lane_available_ps_.size()),copy(copy_lane_available_ps_.size());
    std::map<std::string,uint64_t> stream_ends;std::unordered_set<std::string> ids;
    const auto lane=[&](const std::string& name,const std::string& prefix,std::vector<uint64_t>& ends,uint64_t finish){
        const auto pos=name.find(prefix);if(pos==std::string::npos)return;
        const auto begin=pos+prefix.size(),end=name.find('+',begin);const auto token=name.substr(begin,end-begin);
        need(!token.empty() && token.find_first_not_of("0123456789")==std::string::npos);const auto index=std::stoull(token);need(index<ends.size());ends[index]=std::max(ends[index],finish);
    };
    for(size_t i=0;i<expected.size();++i){const auto& a=executions_[i];const auto& b=expected[i];
        need(a.task_id==b.task_id && a.resource_lane==b.resource_lane && a.ready_time_ps==b.ready_time_ps && a.start_time_ps==b.start_time_ps && a.finish_time_ps==b.finish_time_ps &&
             a.contention_delay_ps==b.contention_delay_ps && a.compute_service_ps==b.compute_service_ps && a.memory_service_ps==b.memory_service_ps && a.copy_service_ps==b.copy_service_ps && ids.insert(a.task_id).second);
        lane(a.resource_lane,"compute:",compute,a.finish_time_ps);lane(a.resource_lane,"memory:",memory,a.finish_time_ps);lane(a.resource_lane,"copy:",copy,a.finish_time_ps);
        need(streams.count(a.task_id));auto& end=stream_ends[streams.at(a.task_id)];end=std::max(end,a.finish_time_ps);
    }
    need(ids==submitted_task_ids_ && compute==compute_lane_available_ps_ && memory==memory_lane_available_ps_ && copy==copy_lane_available_ps_ && stream_ends==stream_available_ps_);
}

std::string DeviceResourceStateMachine::boundary_state_json() const {
    if (!kernel_reservations_.empty())
        throw std::invalid_argument("BOUNDARY_KERNEL_PRIVATE_STATE_UNSUPPORTED");
    std::ostringstream out;
    out << "{\"compute_lanes\":[";
    const auto array = [&](const auto &values) { bool first=true; for (const auto value:values) { if (!first) out << ','; first=false; out << value; } };
    array(compute_lane_available_ps_);out << "],\"memory_lanes\":[";array(memory_lane_available_ps_);
    out << "],\"copy_lanes\":[";array(copy_lane_available_ps_);out << "],\"streams\":{";
    bool first=true;for (const auto &[id,time]:stream_available_ps_) { if (!first) out << ',';first=false;out << '\"' << Core::escape_json_string(id) << "\":" << time; }
    out << "},\"accepted_tasks\":[";first=true;
    const std::set<std::string> ids(submitted_task_ids_.begin(),submitted_task_ids_.end());
    for (const auto &id:ids) { if (!first) out << ',';first=false;out << '\"' << Core::escape_json_string(id) << '\"'; }
    out << "]}";return out.str();
}

std::string to_string(const DeviceTaskKind kind) {
    switch (kind) {
    case DeviceTaskKind::Control:
        return "control";
    case DeviceTaskKind::Compute:
        return "compute";
    case DeviceTaskKind::Memory:
        return "memory";
    case DeviceTaskKind::Copy:
        return "copy";
    case DeviceTaskKind::ComputeAndMemory:
        return "compute_and_memory";
    }
    return "unknown";
}

} // namespace S4
} // namespace TileSim
