#include "LayerAdapterInternal.h"
#include "LayerCalibration.h"

#include <algorithm>
#include <cmath>

namespace TileSim::Core::layer_detail {

using namespace layer_calibration;

namespace {

bool boundary_expects_runtime_trace(const SimulationRange& range) {
    return (range.from_subsystem == SubsystemId::S0 ||
            range.from_subsystem == SubsystemId::S1) &&
           static_cast<int>(range.to_subsystem) >= static_cast<int>(SubsystemId::S2);
}

} // namespace

bool boundary_expects_resource_convergence(const SubsystemExecutionRequest& request) {
    if (request.range.to_subsystem != SubsystemId::S6) {
        return false;
    }
    if (request.range.from_subsystem == SubsystemId::S0 ||
        request.range.from_subsystem == SubsystemId::S1) {
        return true;
    }
    return request.range.from_subsystem == SubsystemId::S2 &&
           !request.s2_trace.nodes.empty();
}

namespace {

bool envelope_has_stage_kind(const S7ExecutionEnvelope& envelope,
                             const std::string& stage_kind) {
    for (const auto& stage : envelope.stages) {
        if (stage.stage_kind == stage_kind) {
            return true;
        }
    }
    return false;
}

const ValidationCheck* find_validation_check(const ValidationReport& report,
                                             const std::string& check_id) {
    for (const auto& check : report.checks) {
        if (check.check_id == check_id) {
            return &check;
        }
    }
    return nullptr;
}

bool validation_check_passed(const ValidationReport& report,
                             const std::string& check_id) {
    const ValidationCheck* check = find_validation_check(report, check_id);
    return check != nullptr && check->status == "pass";
}

bool validation_check_satisfied(const ValidationReport& report,
                                const std::string& check_id) {
    const ValidationCheck* check = find_validation_check(report, check_id);
    return check != nullptr && (check->status == "pass" || check->status == "expected_absence");
}

LayerErrorBudgetEntry make_error_budget_entry(const std::string& metric_id,
                                              const std::string& subsystem,
                                              double observed_value,
                                              double expected_value,
                                              double tolerance,
                                              const std::string& unit) {
    LayerErrorBudgetEntry entry;
    entry.metric_id = metric_id;
    entry.subsystem = subsystem;
    entry.observed_value = observed_value;
    entry.expected_value = expected_value;
    entry.absolute_error = std::fabs(observed_value - expected_value);
    entry.tolerance = tolerance;
    entry.unit = unit;
    entry.status = entry.absolute_error <= tolerance ? "pass" : "fail";
    return entry;
}

bool error_budget_entries_passed(const std::vector<LayerErrorBudgetEntry>& entries) {
    return !entries.empty() &&
           std::all_of(entries.begin(), entries.end(), [](const LayerErrorBudgetEntry& entry) {
               return entry.status == "pass";
           });
}

void finalize_validation_claim_summary(ValidationReport& report) {
    if (report.validation_lane == "held_out_real_trace") {
        const bool has_held_out_evidence =
            validation_check_passed(report, "held_out_baseline_manifest") &&
            validation_check_passed(report, "held_out_calibration_inputs") &&
            validation_check_passed(report, "held_out_baseline_consistency") &&
            validation_check_passed(report, "held_out_error_budget") &&
            validation_check_satisfied(report, "held_out_device_contention_consistency") &&
            validation_check_satisfied(report, "multi_sample_device_contention_calibration") &&
            validation_check_satisfied(report, "held_out_memory_eviction_consistency") &&
            validation_check_satisfied(report, "multi_sample_memory_hierarchy_calibration") &&
            validation_check_satisfied(report, "held_out_fabric_feedback_policy_consistency") &&
            validation_check_satisfied(report, "multi_window_fabric_feedback_policy_calibration") &&
            validation_check_satisfied(report, "live_window_fabric_feedback_policy_applied");
        if (has_held_out_evidence) {
            report.evidence_tier = "held_out_validation";
            report.claim_scope_summary =
                "Held-out real-trace evidence is attached; claims may use held_out_validation within this validation scope.";
        } else {
            report.evidence_tier = "real_trace_incomplete";
            report.claim_scope_summary =
                "Real-trace provenance requested held-out validation, but baseline or calibration evidence is incomplete; claims remain bounded.";
        }
    } else if (report.validation_lane == "real_trace_calibration") {
        report.evidence_tier = "real_trace_calibration";
        report.claim_scope_summary =
            "Real-trace evidence is available for calibration context, but this report is not held-out validation.";
    } else if (report.validation_lane == "synthetic_consistency") {
        report.evidence_tier = "synthetic_consistency";
        report.claim_scope_summary =
            "Synthetic-trace evidence supports consistency and exploratory or comparative analysis only; it is not held-out real-trace evidence.";
    } else if (report.validation_lane == "compatibility_cross_check") {
        report.evidence_tier = "compatibility_semantic_cross_check";
        report.claim_scope_summary =
            "Compatibility-harness evidence supports semantic extraction and cross-checking only; it is not hardware-equivalence evidence.";
    } else {
        report.evidence_tier = "unknown";
        report.claim_scope_summary =
            "Trace provenance is incomplete, so validation claims must remain conservative.";
    }

    report.benchmark_manifests.push_back("evidence-tier:" + report.evidence_tier);
}

} // namespace

ValidationReport build_validation_report(const S7HostRequest& request,
                                         const S7ExecutionEnvelope& envelope,
                                         const SubsystemExecutionResult& result,
                                         bool has_tail_cause_chain_report,
                                         const TailCauseChainReport* tail_cause_chain_report) {
    ValidationReport report;
    report.trace_name = envelope.trace_name;
    report.report_id = envelope.trace_name.empty() ? "validation-report" : envelope.trace_name + "-validation";
    report.validation_scope = envelope.range_label;
    report.validation_lane = resolve_validation_lane(request.execution_request.trace_provenance);
    report.trace_provenance = request.execution_request.trace_provenance;
    report.benchmark_manifests.push_back("host-envelope-baseline");
    const bool expects_runtime_trace = boundary_expects_runtime_trace(request.execution_request.range);

    ValidationCheck boundary_check;
    boundary_check.check_id = "boundary_contract";
    boundary_check.subsystem = "S8";
    boundary_check.status = "pass";
    boundary_check.detail = expects_runtime_trace
        ? "Boundary " + envelope.range_label + " expects S1 runtime evidence in addition to S6 fabric realization."
        : "Boundary " + envelope.range_label + " allows direct lowering without mandatory S1 runtime evidence.";
    report.checks.push_back(boundary_check);

    ValidationCheck provenance_check;
    provenance_check.check_id = "trace_provenance_scope";
    provenance_check.subsystem = "S8";
    switch (report.trace_provenance.source_mode) {
        case TraceSourceMode::RealTrace:
            provenance_check.status = "pass";
            provenance_check.detail =
                "real_trace provenance is available; final claim strength is further bounded by calibration_level and allowed_claim_scope.";
            report.benchmark_manifests.push_back("validation-source:real_trace");
            break;
        case TraceSourceMode::SyntheticTrace:
            provenance_check.status = "partial";
            provenance_check.detail =
                "synthetic_trace provenance is available; treat this report as consistency-oriented unless calibrated against real traces.";
            report.benchmark_manifests.push_back("validation-source:synthetic_trace");
            report.open_gaps.push_back("Synthetic-trace validation cannot stand in for held-out real-trace fidelity claims.");
            break;
        case TraceSourceMode::CompatibilityHarnessTrace:
            provenance_check.status = "partial";
            provenance_check.detail =
                "compatibility_harness_trace provenance is available; use it for semantic extraction, not as ground-truth fidelity evidence.";
            report.benchmark_manifests.push_back("validation-source:compatibility_harness_trace");
            report.open_gaps.push_back("Compatibility-harness traces are auxiliary and should be cross-checked with real traces for fidelity claims.");
            break;
        case TraceSourceMode::Unknown:
            provenance_check.status = "partial";
            provenance_check.detail =
                "Trace provenance source_mode is unknown, so validation claims should remain conservative.";
            report.benchmark_manifests.push_back("validation-source:unknown");
            report.open_gaps.push_back("Trace provenance source_mode is unknown.");
            break;
    }
    report.checks.push_back(provenance_check);

    ValidationCheck host_check;
    host_check.check_id = "s7_envelope_present";
    host_check.subsystem = "S7";
    host_check.status = "pass";
    host_check.detail = "Execution envelope was emitted for the preferred host path.";
    report.checks.push_back(host_check);

    ValidationCheck convergence_check;
    convergence_check.check_id = "resource_convergence_stage_present";
    convergence_check.subsystem = "S7";
    const bool expects_resource_convergence =
        boundary_expects_resource_convergence(request.execution_request);
    if (expects_resource_convergence && envelope_has_stage_kind(envelope, "resource_convergence")) {
        convergence_check.status = "pass";
        convergence_check.detail =
            "Execution envelope records S3/S4/S5 resource convergence before S6 fabric realization.";
    } else if (!expects_resource_convergence) {
        convergence_check.status = "expected_absence";
        convergence_check.detail =
            "Resource convergence stage is not expected for this execution boundary.";
    } else {
        convergence_check.status = "partial";
        convergence_check.detail =
            "Resource convergence was expected but not recorded in the execution envelope.";
        report.open_gaps.push_back("S7 execution envelope is missing resource convergence evidence.");
    }
    report.checks.push_back(convergence_check);

    if (expects_resource_convergence) {
        ValidationCheck peer_match_check;
        peer_match_check.check_id = "resource_convergence_peer_match";
        peer_match_check.subsystem = "S3/S4/S5";
        if (result.has_dense_resource_evidence) {
            peer_match_check.check_id = "dense_resource_completion_evidence";
            peer_match_check.status = "pass";
            peer_match_check.detail = "Direct KV/device/collective operations reconciled with committed fragment and network completion events; legacy analytical peer matching is not used.";
        } else if (!result.has_resource_convergence_report) {
            peer_match_check.status = "partial";
            peer_match_check.detail =
                "Resource convergence was expected, but no peer-match report was attached.";
            report.open_gaps.push_back("Resource convergence peer-match diagnostics are missing.");
        } else if (result.resource_convergence_report.complete()) {
            peer_match_check.status = "pass";
            peer_match_check.detail =
                "All " + std::to_string(result.resource_convergence_report.collective_phase_count) +
                " collective phase(s) matched S3 memory and S4 device semantics.";
        } else {
            peer_match_check.status = "partial";
            peer_match_check.detail =
                std::to_string(result.resource_convergence_report.converged_request_count) + " of " +
                std::to_string(result.resource_convergence_report.collective_phase_count) +
                " collective phase(s) matched both S3 memory and S4 device semantics; missing_memory_events=" +
                std::to_string(result.resource_convergence_report.missing_memory_event_count) +
                ", missing_device_tasks=" +
                std::to_string(result.resource_convergence_report.missing_device_task_count) + ".";
            for (const auto& issue : result.resource_convergence_report.issues) {
                report.open_gaps.push_back(issue.issue_id + ":" + issue.phase_id + ":" + issue.detail);
            }
        }
        report.checks.push_back(peer_match_check);
    }

    ValidationCheck runtime_check;
    runtime_check.check_id = "runtime_trace_available";
    runtime_check.subsystem = "S1";
    if (result.has_runtime_event_trace && result.runtime_event_summary.has_events) {
        runtime_check.status = "pass";
        runtime_check.detail =
            "Runtime event trace contains " + std::to_string(result.runtime_event_summary.total_events) + " events.";
    } else if (!expects_runtime_trace) {
        runtime_check.status = "expected_absence";
        runtime_check.detail = "Runtime event trace is not expected for this execution boundary.";
    } else {
        runtime_check.status = "partial";
        runtime_check.detail = "Runtime event trace is unavailable for this execution range.";
        report.open_gaps.push_back("Runtime event windows are missing for this validation scope.");
    }
    report.checks.push_back(runtime_check);

    ValidationCheck fabric_check;
    fabric_check.check_id = "fabric_timeline_available";
    fabric_check.subsystem = "S6";
    const bool fabric_timeline_expected =
        request.execution_request.range.from_subsystem == SubsystemId::S0 ||
        request.execution_request.range.from_subsystem == SubsystemId::S1 ||
        request.execution_request.range.from_subsystem == SubsystemId::S2 ||
        request.execution_request.range.from_subsystem == SubsystemId::S5 ||
        expects_resource_convergence;
    if (!result.fabric_report.timeline.empty()) {
        fabric_check.status = "pass";
        fabric_check.detail =
            "Fabric report contains " + std::to_string(result.fabric_report.timeline.size()) + " execution record(s).";
    } else if (!fabric_timeline_expected) {
        fabric_check.status = "expected_absence";
        fabric_check.detail =
            "Fabric timeline is not expected for this direct resource evidence boundary.";
    } else {
        fabric_check.status = "fail";
        fabric_check.detail = "Fabric report is missing timeline data.";
        report.open_gaps.push_back("S6 fabric realization timeline is unavailable.");
    }
    report.checks.push_back(fabric_check);

    ValidationCheck attribution_check;
    attribution_check.check_id = "tail_attribution_attached";
    attribution_check.subsystem = "S9";
    if (has_tail_cause_chain_report && tail_cause_chain_report != nullptr) {
        attribution_check.status = "pass";
        attribution_check.detail =
            "TailCauseChainReport is attached for " + tail_cause_chain_report->explained_entity_id + ".";
    } else if (!expects_runtime_trace) {
        attribution_check.status = "expected_absence";
        attribution_check.detail = "Tail attribution is not expected for this execution boundary.";
    } else {
        attribution_check.status = "partial";
        attribution_check.detail = "Tail attribution was not attached to this host result.";
        report.open_gaps.push_back("Tail attribution is unavailable for this validation scope.");
    }
    report.checks.push_back(attribution_check);

    ValidationCheck live_window_fabric_feedback_check;
    live_window_fabric_feedback_check.check_id = "live_window_fabric_feedback_policy_applied";
    live_window_fabric_feedback_check.subsystem = "S1/S7";
    if (result.runtime_event_summary.has_fabric_backpressure_policy_recommendation &&
        result.runtime_event_summary.has_fabric_backpressure_live_window_application) {
        live_window_fabric_feedback_check.status = "pass";
        live_window_fabric_feedback_check.detail =
            "S7 executed a live-window fabric feedback policy application with scheduler " +
            result.runtime_event_summary.fabric_backpressure_live_window_scheduler +
            ", s2_nodes=" +
            std::to_string(result.runtime_event_summary.fabric_backpressure_live_window_s2_node_count) +
            ", fabric_records=" +
            std::to_string(result.runtime_event_summary.fabric_backpressure_live_window_fabric_record_count) + ".";
    } else if (!expects_runtime_trace ||
               !result.runtime_event_summary.has_fabric_backpressure_policy_recommendation) {
        live_window_fabric_feedback_check.status = "expected_absence";
        live_window_fabric_feedback_check.detail =
            "Live-window fabric feedback policy application is only expected when S1/S6 feedback recommends a policy.";
    } else {
        live_window_fabric_feedback_check.status = "partial";
        live_window_fabric_feedback_check.detail =
            "S1/S6 fabric feedback recommended a policy, but no S7 live-window fabric feedback policy application was executed.";
        report.open_gaps.push_back(
            "Live-window fabric feedback policy application is missing for an S1/S6 feedback recommendation.");
    }
    report.checks.push_back(live_window_fabric_feedback_check);

    ValidationCheck baseline_manifest_check;
    baseline_manifest_check.check_id = "held_out_baseline_manifest";
    baseline_manifest_check.subsystem = "S8";

    ValidationCheck calibration_inputs_check;
    calibration_inputs_check.check_id = "held_out_calibration_inputs";
    calibration_inputs_check.subsystem = "S8";

    ValidationCheck baseline_consistency_check;
    baseline_consistency_check.check_id = "held_out_baseline_consistency";
    baseline_consistency_check.subsystem = "S8";

    ValidationCheck error_budget_check;
    error_budget_check.check_id = "held_out_error_budget";
    error_budget_check.subsystem = "S8";

    ValidationCheck device_contention_check;
    device_contention_check.check_id = "held_out_device_contention_consistency";
    device_contention_check.subsystem = "S4";

    ValidationCheck multi_sample_device_contention_calibration_check;
    multi_sample_device_contention_calibration_check.check_id =
        "multi_sample_device_contention_calibration";
    multi_sample_device_contention_calibration_check.subsystem = "S8";

    ValidationCheck memory_eviction_check;
    memory_eviction_check.check_id = "held_out_memory_eviction_consistency";
    memory_eviction_check.subsystem = "S3";

    ValidationCheck multi_sample_memory_hierarchy_calibration_check;
    multi_sample_memory_hierarchy_calibration_check.check_id =
        "multi_sample_memory_hierarchy_calibration";
    multi_sample_memory_hierarchy_calibration_check.subsystem = "S8";

    ValidationCheck fabric_feedback_policy_check;
    fabric_feedback_policy_check.check_id = "held_out_fabric_feedback_policy_consistency";
    fabric_feedback_policy_check.subsystem = "S1/S6";

    ValidationCheck multi_window_fabric_feedback_calibration_check;
    multi_window_fabric_feedback_calibration_check.check_id =
        "multi_window_fabric_feedback_policy_calibration";
    multi_window_fabric_feedback_calibration_check.subsystem = "S8";

    ValidationCheck production_trace_calibration_coverage_check;
    production_trace_calibration_coverage_check.check_id =
        "production_trace_calibration_coverage";
    production_trace_calibration_coverage_check.subsystem = "S8";

    if (is_held_out_validation_lane(report.trace_provenance)) {
        const ValidationBaselineLookupResult baseline_lookup = find_matching_validation_baseline(report);
        if (!baseline_lookup.package_loaded) {
            baseline_manifest_check.status = "partial";
            baseline_manifest_check.detail = baseline_lookup.failure_detail;
            calibration_inputs_check.status = "partial";
            calibration_inputs_check.detail =
                "Calibration inputs could not be resolved because the held-out baseline package is unavailable.";
            baseline_consistency_check.status = "partial";
            baseline_consistency_check.detail =
                "Held-out consistency could not be checked because the baseline package is unavailable.";
            error_budget_check.status = "partial";
            error_budget_check.detail =
                "Layer-wise held-out error budget could not be computed because the baseline package is unavailable.";
            device_contention_check.status = "partial";
            device_contention_check.detail =
                "Held-out device contention consistency could not be checked because the baseline package is unavailable.";
            multi_sample_device_contention_calibration_check.status = "partial";
            multi_sample_device_contention_calibration_check.detail =
                "Multi-sample device contention calibration could not be checked because the baseline package is unavailable.";
            memory_eviction_check.status = "partial";
            memory_eviction_check.detail =
                "Held-out memory eviction consistency could not be checked because the baseline package is unavailable.";
            multi_sample_memory_hierarchy_calibration_check.status = "partial";
            multi_sample_memory_hierarchy_calibration_check.detail =
                "Multi-sample memory hierarchy calibration could not be checked because the baseline package is unavailable.";
            fabric_feedback_policy_check.status = "partial";
            fabric_feedback_policy_check.detail =
                "Held-out fabric feedback policy consistency could not be checked because the baseline package is unavailable.";
            multi_window_fabric_feedback_calibration_check.status = "partial";
            multi_window_fabric_feedback_calibration_check.detail =
                "Multi-window fabric feedback policy calibration could not be checked because the baseline package is unavailable.";
            production_trace_calibration_coverage_check.status = "partial";
            production_trace_calibration_coverage_check.detail =
                "Production-trace calibration coverage could not be checked because the baseline package is unavailable.";
            if (!baseline_lookup.failure_detail.empty()) {
                report.open_gaps.push_back(baseline_lookup.failure_detail);
            }
            report.open_gaps.push_back("Layer-wise error accounting still needs real calibration inputs.");
        } else if (!baseline_lookup.manifest_matched) {
            report.baseline_package_id = baseline_lookup.package.package_id;
            report.benchmark_manifests.push_back("baseline-package:" + baseline_lookup.package.package_id);
            baseline_manifest_check.status = "partial";
            baseline_manifest_check.detail = baseline_lookup.failure_detail;
            calibration_inputs_check.status = "partial";
            calibration_inputs_check.detail =
                "Calibration inputs are unavailable because no held-out manifest matched this trace.";
            baseline_consistency_check.status = "partial";
            baseline_consistency_check.detail =
                "Held-out consistency could not be checked because no baseline manifest matched this trace.";
            error_budget_check.status = "partial";
            error_budget_check.detail =
                "Layer-wise held-out error budget could not be computed because no baseline manifest matched this trace.";
            device_contention_check.status = "partial";
            device_contention_check.detail =
                "Held-out device contention consistency could not be checked because no baseline manifest matched this trace.";
            multi_sample_device_contention_calibration_check.status = "partial";
            multi_sample_device_contention_calibration_check.detail =
                "Multi-sample device contention calibration could not be checked because no baseline manifest matched this trace.";
            memory_eviction_check.status = "partial";
            memory_eviction_check.detail =
                "Held-out memory eviction consistency could not be checked because no baseline manifest matched this trace.";
            multi_sample_memory_hierarchy_calibration_check.status = "partial";
            multi_sample_memory_hierarchy_calibration_check.detail =
                "Multi-sample memory hierarchy calibration could not be checked because no baseline manifest matched this trace.";
            fabric_feedback_policy_check.status = "partial";
            fabric_feedback_policy_check.detail =
                "Held-out fabric feedback policy consistency could not be checked because no baseline manifest matched this trace.";
            multi_window_fabric_feedback_calibration_check.status = "partial";
            multi_window_fabric_feedback_calibration_check.detail =
                "Multi-window fabric feedback policy calibration could not be checked because no baseline manifest matched this trace.";
            production_trace_calibration_coverage_check.status = "partial";
            production_trace_calibration_coverage_check.detail =
                "Production-trace calibration coverage could not be checked because no baseline manifest matched this trace.";
            if (!baseline_lookup.failure_detail.empty()) {
                report.open_gaps.push_back(baseline_lookup.failure_detail);
            }
            report.open_gaps.push_back("Layer-wise error accounting still needs real calibration inputs.");
        } else {
            report.baseline_package_id = baseline_lookup.package.package_id;
            report.benchmark_manifests.push_back("baseline-package:" + baseline_lookup.package.package_id);
            report.benchmark_manifests.push_back(baseline_lookup.manifest.manifest_id);
            report.calibration_inputs = baseline_lookup.manifest.required_calibration_inputs;

            baseline_manifest_check.status = "pass";
            baseline_manifest_check.detail =
                "Held-out baseline manifest " + baseline_lookup.manifest.manifest_id + " matched this validation run.";

            std::vector<std::string> missing_inputs;
            if (report.calibration_inputs.empty()) {
                calibration_inputs_check.status = "partial";
                calibration_inputs_check.detail =
                    "Matched held-out manifest did not declare calibration inputs.";
                report.open_gaps.push_back("Matched held-out manifest is missing declared calibration inputs.");
            } else if (!calibration_inputs_exist(
                           baseline_lookup.package_path,
                           report.calibration_inputs,
                           &missing_inputs)) {
                calibration_inputs_check.status = "partial";
                calibration_inputs_check.detail =
                    "Some held-out calibration inputs are missing: " + join_with_comma(missing_inputs) + ".";
                report.open_gaps.push_back(
                    "Held-out calibration inputs are missing: " + join_with_comma(missing_inputs) + ".");
            } else {
                calibration_inputs_check.status = "pass";
                calibration_inputs_check.detail =
                    "Calibration inputs are available: " + join_with_comma(report.calibration_inputs) + ".";
            }

            const double latency_delta = std::fabs(
                result.fabric_report.end_to_end_latency_us -
                baseline_lookup.manifest.expected_end_to_end_latency_us);
            const bool latency_ok = latency_delta <= baseline_lookup.manifest.latency_tolerance_us;
            const bool runtime_count_ok = !expects_runtime_trace ||
                result.runtime_event_summary.total_events ==
                    baseline_lookup.manifest.expected_runtime_event_count;
            const bool fabric_count_ok =
                result.fabric_report.timeline.size() ==
                baseline_lookup.manifest.expected_fabric_record_count;

            report.error_budget.push_back(make_error_budget_entry(
                "end_to_end_latency_us",
                "S7",
                result.fabric_report.end_to_end_latency_us,
                baseline_lookup.manifest.expected_end_to_end_latency_us,
                baseline_lookup.manifest.latency_tolerance_us,
                "us"));
            report.error_budget.push_back(make_error_budget_entry(
                "runtime_event_count",
                "S1",
                static_cast<double>(result.runtime_event_summary.total_events),
                static_cast<double>(baseline_lookup.manifest.expected_runtime_event_count),
                0.0,
                "count"));
            report.error_budget.push_back(make_error_budget_entry(
                "fabric_record_count",
                "S6",
                static_cast<double>(result.fabric_report.timeline.size()),
                static_cast<double>(baseline_lookup.manifest.expected_fabric_record_count),
                0.0,
                "count"));
            report.error_budget.push_back(make_error_budget_entry(
                "device_contention_delay_us",
                "S4",
                result.device_task_summary.total_contention_delay_us,
                baseline_lookup.manifest.expected_device_contention_delay_us,
                baseline_lookup.manifest.device_contention_tolerance_us,
                "us"));
            report.error_budget.push_back(make_error_budget_entry(
                "max_kv_pressure_ratio",
                "S3",
                result.memory_event_summary.max_kv_pressure_ratio,
                baseline_lookup.manifest.expected_max_kv_pressure_ratio,
                baseline_lookup.manifest.memory_pressure_tolerance,
                "ratio"));
            report.error_budget.push_back(make_error_budget_entry(
                "memory_event_count",
                "S3",
                static_cast<double>(result.memory_event_summary.total_events),
                static_cast<double>(baseline_lookup.manifest.expected_memory_event_count),
                0.0,
                "count"));
            report.error_budget.push_back(make_error_budget_entry(
                "kv_eviction_event_count",
                "S3",
                static_cast<double>(result.memory_event_summary.kv_eviction_events),
                static_cast<double>(baseline_lookup.manifest.expected_kv_eviction_event_count),
                0.0,
                "count"));
            report.error_budget.push_back(make_error_budget_entry(
                "page_contention_event_count",
                "S3",
                static_cast<double>(result.memory_event_summary.page_contention_events),
                static_cast<double>(baseline_lookup.manifest.expected_page_contention_event_count),
                0.0,
                "count"));
            if (error_budget_entries_passed(report.error_budget)) {
                error_budget_check.status = "pass";
                error_budget_check.detail =
                    "Layer-wise held-out error budget matched " +
                    std::to_string(report.error_budget.size()) + " metric(s) within tolerance.";
                report.benchmark_manifests.push_back("held_out_error_budget:pass");
            } else {
                error_budget_check.status = "fail";
                error_budget_check.detail =
                    "Layer-wise held-out error budget mismatch detected across " +
                    std::to_string(report.error_budget.size()) + " metric(s).";
                report.benchmark_manifests.push_back("held_out_error_budget:fail");
                report.open_gaps.push_back(
                    "Layer-wise held-out error budget mismatch detected for " +
                    baseline_lookup.manifest.manifest_id + ".");
            }

            if (latency_ok && runtime_count_ok && fabric_count_ok) {
                baseline_consistency_check.status = "pass";
                baseline_consistency_check.detail =
                    "Held-out baseline matched latency and event-count expectations within tolerance.";
            } else {
                baseline_consistency_check.status = "fail";
                baseline_consistency_check.detail =
                    "Held-out baseline mismatch: latency delta=" + std::to_string(latency_delta) +
                    "us, runtime_events=" + std::to_string(result.runtime_event_summary.total_events) +
                    ", fabric_records=" + std::to_string(result.fabric_report.timeline.size()) + ".";
                report.open_gaps.push_back(
                    "Held-out baseline mismatch detected for " + baseline_lookup.manifest.manifest_id + ".");
            }

            const bool has_device_contention_baseline =
                baseline_lookup.manifest.expected_device_task_count > 0 ||
                baseline_lookup.manifest.expected_device_contention_delay_us > 0.0 ||
                baseline_lookup.manifest.expected_max_device_occupancy_ratio > 0.0;
            if (!has_device_contention_baseline) {
                if (!result.has_device_task_summary || !result.device_task_summary.has_tasks) {
                    device_contention_check.status = "expected_absence";
                    device_contention_check.detail =
                        "Device contention baseline is not expected for this validation scope.";
                } else {
                    device_contention_check.status = "partial";
                    device_contention_check.detail =
                        "Held-out manifest did not declare device contention baseline fields.";
                    report.open_gaps.push_back(
                        "Held-out manifest is missing device contention baseline fields.");
                }
            } else if (!result.has_device_task_summary || !result.device_task_summary.has_des_task_evidence) {
                device_contention_check.status = "partial";
                device_contention_check.detail =
                    "Held-out device contention baseline exists, but S4 device DES summary evidence is missing.";
                report.open_gaps.push_back(
                    "Held-out device contention validation is missing S4 device DES summary evidence.");
            } else {
                const bool task_count_ok =
                    result.device_task_summary.total_tasks ==
                    baseline_lookup.manifest.expected_device_task_count;
                const double contention_delta = std::fabs(
                    result.device_task_summary.total_contention_delay_us -
                    baseline_lookup.manifest.expected_device_contention_delay_us);
                const bool contention_ok =
                    contention_delta <= baseline_lookup.manifest.device_contention_tolerance_us;
                const double occupancy_delta = std::fabs(
                    result.device_task_summary.max_occupancy_ratio -
                    baseline_lookup.manifest.expected_max_device_occupancy_ratio);
                const bool occupancy_ok =
                    occupancy_delta <= baseline_lookup.manifest.device_occupancy_tolerance;
                const bool evidence_ok =
                    result.device_task_summary.has_stream_occupancy_evidence &&
                    result.device_task_summary.has_contention_delay_evidence;
                if (task_count_ok && contention_ok && occupancy_ok && evidence_ok) {
                    device_contention_check.status = "pass";
                    device_contention_check.detail =
                        "Held-out device contention baseline matched S4 task count, total device contention delay, and max occupancy within tolerance.";
                } else {
                    device_contention_check.status = "fail";
                    device_contention_check.detail =
                        "Held-out device contention mismatch: device_tasks=" +
                        std::to_string(result.device_task_summary.total_tasks) +
                        ", total_contention_delay_us=" +
                        std::to_string(result.device_task_summary.total_contention_delay_us) +
                        ", max_occupancy_ratio=" +
                        std::to_string(result.device_task_summary.max_occupancy_ratio) +
                        ", contention_delta_us=" + std::to_string(contention_delta) +
                        ", occupancy_delta=" + std::to_string(occupancy_delta) + ".";
                    report.open_gaps.push_back(
                        "Held-out device contention baseline mismatch detected for " +
                        baseline_lookup.manifest.manifest_id + ".");
                }
            }

            if (baseline_lookup.manifest.expected_device_contention_calibration_min_samples == 0) {
                multi_sample_device_contention_calibration_check.status = "expected_absence";
                multi_sample_device_contention_calibration_check.detail =
                    "Multi-sample device contention calibration is not expected for this validation scope.";
            } else if (calibration_inputs_check.status != "pass") {
                multi_sample_device_contention_calibration_check.status = "partial";
                multi_sample_device_contention_calibration_check.detail =
                    "Multi-sample device contention calibration could not be checked because calibration inputs are incomplete.";
                report.open_gaps.push_back(
                    "Multi-sample device contention calibration inputs are incomplete.");
            } else {
                const auto calibration_evidence = inspect_device_contention_calibration_inputs(
                    baseline_lookup.package_path,
                    report.calibration_inputs);
                if (calibration_evidence.found_profile &&
                    calibration_evidence.matching_sample_count >=
                        baseline_lookup.manifest.expected_device_contention_calibration_min_samples) {
                    multi_sample_device_contention_calibration_check.status = "pass";
                    multi_sample_device_contention_calibration_check.detail =
                        "Held-out multi-sample device contention calibration matched " +
                        std::to_string(calibration_evidence.matching_sample_count) +
                        " observed sample(s) with occupancy and contention-delay evidence.";
                } else {
                    multi_sample_device_contention_calibration_check.status = "partial";
                    multi_sample_device_contention_calibration_check.detail =
                        "Held-out multi-sample device contention calibration is incomplete: matched_samples=" +
                        std::to_string(calibration_evidence.matching_sample_count) +
                        ", required_samples=" +
                        std::to_string(
                            baseline_lookup.manifest.expected_device_contention_calibration_min_samples) +
                        ". " + calibration_evidence.failure_detail;
                    report.open_gaps.push_back(
                        "Held-out multi-sample device contention calibration is incomplete for " +
                        baseline_lookup.manifest.manifest_id + ".");
                }
            }

            const bool has_memory_eviction_baseline =
                baseline_lookup.manifest.expected_memory_event_count > 0 ||
                baseline_lookup.manifest.expected_page_contention_event_count > 0 ||
                baseline_lookup.manifest.expected_max_kv_pressure_ratio > 0.0 ||
                baseline_lookup.manifest.expected_max_page_contention_ratio > 0.0 ||
                baseline_lookup.manifest.expected_kv_eviction_event_count > 0 ||
                baseline_lookup.manifest.expected_evicted_request_count > 0;
            if (!has_memory_eviction_baseline) {
                memory_eviction_check.status = "partial";
                memory_eviction_check.detail =
                    "Held-out manifest did not declare memory eviction or page-contention baseline fields.";
                report.open_gaps.push_back(
                    "Held-out manifest is missing memory eviction/page-contention baseline fields.");
            } else if (!result.has_memory_event_summary || !result.memory_event_summary.has_des_event_evidence) {
                memory_eviction_check.status = "partial";
                memory_eviction_check.detail =
                    "Held-out memory eviction baseline exists, but S3 memory DES summary evidence is missing.";
                report.open_gaps.push_back(
                    "Held-out memory eviction validation is missing S3 memory DES summary evidence.");
            } else {
                const bool memory_event_count_ok =
                    result.memory_event_summary.total_events ==
                    baseline_lookup.manifest.expected_memory_event_count;
                const bool eviction_count_ok =
                    result.memory_event_summary.kv_eviction_events ==
                    baseline_lookup.manifest.expected_kv_eviction_event_count;
                const bool evicted_request_count_ok =
                    result.memory_event_summary.evicted_request_count ==
                    baseline_lookup.manifest.expected_evicted_request_count;
                const bool page_contention_count_ok =
                    result.memory_event_summary.page_contention_events ==
                    baseline_lookup.manifest.expected_page_contention_event_count;
                const bool total_pages_ok =
                    result.memory_event_summary.total_kv_pages ==
                    baseline_lookup.manifest.expected_total_kv_pages;
                const double pressure_delta = std::fabs(
                    result.memory_event_summary.max_kv_pressure_ratio -
                    baseline_lookup.manifest.expected_max_kv_pressure_ratio);
                const bool pressure_ok =
                    pressure_delta <= baseline_lookup.manifest.memory_pressure_tolerance;
                const double page_contention_delta = std::fabs(
                    result.memory_event_summary.max_page_contention_ratio -
                    baseline_lookup.manifest.expected_max_page_contention_ratio);
                const bool page_contention_ok =
                    page_contention_delta <= baseline_lookup.manifest.page_contention_tolerance;
                const bool evidence_ok =
                    result.memory_event_summary.has_pressure_timing_evidence &&
                    result.memory_event_summary.has_page_contention_evidence;
                if (memory_event_count_ok &&
                    eviction_count_ok &&
                    evicted_request_count_ok &&
                    page_contention_count_ok &&
                    total_pages_ok &&
                    pressure_ok &&
                    page_contention_ok &&
                    evidence_ok) {
                    memory_eviction_check.status = "pass";
                    memory_eviction_check.detail =
                        "Held-out memory eviction/page-contention baseline matched S3 event count, eviction count, page contention count, total KV pages, max pressure, and max page contention within tolerance.";
                } else {
                    memory_eviction_check.status = "fail";
                    memory_eviction_check.detail =
                        "Held-out memory eviction mismatch: memory_events=" +
                        std::to_string(result.memory_event_summary.total_events) +
                        ", kv_evictions=" +
                        std::to_string(result.memory_event_summary.kv_eviction_events) +
                        ", evicted_requests=" +
                        std::to_string(result.memory_event_summary.evicted_request_count) +
                        ", page_contention_events=" +
                        std::to_string(result.memory_event_summary.page_contention_events) +
                        ", total_kv_pages=" +
                        std::to_string(result.memory_event_summary.total_kv_pages) +
                        ", pressure_delta=" + std::to_string(pressure_delta) +
                        ", page_contention_delta=" + std::to_string(page_contention_delta) + ".";
                    report.open_gaps.push_back(
                        "Held-out memory eviction baseline mismatch detected for " +
                        baseline_lookup.manifest.manifest_id + ".");
                }
            }

            if (baseline_lookup.manifest.expected_memory_hierarchy_calibration_min_samples == 0) {
                multi_sample_memory_hierarchy_calibration_check.status = "expected_absence";
                multi_sample_memory_hierarchy_calibration_check.detail =
                    "Multi-sample memory hierarchy calibration is not expected for this validation scope.";
            } else if (calibration_inputs_check.status != "pass") {
                multi_sample_memory_hierarchy_calibration_check.status = "partial";
                multi_sample_memory_hierarchy_calibration_check.detail =
                    "Multi-sample memory hierarchy calibration could not be checked because calibration inputs are incomplete.";
                report.open_gaps.push_back(
                    "Multi-sample memory hierarchy calibration inputs are incomplete.");
            } else {
                const auto calibration_evidence = inspect_memory_hierarchy_calibration_inputs(
                    baseline_lookup.package_path,
                    report.calibration_inputs);
                if (calibration_evidence.found_profile &&
                    calibration_evidence.matching_sample_count >=
                        baseline_lookup.manifest.expected_memory_hierarchy_calibration_min_samples) {
                    multi_sample_memory_hierarchy_calibration_check.status = "pass";
                    multi_sample_memory_hierarchy_calibration_check.detail =
                        "Held-out multi-sample memory hierarchy calibration matched " +
                        std::to_string(calibration_evidence.matching_sample_count) +
                        " observed sample(s) with KV pressure and page-contention evidence.";
                } else {
                    multi_sample_memory_hierarchy_calibration_check.status = "partial";
                    multi_sample_memory_hierarchy_calibration_check.detail =
                        "Held-out multi-sample memory hierarchy calibration is incomplete: matched_samples=" +
                        std::to_string(calibration_evidence.matching_sample_count) +
                        ", required_samples=" +
                        std::to_string(
                            baseline_lookup.manifest.expected_memory_hierarchy_calibration_min_samples) +
                        ". " + calibration_evidence.failure_detail;
                    report.open_gaps.push_back(
                        "Held-out multi-sample memory hierarchy calibration is incomplete for " +
                        baseline_lookup.manifest.manifest_id + ".");
                }
            }

            const bool has_fabric_feedback_policy_baseline =
                baseline_lookup.manifest.expected_fabric_backpressure_event_count > 0 ||
                !baseline_lookup.manifest.expected_fabric_feedback_scheduler.empty() ||
                !baseline_lookup.manifest.expected_fabric_feedback_action.empty() ||
                baseline_lookup.manifest.expected_fabric_feedback_prefill_batch_limit > 0 ||
                baseline_lookup.manifest.expected_fabric_feedback_application_min_s2_nodes > 0;
            const bool has_runtime_fabric_feedback_evidence =
                result.runtime_event_summary.fabric_backpressure_events > 0 ||
                result.runtime_event_summary.has_fabric_backpressure_policy_recommendation ||
                result.runtime_event_summary.has_fabric_backpressure_policy_application;
            if (!has_fabric_feedback_policy_baseline) {
                if (!has_runtime_fabric_feedback_evidence) {
                    fabric_feedback_policy_check.status = "expected_absence";
                    fabric_feedback_policy_check.detail =
                        "Fabric feedback policy baseline is not expected for this validation scope.";
                } else {
                    fabric_feedback_policy_check.status = "partial";
                    fabric_feedback_policy_check.detail =
                        "Held-out manifest did not declare fabric feedback policy baseline fields.";
                    report.open_gaps.push_back(
                        "Held-out manifest is missing fabric feedback policy baseline fields.");
                }
            } else if (!result.runtime_event_summary.has_fabric_backpressure_policy_recommendation ||
                       !result.runtime_event_summary.has_fabric_backpressure_policy_application) {
                fabric_feedback_policy_check.status = "partial";
                fabric_feedback_policy_check.detail =
                    "Held-out fabric feedback policy baseline exists, but S1 recommendation or lowering preview evidence is missing.";
                report.open_gaps.push_back(
                    "Held-out fabric feedback policy validation is missing S1 recommendation or S2 lowering preview evidence.");
            } else {
                const bool event_count_ok =
                    result.runtime_event_summary.fabric_backpressure_events ==
                    baseline_lookup.manifest.expected_fabric_backpressure_event_count;
                const bool scheduler_ok =
                    baseline_lookup.manifest.expected_fabric_feedback_scheduler.empty() ||
                    result.runtime_event_summary.fabric_backpressure_recommended_scheduler ==
                        baseline_lookup.manifest.expected_fabric_feedback_scheduler;
                const bool action_ok =
                    baseline_lookup.manifest.expected_fabric_feedback_action.empty() ||
                    result.runtime_event_summary.fabric_backpressure_recommended_action ==
                        baseline_lookup.manifest.expected_fabric_feedback_action;
                const bool prefill_limit_ok =
                    baseline_lookup.manifest.expected_fabric_feedback_prefill_batch_limit == 0 ||
                    result.runtime_event_summary.fabric_backpressure_recommended_prefill_batch_limit ==
                        baseline_lookup.manifest.expected_fabric_feedback_prefill_batch_limit;
                const bool application_scheduler_ok =
                    baseline_lookup.manifest.expected_fabric_feedback_scheduler.empty() ||
                    result.runtime_event_summary.fabric_backpressure_applied_scheduler ==
                        baseline_lookup.manifest.expected_fabric_feedback_scheduler;
                const bool application_nodes_ok =
                    baseline_lookup.manifest.expected_fabric_feedback_application_min_s2_nodes == 0 ||
                    result.runtime_event_summary.fabric_backpressure_applied_s2_node_count >=
                        baseline_lookup.manifest.expected_fabric_feedback_application_min_s2_nodes;
                if (event_count_ok &&
                    scheduler_ok &&
                    action_ok &&
                    prefill_limit_ok &&
                    application_scheduler_ok &&
                    application_nodes_ok) {
                    fabric_feedback_policy_check.status = "pass";
                    fabric_feedback_policy_check.detail =
                        "Held-out fabric feedback policy baseline matched fabric feedback policy recommendation and lowering preview application.";
                } else {
                    fabric_feedback_policy_check.status = "fail";
                    fabric_feedback_policy_check.detail =
                        "Held-out fabric feedback policy mismatch: fabric_backpressure_events=" +
                        std::to_string(result.runtime_event_summary.fabric_backpressure_events) +
                        ", recommended_scheduler=" +
                        result.runtime_event_summary.fabric_backpressure_recommended_scheduler +
                        ", recommended_action=" +
                        result.runtime_event_summary.fabric_backpressure_recommended_action +
                        ", recommended_prefill_batch_limit=" +
                        std::to_string(result.runtime_event_summary.fabric_backpressure_recommended_prefill_batch_limit) +
                        ", applied_scheduler=" +
                        result.runtime_event_summary.fabric_backpressure_applied_scheduler +
                        ", applied_s2_node_count=" +
                        std::to_string(result.runtime_event_summary.fabric_backpressure_applied_s2_node_count) + ".";
                    report.open_gaps.push_back(
                        "Held-out fabric feedback policy baseline mismatch detected for " +
                        baseline_lookup.manifest.manifest_id + ".");
                }
            }

            if (baseline_lookup.manifest.expected_fabric_feedback_calibration_min_windows == 0) {
                multi_window_fabric_feedback_calibration_check.status = "expected_absence";
                multi_window_fabric_feedback_calibration_check.detail =
                    "Multi-window fabric feedback policy calibration is not expected for this validation scope.";
            } else if (calibration_inputs_check.status != "pass") {
                multi_window_fabric_feedback_calibration_check.status = "partial";
                multi_window_fabric_feedback_calibration_check.detail =
                    "Multi-window fabric feedback policy calibration could not be checked because calibration inputs are incomplete.";
                report.open_gaps.push_back(
                    "Multi-window fabric feedback policy calibration inputs are incomplete.");
            } else {
                const auto calibration_evidence = inspect_fabric_feedback_calibration_inputs(
                    baseline_lookup.package_path,
                    report.calibration_inputs,
                    baseline_lookup.manifest.expected_fabric_feedback_scheduler,
                    baseline_lookup.manifest.expected_fabric_feedback_action);
                if (calibration_evidence.found_profile &&
                    calibration_evidence.matching_window_count >=
                        baseline_lookup.manifest.expected_fabric_feedback_calibration_min_windows) {
                    multi_window_fabric_feedback_calibration_check.status = "pass";
                    multi_window_fabric_feedback_calibration_check.detail =
                        "Held-out multi-window fabric feedback policy calibration matched " +
                        std::to_string(calibration_evidence.matching_window_count) +
                        " observed window(s) for scheduler " +
                        baseline_lookup.manifest.expected_fabric_feedback_scheduler + ".";
                } else {
                    multi_window_fabric_feedback_calibration_check.status = "partial";
                    multi_window_fabric_feedback_calibration_check.detail =
                        "Held-out multi-window fabric feedback policy calibration is incomplete: matched_windows=" +
                        std::to_string(calibration_evidence.matching_window_count) +
                        ", required_windows=" +
                        std::to_string(
                            baseline_lookup.manifest.expected_fabric_feedback_calibration_min_windows) +
                        ". " + calibration_evidence.failure_detail;
                    report.open_gaps.push_back(
                        "Held-out multi-window fabric feedback policy calibration is incomplete for " +
                        baseline_lookup.manifest.manifest_id + ".");
                }
            }

            if (baseline_lookup.manifest.expected_production_trace_calibration_min_windows == 0) {
                const auto calibration_evidence = calibration_inputs_check.status == "pass"
                    ? inspect_production_trace_calibration_inputs(
                          baseline_lookup.package_path,
                          report.calibration_inputs)
                    : ProductionTraceCalibrationCoverageEvidence{};
                const std::vector<std::string> missing_scopes =
                    missing_production_trace_calibration_scopes(calibration_evidence.matched_scopes);
                production_trace_calibration_coverage_check.status = "partial";
                production_trace_calibration_coverage_check.detail =
                    "Production-trace calibration coverage is not required by this example held-out manifest; production high-fidelity claims remain blocked until production-trace calibration windows are declared; missing production calibration scopes: " +
                    join_with_comma(missing_scopes) + "; matched production calibration scopes: " +
                    join_with_comma(calibration_evidence.matched_scopes) + ".";
                report.benchmark_manifests.push_back(
                    "calibration-gate:production_trace_calibration_coverage:partial:not_required");
                for (const auto& scope : calibration_evidence.matched_scopes) {
                    report.benchmark_manifests.push_back(
                        "calibration-gate:production_trace_calibration_coverage:matched:" + scope);
                }
                for (const auto& scope : missing_scopes) {
                    report.benchmark_manifests.push_back(
                        "calibration-gate:production_trace_calibration_coverage:missing:" + scope);
                }
            } else if (calibration_inputs_check.status != "pass") {
                production_trace_calibration_coverage_check.status = "partial";
                production_trace_calibration_coverage_check.detail =
                    "Production-trace calibration coverage could not be checked because calibration inputs are incomplete.";
                report.benchmark_manifests.push_back(
                    "calibration-gate:production_trace_calibration_coverage:partial:inputs_incomplete");
                report.open_gaps.push_back(
                    "Production-trace calibration coverage inputs are incomplete.");
            } else {
                const auto calibration_evidence = inspect_production_trace_calibration_inputs(
                    baseline_lookup.package_path,
                    report.calibration_inputs);
                const std::vector<std::string> missing_scopes =
                    missing_production_trace_calibration_scopes(calibration_evidence.matched_scopes);
                const std::vector<std::string> insufficient_scopes =
                    insufficient_production_trace_calibration_scopes(
                        calibration_evidence,
                        baseline_lookup.manifest.expected_production_trace_calibration_min_windows_per_scope);
                if (calibration_evidence.found_profile &&
                    calibration_evidence.matching_window_count >=
                        baseline_lookup.manifest.expected_production_trace_calibration_min_windows &&
                    missing_scopes.empty() &&
                    insufficient_scopes.empty()) {
                    production_trace_calibration_coverage_check.status = "pass";
                    production_trace_calibration_coverage_check.detail =
                        "Production-trace calibration coverage matched " +
                        std::to_string(calibration_evidence.matching_window_count) +
                        " real-trace calibration window(s); required production windows per scope: " +
                        std::to_string(
                            baseline_lookup.manifest.expected_production_trace_calibration_min_windows_per_scope) +
                        "; production scope windows: " +
                        production_trace_scope_counts_summary(calibration_evidence) +
                        "; matched production calibration scopes: " +
                        join_with_comma(calibration_evidence.matched_scopes) + ".";
                    report.benchmark_manifests.push_back(
                        "calibration-gate:production_trace_calibration_coverage:pass:matched");
                    for (const auto& scope : calibration_evidence.matched_scopes) {
                        report.benchmark_manifests.push_back(
                            "calibration-gate:production_trace_calibration_coverage:matched:" + scope);
                    }
                } else {
                    production_trace_calibration_coverage_check.status = "partial";
                    production_trace_calibration_coverage_check.detail =
                        "Production-trace calibration coverage is incomplete: matched_windows=" +
                        std::to_string(calibration_evidence.matching_window_count) +
                        ", required_windows=" +
                        std::to_string(
                            baseline_lookup.manifest.expected_production_trace_calibration_min_windows) +
                        ", required_windows_per_scope=" +
                        std::to_string(
                            baseline_lookup.manifest.expected_production_trace_calibration_min_windows_per_scope) +
                        ", production scope windows: " +
                        production_trace_scope_counts_summary(calibration_evidence) +
                        ", missing production calibration scopes: " + join_with_comma(missing_scopes) +
                        ", insufficient production calibration scopes: " +
                        join_with_comma(insufficient_scopes) +
                        ", matched production calibration scopes: " +
                        join_with_comma(calibration_evidence.matched_scopes) +
                        ". " + calibration_evidence.failure_detail;
                    report.benchmark_manifests.push_back(
                        "calibration-gate:production_trace_calibration_coverage:partial:insufficient");
                    for (const auto& scope : calibration_evidence.matched_scopes) {
                        report.benchmark_manifests.push_back(
                            "calibration-gate:production_trace_calibration_coverage:matched:" + scope);
                    }
                    for (const auto& scope : missing_scopes) {
                        report.benchmark_manifests.push_back(
                            "calibration-gate:production_trace_calibration_coverage:missing:" + scope);
                    }
                    report.open_gaps.push_back(
                        "Production-trace calibration coverage is incomplete for " +
                        baseline_lookup.manifest.manifest_id + ".");
                }
            }
        }
    } else {
        baseline_manifest_check.status = "expected_absence";
        baseline_manifest_check.detail =
            "Held-out baseline manifest lookup is only active for held-out real-trace validation lanes.";
        calibration_inputs_check.status = "expected_absence";
        calibration_inputs_check.detail =
            "Calibration input attachment is only active for held-out real-trace validation lanes.";
        baseline_consistency_check.status = "expected_absence";
        baseline_consistency_check.detail =
            "Held-out baseline consistency checks are only active for held-out real-trace validation lanes.";
        error_budget_check.status = "expected_absence";
        error_budget_check.detail =
            "Layer-wise held-out error budget checks are only active for held-out real-trace validation lanes.";
        device_contention_check.status = "expected_absence";
        device_contention_check.detail =
            "Held-out device contention consistency checks are only active for held-out real-trace validation lanes.";
        multi_sample_device_contention_calibration_check.status = "expected_absence";
        multi_sample_device_contention_calibration_check.detail =
            "Multi-sample device contention calibration checks are only active for held-out real-trace validation lanes.";
        memory_eviction_check.status = "expected_absence";
        memory_eviction_check.detail =
            "Held-out memory eviction consistency checks are only active for held-out real-trace validation lanes.";
        multi_sample_memory_hierarchy_calibration_check.status = "expected_absence";
        multi_sample_memory_hierarchy_calibration_check.detail =
            "Multi-sample memory hierarchy calibration checks are only active for held-out real-trace validation lanes.";
        fabric_feedback_policy_check.status = "expected_absence";
        fabric_feedback_policy_check.detail =
            "Held-out fabric feedback policy consistency checks are only active for held-out real-trace validation lanes.";
        multi_window_fabric_feedback_calibration_check.status = "expected_absence";
        multi_window_fabric_feedback_calibration_check.detail =
            "Multi-window fabric feedback policy calibration checks are only active for held-out real-trace validation lanes.";
        production_trace_calibration_coverage_check.status = "expected_absence";
        production_trace_calibration_coverage_check.detail =
            "Production-trace calibration coverage checks are only active for held-out real-trace validation lanes.";
    }
    report.checks.push_back(baseline_manifest_check);
    report.checks.push_back(calibration_inputs_check);
    report.checks.push_back(baseline_consistency_check);
    report.checks.push_back(error_budget_check);
    report.checks.push_back(device_contention_check);
    report.checks.push_back(multi_sample_device_contention_calibration_check);
    report.checks.push_back(memory_eviction_check);
    report.checks.push_back(multi_sample_memory_hierarchy_calibration_check);
    report.checks.push_back(fabric_feedback_policy_check);
    report.checks.push_back(multi_window_fabric_feedback_calibration_check);
    report.checks.push_back(production_trace_calibration_coverage_check);
    finalize_validation_claim_summary(report);

    report.completeness = 0.25;
    for (const auto& check : report.checks) {
        if (check.status == "pass") {
            report.completeness += 0.15;
        } else if (check.status == "expected_absence") {
            report.completeness += 0.10;
        } else if (check.status == "partial") {
            report.completeness += 0.05;
        }
    }
    if (report.completeness > 0.95) {
        report.completeness = 0.95;
    }
    return report;
}

} // namespace TileSim::Core::layer_detail
