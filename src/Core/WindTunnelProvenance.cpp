#include "WindTunnelInternal.h"
#include "Core/TraceKindDetection.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <set>

namespace TileSim::Core {

namespace wind_tunnel {

std::string to_lower_copy(std::string value) {
    std::transform(value.begin(), value.end(), value.begin(),
                   [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
    return value;
}

namespace {

std::string default_source_mode_for_execution_mode(const ExecutionMode mode) {
    return mode == ExecutionMode::Real ? "real_trace" : "synthetic_trace";
}

} // namespace

bool apply_trace_provenance_overrides(TraceProvenance &provenance, const ExecutionMode mode,
                                      const std::string &source_mode_arg,
                                      const std::string &calibration_level_arg,
                                      const std::string &claim_scope_arg) {
    if (!source_mode_arg.empty()) {
        provenance.source_mode = trace_source_mode_from_string(source_mode_arg);
    } else if (provenance.source_mode == TraceSourceMode::Unknown) {
        provenance.source_mode =
            trace_source_mode_from_string(default_source_mode_for_execution_mode(mode));
    }

    if (!calibration_level_arg.empty()) {
        provenance.calibration_level = calibration_level_from_string(calibration_level_arg);
    } else if (provenance.calibration_level == CalibrationLevel::Unknown) {
        provenance.calibration_level = CalibrationLevel::Uncalibrated;
    }

    if (!claim_scope_arg.empty()) {
        provenance.allowed_claim_scope = allowed_claim_scope_from_string(claim_scope_arg);
    } else if (provenance.allowed_claim_scope == AllowedClaimScope::Unknown) {
        provenance.allowed_claim_scope = AllowedClaimScope::Exploratory;
    }

    return provenance.source_mode != TraceSourceMode::Unknown &&
           provenance.calibration_level != CalibrationLevel::Unknown &&
           provenance.allowed_claim_scope != AllowedClaimScope::Unknown;
}

bool same_trace_provenance(const TraceProvenance &left, const TraceProvenance &right) {
    return left.source_mode == right.source_mode &&
           left.calibration_level == right.calibration_level &&
           left.allowed_claim_scope == right.allowed_claim_scope &&
           left.source_id == right.source_id && left.generation_path == right.generation_path &&
           left.capture_or_generation_time == right.capture_or_generation_time &&
           left.upstream_tooling == right.upstream_tooling && left.trace_kind == right.trace_kind &&
           left.notes == right.notes;
}

bool supported_trace_provenance(const TraceProvenance &provenance) {
    const bool synthetic_provenance =
        provenance.source_mode == TraceSourceMode::SyntheticTrace &&
        provenance.calibration_level == CalibrationLevel::Uncalibrated &&
        provenance.allowed_claim_scope == AllowedClaimScope::Exploratory;
    const bool compatibility_provenance =
        provenance.source_mode == TraceSourceMode::CompatibilityHarnessTrace &&
        (provenance.calibration_level == CalibrationLevel::Uncalibrated ||
         provenance.calibration_level == CalibrationLevel::PartiallyCalibrated) &&
        (provenance.allowed_claim_scope == AllowedClaimScope::Exploratory ||
         provenance.allowed_claim_scope == AllowedClaimScope::Comparative);
    const bool real_provenance =
        provenance.source_mode == TraceSourceMode::RealTrace &&
        ((provenance.calibration_level == CalibrationLevel::Uncalibrated &&
          provenance.allowed_claim_scope == AllowedClaimScope::Exploratory) ||
         (provenance.calibration_level == CalibrationLevel::PartiallyCalibrated &&
          provenance.allowed_claim_scope == AllowedClaimScope::Comparative) ||
         (provenance.calibration_level == CalibrationLevel::Calibrated &&
          provenance.allowed_claim_scope == AllowedClaimScope::CalibratedPrediction) ||
         (provenance.calibration_level == CalibrationLevel::HeldOutValidated &&
          provenance.allowed_claim_scope == AllowedClaimScope::HeldOutValidation));
    return synthetic_provenance || compatibility_provenance || real_provenance;
}

ExecutionObservationAudit
audit_execution_observation(const SubsystemExecutionResult &execution_result) {
    ExecutionObservationAudit audit;
    audit.runtime_event_count =
        static_cast<uint64_t>(execution_result.runtime_event_trace.events.size());
    audit.fabric_record_count =
        static_cast<uint64_t>(execution_result.fabric_report.timeline.size());

    uint64_t maximum_finish_time_ps = 0;
    bool timeline_valid = true;
    for (const Fabric::ExecutionRecord &record : execution_result.fabric_report.timeline) {
        timeline_valid = timeline_valid && record.finish_time_ps >= record.start_time_ps;
        maximum_finish_time_ps = std::max(maximum_finish_time_ps, record.finish_time_ps);
    }
    // Model sampling/device work may complete after the last network transfer.
    // The authoritative observation window includes runtime completion as well.
    if (execution_result.has_authoritative_resource_timeline) {
        for (const auto& event : execution_result.runtime_event_trace.events) {
            maximum_finish_time_ps = std::max(maximum_finish_time_ps, event.event_time_ps);
        }
    }
    audit.end_to_end_latency_us = static_cast<double>(maximum_finish_time_ps) / 1e6;
    audit.structurally_valid =
        timeline_valid && std::isfinite(execution_result.fabric_report.end_to_end_latency_us) &&
        execution_result.fabric_report.end_to_end_latency_us >= 0.0 &&
        execution_result.fabric_report.end_to_end_latency_us == audit.end_to_end_latency_us &&
        execution_result.runtime_event_summary.total_events == audit.runtime_event_count &&
        execution_result.has_runtime_event_trace ==
            !execution_result.runtime_event_trace.events.empty();
    return audit;
}

bool execution_observation_matches_artifacts(const ExecutionObservationAudit &execution,
                                             const S7ExecutionEnvelope &envelope,
                                             const WindTunnelRunSummary &summary) {
    return execution.structurally_valid && std::isfinite(summary.end_to_end_latency_us) &&
           summary.end_to_end_latency_us >= 0.0 && std::isfinite(envelope.end_to_end_latency_us) &&
           envelope.end_to_end_latency_us >= 0.0 &&
           summary.end_to_end_latency_us == execution.end_to_end_latency_us &&
           summary.runtime_event_count == execution.runtime_event_count &&
           summary.fabric_record_count == execution.fabric_record_count &&
           envelope.end_to_end_latency_us == execution.end_to_end_latency_us &&
           envelope.runtime_event_count == execution.runtime_event_count &&
           envelope.fabric_record_count == execution.fabric_record_count;
}

HeldOutGateAudit audit_held_out_gate(const MetricsReport &metrics,
                                     const ExecutionObservationAudit &execution,
                                     const S7ExecutionEnvelope &envelope,
                                     const ValidationReport &validation,
                                     const WindTunnelRunSummary &summary) {
    HeldOutGateAudit audit;
    audit.has_held_out_real_context =
        metrics.trace_provenance.source_mode == TraceSourceMode::RealTrace &&
        metrics.trace_provenance.calibration_level == CalibrationLevel::HeldOutValidated &&
        metrics.trace_provenance.allowed_claim_scope == AllowedClaimScope::HeldOutValidation &&
        metrics.metric_lane == "held_out_real_trace" &&
        (metrics.evidence_tier == "held_out_metric_with_resource_convergence" ||
         metrics.evidence_tier == "held_out_metric_runtime_only" ||
         metrics.evidence_tier == "held_out_resource_boundary_evidence" ||
         metrics.evidence_tier == "real_trace_incomplete") &&
        same_trace_provenance(metrics.trace_provenance, envelope.trace_provenance) &&
        same_trace_provenance(metrics.trace_provenance, validation.trace_provenance) &&
        validation.validation_lane == "held_out_real_trace" &&
        ((validation.evidence_tier == "held_out_validation" &&
          validation.claim_scope_summary ==
              "Held-out real-trace evidence is attached; claims may use held_out_validation "
              "within this validation scope.") ||
         (validation.evidence_tier == "real_trace_incomplete" &&
          validation.claim_scope_summary ==
              "Real-trace provenance requested held-out validation, but baseline or "
              "calibration evidence is incomplete; claims remain bounded."));

    const auto validation_check_has_status = [&](const std::string &check_id,
                                                 const bool expected_absence_satisfies) {
        const auto check = std::find_if(
            validation.checks.begin(), validation.checks.end(),
            [&](const ValidationCheck &candidate) { return candidate.check_id == check_id; });
        return check != validation.checks.end() &&
               std::count_if(validation.checks.begin(), validation.checks.end(),
                             [&](const ValidationCheck &candidate) {
                                 return candidate.check_id == check_id;
                             }) == 1 &&
               (check->status == "pass" ||
                (expected_absence_satisfies && check->status == "expected_absence"));
    };
    const auto manifest_count = [&](const std::string &manifest) {
        return std::count(validation.benchmark_manifests.begin(),
                          validation.benchmark_manifests.end(), manifest);
    };
    const bool baseline_manifest_evidence_valid =
        !validation.baseline_package_id.empty() &&
        manifest_count("baseline-package:" + validation.baseline_package_id) == 1 &&
        std::any_of(validation.benchmark_manifests.begin(), validation.benchmark_manifests.end(),
                    [](const std::string &manifest) {
                        return !manifest.empty() && manifest != "host-envelope-baseline" &&
                               manifest.find(':') == std::string::npos;
                    });
    std::set<std::string> unique_calibration_inputs;
    const bool calibration_input_evidence_valid =
        !validation.calibration_inputs.empty() &&
        std::all_of(validation.calibration_inputs.begin(), validation.calibration_inputs.end(),
                    [&](const std::string &input) {
                        return !input.empty() && unique_calibration_inputs.insert(input).second;
                    });
    std::set<std::string> unique_error_budget_metrics;
    const bool error_budget_evidence_valid =
        !validation.error_budget.empty() &&
        std::all_of(validation.error_budget.begin(), validation.error_budget.end(),
                    [&](const LayerErrorBudgetEntry &entry) {
                        const double expected_absolute_error =
                            std::abs(entry.observed_value - entry.expected_value);
                        return !entry.metric_id.empty() && !entry.subsystem.empty() &&
                               !entry.unit.empty() &&
                               unique_error_budget_metrics.insert(entry.metric_id).second &&
                               std::isfinite(entry.observed_value) &&
                               std::isfinite(entry.expected_value) &&
                               std::isfinite(entry.absolute_error) &&
                               std::isfinite(entry.tolerance) && entry.tolerance >= 0.0 &&
                               entry.absolute_error == expected_absolute_error &&
                               entry.absolute_error <= entry.tolerance && entry.status == "pass";
                    }) &&
        manifest_count("held_out_error_budget:pass") == 1 &&
        manifest_count("held_out_error_budget:fail") == 0;
    const auto error_budget_entry = [&](const std::string &metric_id) {
        return std::find_if(
            validation.error_budget.begin(), validation.error_budget.end(),
            [&](const LayerErrorBudgetEntry &entry) { return entry.metric_id == metric_id; });
    };
    const auto end_to_end_latency_entry = error_budget_entry("end_to_end_latency_us");
    const auto runtime_event_count_entry = error_budget_entry("runtime_event_count");
    const auto fabric_record_count_entry = error_budget_entry("fabric_record_count");
    const bool baseline_consistency_evidence_valid =
        end_to_end_latency_entry != validation.error_budget.end() &&
        runtime_event_count_entry != validation.error_budget.end() &&
        fabric_record_count_entry != validation.error_budget.end() &&
        execution_observation_matches_artifacts(execution, envelope, summary) &&
        end_to_end_latency_entry->observed_value == execution.end_to_end_latency_us &&
        runtime_event_count_entry->observed_value ==
            static_cast<double>(execution.runtime_event_count) &&
        fabric_record_count_entry->observed_value ==
            static_cast<double>(execution.fabric_record_count) &&
        execution.fabric_record_count == metrics.system_metrics.fabric_record_count;
    const bool checks_passed =
        validation_check_has_status("held_out_baseline_manifest", false) &&
        baseline_manifest_evidence_valid &&
        validation_check_has_status("held_out_calibration_inputs", false) &&
        calibration_input_evidence_valid &&
        validation_check_has_status("held_out_baseline_consistency", false) &&
        baseline_consistency_evidence_valid &&
        validation_check_has_status("held_out_error_budget", false) &&
        error_budget_evidence_valid &&
        validation_check_has_status("held_out_device_contention_consistency", true) &&
        validation_check_has_status("multi_sample_device_contention_calibration", true) &&
        validation_check_has_status("held_out_memory_eviction_consistency", true) &&
        validation_check_has_status("multi_sample_memory_hierarchy_calibration", true) &&
        validation_check_has_status("held_out_fabric_feedback_policy_consistency", true) &&
        validation_check_has_status("multi_window_fabric_feedback_policy_calibration", true) &&
        validation_check_has_status("live_window_fabric_feedback_policy_applied", true);
    audit.passed = audit.has_held_out_real_context &&
                   metrics.evidence_tier != "real_trace_incomplete" &&
                   validation.evidence_tier == "held_out_validation" && checks_passed;
    return audit;
}

} // namespace wind_tunnel

} // namespace TileSim::Core
