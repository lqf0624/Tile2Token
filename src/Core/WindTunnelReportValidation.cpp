#include "WindTunnelInternal.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <limits>
#include <map>
#include <set>
#include <utility>

namespace TileSim::Core {

using wind_tunnel::ExecutionObservationAudit;
using wind_tunnel::audit_execution_observation;
using wind_tunnel::audit_held_out_gate;
using wind_tunnel::execution_observation_matches_artifacts;
using wind_tunnel::kRunEvidenceArtifactId;
using wind_tunnel::same_trace_provenance;
using wind_tunnel::supported_trace_provenance;
using wind_tunnel::to_lower_copy;

ContractResult validate_f6b_contract_set(const MetricsReport &metrics,
                                         const TailCauseChainReport *tail,
                                         const S7ExecutionEnvelope &envelope,
                                         const ValidationReport &validation,
                                         const RunBoundDesEvidence *run_bound_des,
                                         const WindTunnelRunSummary &summary,
                                         const SubsystemExecutionResult &execution_result) {
    const auto fail = [](const std::string &code, const std::string &message,
                         const std::string &path) {
        return contract_fail_closed(ErrorCategory::ContractViolation, code, message, path);
    };
    if (metrics.schema_version != kMetricsReportSchemaVersion) {
        return fail("F6B_UNSUPPORTED_METRICS_SCHEMA", "unsupported metrics schema",
                    "/metrics/schema_version");
    }
    if (envelope.schema_version != kS7ExecutionEnvelopeSchemaVersion) {
        return fail("F6B_UNSUPPORTED_ENVELOPE_SCHEMA", "unsupported execution-envelope schema",
                    "/execution_envelope/schema_version");
    }
    if (validation.schema_version != kValidationReportSchemaVersion) {
        return fail("F6B_UNSUPPORTED_VALIDATION_SCHEMA", "unsupported validation schema",
                    "/validation/schema_version");
    }
    if (tail != nullptr && tail->schema_version != kTailCauseChainReportSchemaVersion) {
        return fail("F6B_UNSUPPORTED_TAIL_SCHEMA", "unsupported tail schema",
                    "/tail/schema_version");
    }
    if (metrics.run_id.empty() || metrics.run_id != envelope.run_id ||
        metrics.run_id != validation.run_id || metrics.run_id != summary.run_id ||
        (tail != nullptr && metrics.run_id != tail->run_id) ||
        (run_bound_des != nullptr && metrics.run_id != run_bound_des->run_id)) {
        return fail("F6B_RUN_BINDING_MISMATCH", "all F6B artifacts must bind the same run_id",
                    "/run_id");
    }
    const ExecutionObservationAudit execution = audit_execution_observation(execution_result);
    if (!execution_observation_matches_artifacts(execution, envelope, summary)) {
        return fail("F6B_EXECUTION_OBSERVATION_MISMATCH",
                    "summary and execution-envelope measurements must be nonnegative and match "
                    "the runtime trace and Fabric timeline",
                    "/execution_envelope");
    }
    if (!supported_trace_provenance(metrics.trace_provenance)) {
        return fail("F6B_PROVENANCE_UPGRADE_REJECTED",
                    "F6B source mode, calibration level, and claim scope must form a supported "
                    "provenance tuple",
                    "/metrics/trace_provenance");
    }
    if (!same_trace_provenance(metrics.trace_provenance, envelope.trace_provenance)) {
        return fail("F6B_CROSS_ARTIFACT_PROVENANCE_MISMATCH",
                    "metrics and execution envelope must preserve one complete trace provenance tuple",
                    "/execution_envelope/trace_provenance");
    }
    if (!same_trace_provenance(metrics.trace_provenance, validation.trace_provenance)) {
        return fail("F6B_CROSS_ARTIFACT_PROVENANCE_MISMATCH",
                    "metrics and validation must preserve one complete trace provenance tuple",
                    "/validation/trace_provenance");
    }
    if (tail != nullptr &&
        !same_trace_provenance(metrics.trace_provenance, tail->trace_provenance)) {
        return fail("F6B_CROSS_ARTIFACT_PROVENANCE_MISMATCH",
                    "metrics and tail attribution must preserve one complete trace provenance tuple",
                    "/tail/trace_provenance");
    }
    if (run_bound_des != nullptr &&
        !same_trace_provenance(metrics.trace_provenance, run_bound_des->provenance)) {
        return fail("F6B_CROSS_ARTIFACT_PROVENANCE_MISMATCH",
                    "metrics and run-bound DES evidence must preserve one complete trace provenance tuple",
                    "/run_bound_des/provenance");
    }

    const bool metrics_expected_absence =
        metrics.report_id.empty() && metrics.trace_name.empty() && metrics.metric_lane.empty() &&
        metrics.evidence_tier.empty() &&
        metrics.claim_scope_summary.empty() && metrics.metric_scope.empty() &&
        metrics.request_count == 0 && metrics.completed_request_count == 0 &&
        metrics.rejected_request_count == 0 && metrics.throughput_requests_per_second == 0.0 &&
        metrics.request_metrics.empty() && metrics.ttft_distribution.sample_count == 0 &&
        metrics.tpot_distribution.sample_count == 0 &&
        metrics.end_to_end_latency_distribution.sample_count == 0 &&
        !metrics.has_resource_boundary_evidence && !metrics.has_resource_convergence_evidence &&
        !metrics.system_metrics.has_fabric_timeline &&
        metrics.system_metrics.fabric_record_count == 0 &&
        metrics.system_metrics.fabric_domain_utilization.empty() &&
        metrics.system_metrics.request_fabric_contributions.empty() &&
        metrics.system_metrics.phase_fabric_contributions.empty();
    const auto metric_claim_matches = [&]() {
        if (metrics_expected_absence) {
            return true;
        }
        if (metrics.claim_scope_summary.empty()) {
            return false;
        }
        const std::string normalized_claim = to_lower_copy(metrics.claim_scope_summary);
        const auto contains = [&](const std::string &text) {
            return normalized_claim.find(text) != std::string::npos;
        };
        const bool claims_held_out = contains("held_out") || contains("held-out");
        const bool claims_calibrated_prediction =
            contains("calibrated_prediction") || contains("calibrated prediction");
        const bool claims_hardware_equivalence = contains("hardware-equivalence");
        const TraceProvenance &provenance = metrics.trace_provenance;
        if (provenance.source_mode == TraceSourceMode::SyntheticTrace ||
            provenance.source_mode == TraceSourceMode::CompatibilityHarnessTrace) {
            return !claims_held_out && !claims_calibrated_prediction &&
                   !claims_hardware_equivalence;
        }
        if (provenance.source_mode == TraceSourceMode::RealTrace &&
            provenance.calibration_level != CalibrationLevel::HeldOutValidated) {
            return !claims_held_out;
        }
        return true;
    };
    const auto evidence_fields_match_provenance = [&]() {
        if (execution_result.has_dense_model_execution) {
            const std::string scope = "Uncalibrated analytical model prediction on global DES; scope limited to model consistency and exploration.";
            return metrics.metric_lane == "model_consistency" &&
                   metrics.evidence_tier == "uncalibrated_model_prediction" &&
                   validation.validation_lane == "model_consistency" &&
                   validation.evidence_tier == "uncalibrated_model_prediction" &&
                   metrics.claim_scope_summary == scope && validation.claim_scope_summary == scope;
        }
        const auto one_of = [](const std::string &value,
                               std::initializer_list<const char *> allowed) {
            return std::any_of(allowed.begin(), allowed.end(), [&](const char *candidate) {
                return value == candidate;
            });
        };
        const TraceProvenance &provenance = metrics.trace_provenance;
        bool metrics_match = false;
        bool validation_match = false;
        if (provenance.source_mode == TraceSourceMode::SyntheticTrace) {
            metrics_match =
                metrics_expected_absence ||
                (metrics.metric_lane == "synthetic_consistency" &&
                 one_of(metrics.evidence_tier,
                        {"synthetic_consistency",
                         "synthetic_consistency_with_resource_convergence",
                         "synthetic_resource_boundary_evidence"}));
            validation_match =
                validation.validation_lane == "synthetic_consistency" &&
                validation.evidence_tier == "synthetic_consistency" &&
                validation.claim_scope_summary ==
                    "Synthetic-trace evidence supports consistency and exploratory or "
                    "comparative analysis only; it is not held-out real-trace evidence.";
        } else if (provenance.source_mode == TraceSourceMode::CompatibilityHarnessTrace) {
            metrics_match =
                metrics_expected_absence ||
                (metrics.metric_lane == "compatibility_cross_check" &&
                 one_of(metrics.evidence_tier,
                        {"compatibility_metric_cross_check",
                         "compatibility_resource_boundary_evidence"}));
            validation_match =
                validation.validation_lane == "compatibility_cross_check" &&
                validation.evidence_tier == "compatibility_semantic_cross_check" &&
                validation.claim_scope_summary ==
                    "Compatibility-harness evidence supports semantic extraction and "
                    "cross-checking only; it is not hardware-equivalence evidence.";
        } else if (provenance.source_mode == TraceSourceMode::RealTrace &&
                   provenance.calibration_level == CalibrationLevel::HeldOutValidated &&
                   provenance.allowed_claim_scope == AllowedClaimScope::HeldOutValidation) {
            metrics_match =
                metrics_expected_absence ||
                (metrics.metric_lane == "held_out_real_trace" &&
                 one_of(metrics.evidence_tier,
                        {"held_out_metric_with_resource_convergence",
                         "held_out_metric_runtime_only", "held_out_resource_boundary_evidence",
                         "real_trace_incomplete"}));
            validation_match =
                validation.validation_lane == "held_out_real_trace" &&
                ((validation.evidence_tier == "held_out_validation" &&
                  validation.claim_scope_summary ==
                      "Held-out real-trace evidence is attached; claims may use "
                      "held_out_validation within this validation scope.") ||
                 (validation.evidence_tier == "real_trace_incomplete" &&
                  validation.claim_scope_summary ==
                      "Real-trace provenance requested held-out validation, but baseline or "
                      "calibration evidence is incomplete; claims remain bounded."));
        } else if (provenance.source_mode == TraceSourceMode::RealTrace) {
            metrics_match =
                metrics_expected_absence ||
                (metrics.metric_lane == "real_trace_calibration" &&
                 one_of(metrics.evidence_tier,
                        {"real_trace_metric_calibration",
                         "real_trace_resource_boundary_evidence"}));
            validation_match =
                validation.validation_lane == "real_trace_calibration" &&
                validation.evidence_tier == "real_trace_calibration" &&
                validation.claim_scope_summary ==
                    "Real-trace evidence is available for calibration context, but this report "
                    "is not held-out validation.";
        }
        return metrics_match && validation_match && metric_claim_matches();
    };
    if (!evidence_fields_match_provenance()) {
        return fail("F6B_EVIDENCE_SCOPE_MISMATCH",
                    "metrics and validation lane, evidence tier, and claim scope must be derived "
                    "from the common trace provenance (metrics=" +
                        metrics.metric_lane + "/" + metrics.evidence_tier + ", validation=" +
                        validation.validation_lane + "/" + validation.evidence_tier + ")",
                    "/metrics/evidence_tier");
    }

    const auto finite_metrics = [&]() {
        if (!std::isfinite(metrics.throughput_requests_per_second) ||
            !std::isfinite(metrics.system_metrics.fabric_utilization_ratio) ||
            !std::isfinite(metrics.system_metrics.max_fabric_backpressure_delay_us) ||
            !std::isfinite(metrics.resource_boundary_evidence.total_estimated_latency_us) ||
            !std::isfinite(metrics.resource_boundary_evidence.max_estimated_latency_us)) {
            return false;
        }
        const auto finite_domain = [](const FabricDomainUtilizationRecord &record) {
            return std::isfinite(record.utilization_ratio) &&
                   std::isfinite(record.queue_delay_us) &&
                   std::isfinite(record.congestion_delay_us) &&
                   std::isfinite(record.runtime_us) &&
                   std::isfinite(record.queue_delay_ratio) &&
                   std::isfinite(record.congestion_delay_ratio);
        };
        const auto finite_request = [](const FabricRequestContributionRecord &record) {
            return std::isfinite(record.queue_delay_us) &&
                   std::isfinite(record.congestion_delay_us) &&
                   std::isfinite(record.runtime_us) &&
                   std::isfinite(record.queue_delay_ratio) &&
                   std::isfinite(record.congestion_delay_ratio);
        };
        const auto finite_phase = [](const FabricPhaseContributionRecord &record) {
            return std::isfinite(record.queue_delay_us) &&
                   std::isfinite(record.congestion_delay_us) &&
                   std::isfinite(record.runtime_us) &&
                   std::isfinite(record.queue_delay_ratio) &&
                   std::isfinite(record.congestion_delay_ratio) &&
                   std::isfinite(record.memory_latency_us) &&
                   std::isfinite(record.device_latency_us) &&
                   std::isfinite(record.device_occupancy_ratio) &&
                   std::isfinite(record.device_contention_delay_us);
        };
        const auto &pd = metrics.system_metrics.pd_disaggregation;
        return std::all_of(metrics.system_metrics.fabric_domain_utilization.begin(),
                           metrics.system_metrics.fabric_domain_utilization.end(),
                           finite_domain) &&
               std::all_of(metrics.system_metrics.request_fabric_contributions.begin(),
                           metrics.system_metrics.request_fabric_contributions.end(),
                           finite_request) &&
               std::all_of(metrics.system_metrics.phase_fabric_contributions.begin(),
                           metrics.system_metrics.phase_fabric_contributions.end(), finite_phase) &&
               std::isfinite(pd.handoff_latency_us) &&
               std::isfinite(pd.handoff_queue_delay_us) &&
               std::isfinite(pd.handoff_congestion_delay_us) &&
               std::isfinite(pd.handoff_runtime_us);
    };
    const auto finite_tail = [&]() {
        if (tail == nullptr) {
            return true;
        }
        return std::all_of(tail->contributing_factors.begin(), tail->contributing_factors.end(),
                           [](const TailContributingFactor &factor) {
                               return std::isfinite(factor.score);
                           }) &&
               std::all_of(tail->attribution_ranking.begin(), tail->attribution_ranking.end(),
                           [](const TailAttributionRankRecord &record) {
                               return std::isfinite(record.score_ps) && std::isfinite(record.share);
                           }) &&
               std::isfinite(tail->attribution_score_total_ps) &&
               std::isfinite(tail->attribution_share_sum) && std::isfinite(tail->confidence) &&
               std::isfinite(tail->completeness);
    };
    const bool finite_validation =
        std::isfinite(summary.end_to_end_latency_us) &&
        std::isfinite(envelope.end_to_end_latency_us) && std::isfinite(validation.completeness) &&
        std::all_of(validation.error_budget.begin(), validation.error_budget.end(),
                    [](const LayerErrorBudgetEntry &entry) {
                        return std::isfinite(entry.observed_value) &&
                               std::isfinite(entry.expected_value) &&
                               std::isfinite(entry.absolute_error) &&
                               std::isfinite(entry.tolerance);
                    });
    if (!finite_metrics() || !finite_tail() || !finite_validation) {
        return fail("F6B_NONFINITE_SERIALIZED_VALUE",
                    "every floating-point value serialized by F6B artifacts must be finite",
                    "/metrics");
    }
    for (size_t index = 0; index < validation.error_budget.size(); ++index) {
        const auto &entry = validation.error_budget[index];
        const double expected_absolute_error =
            std::abs(entry.observed_value - entry.expected_value);
        const std::string expected_status =
            expected_absolute_error <= entry.tolerance ? "pass" : "fail";
        if (entry.metric_id.empty() || entry.subsystem.empty() || entry.unit.empty() ||
            entry.tolerance < 0.0 || entry.absolute_error != expected_absolute_error ||
            entry.status != expected_status) {
            return fail("F6B_ERROR_BUDGET_ARITHMETIC_MISMATCH",
                        "validation error-budget entries must recompute absolute error and pass "
                        "status from finite values and a nonnegative tolerance",
                        "/validation/error_budget/" + std::to_string(index));
        }
    }
    const auto held_out_error_budget_checks = std::count_if(
        validation.checks.begin(), validation.checks.end(),
        [](const ValidationCheck &check) { return check.check_id == "held_out_error_budget"; });
    const bool held_out_error_budget_lane =
        validation.validation_lane == "held_out_real_trace" &&
        validation.trace_provenance.source_mode == TraceSourceMode::RealTrace &&
        validation.trace_provenance.calibration_level == CalibrationLevel::HeldOutValidated &&
        validation.trace_provenance.allowed_claim_scope == AllowedClaimScope::HeldOutValidation;
    const auto held_out_error_budget_check = std::find_if(
        validation.checks.begin(), validation.checks.end(),
        [](const ValidationCheck &check) { return check.check_id == "held_out_error_budget"; });
    const bool held_out_error_budget_claimed =
        held_out_error_budget_check != validation.checks.end() &&
        (held_out_error_budget_check->status == "pass" ||
         held_out_error_budget_check->status == "fail");
    if ((!validation.error_budget.empty() || held_out_error_budget_claimed) &&
        !held_out_error_budget_lane) {
        return fail("F6B_ERROR_BUDGET_PROVENANCE_MISMATCH",
                    "error-budget entries and pass/fail held_out_error_budget checks require "
                    "held-out real-trace provenance",
                    "/validation/error_budget");
    }
    if (!validation.error_budget.empty()) {
        const bool entries_passed =
            std::all_of(validation.error_budget.begin(), validation.error_budget.end(),
                        [](const LayerErrorBudgetEntry &entry) { return entry.status == "pass"; });
        const std::string expected_status = entries_passed ? "pass" : "fail";
        if (held_out_error_budget_checks != 1 ||
            held_out_error_budget_check == validation.checks.end() ||
            held_out_error_budget_check->status != expected_status) {
            return fail("F6B_ERROR_BUDGET_AGGREGATE_MISMATCH",
                        "the unique held_out_error_budget check must equal the aggregate status "
                        "of the recomputed error-budget entries",
                        "/validation/checks/held_out_error_budget");
        }
    } else {
        if (held_out_error_budget_claimed) {
            return fail("F6B_ERROR_BUDGET_AGGREGATE_MISMATCH",
                        "held_out_error_budget cannot report pass or fail without recomputable "
                        "error-budget entries",
                        "/validation/checks/held_out_error_budget");
        }
    }
    if (validation.evidence_tier == "held_out_validation" &&
        !audit_held_out_gate(metrics, execution, envelope, validation, summary).passed) {
        return fail("F6B_HELD_OUT_GATE_EVIDENCE_INVALID",
                    "held-out validation claims require the complete report-backed baseline, "
                    "calibration-input, consistency, and error-budget gate",
                    "/validation/evidence_tier");
    }
    const auto metric_ranges_valid = [&]() {
        const auto nonnegative = [](const double value) { return value >= 0.0; };
        const auto ratio = [](const double value) { return value >= 0.0 && value <= 1.0; };
        if (!nonnegative(metrics.throughput_requests_per_second) ||
            !ratio(metrics.system_metrics.fabric_utilization_ratio) ||
            !nonnegative(metrics.system_metrics.max_fabric_backpressure_delay_us) ||
            !nonnegative(metrics.resource_boundary_evidence.total_estimated_latency_us) ||
            !nonnegative(metrics.resource_boundary_evidence.max_estimated_latency_us)) {
            return false;
        }
        const auto valid_domain = [&](const FabricDomainUtilizationRecord &record) {
            return ratio(record.utilization_ratio) && nonnegative(record.queue_delay_us) &&
                   nonnegative(record.congestion_delay_us) && nonnegative(record.runtime_us) &&
                   ratio(record.queue_delay_ratio) && ratio(record.congestion_delay_ratio);
        };
        const auto valid_request = [&](const FabricRequestContributionRecord &record) {
            return nonnegative(record.queue_delay_us) &&
                   nonnegative(record.congestion_delay_us) && nonnegative(record.runtime_us) &&
                   ratio(record.queue_delay_ratio) && ratio(record.congestion_delay_ratio);
        };
        const auto valid_phase = [&](const FabricPhaseContributionRecord &record) {
            return nonnegative(record.queue_delay_us) &&
                   nonnegative(record.congestion_delay_us) && nonnegative(record.runtime_us) &&
                   ratio(record.queue_delay_ratio) && ratio(record.congestion_delay_ratio) &&
                   nonnegative(record.memory_latency_us) &&
                   nonnegative(record.device_latency_us) && ratio(record.device_occupancy_ratio) &&
                   nonnegative(record.device_contention_delay_us);
        };
        const auto &pd = metrics.system_metrics.pd_disaggregation;
        return std::all_of(metrics.system_metrics.fabric_domain_utilization.begin(),
                           metrics.system_metrics.fabric_domain_utilization.end(), valid_domain) &&
               std::all_of(metrics.system_metrics.request_fabric_contributions.begin(),
                           metrics.system_metrics.request_fabric_contributions.end(),
                           valid_request) &&
               std::all_of(metrics.system_metrics.phase_fabric_contributions.begin(),
                           metrics.system_metrics.phase_fabric_contributions.end(), valid_phase) &&
               nonnegative(pd.handoff_latency_us) && nonnegative(pd.handoff_queue_delay_us) &&
               nonnegative(pd.handoff_congestion_delay_us) && nonnegative(pd.handoff_runtime_us);
    };
    if (!metric_ranges_valid()) {
        return fail("F6B_METRIC_VALUE_RANGE_INVALID",
                    "F6B throughput, delays, and latency metrics must be nonnegative, and "
                    "utilization or ratio metrics must remain within [0, 1]",
                    "/metrics");
    }

    if (metrics.observation_end_time_ps < metrics.observation_start_time_ps) {
        return fail("F6B_OBSERVATION_WINDOW_INVALID",
                    "metrics observation end time must not precede its start time",
                    "/metrics/summary/observation_end_time_ps");
    }

    std::set<std::string> request_ids;
    std::map<std::string, std::string> request_pointers;
    std::uint64_t completed_request_count = 0;
    std::uint64_t rejected_request_count = 0;
    for (size_t index = 0; index < metrics.request_metrics.size(); ++index) {
        const auto &record = metrics.request_metrics[index];
        const auto &id = record.request_id;
        if (id.empty() || !request_ids.insert(id).second) {
            return fail("F6B_DUPLICATE_REQUEST_ID", "request IDs must be nonempty and unique",
                        "/metrics/request_metrics/" + std::to_string(index) + "/request_id");
        }
        if (record.status != "completed" && record.status != "rejected" &&
            record.status != "incomplete") {
            return fail("F6B_REQUEST_STATUS_INVALID",
                        "request status must be completed, rejected, or incomplete",
                        "/metrics/request_metrics/" + std::to_string(index) + "/status");
        }
        completed_request_count += record.status == "completed" ? 1U : 0U;
        rejected_request_count += record.status == "rejected" ? 1U : 0U;
        const bool completed = record.status == "completed";
        if (completed &&
            (!record.has_first_token_time || record.first_token_time_ps < record.arrival_time_ps ||
             record.first_token_time_ps > record.completion_time_ps ||
             record.completion_time_ps < record.arrival_time_ps)) {
            return fail("F6B_REQUEST_TIME_RANGE_INVALID",
                        "completed requests must satisfy arrival <= first token <= completion",
                        "/metrics/request_metrics/" + std::to_string(index));
        }
        if (completed && (record.arrival_time_ps < metrics.observation_start_time_ps ||
                          record.completion_time_ps > metrics.observation_end_time_ps)) {
            return fail("F6B_REQUEST_OUTSIDE_OBSERVATION_WINDOW",
                        "completed request samples must be contained in the metrics observation "
                        "window used to compute throughput",
                        "/metrics/request_metrics/" + std::to_string(index));
        }
        const bool expected_end_to_end =
            completed && record.completion_time_ps >= record.arrival_time_ps;
        const bool expected_ttft = completed && record.has_first_token_time &&
                                   record.first_token_time_ps >= record.arrival_time_ps;
        const bool expected_tpot = expected_ttft && record.decode_step_count >= 2 &&
                                   record.completion_time_ps >= record.first_token_time_ps;
        if (record.has_end_to_end_latency_sample != expected_end_to_end ||
            (record.has_end_to_end_latency_sample &&
             record.end_to_end_latency_ps !=
                 record.completion_time_ps - record.arrival_time_ps) ||
            record.has_ttft_sample != expected_ttft || record.has_tpot_sample != expected_tpot ||
            (record.has_ttft_sample &&
             record.ttft_ps != record.first_token_time_ps - record.arrival_time_ps) ||
            (record.has_tpot_sample &&
             record.tpot_ps != (record.completion_time_ps - record.first_token_time_ps) /
                                   (record.decode_step_count - 1)) ||
            (!record.has_ttft_sample && record.ttft_ps != 0) ||
            (!record.has_tpot_sample && record.tpot_ps != 0) ||
            (!record.has_end_to_end_latency_sample && record.end_to_end_latency_ps != 0)) {
            return fail("F6B_METRIC_SAMPLE_ELIGIBILITY_INVALID",
                        "request metric eligibility and values must be derivable from status, "
                        "timestamps, and decode-step count",
                        "/metrics/request_metrics/" + std::to_string(index));
        }
        request_pointers.emplace(id, "/request_metrics/" + std::to_string(index));
    }
    if (metrics.request_count != metrics.request_metrics.size() ||
        metrics.completed_request_count != completed_request_count ||
        metrics.rejected_request_count != rejected_request_count) {
        return fail("F6B_REQUEST_COUNT_MISMATCH",
                    "aggregate request counts must match the underlying request records",
                    "/metrics/summary");
    }
    const std::uint64_t observation_window_ps =
        metrics.observation_end_time_ps - metrics.observation_start_time_ps;
    const double expected_throughput =
        observation_window_ps == 0
            ? 0.0
            : static_cast<double>(metrics.completed_request_count) * 1e12 /
                  static_cast<double>(observation_window_ps);
    const double throughput_tolerance =
        std::max(1.0, std::abs(expected_throughput)) * 1e-12;
    const bool throughput_matches =
        expected_throughput == 0.0
            ? metrics.throughput_requests_per_second == 0.0
            : std::abs(metrics.throughput_requests_per_second - expected_throughput) <=
                  throughput_tolerance;
    if (!throughput_matches) {
        return fail("F6B_THROUGHPUT_MISMATCH",
                    "throughput must be recomputed from completed requests and the observation "
                    "window; a zero-length window requires zero throughput",
                    "/metrics/summary/throughput_requests_per_second");
    }
    const auto summarize_values = [](std::vector<std::uint64_t> values) {
        MetricDistributionSummary summary;
        if (values.empty()) {
            return summary;
        }
        std::sort(values.begin(), values.end());
        const auto percentile = [&](const std::uint64_t value) {
            const std::uint64_t rank = std::max<std::uint64_t>(
                1, (value * static_cast<std::uint64_t>(values.size()) + 99) / 100);
            return values[static_cast<size_t>(std::min<std::uint64_t>(
                static_cast<std::uint64_t>(values.size() - 1), rank - 1))];
        };
        summary.sample_count = static_cast<std::uint64_t>(values.size());
        summary.p50_ps = percentile(50);
        summary.p95_ps = percentile(95);
        summary.p99_ps = percentile(99);
        summary.max_ps = values.back();
        return summary;
    };
    const auto collect_values = [&](std::uint64_t RequestMetricsRecord::*value,
                                    bool RequestMetricsRecord::*has_sample) {
        std::vector<std::uint64_t> values;
        for (const auto &record : metrics.request_metrics) {
            if (record.status == "completed" && record.*has_sample) {
                values.push_back(record.*value);
            }
        }
        return values;
    };
    MetricsReport expected_percentiles = metrics;
    expected_percentiles.ttft_distribution = summarize_values(collect_values(
        &RequestMetricsRecord::ttft_ps, &RequestMetricsRecord::has_ttft_sample));
    expected_percentiles.tpot_distribution = summarize_values(collect_values(
        &RequestMetricsRecord::tpot_ps, &RequestMetricsRecord::has_tpot_sample));
    expected_percentiles.end_to_end_latency_distribution = summarize_values(
        collect_values(&RequestMetricsRecord::end_to_end_latency_ps,
                       &RequestMetricsRecord::has_end_to_end_latency_sample));
    const auto same_distribution = [](const MetricDistributionSummary &left,
                                      const MetricDistributionSummary &right) {
        return left.sample_count == right.sample_count && left.p50_ps == right.p50_ps &&
               left.p95_ps == right.p95_ps && left.p99_ps == right.p99_ps &&
               left.max_ps == right.max_ps;
    };
    if (!same_distribution(metrics.ttft_distribution,
                           expected_percentiles.ttft_distribution) ||
        !same_distribution(metrics.tpot_distribution,
                           expected_percentiles.tpot_distribution) ||
        !same_distribution(metrics.end_to_end_latency_distribution,
                           expected_percentiles.end_to_end_latency_distribution)) {
        return fail("F6B_METRIC_DISTRIBUTION_MISMATCH",
                    "metric distributions must be recomputed from eligible request samples",
                    "/metrics/distributions");
    }
    populate_metric_percentile_subjects(expected_percentiles);
    if (metrics.percentile_subjects.size() != expected_percentiles.percentile_subjects.size()) {
        return fail("F6B_PERCENTILE_SELECTION_MISMATCH",
                    "percentile selections must cover every canonical metric and percentile",
                    "/metrics/percentile_subjects");
    }
    std::set<std::pair<std::string, std::uint64_t>> percentile_keys;
    for (const auto &selection : metrics.percentile_subjects) {
        const auto key = std::make_pair(selection.metric_kind, selection.percentile);
        if (!percentile_keys.insert(key).second) {
            return fail("F6B_PERCENTILE_SELECTION_MISMATCH",
                        "percentile selection identities must be unique",
                        "/metrics/percentile_subjects");
        }
        const auto expected = std::find_if(
            expected_percentiles.percentile_subjects.begin(),
            expected_percentiles.percentile_subjects.end(), [&](const auto &candidate) {
                return candidate.metric_kind == selection.metric_kind &&
                       candidate.percentile == selection.percentile;
            });
        if (expected == expected_percentiles.percentile_subjects.end() ||
            selection.value_ps != expected->value_ps ||
            selection.selection_rule != expected->selection_rule ||
            selection.selection_semantics != expected->selection_semantics ||
            selection.selected_request_id != expected->selected_request_id ||
            selection.member_request_ids != expected->member_request_ids) {
            return fail("F6B_PERCENTILE_SELECTION_MISMATCH",
                        "percentile values and members must be recomputed from eligible samples",
                        "/metrics/percentile_subjects");
        }
    }
    for (size_t index = 0; index < metrics.percentile_subjects.size(); ++index) {
        const auto &selection = metrics.percentile_subjects[index];
        if (selection.selection_semantics == "single_request") {
            if (selection.selected_request_id.empty() || selection.member_request_ids.size() != 1 ||
                selection.selected_request_id != selection.member_request_ids.front()) {
                return fail("F6B_PERCENTILE_SINGLE_SUBJECT_INVALID",
                            "single-request percentile selection is inconsistent",
                            "/metrics/percentile_subjects/" + std::to_string(index));
            }
        } else if (selection.selection_semantics == "tie_no_single_request") {
            if (!selection.selected_request_id.empty() || selection.member_request_ids.size() < 2) {
                return fail("F6B_PERCENTILE_TIE_INVALID",
                            "tie percentile must expose members without forcing one request",
                            "/metrics/percentile_subjects/" + std::to_string(index));
            }
        } else if (selection.selection_semantics != "not_applicable") {
            return fail("F6B_PERCENTILE_SEMANTICS_UNSUPPORTED",
                        "unsupported percentile selection semantics",
                        "/metrics/percentile_subjects/" + std::to_string(index) +
                            "/selection_semantics");
        }
        for (const auto &id : selection.member_request_ids) {
            if (request_ids.find(id) == request_ids.end()) {
                return fail("F6B_DANGLING_PERCENTILE_REQUEST",
                            "percentile request subject does not resolve",
                            "/metrics/percentile_subjects/" + std::to_string(index));
            }
        }
        std::set<std::string> subject_request_ids;
        for (const auto &subject : selection.subject_refs) {
            if (subject.kind != "request" || subject.id.empty() ||
                subject.request_id != subject.id ||
                !subject_request_ids.insert(subject.id).second) {
                return fail("F6B_PERCENTILE_SUBJECT_REF_INVALID",
                            "percentile subject_refs must be unique structured request IDs",
                            "/metrics/percentile_subjects/" + std::to_string(index) +
                                "/subject_refs");
            }
        }
        const std::set<std::string> member_ids(selection.member_request_ids.begin(),
                                               selection.member_request_ids.end());
        if (subject_request_ids != member_ids) {
            return fail("F6B_PERCENTILE_SUBJECT_SET_MISMATCH",
                        "percentile subject_refs must exactly match the backend-selected members",
                        "/metrics/percentile_subjects/" + std::to_string(index) +
                            "/subject_refs");
        }
    }

    std::set<std::string> fabric_domain_ids;
    for (size_t index = 0; index < metrics.system_metrics.fabric_domain_utilization.size();
         ++index) {
        const std::string &domain_id =
            metrics.system_metrics.fabric_domain_utilization[index].domain_id;
        if (domain_id.empty() || !fabric_domain_ids.insert(domain_id).second) {
            return fail("F6B_FABRIC_CONTRIBUTION_REFERENCE_INVALID",
                        "Fabric domain contribution IDs must be nonempty and unique",
                        "/metrics/system_summary/fabric_domain_utilization/" +
                            std::to_string(index) + "/domain_id");
        }
    }
    std::set<std::string> request_contribution_ids;
    for (size_t index = 0; index < metrics.system_metrics.request_fabric_contributions.size();
         ++index) {
        const auto &request = metrics.system_metrics.request_fabric_contributions[index];
        if (request.request_id.empty() || request_ids.count(request.request_id) != 1 ||
            !request_contribution_ids.insert(request.request_id).second ||
            request.dominant_domain_id.empty() ||
            fabric_domain_ids.count(request.dominant_domain_id) != 1) {
            return fail(
                "F6B_FABRIC_CONTRIBUTION_REFERENCE_INVALID",
                "Fabric request contributions must resolve uniquely to request metrics "
                "and a declared Fabric domain (request_id=" +
                    request.request_id + ", dominant_domain_id=" + request.dominant_domain_id + ")",
                "/metrics/system_summary/request_fabric_contributions/" + std::to_string(index));
        }
    }

    std::map<std::string, std::string> phase_pointers;
    std::map<std::string, std::string> phase_request_ids;
    std::map<std::string, std::string> phase_collective_ids;
    struct RequestPhaseAggregate {
        uint64_t record_count = 0;
        uint64_t busy_time_ps = 0;
        double queue_delay_us = 0.0;
        double congestion_delay_us = 0.0;
        double runtime_us = 0.0;
        size_t phase_count = 0;
        std::map<std::string, double> domain_delay_us;
        std::map<std::string, double> phase_delay_us;
        std::map<std::string, std::string> phase_collective_ids;
    };
    std::map<std::string, RequestPhaseAggregate> request_phase_aggregates;
    std::map<std::string, std::set<std::string>> memory_event_pointers;
    std::map<std::string, std::set<std::string>> device_task_pointers;
    std::map<std::string, std::set<std::string>> collective_pointers;
    for (size_t index = 0; index < metrics.system_metrics.phase_fabric_contributions.size();
         ++index) {
        const auto &phase = metrics.system_metrics.phase_fabric_contributions[index];
        const std::string pointer =
            "/system_summary/phase_fabric_contributions/" + std::to_string(index);
        if (phase.phase_id.empty() || !phase_pointers.emplace(phase.phase_id, pointer).second) {
            return fail("F6B_DUPLICATE_PHASE_ID", "phase IDs must be nonempty and unique",
                        "/metrics" + pointer + "/phase_id");
        }
        if (phase.request_id.empty() || request_ids.count(phase.request_id) != 1 ||
            request_contribution_ids.count(phase.request_id) != 1 || phase.domain_id.empty() ||
            fabric_domain_ids.count(phase.domain_id) != 1) {
            return fail("F6B_FABRIC_CONTRIBUTION_REFERENCE_INVALID",
                        "Fabric phases must resolve uniquely through request metrics, request "
                        "contributions, and declared Fabric domains",
                        "/metrics" + pointer);
        }
        phase_request_ids.emplace(phase.phase_id, phase.request_id);
        phase_collective_ids.emplace(phase.phase_id, phase.collective_id);
        auto &aggregate = request_phase_aggregates[phase.request_id];
        if (phase.record_count > std::numeric_limits<uint64_t>::max() - aggregate.record_count ||
            phase.busy_time_ps > std::numeric_limits<uint64_t>::max() - aggregate.busy_time_ps) {
            return fail("F6B_FABRIC_CONTRIBUTION_AGGREGATE_MISMATCH",
                        "Fabric phase counts must aggregate without overflow",
                        "/metrics" + pointer);
        }
        aggregate.record_count += phase.record_count;
        aggregate.busy_time_ps += phase.busy_time_ps;
        aggregate.queue_delay_us += phase.queue_delay_us;
        aggregate.congestion_delay_us += phase.congestion_delay_us;
        aggregate.runtime_us += phase.runtime_us;
        ++aggregate.phase_count;
        aggregate.domain_delay_us[phase.domain_id] +=
            phase.queue_delay_us + phase.congestion_delay_us;
        aggregate.phase_delay_us[phase.phase_id] +=
            phase.queue_delay_us + phase.congestion_delay_us;
        aggregate.phase_collective_ids[phase.phase_id] = phase.collective_id;
        if (!phase.memory_event_id.empty()) {
            memory_event_pointers[phase.memory_event_id].insert(pointer);
        }
        if (!phase.device_task_id.empty()) {
            device_task_pointers[phase.device_task_id].insert(pointer);
        }
        if (!phase.not_s5_collective && !phase.collective_id.empty()) {
            collective_pointers[phase.collective_id].insert(pointer);
        }
    }
    for (size_t index = 0; index < metrics.system_metrics.request_fabric_contributions.size();
         ++index) {
        const auto &request = metrics.system_metrics.request_fabric_contributions[index];
        const auto aggregate = request_phase_aggregates.find(request.request_id);
        const auto phase_request = phase_request_ids.find(request.dominant_phase_id);
        const auto phase_collective = phase_collective_ids.find(request.dominant_phase_id);
        if (aggregate == request_phase_aggregates.end() || request.dominant_phase_id.empty() ||
            phase_request == phase_request_ids.end() ||
            phase_request->second != request.request_id ||
            phase_collective == phase_collective_ids.end() ||
            phase_collective->second != request.dominant_collective_id) {
            return fail("F6B_FABRIC_CONTRIBUTION_REFERENCE_INVALID",
                        "Fabric request contributions must resolve their dominant phase and "
                        "collective within the same request hierarchy",
                        "/metrics/system_summary/request_fabric_contributions/" +
                            std::to_string(index));
        }
        const auto &expected = aggregate->second;
        const auto aggregate_double_matches = [&](const double actual, const double recomputed) {
            const double scale = std::max({1.0, std::abs(actual), std::abs(recomputed)});
            const double operation_factor =
                static_cast<double>(std::max<size_t>(1, expected.phase_count));
            return std::abs(actual - recomputed) <=
                   scale * std::numeric_limits<double>::epsilon() * operation_factor * 8.0;
        };
        const double expected_queue_ratio =
            expected.runtime_us > 0.0 ? expected.queue_delay_us / expected.runtime_us : 0.0;
        const double expected_congestion_ratio =
            expected.runtime_us > 0.0 ? expected.congestion_delay_us / expected.runtime_us : 0.0;
        const std::string expected_delay_kind =
            expected.queue_delay_us == 0.0 && expected.congestion_delay_us == 0.0
                ? "none"
                : (expected.queue_delay_us >= expected.congestion_delay_us ? "queue_delay"
                                                                           : "congestion_delay");
        const auto dominant_domain = std::max_element(
            expected.domain_delay_us.begin(), expected.domain_delay_us.end(),
            [](const auto &left, const auto &right) { return left.second < right.second; });
        const auto dominant_phase = std::max_element(
            expected.phase_delay_us.begin(), expected.phase_delay_us.end(),
            [](const auto &left, const auto &right) { return left.second < right.second; });
        const std::string expected_domain_id =
            dominant_domain == expected.domain_delay_us.end() ? "" : dominant_domain->first;
        const std::string expected_phase_id =
            dominant_phase == expected.phase_delay_us.end() ? "" : dominant_phase->first;
        const auto expected_collective = expected.phase_collective_ids.find(expected_phase_id);
        const std::string expected_collective_id =
            expected_collective == expected.phase_collective_ids.end()
                ? ""
                : expected_collective->second;
        if (request.record_count != expected.record_count ||
            request.busy_time_ps != expected.busy_time_ps ||
            !aggregate_double_matches(request.queue_delay_us, expected.queue_delay_us) ||
            !aggregate_double_matches(request.congestion_delay_us, expected.congestion_delay_us) ||
            !aggregate_double_matches(request.runtime_us, expected.runtime_us) ||
            !aggregate_double_matches(request.queue_delay_ratio, expected_queue_ratio) ||
            !aggregate_double_matches(request.congestion_delay_ratio, expected_congestion_ratio) ||
            request.dominant_domain_id != expected_domain_id ||
            request.dominant_phase_id != expected_phase_id ||
            request.dominant_collective_id != expected_collective_id ||
            request.dominant_delay_kind != expected_delay_kind) {
            return fail("F6B_FABRIC_CONTRIBUTION_AGGREGATE_MISMATCH",
                        "Fabric request contributions must equal the aggregate of their "
                        "declared phase hierarchy",
                        "/metrics/system_summary/request_fabric_contributions/" +
                            std::to_string(index));
        }
    }

    std::set<std::string> cause_ids;
    std::set<std::string> attribution_ids;
    std::map<std::string, std::string> cause_pointers;
    std::map<std::string, std::string> attribution_pointers;
    if (tail != nullptr) {
        for (size_t index = 0; index < tail->cause_chain.size(); ++index) {
            if (tail->cause_chain[index].cause_id.empty() ||
                !cause_ids.insert(tail->cause_chain[index].cause_id).second) {
                return fail("F6B_DUPLICATE_CAUSE_ID", "cause IDs must be nonempty and unique",
                            "/tail/cause_chain/" + std::to_string(index) + "/cause_id");
            }
            cause_pointers.emplace(tail->cause_chain[index].cause_id,
                                   "/cause_chain/" + std::to_string(index));
        }
        for (size_t index = 0; index < tail->attribution_ranking.size(); ++index) {
            if (tail->attribution_ranking[index].attribution_id.empty() ||
                !attribution_ids.insert(tail->attribution_ranking[index].attribution_id).second) {
                return fail("F6B_DUPLICATE_ATTRIBUTION_ID",
                            "attribution IDs must be nonempty and unique",
                            "/tail/attribution_ranking/" + std::to_string(index) +
                                "/attribution_id");
            }
            attribution_pointers.emplace(tail->attribution_ranking[index].attribution_id,
                                         "/attribution_ranking/" + std::to_string(index));
        }
    }
    std::set<std::string> stage_ids;
    std::map<std::string, std::string> stage_pointers;
    if (envelope.end_time_ps < envelope.start_time_ps) {
        return fail("F6B_EXECUTION_TIME_RANGE_INVALID",
                    "the S7 execution envelope must have a nondecreasing observation interval",
                    "/execution_envelope/end_time_ps");
    }
    for (size_t index = 0; index < envelope.stages.size(); ++index) {
        const auto &stage = envelope.stages[index];
        if (stage.end_time_ps < stage.start_time_ps ||
            stage.start_time_ps < envelope.start_time_ps ||
            stage.end_time_ps > envelope.end_time_ps) {
            return fail("F6B_EXECUTION_TIME_RANGE_INVALID",
                        "every S7 stage must have a nondecreasing interval contained in the "
                        "execution envelope observation interval",
                        "/execution_envelope/stages/" + std::to_string(index));
        }
        if (stage.stage_id.empty() || !stage_ids.insert(stage.stage_id).second) {
            return fail("F6B_DUPLICATE_STAGE_ID", "stage IDs must be nonempty and unique",
                        "/execution_envelope/stages/" + std::to_string(index) + "/stage_id");
        }
        stage_pointers.emplace(stage.stage_id, "/stages/" + std::to_string(index));
    }
    std::set<std::string> check_ids;
    std::map<std::string, std::string> check_pointers;
    for (size_t index = 0; index < validation.checks.size(); ++index) {
        if (validation.checks[index].check_id.empty() ||
            !check_ids.insert(validation.checks[index].check_id).second) {
            return fail("F6B_DUPLICATE_CHECK_ID", "check IDs must be nonempty and unique",
                        "/validation/checks/" + std::to_string(index) + "/check_id");
        }
        check_pointers.emplace(validation.checks[index].check_id,
                               "/checks/" + std::to_string(index));
    }

    const std::map<std::string, std::string> schemas = {
        {"metrics", kMetricsReportSchemaVersion},
        {"tail-cause-chain", kTailCauseChainReportSchemaVersion},
        {"execution-envelope", kS7ExecutionEnvelopeSchemaVersion},
        {"validation", kValidationReportSchemaVersion},
        {kRunEvidenceArtifactId, kRunBoundDesEvidenceSchemaVersion},
    };
    const auto validate_subject = [&](const StructuredSubjectRef &subject,
                                      const std::string &path) -> ContractResult {
        const bool resolved =
            (subject.kind == "request" && subject.request_id == subject.id &&
             request_ids.count(subject.id) != 0) ||
            (subject.kind == "fabric_phase" && subject.phase_id == subject.id &&
             phase_pointers.count(subject.id) != 0) ||
            (subject.kind == "memory_event" && subject.memory_event_id == subject.id &&
             memory_event_pointers.count(subject.id) != 0) ||
            (subject.kind == "device_task" && subject.device_task_id == subject.id &&
             device_task_pointers.count(subject.id) != 0) ||
            (subject.kind == "collective" && subject.collective_id == subject.id &&
             collective_pointers.count(subject.id) != 0) ||
            (subject.kind == "cause" && subject.cause_id == subject.id &&
             cause_ids.count(subject.id) != 0) ||
            (subject.kind == "attribution" && subject.attribution_id == subject.id &&
             attribution_ids.count(subject.id) != 0) ||
            (subject.kind == "stage" && subject.stage_id == subject.id &&
             stage_ids.count(subject.id) != 0) ||
            (subject.kind == "check" && subject.check_id == subject.id &&
             check_ids.count(subject.id) != 0) ||
            (subject.kind == "run" && subject.id == metrics.run_id);
        if (!resolved) {
            return fail("F6B_DANGLING_SUBJECT_REF",
                        "structured subject reference does not resolve by its typed stable ID",
                        path);
        }
        return contract_success();
    };
    const auto pointer_resolves = [&](const StructuredEvidenceRef &ref) {
        if (ref.artifact_id == "metrics" && ref.subject.kind == "request") {
            const auto pointer = request_pointers.find(ref.subject.id);
            return pointer != request_pointers.end() && pointer->second == ref.json_pointer;
        }
        if (ref.artifact_id == "metrics" && ref.subject.kind == "fabric_phase") {
            const auto pointer = phase_pointers.find(ref.subject.id);
            return pointer != phase_pointers.end() && pointer->second == ref.json_pointer;
        }
        const auto resource_pointer_matches = [&](const auto &pointers) {
            const auto found = pointers.find(ref.subject.id);
            return found != pointers.end() && found->second.count(ref.json_pointer) != 0;
        };
        if (ref.artifact_id == "metrics" && ref.subject.kind == "memory_event") {
            return resource_pointer_matches(memory_event_pointers);
        }
        if (ref.artifact_id == "metrics" && ref.subject.kind == "device_task") {
            return resource_pointer_matches(device_task_pointers);
        }
        if (ref.artifact_id == "metrics" && ref.subject.kind == "collective") {
            return resource_pointer_matches(collective_pointers);
        }
        if (ref.artifact_id == "tail-cause-chain" && ref.subject.kind == "cause") {
            const auto pointer = cause_pointers.find(ref.subject.id);
            return pointer != cause_pointers.end() && pointer->second == ref.json_pointer;
        }
        if (ref.artifact_id == "tail-cause-chain" && ref.subject.kind == "attribution") {
            const auto pointer = attribution_pointers.find(ref.subject.id);
            return pointer != attribution_pointers.end() && pointer->second == ref.json_pointer;
        }
        if (ref.artifact_id == "execution-envelope" && ref.subject.kind == "stage") {
            const auto pointer = stage_pointers.find(ref.subject.id);
            return pointer != stage_pointers.end() && pointer->second == ref.json_pointer;
        }
        if (ref.artifact_id == "validation" && ref.subject.kind == "check") {
            const auto pointer = check_pointers.find(ref.subject.id);
            return pointer != check_pointers.end() && pointer->second == ref.json_pointer;
        }
        return ref.artifact_id == kRunEvidenceArtifactId && ref.subject.kind == "run" &&
               run_bound_des != nullptr && ref.json_pointer == "/run_id";
    };
    const auto validate_refs = [&](const std::vector<StructuredEvidenceRef> &refs,
                                   const std::string &path) -> ContractResult {
        for (size_t index = 0; index < refs.size(); ++index) {
            const auto &ref = refs[index];
            const auto schema = schemas.find(ref.artifact_id);
            if (schema == schemas.end() || schema->second != ref.schema_identity) {
                return fail("F6B_UNSUPPORTED_EVIDENCE_SCHEMA",
                            "structured evidence reference uses an unsupported artifact schema",
                            path + "/" + std::to_string(index) + "/schema_identity");
            }
            if (ref.run_id != metrics.run_id || ref.json_pointer.empty() ||
                ref.json_pointer.front() != '/' || ref.subject.kind.empty() ||
                ref.subject.id.empty()) {
                return fail("F6B_DANGLING_EVIDENCE_REF",
                            "structured evidence reference is incomplete or run-mismatched",
                            path + "/" + std::to_string(index));
            }
            if (ref.availability != "available" && ref.availability != "partial" &&
                ref.availability != "run_scope_only" &&
                ref.availability != "not_applicable") {
                return fail("F6B_EVIDENCE_AVAILABILITY_UNSUPPORTED",
                            "structured evidence availability is unsupported",
                            path + "/" + std::to_string(index) + "/availability");
            }
            ContractResult subject_result = validate_subject(
                ref.subject, path + "/" + std::to_string(index) + "/subject");
            if (!subject_result.succeeded()) {
                return subject_result;
            }
            if (!pointer_resolves(ref)) {
                return fail("F6B_DANGLING_EVIDENCE_POINTER",
                            "JSON Pointer and structured subject must resolve the same stable ID",
                            path + "/" + std::to_string(index) + "/json_pointer");
            }
        }
        return contract_success();
    };
    const auto validate_subjects = [&](const std::vector<StructuredSubjectRef> &subjects,
                                       const std::string &path) -> ContractResult {
        for (size_t index = 0; index < subjects.size(); ++index) {
            ContractResult result =
                validate_subject(subjects[index], path + "/" + std::to_string(index));
            if (!result.succeeded()) {
                return result;
            }
        }
        return contract_success();
    };
    if (tail != nullptr) {
        for (size_t index = 0; index < tail->cause_chain.size(); ++index) {
            ContractResult subjects = validate_subjects(
                tail->cause_chain[index].subject_refs,
                "/tail/cause_chain/" + std::to_string(index) + "/subject_refs");
            if (!subjects.succeeded()) {
                return subjects;
            }
            ContractResult result = validate_refs(tail->cause_chain[index].evidence_refs,
                                                  "/tail/cause_chain/" +
                                                      std::to_string(index) + "/evidence_refs");
            if (!result.succeeded()) {
                return result;
            }
        }
        for (size_t index = 0; index < tail->attribution_ranking.size(); ++index) {
            ContractResult subjects = validate_subjects(
                tail->attribution_ranking[index].subject_refs,
                "/tail/attribution_ranking/" + std::to_string(index) + "/subject_refs");
            if (!subjects.succeeded()) {
                return subjects;
            }
            ContractResult result = validate_refs(
                tail->attribution_ranking[index].evidence_refs,
                "/tail/attribution_ranking/" + std::to_string(index) + "/evidence_refs");
            if (!result.succeeded()) {
                return result;
            }
        }
    }
    ContractResult envelope_refs =
        validate_refs(envelope.evidence_refs, "/execution_envelope/evidence_refs");
    if (!envelope_refs.succeeded()) {
        return envelope_refs;
    }
    for (size_t index = 0; index < envelope.stages.size(); ++index) {
        ContractResult subjects = validate_subjects(
            envelope.stages[index].subject_refs,
            "/execution_envelope/stages/" + std::to_string(index) + "/subject_refs");
        if (!subjects.succeeded()) {
            return subjects;
        }
        ContractResult result = validate_refs(envelope.stages[index].evidence_refs,
                                              "/execution_envelope/stages/" +
                                                  std::to_string(index) + "/evidence_refs");
        if (!result.succeeded()) {
            return result;
        }
    }
    for (size_t index = 0; index < validation.checks.size(); ++index) {
        ContractResult subjects = validate_subjects(
            validation.checks[index].subject_refs,
            "/validation/checks/" + std::to_string(index) + "/subject_refs");
        if (!subjects.succeeded()) {
            return subjects;
        }
        ContractResult result = validate_refs(validation.checks[index].evidence_refs,
                                              "/validation/checks/" +
                                                  std::to_string(index) + "/evidence_refs");
        if (!result.succeeded()) {
            return result;
        }
    }
    if (run_bound_des != nullptr) {
        ContractResult result = validate_run_bound_des_evidence(*run_bound_des);
        if (!result.succeeded()) {
            return result;
        }
    }
    if (tail != nullptr) {
        TailCauseChainReport audited_tail = *tail;
        S9::apply_tail_attribution_audit(audited_tail);
        if (audited_tail.attribution_audit_status == "failed") {
            return fail("F6B_TAIL_ATTRIBUTION_AUDIT_FAILED",
                        "F6B tail attribution must satisfy the canonical S9 ranking, share, "
                        "conservation, and propagation audit",
                        "/tail_cause_chain/attribution_audit");
        }
        if (tail->attribution_audit_status != audited_tail.attribution_audit_status ||
            tail->attribution_evidence_tier != audited_tail.attribution_evidence_tier ||
            tail->attribution_score_total_ps != audited_tail.attribution_score_total_ps ||
            tail->attribution_share_sum != audited_tail.attribution_share_sum ||
            tail->attribution_conserved != audited_tail.attribution_conserved ||
            tail->attribution_propagation_complete !=
                audited_tail.attribution_propagation_complete ||
            tail->attribution_audit_issues != audited_tail.attribution_audit_issues) {
            return fail("F6B_TAIL_ATTRIBUTION_AUDIT_MISMATCH",
                        "serialized tail attribution audit fields must equal a fresh canonical "
                        "S9 audit",
                        "/tail_cause_chain/attribution_audit");
        }
    }
    return contract_success();
}

} // namespace TileSim::Core
